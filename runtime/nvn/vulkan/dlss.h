// sshd-quest: NVIDIA DLSS Super Resolution + Frame Generation backend (Windows now, Linux SR later). Everything here is OFF unless asked for:
//   larecomp.ini  upscaler = dlss         (or env LARECOMP_UPSCALER=dlss)     DLSS Super Resolution / DLAA behind runtime/nvn/vulkan/temporal.h
//                 frame_generation = dlss (or env LARECOMP_FRAMEGEN=dlss)     DLSS Frame Generation (Streamline, swapchain level)
//                 dlss_quality = quality|balanced|performance|ultra|dlaa       (env LARECOMP_DLSS_QUALITY; default quality)
//                 LARECOMP_DLSS=0 kills both. Quest / OpenXR modes never use it.
// The work is done by dlss_shim.dll (tools/dlss_shim, MSVC + NVIDIA Streamline, loaded with LoadLibrary; libsshd_dlss.so with dlopen on Linux, SR only):
// when it, NVIDIA's sl.*.dll / nvngx_*.dll, an NVIDIA GPU or the driver are missing, dlss_early_init() logs one line and returns false and the renderer
// carries on exactly as without DLSS (every wrapper below is then a plain forward to the native Vulkan call).
//
// Device hooks: device.c includes this header with DLSS_REDIRECT_VK defined, which maps the few Vulkan entry points Streamline must see
// (vkCreateDevice, vkEnumeratePhysicalDevices, swapchain create / destroy / images / acquire / present, vkDeviceWaitIdle) to the wrappers here,
// plus dlss_create_instance() and dlss_create_surface(). See sshd/docs/dlss.md.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vk.h"
#include "temporal.h"

typedef struct SDL_Window SDL_Window;

bool dlss_wanted_sr(void);          // upscaler = dlss (and not killed)
bool dlss_wanted_fg(void);          // frame_generation = dlss
bool dlss_early_init(void);         // device.c, before vkCreateInstance: loads the shim + Streamline when wanted. false = pass-through
bool dlss_active(void);             // Streamline is initialised (instance / device go through its proxies)
bool dlss_sr_available(void);       // after device creation: DLSS SR can run on this device
bool dlss_fg_available(void);       // after device creation: DLSS-G can run (it also needs a Streamline swapchain: dlss_fg_swapchain())
bool dlss_fg_swapchain(void);       // the current swapchain was created through the proxy with frame generation on
void dlss_device_created(VkPhysicalDevice phys, VkDevice dev);   // device.c, after vkCreateDevice: loads device proxies, logs capabilities
void dlss_shutdown(void);           // before vkDestroyDevice

// Wrappers for device.c (forward to the native call when !dlss_active()).
VkResult dlss_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out);
VkResult dlss_vkEnumeratePhysicalDevices(VkInstance inst, uint32_t *n, VkPhysicalDevice *pd);
VkResult dlss_vkCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out);
VkResult dlss_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *out);
void dlss_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a);
VkResult dlss_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *img);
VkResult dlss_vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore s, VkFence f, uint32_t *idx);
VkResult dlss_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi);
VkResult dlss_vkDeviceWaitIdle(VkDevice d);
bool dlss_create_surface(SDL_Window *w, VkInstance inst, VkSurfaceKHR *out);   // proxy vkCreateWin32SurfaceKHR when active (Windows), else SDL's

// Temporal backend (temporal.h): NULL when DLSS SR is not wanted / not available. Frame generation is NOT an `interpolate`: Streamline generates
// the in-between frames inside vkQueuePresentKHR, so it has its own per-frame entry:
void dlss_frame_begin(void);        // device.c vk_frame_begin: the frame token + Reflex sleep + markers (no-op when DLSS is off)
const TemporalBackend *dlss_backend(void);
bool dlss_fg_frame(const TemporalFgInputs *in, bool sr_ran_this_frame);   // once per presented frame, before dlss_vkQueuePresentKHR: constants + tags
bool dlss_sr_optimal_size(uint32_t out_w, uint32_t out_h, uint32_t *render_w, uint32_t *render_h);   // render size the quality mode wants
bool dlss_fg_set(bool on, uint32_t frames_to_generate);   // switch off for menus / loading / resizes; true = recreate the swapchain now (every on / off change needs one)

#ifdef DLSS_REDIRECT_VK
#define vkCreateDevice dlss_vkCreateDevice
#define vkEnumeratePhysicalDevices dlss_vkEnumeratePhysicalDevices
#define vkCreateSwapchainKHR dlss_vkCreateSwapchainKHR
#define vkDestroySwapchainKHR dlss_vkDestroySwapchainKHR
#define vkGetSwapchainImagesKHR dlss_vkGetSwapchainImagesKHR
#define vkAcquireNextImageKHR dlss_vkAcquireNextImageKHR
#define vkQueuePresentKHR dlss_vkQueuePresentKHR
#define vkDeviceWaitIdle dlss_vkDeviceWaitIdle
#endif
