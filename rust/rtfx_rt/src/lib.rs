//! rtfx_rt: hardware ray-traced shadows for the sister Breath of the Wild recompilation's renderer (runtime/nvn/vulkan/rtfx.inc), as a C-ABI cdylib.
//!
//! What it does per eye and frame, all recorded into the command buffer the renderer hands in:
//!   1. verts.comp: the eye's depth buffer becomes a grid of world-space vertices (one per `grid` pixels; sky = NaN, which makes a triangle inactive);
//!   2. idx.comp:   the grid's cells become two triangles each, or nothing where the surface is not continuous (silhouettes);
//!   3. a bottom-level acceleration structure is built over that mesh, and a one-instance top-level one over it;
//!   4. shadow.comp: one ray_query ray per output pixel towards a random point of the sun's disc (soft shadows), result 0/1 into a storage image.
//! The same plumbing takes real geometry later: replace steps 1-2 by the draws' own vertex/index buffers (BLAS per static mesh, one TLAS instance per draw).
//! Nothing here owns a Vulkan device: the renderer passes its handles in (`rtfx_rt_create`), and the extensions (VK_KHR_acceleration_structure,
//! VK_KHR_ray_query, VK_KHR_deferred_host_operations) plus the bufferDeviceAddress / accelerationStructure / rayQuery features must be enabled on it.
//! Built as an msvc cdylib (no download: `ash` only, loaded through the renderer's vkGetInstanceProcAddr), loaded by the renderer with LoadLibrary.

use ash::{khr, vk};
use std::ffi::c_void;
use std::ptr::null_mut;

pub const ABI_VERSION: u32 = 1;

#[repr(C)]
pub struct RtfxRtDesc {
    pub get_instance_proc_addr: vk::PFN_vkGetInstanceProcAddr,
    pub instance: vk::Instance,
    pub phys: vk::PhysicalDevice,
    pub device: vk::Device,
    pub queue_family: u32,
}

#[repr(C)]
pub struct RtfxRtShadowDesc {
    pub cb: vk::CommandBuffer,
    pub depth_view: vk::ImageView, // sampled, layout GENERAL
    pub out_view: vk::ImageView,   // storage image (R16F), layout GENERAL, out_w x out_h
    pub render_w: u32,
    pub render_h: u32,
    pub out_w: u32,
    pub out_h: u32,
    pub c2w: [f32; 16], // camera-relative clip -> world, the shaders' four columns
    pub sun: [f32; 4],  // direction towards the sun, angular radius (radians)
    pub flags: u32,     // 1 clip y up, 2 depth was -1..1, 4 reversed Z
    pub frame: u32,
    pub grid: u32, // pixels per mesh cell (4 .. 16)
    pub bias: f32, // normal offset, in mesh cells
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Push {
    c2w: [f32; 16],
    a: [f32; 4],
    sun: [f32; 4],
    g: [f32; 4],
    f: [u32; 4],
}

struct Buf {
    buf: vk::Buffer,
    mem: vk::DeviceMemory,
    addr: u64,
    size: u64,
}

struct Mesh {
    w: u32,
    h: u32,
    grid: u32,
    nv: (u32, u32),
    verts: Buf,
    idx: Buf,
    blas_buf: Buf,
    blas: vk::AccelerationStructureKHR,
    blas_scratch: Buf,
    tlas_buf: Buf,
    tlas: vk::AccelerationStructureKHR,
    tlas_scratch: Buf,
    inst: Buf,
    prims: u32,
}

pub struct Ctx {
    dev: ash::Device,
    asl: khr::acceleration_structure::Device,
    mem_props: vk::PhysicalDeviceMemoryProperties,
    sampler: vk::Sampler,
    dsl: vk::DescriptorSetLayout,
    layout: vk::PipelineLayout,
    pool: vk::DescriptorPool,
    sets: Vec<vk::DescriptorSet>,
    next_set: usize,
    p_verts: vk::Pipeline,
    p_idx: vk::Pipeline,
    p_shadow: vk::Pipeline,
    mesh: Option<Mesh>,
    last_err: String,
}

const SETS: usize = 24;

fn find_mem(mp: &vk::PhysicalDeviceMemoryProperties, bits: u32, want: vk::MemoryPropertyFlags) -> Option<u32> {
    (0..mp.memory_type_count).find(|&i| bits & (1 << i) != 0 && mp.memory_types[i as usize].property_flags.contains(want))
}

impl Ctx {
    unsafe fn buffer(&self, size: u64, usage: vk::BufferUsageFlags, host: bool) -> Result<Buf, String> {
        let usage = usage | vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS;
        let ci = vk::BufferCreateInfo::default().size(size.max(256)).usage(usage).sharing_mode(vk::SharingMode::EXCLUSIVE);
        let buf = self.dev.create_buffer(&ci, None).map_err(|e| format!("create_buffer: {e:?}"))?;
        let req = self.dev.get_buffer_memory_requirements(buf);
        let want = if host { vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT } else { vk::MemoryPropertyFlags::DEVICE_LOCAL };
        let ty = find_mem(&self.mem_props, req.memory_type_bits, want).ok_or("no memory type")?;
        let mut fl = vk::MemoryAllocateFlagsInfo::default().flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
        let ai = vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(ty).push_next(&mut fl);
        let mem = self.dev.allocate_memory(&ai, None).map_err(|e| format!("allocate_memory: {e:?}"))?;
        self.dev.bind_buffer_memory(buf, mem, 0).map_err(|e| format!("bind: {e:?}"))?;
        let addr = self.dev.get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(buf));
        Ok(Buf { buf, mem, addr, size: req.size })
    }

    unsafe fn free_buf(&self, b: &Buf) {
        self.dev.destroy_buffer(b.buf, None);
        self.dev.free_memory(b.mem, None);
    }

    unsafe fn free_mesh(&mut self) {
        if let Some(m) = self.mesh.take() {
            let _ = self.dev.device_wait_idle();
            self.asl.destroy_acceleration_structure(m.blas, None);
            self.asl.destroy_acceleration_structure(m.tlas, None);
            for b in [&m.verts, &m.idx, &m.blas_buf, &m.blas_scratch, &m.tlas_buf, &m.tlas_scratch, &m.inst] {
                self.free_buf(b);
            }
        }
    }

    unsafe fn make_mesh(&mut self, w: u32, h: u32, grid: u32) -> Result<(), String> {
        self.free_mesh();
        let nv = (w / grid + 2, h / grid + 2);
        let nverts = nv.0 as u64 * nv.1 as u64;
        let quads = (nv.0 - 1) as u64 * (nv.1 - 1) as u64;
        let prims = (quads * 2) as u32;
        let verts = self.buffer(nverts * 16, vk::BufferUsageFlags::STORAGE_BUFFER | vk::BufferUsageFlags::ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_KHR, false)?;
        let idx = self.buffer(quads * 6 * 4, vk::BufferUsageFlags::STORAGE_BUFFER | vk::BufferUsageFlags::ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_KHR, false)?;
        let tri = vk::AccelerationStructureGeometryTrianglesDataKHR::default()
            .vertex_format(vk::Format::R32G32B32_SFLOAT)
            .vertex_data(vk::DeviceOrHostAddressConstKHR { device_address: verts.addr })
            .vertex_stride(16)
            .max_vertex((nverts - 1) as u32)
            .index_type(vk::IndexType::UINT32)
            .index_data(vk::DeviceOrHostAddressConstKHR { device_address: idx.addr });
        let geo = [vk::AccelerationStructureGeometryKHR::default()
            .geometry_type(vk::GeometryTypeKHR::TRIANGLES)
            .flags(vk::GeometryFlagsKHR::OPAQUE)
            .geometry(vk::AccelerationStructureGeometryDataKHR { triangles: tri })];
        let bi = vk::AccelerationStructureBuildGeometryInfoKHR::default()
            .ty(vk::AccelerationStructureTypeKHR::BOTTOM_LEVEL)
            .flags(vk::BuildAccelerationStructureFlagsKHR::PREFER_FAST_BUILD)
            .geometries(&geo);
        let mut sz = vk::AccelerationStructureBuildSizesInfoKHR::default();
        self.asl.get_acceleration_structure_build_sizes(vk::AccelerationStructureBuildTypeKHR::DEVICE, &bi, &[prims], &mut sz);
        let blas_buf = self.buffer(sz.acceleration_structure_size, vk::BufferUsageFlags::ACCELERATION_STRUCTURE_STORAGE_KHR, false)?;
        let blas_scratch = self.buffer(sz.build_scratch_size, vk::BufferUsageFlags::STORAGE_BUFFER, false)?;
        let blas = self
            .asl
            .create_acceleration_structure(
                &vk::AccelerationStructureCreateInfoKHR::default()
                    .buffer(blas_buf.buf)
                    .size(sz.acceleration_structure_size)
                    .ty(vk::AccelerationStructureTypeKHR::BOTTOM_LEVEL),
                None,
            )
            .map_err(|e| format!("create blas: {e:?}"))?;
        let blas_addr = self.asl.get_acceleration_structure_device_address(&vk::AccelerationStructureDeviceAddressInfoKHR::default().acceleration_structure(blas));
        // the one instance: identity, mask 0xFF, the BLAS's address (it is rebuilt in place, so this never changes)
        let inst = self.buffer(64, vk::BufferUsageFlags::ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_KHR, true)?;
        {
            let ptr = self.dev.map_memory(inst.mem, 0, 64, vk::MemoryMapFlags::empty()).map_err(|e| format!("map: {e:?}"))? as *mut u8;
            let mut i = vk::AccelerationStructureInstanceKHR {
                transform: vk::TransformMatrixKHR { matrix: [1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0] },
                instance_custom_index_and_mask: vk::Packed24_8::new(0, 0xFF),
                instance_shader_binding_table_record_offset_and_flags: vk::Packed24_8::new(0, vk::GeometryInstanceFlagsKHR::TRIANGLE_FACING_CULL_DISABLE.as_raw() as u8),
                acceleration_structure_reference: vk::AccelerationStructureReferenceKHR { device_handle: blas_addr },
            };
            std::ptr::copy_nonoverlapping(&mut i as *mut _ as *const u8, ptr, std::mem::size_of_val(&i));
            self.dev.unmap_memory(inst.mem);
        }
        let ig = vk::AccelerationStructureGeometryInstancesDataKHR::default()
            .array_of_pointers(false)
            .data(vk::DeviceOrHostAddressConstKHR { device_address: inst.addr });
        let tgeo = [vk::AccelerationStructureGeometryKHR::default()
            .geometry_type(vk::GeometryTypeKHR::INSTANCES)
            .flags(vk::GeometryFlagsKHR::OPAQUE)
            .geometry(vk::AccelerationStructureGeometryDataKHR { instances: ig })];
        let tbi = vk::AccelerationStructureBuildGeometryInfoKHR::default()
            .ty(vk::AccelerationStructureTypeKHR::TOP_LEVEL)
            .flags(vk::BuildAccelerationStructureFlagsKHR::PREFER_FAST_BUILD)
            .geometries(&tgeo);
        let mut tsz = vk::AccelerationStructureBuildSizesInfoKHR::default();
        self.asl.get_acceleration_structure_build_sizes(vk::AccelerationStructureBuildTypeKHR::DEVICE, &tbi, &[1], &mut tsz);
        let tlas_buf = self.buffer(tsz.acceleration_structure_size, vk::BufferUsageFlags::ACCELERATION_STRUCTURE_STORAGE_KHR, false)?;
        let tlas_scratch = self.buffer(tsz.build_scratch_size, vk::BufferUsageFlags::STORAGE_BUFFER, false)?;
        let tlas = self
            .asl
            .create_acceleration_structure(
                &vk::AccelerationStructureCreateInfoKHR::default()
                    .buffer(tlas_buf.buf)
                    .size(tsz.acceleration_structure_size)
                    .ty(vk::AccelerationStructureTypeKHR::TOP_LEVEL),
                None,
            )
            .map_err(|e| format!("create tlas: {e:?}"))?;
        self.mesh = Some(Mesh { w, h, grid, nv, verts, idx, blas_buf, blas, blas_scratch, tlas_buf, tlas, tlas_scratch, inst, prims });
        Ok(())
    }

    unsafe fn shadow(&mut self, d: &RtfxRtShadowDesc) -> Result<(), String> {
        let grid = d.grid.clamp(4, 16);
        let need = match &self.mesh {
            Some(m) => m.w != d.render_w || m.h != d.render_h || m.grid != grid,
            None => true,
        };
        if need {
            self.make_mesh(d.render_w, d.render_h, grid)?;
        }
        let m = self.mesh.as_ref().unwrap();
        let cb = d.cb;
        let set = self.sets[self.next_set];
        self.next_set = (self.next_set + 1) % self.sets.len();
        let dii = [vk::DescriptorImageInfo::default().sampler(self.sampler).image_view(d.depth_view).image_layout(vk::ImageLayout::GENERAL)];
        let vbi = [vk::DescriptorBufferInfo::default().buffer(m.verts.buf).range(vk::WHOLE_SIZE)];
        let ibi = [vk::DescriptorBufferInfo::default().buffer(m.idx.buf).range(vk::WHOLE_SIZE)];
        let tl = [m.tlas];
        let mut asw = vk::WriteDescriptorSetAccelerationStructureKHR::default().acceleration_structures(&tl);
        let oii = [vk::DescriptorImageInfo::default().image_view(d.out_view).image_layout(vk::ImageLayout::GENERAL)];
        let mut w = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(0).descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER).image_info(&dii),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(1).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&vbi),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(2).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&ibi),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(3).descriptor_type(vk::DescriptorType::ACCELERATION_STRUCTURE_KHR).push_next(&mut asw),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(4).descriptor_type(vk::DescriptorType::STORAGE_IMAGE).image_info(&oii),
        ];
        w[3].descriptor_count = 1;
        self.dev.update_descriptor_sets(&w, &[]);
        let push = Push {
            c2w: d.c2w,
            a: [d.render_w as f32, d.render_h as f32, d.out_w as f32, d.out_h as f32],
            sun: d.sun,
            g: [grid as f32, m.nv.0 as f32, m.nv.1 as f32, d.bias],
            f: [d.flags, d.frame, 0, 0],
        };
        let barrier = |src_stage, src_acc, dst_stage, dst_acc| {
            let mb = [vk::MemoryBarrier::default().src_access_mask(src_acc).dst_access_mask(dst_acc)];
            self.dev.cmd_pipeline_barrier(cb, src_stage, dst_stage, vk::DependencyFlags::empty(), &mb, &[], &[]);
        };
        let all = vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE;
        // everything the renderer wrote (the depth) and everything earlier frames read of these buffers
        barrier(vk::PipelineStageFlags::ALL_COMMANDS, all, vk::PipelineStageFlags::COMPUTE_SHADER, all);
        self.dev.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, self.layout, 0, &[set], &[]);
        let bytes = std::slice::from_raw_parts(&push as *const Push as *const u8, std::mem::size_of::<Push>());
        self.dev.cmd_push_constants(cb, self.layout, vk::ShaderStageFlags::COMPUTE, 0, bytes);
        let g8 = |n: u32| (n + 7) / 8;
        self.dev.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, self.p_verts);
        self.dev.cmd_dispatch(cb, g8(m.nv.0), g8(m.nv.1), 1);
        barrier(vk::PipelineStageFlags::COMPUTE_SHADER, vk::AccessFlags::SHADER_WRITE, vk::PipelineStageFlags::COMPUTE_SHADER, vk::AccessFlags::SHADER_READ);
        self.dev.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, self.p_idx);
        self.dev.cmd_dispatch(cb, g8(m.nv.0 - 1), g8(m.nv.1 - 1), 1);
        barrier(
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::AccessFlags::SHADER_WRITE,
            vk::PipelineStageFlags::ACCELERATION_STRUCTURE_BUILD_KHR,
            vk::AccessFlags::ACCELERATION_STRUCTURE_READ_KHR | vk::AccessFlags::SHADER_READ,
        );
        // the BLAS over the mesh
        let tri = vk::AccelerationStructureGeometryTrianglesDataKHR::default()
            .vertex_format(vk::Format::R32G32B32_SFLOAT)
            .vertex_data(vk::DeviceOrHostAddressConstKHR { device_address: m.verts.addr })
            .vertex_stride(16)
            .max_vertex(m.nv.0 * m.nv.1 - 1)
            .index_type(vk::IndexType::UINT32)
            .index_data(vk::DeviceOrHostAddressConstKHR { device_address: m.idx.addr });
        let geo = [vk::AccelerationStructureGeometryKHR::default()
            .geometry_type(vk::GeometryTypeKHR::TRIANGLES)
            .flags(vk::GeometryFlagsKHR::OPAQUE)
            .geometry(vk::AccelerationStructureGeometryDataKHR { triangles: tri })];
        let bi = [vk::AccelerationStructureBuildGeometryInfoKHR::default()
            .ty(vk::AccelerationStructureTypeKHR::BOTTOM_LEVEL)
            .flags(vk::BuildAccelerationStructureFlagsKHR::PREFER_FAST_BUILD)
            .mode(vk::BuildAccelerationStructureModeKHR::BUILD)
            .geometries(&geo)
            .dst_acceleration_structure(m.blas)
            .scratch_data(vk::DeviceOrHostAddressKHR { device_address: m.blas_scratch.addr })];
        let range = [vk::AccelerationStructureBuildRangeInfoKHR::default().primitive_count(m.prims)];
        let ranges: [&[vk::AccelerationStructureBuildRangeInfoKHR]; 1] = [&range];
        self.asl.cmd_build_acceleration_structures(cb, &bi, &ranges);
        barrier(
            vk::PipelineStageFlags::ACCELERATION_STRUCTURE_BUILD_KHR,
            vk::AccessFlags::ACCELERATION_STRUCTURE_WRITE_KHR,
            vk::PipelineStageFlags::ACCELERATION_STRUCTURE_BUILD_KHR,
            vk::AccessFlags::ACCELERATION_STRUCTURE_READ_KHR,
        );
        // the TLAS (one instance)
        let ig = vk::AccelerationStructureGeometryInstancesDataKHR::default()
            .array_of_pointers(false)
            .data(vk::DeviceOrHostAddressConstKHR { device_address: m.inst.addr });
        let tgeo = [vk::AccelerationStructureGeometryKHR::default()
            .geometry_type(vk::GeometryTypeKHR::INSTANCES)
            .flags(vk::GeometryFlagsKHR::OPAQUE)
            .geometry(vk::AccelerationStructureGeometryDataKHR { instances: ig })];
        let tbi = [vk::AccelerationStructureBuildGeometryInfoKHR::default()
            .ty(vk::AccelerationStructureTypeKHR::TOP_LEVEL)
            .flags(vk::BuildAccelerationStructureFlagsKHR::PREFER_FAST_BUILD)
            .mode(vk::BuildAccelerationStructureModeKHR::BUILD)
            .geometries(&tgeo)
            .dst_acceleration_structure(m.tlas)
            .scratch_data(vk::DeviceOrHostAddressKHR { device_address: m.tlas_scratch.addr })];
        let trange = [vk::AccelerationStructureBuildRangeInfoKHR::default().primitive_count(1)];
        let tranges: [&[vk::AccelerationStructureBuildRangeInfoKHR]; 1] = [&trange];
        self.asl.cmd_build_acceleration_structures(cb, &tbi, &tranges);
        barrier(
            vk::PipelineStageFlags::ACCELERATION_STRUCTURE_BUILD_KHR,
            vk::AccessFlags::ACCELERATION_STRUCTURE_WRITE_KHR,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::AccessFlags::ACCELERATION_STRUCTURE_READ_KHR,
        );
        self.dev.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, self.p_shadow);
        self.dev.cmd_dispatch(cb, g8(d.out_w), g8(d.out_h), 1);
        // the renderer's own passes read the result next
        barrier(vk::PipelineStageFlags::COMPUTE_SHADER, vk::AccessFlags::SHADER_WRITE, vk::PipelineStageFlags::ALL_COMMANDS, all);
        Ok(())
    }
}

unsafe fn make_pipeline(dev: &ash::Device, layout: vk::PipelineLayout, spv: &[u8]) -> Result<vk::Pipeline, String> {
    let words: Vec<u32> = spv.chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
    let sm = dev.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None).map_err(|e| format!("shader module: {e:?}"))?;
    let name = std::ffi::CString::new("main").unwrap();
    let stage = vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::COMPUTE).module(sm).name(&name);
    let ci = [vk::ComputePipelineCreateInfo::default().stage(stage).layout(layout)];
    let p = dev.create_compute_pipelines(vk::PipelineCache::null(), &ci, None).map_err(|e| format!("pipeline: {:?}", e.1))?;
    dev.destroy_shader_module(sm, None);
    Ok(p[0])
}

unsafe fn create(d: &RtfxRtDesc) -> Result<Box<Ctx>, String> {
    let sf = ash::StaticFn { get_instance_proc_addr: d.get_instance_proc_addr };
    let inst = ash::Instance::load(&sf, d.instance);
    let dev = ash::Device::load(inst.fp_v1_0(), d.device);
    let asl = khr::acceleration_structure::Device::new(&inst, &dev);
    let mem_props = inst.get_physical_device_memory_properties(d.phys);
    let sampler = dev
        .create_sampler(&vk::SamplerCreateInfo::default().mag_filter(vk::Filter::NEAREST).min_filter(vk::Filter::NEAREST).address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE).address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE), None)
        .map_err(|e| format!("sampler: {e:?}"))?;
    let cs = vk::ShaderStageFlags::COMPUTE;
    let bind = |i: u32, t: vk::DescriptorType| vk::DescriptorSetLayoutBinding::default().binding(i).descriptor_type(t).descriptor_count(1).stage_flags(cs);
    let bs = [
        bind(0, vk::DescriptorType::COMBINED_IMAGE_SAMPLER),
        bind(1, vk::DescriptorType::STORAGE_BUFFER),
        bind(2, vk::DescriptorType::STORAGE_BUFFER),
        bind(3, vk::DescriptorType::ACCELERATION_STRUCTURE_KHR),
        bind(4, vk::DescriptorType::STORAGE_IMAGE),
    ];
    let dsl = dev.create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(&bs), None).map_err(|e| format!("dsl: {e:?}"))?;
    let pr = [vk::PushConstantRange::default().stage_flags(cs).offset(0).size(std::mem::size_of::<Push>() as u32)];
    let sl = [dsl];
    let layout = dev.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().set_layouts(&sl).push_constant_ranges(&pr), None).map_err(|e| format!("layout: {e:?}"))?;
    let sizes = [
        vk::DescriptorPoolSize::default().ty(vk::DescriptorType::COMBINED_IMAGE_SAMPLER).descriptor_count(SETS as u32),
        vk::DescriptorPoolSize::default().ty(vk::DescriptorType::STORAGE_BUFFER).descriptor_count(2 * SETS as u32),
        vk::DescriptorPoolSize::default().ty(vk::DescriptorType::ACCELERATION_STRUCTURE_KHR).descriptor_count(SETS as u32),
        vk::DescriptorPoolSize::default().ty(vk::DescriptorType::STORAGE_IMAGE).descriptor_count(SETS as u32),
    ];
    let pool = dev.create_descriptor_pool(&vk::DescriptorPoolCreateInfo::default().max_sets(SETS as u32).pool_sizes(&sizes), None).map_err(|e| format!("pool: {e:?}"))?;
    let layouts = vec![dsl; SETS];
    let sets = dev.allocate_descriptor_sets(&vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(&layouts)).map_err(|e| format!("sets: {e:?}"))?;
    let p_verts = make_pipeline(&dev, layout, include_bytes!("../shaders/verts.spv"))?;
    let p_idx = make_pipeline(&dev, layout, include_bytes!("../shaders/idx.spv"))?;
    let p_shadow = make_pipeline(&dev, layout, include_bytes!("../shaders/shadow.spv"))?;
    Ok(Box::new(Ctx { dev, asl, mem_props, sampler, dsl, layout, pool, sets, next_set: 0, p_verts, p_idx, p_shadow, mesh: None, last_err: String::new() }))
}

#[no_mangle]
pub extern "C" fn rtfx_rt_abi_version() -> u32 {
    ABI_VERSION
}

/// Makes the context; NULL on failure (the reason is copied, NUL-terminated, into `err` when given).
#[no_mangle]
pub unsafe extern "C" fn rtfx_rt_create(desc: *const RtfxRtDesc, err: *mut u8, err_len: u32) -> *mut c_void {
    if desc.is_null() {
        return null_mut();
    }
    match std::panic::catch_unwind(|| create(&*desc)) {
        Ok(Ok(b)) => Box::into_raw(b) as *mut c_void,
        other => {
            let msg = match other {
                Ok(Err(e)) => e,
                _ => "panic".to_string(),
            };
            if !err.is_null() && err_len > 0 {
                let n = msg.len().min(err_len as usize - 1);
                std::ptr::copy_nonoverlapping(msg.as_ptr(), err, n);
                *err.add(n) = 0;
            }
            null_mut()
        }
    }
}

/// Records the mesh build, both acceleration structures and the shadow trace for one eye into d.cb. 0: ok, else an error (see rtfx_rt_last_error).
#[no_mangle]
pub unsafe extern "C" fn rtfx_rt_shadow(h: *mut c_void, d: *const RtfxRtShadowDesc) -> i32 {
    if h.is_null() || d.is_null() {
        return -1;
    }
    let ctx = &mut *(h as *mut Ctx);
    match ctx.shadow(&*d) {
        Ok(()) => 0,
        Err(e) => {
            ctx.last_err = e;
            -2
        }
    }
}

/// The last error of rtfx_rt_shadow, copied NUL-terminated into buf.
#[no_mangle]
pub unsafe extern "C" fn rtfx_rt_last_error(h: *mut c_void, buf: *mut u8, len: u32) {
    if h.is_null() || buf.is_null() || len == 0 {
        return;
    }
    let ctx = &*(h as *mut Ctx);
    let n = ctx.last_err.len().min(len as usize - 1);
    std::ptr::copy_nonoverlapping(ctx.last_err.as_ptr(), buf, n);
    *buf.add(n) = 0;
}

#[no_mangle]
pub unsafe extern "C" fn rtfx_rt_destroy(h: *mut c_void) {
    if h.is_null() {
        return;
    }
    let mut ctx = Box::from_raw(h as *mut Ctx);
    let _ = ctx.dev.device_wait_idle();
    ctx.free_mesh();
    ctx.dev.destroy_pipeline(ctx.p_verts, None);
    ctx.dev.destroy_pipeline(ctx.p_idx, None);
    ctx.dev.destroy_pipeline(ctx.p_shadow, None);
    ctx.dev.destroy_descriptor_pool(ctx.pool, None);
    ctx.dev.destroy_pipeline_layout(ctx.layout, None);
    ctx.dev.destroy_descriptor_set_layout(ctx.dsl, None);
    ctx.dev.destroy_sampler(ctx.sampler, None);
}
