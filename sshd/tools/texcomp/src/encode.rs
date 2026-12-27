//! Block encoders and decoders.
use crate::container::{self, Tex, ASTC, BC7};
use crate::image::{self, Img};
use intel_tex_2 as intel; // also pulls in the link lines of the prebuilt kernels

// intel_tex_2's own ASTC wrapper is a stub (its astc_encode is unimplemented!()), but the prebuilt library it links holds Intel's
// C driver (ispc_texcomp.h), so call that directly.
#[repr(C)]
struct RgbaSurface {
    ptr: *const u8,
    width: i32,
    height: i32,
    stride: i32,
}
#[repr(C)]
#[derive(Default)]
struct AstcSettings {
    block_width: i32,
    block_height: i32,
    channels: i32,
    fast_skip_threshold: i32,
    refine_iterations: i32,
}
extern "C" {
    fn GetProfile_astc_fast(s: *mut AstcSettings, bw: i32, bh: i32);
    fn GetProfile_astc_alpha_slow(s: *mut AstcSettings, bw: i32, bh: i32);
    fn CompressBlocksASTC(src: *const RgbaSurface, dst: *mut u8, s: *mut AstcSettings);
    fn astc_decode_block(block: *const u8, bw: u32, bh: u32, srgb: bool, rgba: *mut u8) -> bool; // runtime/nvn/astc.c
}

pub fn opaque(i: &Img) -> bool {
    i.px.chunks_exact(4).all(|p| p[3] == 255)
}

fn blocks(img: &Img, codec: u8, bw: u32, bh: u32, alpha: bool) -> Vec<u8> {
    let p = image::pad(img, bw, bh);
    let mut out = vec![0u8; (p.w / bw) as usize * (p.h / bh) as usize * 16];
    if codec == ASTC {
        let src = RgbaSurface { ptr: p.px.as_ptr(), width: p.w as i32, height: p.h as i32, stride: p.w as i32 * 4 };
        let mut s = AstcSettings::default();
        unsafe {
            if alpha {
                GetProfile_astc_alpha_slow(&mut s, bw as i32, bh as i32);
            } else {
                GetProfile_astc_fast(&mut s, bw as i32, bh as i32);
                s.fast_skip_threshold = 64; // the slowest setting: this runs offline, once
            }
            CompressBlocksASTC(&src, out.as_mut_ptr(), &mut s);
        }
    } else {
        let s = if alpha { intel::bc7::alpha_slow_settings() } else { intel::bc7::opaque_slow_settings() };
        let src = intel::RgbaSurface { data: &p.px, width: p.w, height: p.h, stride: p.w * 4 };
        intel::bc7::compress_blocks_into(&s, &src, &mut out);
    }
    out
}

/// One level back to RGBA8. The second value counts blocks our decoder rejects.
pub fn decode(data: &[u8], w: u32, h: u32, codec: u8, bw: u32, bh: u32, srgb: bool) -> (Img, usize) {
    let mut px = vec![0u8; (w * h * 4) as usize];
    let mut bad = 0;
    let mut tile = [0u8; 12 * 12 * 4];
    for (n, b) in data.chunks_exact(16).enumerate() {
        let (bx, by) = (n as u32 % w.div_ceil(bw), n as u32 / w.div_ceil(bw));
        if codec == ASTC {
            if !unsafe { astc_decode_block(b.as_ptr(), bw, bh, srgb, tile.as_mut_ptr()) } {
                bad += 1;
            }
        } else {
            bcdec_rs::bc7(b, &mut tile[..64], 16);
        }
        for y in 0..bh.min(h.saturating_sub(by * bh)) {
            let len = bw.min(w.saturating_sub(bx * bw)) as usize * 4;
            let d = (((by * bh + y) * w + bx * bw) * 4) as usize;
            let s = (y * bw * 4) as usize;
            px[d..d + len].copy_from_slice(&tile[s..s + len]);
        }
    }
    (Img { w, h, px }, bad)
}

/// The whole mip chain. Alpha is encoded when any level has it.
/// `keep`: a cut-out: each mip keeps level 0's alpha-tested area.
pub fn texture(top: &Img, codec: u8, block: u32, srgb: bool, keep: bool) -> Tex {
    assert!(codec == ASTC || (codec == BC7 && block == 4));
    let alpha = !opaque(top);
    let mut levels = Vec::new();
    let mut img = top.clone();
    for i in 0..container::full_levels(top.w, top.h) {
        if i > 0 {
            img = image::half(&img, srgb); // from the unscaled level above, so the scaling below does not pile up
        }
        if i > 0 && keep {
            levels.push(blocks(&image::keep_coverage(&img, image::coverage(top)), codec, block, block, alpha));
        } else {
            levels.push(blocks(&img, codec, block, block, alpha));
        }
    }
    Tex { codec, srgb, bw: block, bh: block, w: top.w, h: top.h, levels }
}
