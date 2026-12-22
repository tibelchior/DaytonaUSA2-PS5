// What the Direct3D 11 layer needs from whoever owns Vulkan: ps5_present.cpp on the console, sr_gpu_host.c on the test host.
#pragma once
#include <stdint.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

struct sr_gpu {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;          // Vulkan 1.3: dynamicRendering, shaderDrawParameters, VK_KHR_push_descriptor
    VkQueue queue;
    uint32_t family;
    PFN_vkGetInstanceProcAddr gipa;
};

#ifdef __cplusplus
extern "C" {
#endif
int ut_ps5_gpu_open(struct sr_gpu *out, int width, int height);          // 1 = ready
void ut_ps5_gpu_present(VkImage image, int width, int height);          // image: finished, in VK_IMAGE_LAYOUT_GENERAL
void ut_ps5_gpu_time(double ms);                                        // GPU time of one command buffer
#ifdef __cplusplus
}
#endif
