// sshd-quest: list the Vulkan device, API version and the ray-tracing / multiview related extensions and features
// (run on a headset or phone through `adb shell`, no app or window needed). Build: sshd/tools/vkcaps/build.sh
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

int main(void) {
    void *lib = dlopen("libvulkan.so", RTLD_NOW);
    if (!lib) { printf("no libvulkan.so\n"); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst;
    if (ci(&ici, NULL, &inst) != VK_SUCCESS) { printf("vkCreateInstance failed\n"); return 1; }
    PFN_vkEnumeratePhysicalDevices epd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties ede = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFeatures2 gpf2 = (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
    uint32_t n = 4;
    VkPhysicalDevice pd[4];
    epd(inst, &n, pd);
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        gpp(pd[i], &p);
        printf("device %u: %s, Vulkan %u.%u.%u, driver %#x\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion);
        uint32_t ne = 0;
        ede(pd[i], NULL, &ne, NULL);
        VkExtensionProperties ex[512];
        if (ne > 512) ne = 512;
        ede(pd[i], NULL, &ne, ex);
        const char *want[] = {"VK_KHR_ray_query", "VK_KHR_acceleration_structure", "VK_KHR_ray_tracing_pipeline",
                              "VK_KHR_deferred_host_operations", "VK_KHR_multiview", "VK_QCOM_render_pass_transform",
                              "VK_KHR_fragment_shading_rate", "VK_EXT_fragment_density_map", "VK_KHR_buffer_device_address"};
        for (unsigned w = 0; w < sizeof want / sizeof *want; w++) {
            int has = 0;
            for (uint32_t e = 0; e < ne; e++) if (!strcmp(ex[e].extensionName, want[w])) has = 1;
            printf("  %-36s %s\n", want[w], has ? "yes" : "no");
        }
        VkPhysicalDeviceRayQueryFeaturesKHR rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &rq};
        VkPhysicalDeviceVulkan11Features v11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &as};
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v11};
        gpf2(pd[i], &f2);
        printf("  features: multiview %u, rayQuery %u, accelerationStructure %u, %u extensions total\n", v11.multiview, rq.rayQuery,
               as.accelerationStructure, ne);
    }
    return 0;
}
