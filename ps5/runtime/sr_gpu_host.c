// The test host's side of sr_gpu.h: a headless Vulkan device (lavapipe) and a "present" that reads the picture back (SR_DUMP=<n>: PPM).
#include "sr_gpu.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
static struct sr_gpu g;
#define F(n) static PFN_##n n;
F(vkCreateInstance) F(vkEnumeratePhysicalDevices) F(vkCreateDevice) F(vkGetDeviceProcAddr) F(vkGetPhysicalDeviceMemoryProperties) F(vkGetDeviceQueue)
F(vkCreateBuffer) F(vkGetBufferMemoryRequirements) F(vkAllocateMemory) F(vkBindBufferMemory) F(vkMapMemory) F(vkCreateCommandPool)
F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer) F(vkEndCommandBuffer) F(vkCmdCopyImageToBuffer) F(vkQueueSubmit) F(vkQueueWaitIdle) F(vkResetCommandBuffer)
int ut_ps5_gpu_open(struct sr_gpu *out, int w, int h) {
    void *so = dlopen("libvulkan.so.1", RTLD_NOW); if (!so) { fprintf(stderr, "[host] no libvulkan\n"); return 0; }
    g.gipa = (PFN_vkGetInstanceProcAddr)dlsym(so, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)g.gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (vkCreateInstance(&ic, NULL, &g.instance)) return 0;
#define I(n) n = (PFN_##n)g.gipa(g.instance, #n);
    I(vkEnumeratePhysicalDevices) I(vkCreateDevice) I(vkGetDeviceProcAddr) I(vkGetPhysicalDeviceMemoryProperties)
    uint32_t n = 1; vkEnumeratePhysicalDevices(g.instance, &n, &g.physical); if (!n) return 0;
    float pr = 1; VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = 1};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f13, .shaderDrawParameters = 1};
    VkPhysicalDeviceFeatures f = {.samplerAnisotropy = 1, .depthClamp = 1, .depthBiasClamp = 1};
    const char *ext[] = {"VK_KHR_push_descriptor"};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f11, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                             .enabledExtensionCount = 1, .ppEnabledExtensionNames = ext, .pEnabledFeatures = &f};
    if (vkCreateDevice(g.physical, &dc, NULL, &g.device)) return 0;
#define D(n) n = (PFN_##n)vkGetDeviceProcAddr(g.device, #n);
    D(vkGetDeviceQueue) D(vkCreateBuffer) D(vkGetBufferMemoryRequirements) D(vkAllocateMemory) D(vkBindBufferMemory) D(vkMapMemory)
    D(vkCreateCommandPool) D(vkAllocateCommandBuffers) D(vkBeginCommandBuffer) D(vkEndCommandBuffer) D(vkCmdCopyImageToBuffer)
    D(vkQueueSubmit) D(vkQueueWaitIdle) D(vkResetCommandBuffer)
    vkGetDeviceQueue(g.device, 0, 0, &g.queue);
    *out = g; return 1;
}
void ut_ps5_gpu_time(double ms) {
    static double sum; static int n; sum += ms;
    if (++n % 300 == 0) { fprintf(stderr, "[host] gpu %.2f ms a submission\n", sum / 300); sum = 0; }
}
void ut_ps5_gpu_present(VkImage image, int w, int h) {
    static int frames, every = -1; static VkBuffer buf; static uint8_t *map; static VkCommandBuffer cmd;
    if (every < 0) every = getenv("SR_DUMP") ? atoi(getenv("SR_DUMP")) : 0;
    if (!every || ++frames % every) return;
    if (!buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096 * 2400 * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        vkCreateBuffer(g.device, &bi, NULL, &buf);
        VkMemoryRequirements r; vkGetBufferMemoryRequirements(g.device, buf, &r);
        VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(g.physical, &mp);
        uint32_t t = 0; for (; t < mp.memoryTypeCount; t++) if ((r.memoryTypeBits >> t & 1) && (mp.memoryTypes[t].propertyFlags & 6) == 6) break;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = t};
        VkDeviceMemory m; vkAllocateMemory(g.device, &ai, NULL, &m); vkBindBufferMemory(g.device, buf, m, 0); vkMapMemory(g.device, m, 0, VK_WHOLE_SIZE, 0, (void **)&map);
        VkCommandPool pool; VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
        vkCreateCommandPool(g.device, &pc, NULL, &pool);
        VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
        vkAllocateCommandBuffers(g.device, &ca, &cmd);
    }
    VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkResetCommandBuffer(cmd, 0); vkBeginCommandBuffer(cmd, &b);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    vkQueueSubmit(g.queue, 1, &si, VK_NULL_HANDLE); vkQueueWaitIdle(g.queue);
    char path[256]; snprintf(path, sizeof path, "/tmp/sr_frames/gpu%06d.ppm", frames);
    FILE *o = fopen(path, "wb"); if (!o) return;
    fprintf(o, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) { fputc(map[i * 4 + 2], o); fputc(map[i * 4 + 1], o); fputc(map[i * 4], o); }
    fclose(o); fprintf(stderr, "[host] gpu frame %d written (%dx%d)\n", frames, w, h);
}
