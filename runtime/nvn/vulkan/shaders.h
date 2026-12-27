// Shader compilation and reflection for the Vulkan backend (shaders.c).
#pragma once
#include <stddef.h>

#include "vk.h"

typedef struct { uint32_t set, binding; VkDescriptorType type; } VkBindingInfo;

void vk_shaders_init(void);
// Total ns spent building shaders / pipelines on all threads (GLSL -> SPIR-V, Maxwell translation, vkCreate*Pipelines):
// runtime/frame_rate.c carries the time of such stalls (SkywardRecomp 5b84818 / 8b925fc), but not that of an area load.
uint64_t vk_shader_build_ns(void);
void vk_shader_build_add(uint64_t ns);
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords);  // malloc'd, NULL on error
VkShaderModule vk_module(const uint32_t *spv, size_t nwords);
// Descriptor bindings declared by a SPIR-V module.
int vk_reflect(const uint32_t *spv, size_t nwords, VkBindingInfo *out, int max);
VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages);
