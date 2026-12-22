// The part of Direct3D 11 / DXGI that daytona2.exe's renderer uses, over Vulkan. Entry: D3D11CreateDeviceAndSwapChain.
// Model: one command buffer a frame, submitted and waited for at Present; every image stays in VK_IMAGE_LAYOUT_GENERAL; global memory
// barriers around transfers and between rendering passes; uploads and constants come from a per-frame arena.
// The shaders are the exe's own DXBC, translated at build time (tools/gen_shaders.py -> sr_shaders.h).
#include "sr_rt.h"
#include "sr_gpu.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "sr_shaders.h"

#define S_OK 0
#define E_FAIL ((int32_t)0x80004005)
#define E_NOINTERFACE ((int32_t)0x80004002)
typedef int32_t HR;
#define LOG(...) sr_log("[d3d11/ps5] " __VA_ARGS__)
#define ONCE(...) do { static int o_; if (!o_) { o_ = 1; LOG(__VA_ARGS__); } } while (0)

// ---------------------------------------------------------------- Vulkan
static struct sr_gpu G;
#define VKI(X) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceProperties) X(vkGetDeviceProcAddr)
#define VKD(X) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) \
    X(vkMapMemory) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) \
    X(vkDestroyImageView) X(vkCreateBufferView) X(vkDestroyBufferView) X(vkCreateSampler) X(vkDestroySampler) X(vkCreateShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateGraphicsPipelines) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkDeviceWaitIdle) X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdBlitImage) \
    X(vkCmdResolveImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) \
    X(vkCmdPushDescriptorSetKHR) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) \
    X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed)
#define DECL(n) static PFN_##n n;
VKI(DECL) VKD(DECL)
static VkPhysicalDeviceMemoryProperties memprops;
static VkDeviceSize ubo_align = 256;
static VkCommandBuffer cmd;
static VkFence fence;
static VkQueryPool stamps; static double stamp_ns;
static int recording, rendering;
static uint64_t frame_no = 1;
static pthread_mutex_t lock;
static void unlock_(int *p) { (void)p; pthread_mutex_unlock(&lock); }
#define LOCK __attribute__((cleanup(unlock_))) int l_ = (pthread_mutex_lock(&lock), 0); (void)l_
#define CHK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { LOG("%s = %d", #x, (int)r_); } } while (0)

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++) if (bits & (1u << i)) return i;
    return 0;
}
#define BUF_USAGE (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | \
                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT)
struct hbuf { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; VkDeviceSize size; };
static struct hbuf hbuf_new(VkDeviceSize size) {
    struct hbuf h = {0}; h.size = size;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = BUF_USAGE};
    CHK(vkCreateBuffer(G.device, &bi, NULL, &h.buf));
    VkMemoryRequirements r; vkGetBufferMemoryRequirements(G.device, h.buf, &r);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
        .memoryTypeIndex = mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    CHK(vkAllocateMemory(G.device, &ai, NULL, &h.mem));
    CHK(vkBindBufferMemory(G.device, h.buf, h.mem, 0));
    CHK(vkMapMemory(G.device, h.mem, 0, VK_WHOLE_SIZE, 0, (void **)&h.map));
    return h;
}

// per-frame arena
#define CHUNK (32u << 20)
static struct hbuf chunks[32]; static int nchunks, cur_chunk; static VkDeviceSize cur_off;
struct slice { VkBuffer buf; VkDeviceSize off; uint8_t *map; };
static struct slice arena(VkDeviceSize size) {
    VkDeviceSize at = (cur_off + 255) & ~(VkDeviceSize)255;
    while (cur_chunk >= nchunks || at + size > chunks[cur_chunk].size) {
        if (cur_chunk < nchunks) { cur_chunk++; at = 0; continue; }
        if (nchunks >= 32) { LOG("out of upload memory"); abort(); }
        chunks[nchunks++] = hbuf_new(size > CHUNK ? size : CHUNK); at = 0;
    }
    cur_off = at + size;
    return (struct slice){chunks[cur_chunk].buf, at, chunks[cur_chunk].map + at};
}

static void begin(void) {
    if (recording) return;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHK(vkResetCommandBuffer(cmd, 0));
    CHK(vkBeginCommandBuffer(cmd, &bi));
    vkCmdResetQueryPool(cmd, stamps, 0, 2);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, stamps, 0);
    recording = 1;
}
static void barrier(void) {
    VkMemoryBarrier m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, NULL, 0, NULL);
}
static void end_rendering(void) { if (rendering) { vkCmdEndRendering(cmd); rendering = 0; barrier(); } }
static void transfer_begin(void) { begin(); end_rendering(); }
static void submit_wait(void) {
    if (!recording) return;
    end_rendering();
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, stamps, 1);
    CHK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHK(vkResetFences(G.device, 1, &fence));
    CHK(vkQueueSubmit(G.queue, 1, &si, fence));
    CHK(vkWaitForFences(G.device, 1, &fence, VK_TRUE, ~0ull));
    uint64_t t[2];
    if (vkGetQueryPoolResults(G.device, stamps, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
        ut_ps5_gpu_time((double)(t[1] - t[0]) * stamp_ns / 1e6);
    recording = 0; cur_chunk = 0; cur_off = 0; frame_no++;
}

// ---------------------------------------------------------------- formats
static VkFormat vkfmt(uint32_t f, int depth) {
    switch (f) {
    case 2: return VK_FORMAT_R32G32B32A32_SFLOAT; case 3: return VK_FORMAT_R32G32B32A32_UINT; case 6: return VK_FORMAT_R32G32B32_SFLOAT;
    case 10: return VK_FORMAT_R16G16B16A16_SFLOAT; case 11: return VK_FORMAT_R16G16B16A16_UNORM; case 12: return VK_FORMAT_R16G16B16A16_UINT;
    case 13: return VK_FORMAT_R16G16B16A16_SNORM; case 14: return VK_FORMAT_R16G16B16A16_SINT;
    case 16: return VK_FORMAT_R32G32_SFLOAT; case 17: return VK_FORMAT_R32G32_UINT; case 24: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 27: case 28: return VK_FORMAT_R8G8B8A8_UNORM; case 29: return VK_FORMAT_R8G8B8A8_SRGB; case 30: return VK_FORMAT_R8G8B8A8_UINT;
    case 31: return VK_FORMAT_R8G8B8A8_SNORM;
    case 34: return VK_FORMAT_R16G16_SFLOAT; case 35: return VK_FORMAT_R16G16_UNORM; case 36: return VK_FORMAT_R16G16_UINT;
    case 37: return VK_FORMAT_R16G16_SNORM; case 38: return VK_FORMAT_R16G16_SINT;
    case 39: return depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT; case 40: return VK_FORMAT_D32_SFLOAT;
    case 41: return depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT; case 42: return VK_FORMAT_R32_UINT; case 43: return VK_FORMAT_R32_SINT;
    case 44: case 45: case 46: return VK_FORMAT_D32_SFLOAT_S8_UINT;            // no D24 on AMD
    case 19: case 20: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case 49: return VK_FORMAT_R8G8_UNORM; case 50: return VK_FORMAT_R8G8_UINT;
    case 54: return VK_FORMAT_R16_SFLOAT; case 55: return VK_FORMAT_D16_UNORM;
    case 53: return depth ? VK_FORMAT_D16_UNORM : VK_FORMAT_R16_UNORM; case 56: return VK_FORMAT_R16_UNORM;
    case 57: return VK_FORMAT_R16_UINT; case 58: return VK_FORMAT_R16_SNORM; case 59: return VK_FORMAT_R16_SINT;
    case 61: return VK_FORMAT_R8_UNORM; case 62: return VK_FORMAT_R8_UINT; case 63: return VK_FORMAT_R8_SNORM; case 64: return VK_FORMAT_R8_SINT;
    case 65: return VK_FORMAT_R8_UNORM;
    case 85: return VK_FORMAT_R5G6B5_UNORM_PACK16; case 86: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 87: case 88: case 90: case 92: return VK_FORMAT_B8G8R8A8_UNORM; case 91: case 93: return VK_FORMAT_B8G8R8A8_SRGB;
    case 115: return VK_FORMAT_A4R4G4B4_UNORM_PACK16;
    }
    LOG("unknown DXGI format %u", f);
    return VK_FORMAT_R8G8B8A8_UNORM;
}
static uint32_t fmt_bytes(uint32_t f) {
    if (f >= 1 && f <= 4) return 16;
    if (f >= 5 && f <= 8) return 12;
    if (f >= 9 && f <= 22) return 8;
    if (f >= 23 && f <= 47) return 4;
    if (f >= 48 && f <= 59) return 2;
    if (f >= 60 && f <= 65) return 1;
    if (f == 85 || f == 86 || f == 115) return 2;
    return 4;
}
static int is_depth_fmt(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM; }
static VkImageAspectFlags aspects(VkFormat f) {
    if (f == VK_FORMAT_D32_SFLOAT_S8_UINT) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    return is_depth_fmt(f) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

// ---------------------------------------------------------------- objects
enum { K_DEV, K_CTX, K_SWAP, K_TEX, K_BUF, K_SRV, K_RTV, K_DSV, K_VS, K_PS, K_LAYOUT, K_BLEND, K_DEPTH, K_RASTER, K_SAMPLER, K_QUERY };
struct obj { void *const *vtbl; int ref, kind; };

struct tex { struct obj o; uint32_t w, h, mips, layers, format, samples, usage, bind; VkFormat vf; VkImage img; VkDeviceMemory mem; uint8_t *shadow; uint32_t pitch; };
struct bcopy { struct hbuf h; uint64_t used; VkBufferView view; };
struct buf {
    struct obj o; uint32_t size, usage, bind, cpu;
    uint8_t *shadow; uint64_t version;                       // constant buffers: CPU copy, uploaded on use
    struct slice cslice; uint64_t cframe, cversion;
    struct bcopy *copies; int ncopies, cur;                  // other buffers: host-visible Vulkan buffers (renamed on DISCARD)
};
struct view { struct obj o; struct tex *tex; struct buf *buf; VkImageView iv; uint32_t format, first, count; };
struct shader { struct obj o; const struct sr_shader *info; VkShaderModule mod; };
struct ielem { uint32_t location, format, slot, offset, instanced; };
struct layout { struct obj o; int n; struct ielem e[24]; };
struct blend { struct obj o; int a2c, enable; uint32_t src, dst, op, srca, dsta, opa; uint8_t mask; };
struct depth { struct obj o; int32_t enable, write, func, stencil; uint8_t rmask, wmask; uint32_t front[4], back[4]; };
struct raster { struct obj o; uint32_t fill, cull; int32_t ccw, bias; float clamp, slope; int32_t clip, scissor, msaa, aaline; };
struct sampler { struct obj o; VkSampler s; };
struct query { struct obj o; uint32_t type; };

static void *const vt_dev[], *const vt_ctx[], *const vt_swap[], *const vt_tex[], *const vt_buf[], *const vt_view[], *const vt_misc[];
static struct obj dev_obj = {0}, ctx_obj = {0};
static void *new_obj(size_t n, int kind, void *const *vt) { struct obj *o = calloc(1, n); o->vtbl = vt; o->ref = 1; o->kind = kind; return o; }

// ---------------------------------------------------------------- state
static struct {
    struct buf *vb[16]; uint32_t vstride[16], voff[16];
    struct buf *ib; uint32_t ifmt, ioff;
    struct layout *layout; uint32_t topology;
    struct shader *vs, *ps;
    struct buf *cb[2][14]; struct view *srv[2][32]; struct sampler *smp[2][16];
    struct view *rtv[8]; int nrtv; struct view *dsv;
    struct blend *blend; float bf[4]; struct depth *depth; uint32_t sref; struct raster *raster;
    int nvp; float vp[6]; int nsc; int32_t sc[4];
} S;

static VkSampler default_sampler;
static struct tex *dummy_tex; static struct view dummy_view; static struct hbuf dummy_buf; static VkBufferView dummy_bview;

// ---------------------------------------------------------------- resources
static struct tex *tex_new(uint32_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t format, uint32_t samples, uint32_t usage, uint32_t bind, uint32_t misc) {
    struct tex *t = new_obj(sizeof *t, K_TEX, vt_tex);
    if (!mips) { uint32_t m = w > h ? w : h; while (m) { mips++; m >>= 1; } }
    t->w = w; t->h = h; t->mips = mips; t->layers = layers ? layers : 1; t->format = format; t->samples = samples ? samples : 1; t->usage = usage; t->bind = bind;
    t->vf = vkfmt(format, (bind & 0x40) != 0);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = t->vf, .extent = {w, h, 1},
        .mipLevels = mips, .arrayLayers = t->layers, .samples = t->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (t->samples == 1 || (bind & 8)) ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (bind & 0x20) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (bind & 0x40) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (misc & 4) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (format == 27 || format == 90) ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    CHK(vkCreateImage(G.device, &ci, NULL, &t->img));
    VkMemoryRequirements r; vkGetImageMemoryRequirements(G.device, t->img, &r);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
                               .memoryTypeIndex = mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHK(vkAllocateMemory(G.device, &ai, NULL, &t->mem));
    CHK(vkBindImageMemory(G.device, t->img, t->mem, 0));
    transfer_begin();
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = t->img, .subresourceRange = {aspects(t->vf), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    return t;
}
static void tex_upload(struct tex *t, uint32_t sub, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *data, uint32_t pitch) {
    if (!data || !w || !h) return;
    uint32_t bpp = fmt_bytes(t->format), row = w * bpp;
    struct slice s = arena((VkDeviceSize)row * h);
    for (uint32_t i = 0; i < h; i++) memcpy(s.map + (size_t)i * row, (const uint8_t *)data + (size_t)i * pitch, row);
    transfer_begin();
    VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {is_depth_fmt(t->vf) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, sub % t->mips, sub / t->mips, 1},
                           .imageOffset = {(int32_t)x, (int32_t)y, 0}, .imageExtent = {w, h, 1}};
    vkCmdCopyBufferToImage(cmd, s.buf, t->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    barrier();
}

static int buf_copy_new(struct buf *b) {
    b->copies = realloc(b->copies, (b->ncopies + 1) * sizeof *b->copies);
    memset(&b->copies[b->ncopies], 0, sizeof *b->copies);
    b->copies[b->ncopies].h = hbuf_new(b->size < 256 ? 256 : b->size);
    return b->ncopies++;
}
#define IS_CB(b) ((b)->bind & 4)
static struct bcopy *bcur(struct buf *b) { struct bcopy *c = &b->copies[b->cur]; c->used = frame_no; return c; }
static void buf_write(struct buf *b, uint32_t at, const void *data, uint32_t n) {       // ordered with the draws around it
    if (at >= b->size) return;
    if (n > b->size - at) n = b->size - at;
    if (IS_CB(b)) { memcpy(b->shadow + at, data, n); b->version++; return; }
    struct slice s = arena(n); memcpy(s.map, data, n);
    transfer_begin();
    VkBufferCopy c = {s.off, at, n};
    vkCmdCopyBuffer(cmd, s.buf, bcur(b)->h.buf, 1, &c);
    barrier();
}
static struct slice cb_slice(struct buf *b) {
    if (b->cframe != frame_no || b->cversion != b->version) {
        b->cslice = arena(b->size < 16 ? 16 : b->size); memcpy(b->cslice.map, b->shadow, b->size);
        b->cframe = frame_no; b->cversion = b->version;
    }
    return b->cslice;
}

// ---------------------------------------------------------------- pipelines
struct pkey {
    const void *vs, *ps, *layout, *blend, *depth, *raster;
    uint32_t topology, ncolor, color[4], dsf, samples, stride[8];
};
struct playout { const void *vs, *ps; VkDescriptorSetLayout set; VkPipelineLayout layout; };
static struct { struct pkey k; uint32_t hash; VkPipeline p; VkPipelineLayout layout; } *pipes; static int npipes, cpipes;
static struct playout playouts[64]; static int nplayouts;
static const VkDescriptorType dtype[4] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLER,
                                          VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER};
static struct playout *playout_get(const struct shader *vs, const struct shader *ps) {
    for (int i = 0; i < nplayouts; i++) if (playouts[i].vs == vs && playouts[i].ps == ps) return &playouts[i];
    if (nplayouts == 64) { LOG("too many shader pairs"); abort(); }
    VkDescriptorSetLayoutBinding b[24]; int n = 0;
    for (int s = 0; s < 2; s++) {
        const struct shader *sh = s ? ps : vs; if (!sh) continue;
        for (int i = 0; i < sh->info->n; i++)
            b[n++] = (VkDescriptorSetLayoutBinding){sh->info->b[i].slot, dtype[sh->info->b[i].kind], 1, s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, NULL};
    }
    struct playout *p = &playouts[nplayouts++]; p->vs = vs; p->ps = ps;
    VkDescriptorSetLayoutCreateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = n, .pBindings = b};
    CHK(vkCreateDescriptorSetLayout(G.device, &si, NULL, &p->set));
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->set};
    CHK(vkCreatePipelineLayout(G.device, &li, NULL, &p->layout));
    return p;
}
static VkBlendFactor bfac(uint32_t v) {
    static const VkBlendFactor t[] = {0, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, 0, 0, VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA};
    return v < 20 ? t[v] : VK_BLEND_FACTOR_ONE;
}
static VkPipeline pipeline_get(const struct pkey *k, VkPipelineLayout *layout_out) {
    uint32_t h = 2166136261u; for (size_t i = 0; i < sizeof *k; i++) h = (h ^ ((const uint8_t *)k)[i]) * 16777619u;
    for (int i = npipes - 1; i >= 0; i--) if (pipes[i].hash == h && !memcmp(&pipes[i].k, k, sizeof *k)) { *layout_out = pipes[i].layout; return pipes[i].p; }
    const struct shader *vs = k->vs, *ps = k->ps;
    const struct layout *il = k->layout; const struct blend *bl = k->blend; const struct depth *ds = k->depth; const struct raster *rs = k->raster;
    struct playout *pl = playout_get(vs, ps);
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs->mod, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = ps ? ps->mod : 0, .pName = "main"}};
    VkVertexInputBindingDescription vb[8]; VkVertexInputAttributeDescription va[24]; int nb = 0, na = 0; uint32_t used = 0;
    for (int i = 0; il && i < il->n; i++) {
        const struct ielem *e = &il->e[i];
        va[na++] = (VkVertexInputAttributeDescription){e->location, e->slot, vkfmt(e->format, 0), e->offset};
        if (!(used & (1u << e->slot))) {
            used |= 1u << e->slot;
            vb[nb++] = (VkVertexInputBindingDescription){e->slot, k->stride[e->slot & 7], e->instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        }
    }
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb, .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = k->topology == 1 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : k->topology == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST :
                    k->topology == 3 ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : k->topology == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo r = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f,
        .cullMode = !rs || rs->cull == 3 ? VK_CULL_MODE_BACK_BIT : rs->cull == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE,
        .frontFace = rs && rs->ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE,
        .depthClampEnable = rs && !rs->clip,
        .depthBiasEnable = rs && (rs->bias || rs->slope != 0), .depthBiasConstantFactor = rs ? (float)rs->bias : 0,
        .depthBiasClamp = rs ? rs->clamp : 0, .depthBiasSlopeFactor = rs ? rs->slope : 0};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = k->samples, .alphaToCoverageEnable = bl && bl->a2c};
    VkStencilOpState sf = {0}, sb = {0};
    if (ds) {
        sf = (VkStencilOpState){ds->front[0] - 1, ds->front[2] - 1, ds->front[1] - 1, ds->front[3] - 1, ds->rmask, ds->wmask, 0};
        sb = (VkStencilOpState){ds->back[0] - 1, ds->back[2] - 1, ds->back[1] - 1, ds->back[3] - 1, ds->rmask, ds->wmask, 0};
    }
    VkPipelineDepthStencilStateCreateInfo dss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = k->dsf && (!ds || ds->enable), .depthWriteEnable = k->dsf && (!ds || (ds->enable && ds->write)),
        .depthCompareOp = ds ? (VkCompareOp)(ds->func - 1) : VK_COMPARE_OP_LESS,
        .stencilTestEnable = k->dsf == VK_FORMAT_D32_SFLOAT_S8_UINT && ds && ds->stencil, .front = sf, .back = sb};
    VkPipelineColorBlendAttachmentState at[4];
    for (int i = 0; i < 4; i++) {
        at[i] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = bl ? bl->mask : 15};
        if (bl && bl->enable) {
            at[i].blendEnable = 1;
            at[i].srcColorBlendFactor = bfac(bl->src); at[i].dstColorBlendFactor = bfac(bl->dst); at[i].colorBlendOp = bl->op - 1;
            at[i].srcAlphaBlendFactor = bfac(bl->srca); at[i].dstAlphaBlendFactor = bfac(bl->dsta); at[i].alphaBlendOp = bl->opa - 1;
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = k->ncolor, .pAttachments = at};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 4, .pDynamicStates = dyn};
    VkFormat cf[4]; for (int i = 0; i < 4; i++) cf[i] = k->color[i];
    VkPipelineRenderingCreateInfo rci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor, .pColorAttachmentFormats = cf,
        .depthAttachmentFormat = k->dsf, .stencilAttachmentFormat = k->dsf == VK_FORMAT_D32_SFLOAT_S8_UINT ? k->dsf : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = ps ? 2 : 1, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &r, .pMultisampleState = &ms,
        .pDepthStencilState = &dss, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pl->layout};
    VkPipeline p = 0;
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    CHK(vkCreateGraphicsPipelines(G.device, VK_NULL_HANDLE, 1, &gp, NULL, &p));
    clock_gettime(CLOCK_MONOTONIC, &b);
    LOG("pipeline %d built in %ld ms", npipes, (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000));
    if (npipes == cpipes) { cpipes = cpipes ? cpipes * 2 : 128; pipes = realloc(pipes, cpipes * sizeof *pipes); }
    pipes[npipes].k = *k; pipes[npipes].hash = h; pipes[npipes].p = p; pipes[npipes].layout = pl->layout; npipes++;
    *layout_out = pl->layout;
    return p;
}

// ---------------------------------------------------------------- draw
static int prepare_draw(void) {
    if (!S.vs || (!S.nrtv && !S.dsv)) return 0;
    struct pkey k; memset(&k, 0, sizeof k);
    k.vs = S.vs; k.ps = S.ps; k.layout = S.layout; k.blend = S.blend; k.depth = S.depth; k.raster = S.raster; k.topology = S.topology;
    struct tex *first = NULL;
    for (int i = 0; i < S.nrtv && i < 4; i++) if (S.rtv[i]) { k.color[i] = vkfmt(S.rtv[i]->format, 0); k.ncolor = i + 1; if (!first) first = S.rtv[i]->tex; }
    if (S.dsv) { k.dsf = vkfmt(S.dsv->format, 1); if (!first) first = S.dsv->tex; }
    if (!first) return 0;
    k.samples = first->samples;
    for (int i = 0; i < 8; i++) if (S.layout && S.vb[i]) k.stride[i] = S.vstride[i];
    VkPipelineLayout layout;
    VkPipeline p = pipeline_get(&k, &layout);
    if (!p) return 0;

    // uploads first (they may not happen inside a rendering pass): constant buffers only write mapped memory, so none do
    begin();
    if (!rendering) {
        VkRenderingAttachmentInfo ca[4], da;
        for (int i = 0; i < 4; i++)
            ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = i < (int)k.ncolor && S.rtv[i] ? S.rtv[i]->iv : 0,
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        da = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = S.dsv ? S.dsv->iv : 0,
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {first->w, first->h}}, .layerCount = 1,
            .colorAttachmentCount = k.ncolor, .pColorAttachments = ca, .pDepthAttachment = S.dsv ? &da : NULL,
            .pStencilAttachment = S.dsv && k.dsf == VK_FORMAT_D32_SFLOAT_S8_UINT ? &da : NULL};
        vkCmdBeginRendering(cmd, &ri);
        rendering = 1;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    float x = S.nvp ? S.vp[0] : 0, y = S.nvp ? S.vp[1] : 0, w = S.nvp ? S.vp[2] : first->w, h = S.nvp ? S.vp[3] : first->h;
    VkViewport vp = {x, y + h, w, -h, S.nvp ? S.vp[4] : 0, S.nvp ? S.vp[5] : 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    VkRect2D sc = {{0, 0}, {first->w, first->h}};
    if (S.raster && S.raster->scissor && S.nsc) {
        int32_t l = S.sc[0] < 0 ? 0 : S.sc[0], t = S.sc[1] < 0 ? 0 : S.sc[1], r = S.sc[2] > (int32_t)first->w ? (int32_t)first->w : S.sc[2],
                b = S.sc[3] > (int32_t)first->h ? (int32_t)first->h : S.sc[3];
        sc = (VkRect2D){{l, t}, {r > l ? r - l : 0, b > t ? b - t : 0}};
    }
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdSetBlendConstants(cmd, S.bf);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, S.sref);

    VkWriteDescriptorSet wr[24]; VkDescriptorBufferInfo bi[24]; VkDescriptorImageInfo ii[24]; VkBufferView bv[24]; int n = 0;
    for (int s = 0; s < 2; s++) {
        const struct shader *sh = s ? S.ps : S.vs; if (!sh) continue;
        for (int i = 0; i < sh->info->n; i++) {
            int slot = sh->info->b[i].slot, kind = sh->info->b[i].kind, rel = slot - s * 64;
            wr[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = slot, .descriptorCount = 1, .descriptorType = dtype[kind]};
            if (kind == 0) {
                struct buf *b = S.cb[s][rel];
                if (b && b->shadow) { struct slice c = cb_slice(b); bi[n] = (VkDescriptorBufferInfo){c.buf, c.off, b->size}; }
                else bi[n] = (VkDescriptorBufferInfo){dummy_buf.buf, 0, VK_WHOLE_SIZE};
                wr[n].pBufferInfo = &bi[n];
            } else if (kind == 1) {
                struct sampler *sm = S.smp[s][rel - 48];
                ii[n] = (VkDescriptorImageInfo){sm ? sm->s : default_sampler, 0, VK_IMAGE_LAYOUT_UNDEFINED};
                wr[n].pImageInfo = &ii[n];
            } else if (kind == 2) {
                struct view *v = S.srv[s][rel - 16];
                ii[n] = (VkDescriptorImageInfo){0, v && v->iv ? v->iv : dummy_view.iv, VK_IMAGE_LAYOUT_GENERAL};
                wr[n].pImageInfo = &ii[n];
            } else {
                struct view *v = S.srv[s][rel - 16]; bv[n] = dummy_bview;
                if (v && v->buf && v->buf->ncopies) {
                    struct bcopy *c = bcur(v->buf);
                    if (!c->view) {
                        uint32_t es = fmt_bytes(v->format), count = v->count;
                        if ((uint64_t)(v->first + count) * es > v->buf->size) count = v->buf->size / es - v->first;
                        VkBufferViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = c->h.buf, .format = vkfmt(v->format, 0),
                                                     .offset = (VkDeviceSize)v->first * es, .range = (VkDeviceSize)count * es};
                        CHK(vkCreateBufferView(G.device, &ci, NULL, &c->view));
                    }
                    bv[n] = c->view;
                }
                wr[n].pTexelBufferView = &bv[n];
            }
            n++;
        }
    }
    if (n) vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, n, wr);
    for (int i = 0; S.layout && i < 8; i++) {
        struct buf *b = S.vb[i]; if (!b) continue;
        VkBuffer vbuf; VkDeviceSize off = S.voff[i];
        if (IS_CB(b)) continue;
        vbuf = bcur(b)->h.buf;
        if (off >= b->size) off = 0;
        vkCmdBindVertexBuffers(cmd, i, 1, &vbuf, &off);
    }
    return 1;
}
static int bind_index(void) {
    if (!S.ib || IS_CB(S.ib)) return 0;
    vkCmdBindIndexBuffer(cmd, bcur(S.ib)->h.buf, S.ioff, S.ifmt == 57 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    return 1;
}

// ---------------------------------------------------------------- IUnknown and the unimplemented slots
static MS HR u_QueryInterface(struct obj *o, const uint32_t *iid, void **out) {
    static int n; if (n < 8) { n++; LOG("QueryInterface kind %d iid %08x: not supported", o->kind, iid ? iid[0] : 0); }
    if (out) *out = NULL;
    return E_NOINTERFACE;
}
static MS uint32_t u_AddRef(struct obj *o) { return o ? ++o->ref : 0; }
static MS uint32_t u_Release(struct obj *o);
static MS uint32_t u_Release(struct obj *o) {                 // objects the game made are kept until the process ends, except resources
    if (!o) return 0;
    if (o->ref > 0) o->ref--;
    if (o->ref || o->kind == K_DEV || o->kind == K_CTX) return o->ref;
    LOCK;
    if (o->kind == K_TEX) {
        struct tex *t = (struct tex *)o;
        submit_wait(); vkDestroyImage(G.device, t->img, NULL); vkFreeMemory(G.device, t->mem, NULL); free(t->shadow); free(t);
    } else if (o->kind == K_BUF) {
        struct buf *b = (struct buf *)o;
        submit_wait();
        for (int i = 0; i < b->ncopies; i++) { if (b->copies[i].view) vkDestroyBufferView(G.device, b->copies[i].view, NULL); vkDestroyBuffer(G.device, b->copies[i].h.buf, NULL); vkFreeMemory(G.device, b->copies[i].h.mem, NULL); }
        for (int i = 0; i < 16; i++) if (S.vb[i] == b) S.vb[i] = NULL;
        for (int s = 0; s < 2; s++) for (int i = 0; i < 14; i++) if (S.cb[s][i] == b) S.cb[s][i] = NULL;
        if (S.ib == b) S.ib = NULL;
        free(b->copies); free(b->shadow); free(b);
    } else if (o->kind == K_SRV || o->kind == K_RTV || o->kind == K_DSV) {
        struct view *v = (struct view *)o;
        submit_wait();
        if (v->iv) vkDestroyImageView(G.device, v->iv, NULL);
        for (int s = 0; s < 2; s++) for (int i = 0; i < 32; i++) if (S.srv[s][i] == v) S.srv[s][i] = NULL;
        for (int i = 0; i < 8; i++) if (S.rtv[i] == v) S.rtv[i] = NULL;
        if (S.dsv == v) S.dsv = NULL;
        if (v->tex) u_Release(&v->tex->o);
        if (v->buf) u_Release(&v->buf->o);
        free(v);
    }
    return 0;
}
#define SLOTS(X) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) \
    X(25) X(26) X(27) X(28) X(29) X(30) X(31) X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) \
    X(48) X(49) X(50) X(51) X(52) X(53) X(54) X(55) X(56) X(57) X(58) X(59) X(60) X(61) X(62) X(63) X(64) X(65) X(66) X(67) X(68) X(69) X(70) \
    X(71) X(72) X(73) X(74) X(75) X(76) X(77) X(78) X(79) X(80) X(81) X(82) X(83) X(84) X(85) X(86) X(87) X(88) X(89) X(90) X(91) X(92) X(93) \
    X(94) X(95) X(96) X(97) X(98) X(99) X(100) X(101) X(102) X(103) X(104) X(105) X(106) X(107) X(108) X(109) X(110) X(111) X(112) X(113) X(114)
#define STUB(n) static MS HR stub##n(struct obj *o) { static uint32_t seen; if (!(seen & (1u << o->kind))) { seen |= 1u << o->kind; LOG("unimplemented: object kind %d, method %d", o->kind, n); } return E_FAIL; }
SLOTS(STUB)
#define STUBENT(n) [n] = stub##n,
#define UNKNOWN [0] = u_QueryInterface, [1] = u_AddRef, [2] = u_Release

// ---------------------------------------------------------------- device
struct bdesc { uint32_t ByteWidth, Usage, BindFlags, CPUAccessFlags, MiscFlags, Stride; };
struct subres { const void *p; uint32_t pitch, slice; };
struct tdesc { uint32_t w, h, mips, layers, format, samples, quality, usage, bind, cpu, misc; };

static MS HR d_CreateBuffer(void *self, const struct bdesc *d, const struct subres *init, struct buf **out) {
    LOCK;
    if (!out) return S_OK;
    struct buf *b = new_obj(sizeof *b, K_BUF, vt_buf);
    b->size = d->ByteWidth; b->usage = d->Usage; b->bind = d->BindFlags; b->cpu = d->CPUAccessFlags; b->version = 1;
    if (IS_CB(b)) { b->shadow = calloc(1, b->size + 16); if (init && init->p) memcpy(b->shadow, init->p, b->size); }
    else {
        buf_copy_new(b);
        if (init && init->p) memcpy(b->copies[0].h.map, init->p, b->size); else memset(b->copies[0].h.map, 0, b->size);
    }
    static int n; if (n < 24) { n++; LOG("buffer %u bytes, usage %u, bind %#x", b->size, b->usage, b->bind); }
    *out = b;
    return S_OK;
}
static MS HR d_CreateTexture2D(void *self, const struct tdesc *d, const struct subres *init, struct tex **out) {
    LOCK;
    if (!out) return S_OK;
    static int n; if (n < 40) { n++; LOG("texture %ux%u fmt %u mips %u layers %u samples %u usage %u bind %#x", d->w, d->h, d->format, d->mips, d->layers, d->samples, d->usage, d->bind); }
    struct tex *t = tex_new(d->w, d->h, d->mips, d->layers, d->format, d->samples, d->usage, d->bind, d->misc);
    for (uint32_t i = 0; init && i < t->mips * t->layers; i++) {
        uint32_t m = i % t->mips, w = t->w >> m ? t->w >> m : 1, h = t->h >> m ? t->h >> m : 1;
        tex_upload(t, i, 0, 0, w, h, init[i].p, init[i].pitch);
    }
    *out = t;
    return S_OK;
}
struct srvdesc { uint32_t format, dim, a, b, c, d; };
static VkImageView image_view(struct tex *t, uint32_t format, int depth, uint32_t mip, uint32_t mips, uint32_t layer, int sampled) {
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = is_depth_fmt(t->vf) ? t->vf : vkfmt(format, depth),
        .subresourceRange = {aspects(t->vf), mip, mips, layer, 1}};
    if (sampled && is_depth_fmt(t->vf)) ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    VkImageView v = 0; CHK(vkCreateImageView(G.device, &ci, NULL, &v));
    return v;
}
static MS HR d_CreateShaderResourceView(void *self, struct obj *res, const struct srvdesc *d, struct view **out) {
    LOCK;
    if (!out) return S_OK;
    if (!res) return E_FAIL;
    struct view *v = new_obj(sizeof *v, K_SRV, vt_view);
    u_AddRef(res);
    if (res->kind == K_TEX) {
        struct tex *t = v->tex = (struct tex *)res;
        v->format = d && d->format ? d->format : t->format;
        uint32_t mip = d ? d->a : 0, mips = d && d->b != ~0u && d->b ? d->b : t->mips - mip;
        v->iv = image_view(t, v->format, 0, mip, mips, 0, 1);
    } else {
        v->buf = (struct buf *)res;
        v->format = d ? d->format : 42; v->first = d ? d->a : 0; v->count = d ? d->b : v->buf->size / 4;
    }
    *out = v;
    return S_OK;
}
struct rtvdesc { uint32_t format, dim, a, b, c; };
static HR target_view(struct obj *res, const uint32_t *d, struct view **out, int depth) {
    if (!out) return S_OK;
    if (!res || res->kind != K_TEX) return E_FAIL;
    struct tex *t = (struct tex *)res;
    struct view *v = new_obj(sizeof *v, depth ? K_DSV : K_RTV, vt_view);
    u_AddRef(res);
    v->tex = t; v->format = d && d[0] ? d[0] : t->format;
    v->iv = image_view(t, v->format, depth, 0, 1, 0, 0);
    *out = v;
    return S_OK;
}
static MS HR d_CreateRenderTargetView(void *self, struct obj *res, const uint32_t *d, struct view **out) { LOCK; return target_view(res, d, out, 0); }
static MS HR d_CreateDepthStencilView(void *self, struct obj *res, const uint32_t *d, struct view **out) { LOCK; return target_view(res, d, out, 1); }

struct iedesc { const char *name; uint32_t index, format, slot, offset, cls, step; };
static const uint8_t *dxbc_chunk(const uint8_t *b, const char *tag) {
    uint32_t n; memcpy(&n, b + 28, 4);
    for (uint32_t i = 0; i < n; i++) { uint32_t o; memcpy(&o, b + 32 + 4 * i, 4); if (!memcmp(b + o, tag, 4)) return b + o + 8; }
    return NULL;
}
static MS HR d_CreateInputLayout(void *self, const struct iedesc *e, uint32_t n, const uint8_t *code, size_t len, struct layout **out) {
    LOCK;
    const uint8_t *sig = len > 32 ? dxbc_chunk(code, "ISGN") : NULL;
    if (!out) return S_OK;
    if (!sig) { LOG("input layout: no input signature"); return E_FAIL; }
    uint32_t ns; memcpy(&ns, sig, 4);
    struct layout *l = new_obj(sizeof *l, K_LAYOUT, vt_misc);
    uint32_t next[16] = {0};
    for (uint32_t i = 0; i < n && l->n < 24; i++) {
        uint32_t off = e[i].offset == ~0u ? (next[e[i].slot & 15] + 3) & ~3u : e[i].offset;
        next[e[i].slot & 15] = off + fmt_bytes(e[i].format);
        for (uint32_t s = 0; s < ns; s++) {
            uint32_t f[6]; memcpy(f, sig + 8 + 24 * s, 24);
            if (f[1] == e[i].index && !strcasecmp((const char *)sig + f[0], e[i].name)) {
                l->e[l->n++] = (struct ielem){f[4], e[i].format, e[i].slot, off, e[i].cls};
                break;
            }
        }
    }
    *out = l;
    return S_OK;
}
static HR shader_new(const uint8_t *code, size_t len, int stage, struct shader **out) {
    if (!out) return S_OK;
    const struct sr_shader *info = NULL;
    for (size_t i = 0; len > 20 && i < sizeof sr_shaders / sizeof *sr_shaders; i++)
        if (!memcmp(code + 4, sr_shaders[i].hash, 16) && sr_shaders[i].stage == stage) info = &sr_shaders[i];
    if (!info) { LOG("%cs of %zu bytes is not one of the translated shaders", stage ? 'p' : 'v', len); return E_FAIL; }
    struct shader *s = new_obj(sizeof *s, stage ? K_PS : K_VS, vt_misc);
    s->info = info;
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = info->size, .pCode = info->code};
    CHK(vkCreateShaderModule(G.device, &ci, NULL, &s->mod));
    *out = s;
    return S_OK;
}
static MS HR d_CreateVertexShader(void *self, const uint8_t *code, size_t len, void *linkage, struct shader **out) { LOCK; return shader_new(code, len, 0, out); }
static MS HR d_CreatePixelShader(void *self, const uint8_t *code, size_t len, void *linkage, struct shader **out) { LOCK; return shader_new(code, len, 1, out); }

static MS HR d_CreateBlendState(void *self, const uint8_t *d, struct blend **out) {
    LOCK;
    if (!out) return S_OK;
    struct blend *b = new_obj(sizeof *b, K_BLEND, vt_misc);
    const int32_t *h = (const int32_t *)d, *rt = (const int32_t *)(d + 8);
    b->a2c = h[0]; b->enable = rt[0]; b->src = rt[1]; b->dst = rt[2]; b->op = rt[3]; b->srca = rt[4]; b->dsta = rt[5]; b->opa = rt[6];
    b->mask = d[8 + 28] & 15;
    *out = b;
    return S_OK;
}
static MS HR d_CreateDepthStencilState(void *self, const uint8_t *d, struct depth **out) {
    LOCK;
    if (!out) return S_OK;
    struct depth *s = new_obj(sizeof *s, K_DEPTH, vt_misc);
    memcpy(&s->enable, d, 16); s->rmask = d[16]; s->wmask = d[17]; memcpy(s->front, d + 20, 16); memcpy(s->back, d + 36, 16);
    *out = s;
    return S_OK;
}
static MS HR d_CreateRasterizerState(void *self, const uint8_t *d, struct raster **out) {
    LOCK;
    if (!out) return S_OK;
    struct raster *r = new_obj(sizeof *r, K_RASTER, vt_misc);
    memcpy(&r->fill, d, 40);
    *out = r;
    return S_OK;
}
struct smpdesc { uint32_t filter, u, v, w; float bias; uint32_t aniso, cmp; float border[4], minlod, maxlod; };
static VkSamplerAddressMode addr(uint32_t a) {
    return a == 1 ? VK_SAMPLER_ADDRESS_MODE_REPEAT : a == 2 ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT :
           a == 4 ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}
static MS HR d_CreateSamplerState(void *self, const struct smpdesc *d, struct sampler **out) {
    LOCK;
    if (!out) return S_OK;
    struct sampler *s = new_obj(sizeof *s, K_SAMPLER, vt_misc);
    int aniso = (d->filter & 0x40) != 0;
    VkSamplerCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = aniso || (d->filter & 0x4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = aniso || (d->filter & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = aniso || (d->filter & 0x1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = addr(d->u), .addressModeV = addr(d->v), .addressModeW = addr(d->w), .mipLodBias = d->bias,
        .anisotropyEnable = aniso && d->aniso > 1, .maxAnisotropy = d->aniso > 16 ? 16.0f : (float)d->aniso,
        .minLod = d->minlod < 0 ? 0 : d->minlod, .maxLod = d->maxlod > 1000 ? VK_LOD_CLAMP_NONE : d->maxlod};
    CHK(vkCreateSampler(G.device, &ci, NULL, &s->s));
    *out = s;
    return S_OK;
}
static MS HR d_CreateQuery(void *self, const uint32_t *d, struct query **out) {
    if (!out) return S_OK;
    struct query *q = new_obj(sizeof *q, K_QUERY, vt_misc); q->type = d[0]; *out = q; return S_OK;
}
static MS HR d_CheckFormatSupport(void *self, uint32_t f, uint32_t *support) { if (support) *support = 0x00ffffffu; return S_OK; }
static MS HR d_CheckMultisampleQualityLevels(void *self, uint32_t f, uint32_t count, uint32_t *q) { if (q) *q = count == 1 || count == 2 || count == 4; return S_OK; }
static MS uint32_t d_GetFeatureLevel(void *self) { return 0xb000; }
static MS void d_GetImmediateContext(void *self, void **out) { ctx_obj.ref++; *out = &ctx_obj; }
static MS uint32_t d_zero(void *self) { return 0; }

static void *const vt_dev[] = {
    SLOTS(STUBENT) UNKNOWN,
    [3] = d_CreateBuffer, [5] = d_CreateTexture2D, [7] = d_CreateShaderResourceView, [9] = d_CreateRenderTargetView, [10] = d_CreateDepthStencilView,
    [11] = d_CreateInputLayout, [12] = d_CreateVertexShader, [15] = d_CreatePixelShader, [20] = d_CreateBlendState, [21] = d_CreateDepthStencilState,
    [22] = d_CreateRasterizerState, [23] = d_CreateSamplerState, [24] = d_CreateQuery, [29] = d_CheckFormatSupport,
    [30] = d_CheckMultisampleQualityLevels, [37] = d_GetFeatureLevel, [38] = d_zero, [39] = d_zero, [40] = d_GetImmediateContext,
};

// ---------------------------------------------------------------- context
#define BIND(name, field, stage, type, max) \
    static MS void c_##name(void *self, uint32_t start, uint32_t n, type **v) { LOCK; for (uint32_t i = 0; i < n && start + i < max; i++) S.field[stage][start + i] = v ? v[i] : NULL; }
BIND(VSSetConstantBuffers, cb, 0, struct buf, 14) BIND(PSSetConstantBuffers, cb, 1, struct buf, 14)
BIND(VSSetShaderResources, srv, 0, struct view, 32) BIND(PSSetShaderResources, srv, 1, struct view, 32)
BIND(VSSetSamplers, smp, 0, struct sampler, 16) BIND(PSSetSamplers, smp, 1, struct sampler, 16)
static MS void c_VSSetShader(void *self, struct shader *s, void *ci, uint32_t n) { LOCK; S.vs = s; }
static MS void c_PSSetShader(void *self, struct shader *s, void *ci, uint32_t n) { LOCK; S.ps = s; }
static MS void c_Draw(void *self, uint32_t count, uint32_t start) { LOCK; if (prepare_draw()) vkCmdDraw(cmd, count, 1, start, 0); }
static MS void c_DrawIndexed(void *self, uint32_t count, uint32_t start, int32_t base) { LOCK; if (prepare_draw() && bind_index()) vkCmdDrawIndexed(cmd, count, 1, start, base, 0); }
static MS void c_DrawInstanced(void *self, uint32_t vc, uint32_t ic, uint32_t sv, uint32_t si) { LOCK; if (prepare_draw()) vkCmdDraw(cmd, vc, ic, sv, si); }
static MS void c_DrawIndexedInstanced(void *self, uint32_t ic, uint32_t inst, uint32_t start, int32_t base, uint32_t si) {
    LOCK; if (prepare_draw() && bind_index()) vkCmdDrawIndexed(cmd, ic, inst, start, base, si);
}
struct mapped { void *p; uint32_t pitch, slice; };
static MS HR c_Map(void *self, struct obj *res, uint32_t sub, uint32_t type, uint32_t flags, struct mapped *m) {
    LOCK;
    if (!res || !m) return E_FAIL;
    if (res->kind == K_BUF) {
        struct buf *b = (struct buf *)res;
        if (IS_CB(b)) { m->p = b->shadow; b->version++; }
        else {
            if (type == 4) {          // WRITE_DISCARD: a copy the frame has not used
                if (b->copies[b->cur].used == frame_no) {
                    int i = 0; for (; i < b->ncopies; i++) if (b->copies[i].used < frame_no) break;
                    b->cur = i < b->ncopies ? i : buf_copy_new(b);
                }
            }
            m->p = b->copies[b->cur].h.map;
        }
        m->pitch = m->slice = b->size;
        return S_OK;
    }
    struct tex *t = (struct tex *)res;
    t->pitch = t->w * fmt_bytes(t->format);
    if (!t->shadow) t->shadow = calloc(t->pitch, t->h);
    m->p = t->shadow; m->pitch = t->pitch; m->slice = t->pitch * t->h;
    return S_OK;
}
static MS void c_Unmap(void *self, struct obj *res, uint32_t sub) {
    LOCK;
    if (!res) return;
    if (res->kind == K_BUF) { struct buf *b = (struct buf *)res; if (IS_CB(b)) b->version++; return; }
    struct tex *t = (struct tex *)res;
    if (t->shadow && t->usage != 3) tex_upload(t, sub, 0, 0, t->w, t->h, t->shadow, t->pitch);
}
static MS void c_IASetInputLayout(void *self, struct layout *l) { LOCK; S.layout = l; }
static MS void c_IASetVertexBuffers(void *self, uint32_t start, uint32_t n, struct buf **b, const uint32_t *stride, const uint32_t *off) {
    LOCK; for (uint32_t i = 0; i < n && start + i < 16; i++) { S.vb[start + i] = b ? b[i] : NULL; S.vstride[start + i] = stride ? stride[i] : 0; S.voff[start + i] = off ? off[i] : 0; }
}
static MS void c_IASetIndexBuffer(void *self, struct buf *b, uint32_t fmt, uint32_t off) { LOCK; S.ib = b; S.ifmt = fmt; S.ioff = off; }
static MS void c_IASetPrimitiveTopology(void *self, uint32_t t) { LOCK; S.topology = t; }
static MS void c_Begin(void *self, void *q) { }
static MS void c_End(void *self, void *q) { }
static MS HR c_GetData(void *self, struct query *q, void *data, uint32_t size, uint32_t flags) {
    if (!data || !q) return S_OK;
    memset(data, 0, size);
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t ns = (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
    if (q->type == 0 && size >= 4) *(uint32_t *)data = 1;
    else if (q->type == 2 && size >= 8) memcpy(data, &ns, 8);
    else if (q->type == 3 && size >= 8) { uint64_t f = 1000000000u; memcpy(data, &f, 8); }
    return S_OK;
}
static MS void c_OMSetRenderTargets(void *self, uint32_t n, struct view **rtv, struct view *dsv) {
    LOCK;
    int same = dsv == S.dsv;
    for (uint32_t i = 0; i < 8; i++) if (S.rtv[i] != (rtv && i < n ? rtv[i] : NULL)) same = 0;
    if (same && (int)n == S.nrtv) return;
    end_rendering();
    for (uint32_t i = 0; i < 8; i++) S.rtv[i] = rtv && i < n ? rtv[i] : NULL;
    S.nrtv = n; S.dsv = dsv;
}
static MS void c_OMGetRenderTargets(void *self, uint32_t n, struct view **rtv, struct view **dsv) {
    LOCK;
    for (uint32_t i = 0; rtv && i < n && i < 8; i++) { rtv[i] = S.rtv[i]; if (rtv[i]) rtv[i]->o.ref++; }
    if (dsv) { *dsv = S.dsv; if (*dsv) (*dsv)->o.ref++; }
}
static MS void c_OMSetBlendState(void *self, struct blend *b, const float *f, uint32_t mask) {
    LOCK; S.blend = b; for (int i = 0; i < 4; i++) S.bf[i] = f ? f[i] : 1.0f;
}
static MS void c_OMSetDepthStencilState(void *self, struct depth *d, uint32_t ref) { LOCK; S.depth = d; S.sref = ref; }
static MS void c_RSSetState(void *self, struct raster *r) { LOCK; S.raster = r; }
static MS void c_RSSetViewports(void *self, uint32_t n, const float *v) { LOCK; S.nvp = n; if (n && v) memcpy(S.vp, v, sizeof S.vp); }
static MS void c_RSSetScissorRects(void *self, uint32_t n, const int32_t *r) { LOCK; S.nsc = n; if (n && r) memcpy(S.sc, r, sizeof S.sc); }
struct box { uint32_t l, t, f, r, b, bk; };
static void copy_region(struct obj *dst, uint32_t dsub, uint32_t x, uint32_t y, struct obj *src, uint32_t ssub, const struct box *box) {
    if (!dst || !src) return;
    if (dst->kind == K_BUF && src->kind == K_BUF) {
        struct buf *d = (struct buf *)dst, *s = (struct buf *)src;
        uint32_t from = box ? box->l : 0, n = box ? box->r - box->l : s->size;
        if (from >= s->size) return;
        if (n > s->size - from) n = s->size - from;
        if (x + (uint64_t)n > d->size) n = x < d->size ? d->size - x : 0;
        if (!n) return;
        if (IS_CB(d) || IS_CB(s)) { buf_write(d, x, (IS_CB(s) ? s->shadow : bcur(s)->h.map) + from, n); return; }
        transfer_begin();
        VkBufferCopy c = {from, x, n};
        vkCmdCopyBuffer(cmd, bcur(s)->h.buf, bcur(d)->h.buf, 1, &c);
        barrier();
    } else if (dst->kind == K_TEX && src->kind == K_TEX) {
        struct tex *d = (struct tex *)dst, *s = (struct tex *)src;
        uint32_t sm = ssub % s->mips, w = box ? box->r - box->l : (s->w >> sm ? s->w >> sm : 1), h = box ? box->b - box->t : (s->h >> sm ? s->h >> sm : 1);
        transfer_begin();
        VkImageCopy c = {.srcSubresource = {aspects(s->vf), sm, ssub / s->mips, 1}, .srcOffset = {box ? (int)box->l : 0, box ? (int)box->t : 0, 0},
                         .dstSubresource = {aspects(d->vf), dsub % d->mips, dsub / d->mips, 1}, .dstOffset = {(int)x, (int)y, 0}, .extent = {w, h, 1}};
        vkCmdCopyImage(cmd, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        barrier();
    }
}
static MS void c_CopySubresourceRegion(void *self, struct obj *dst, uint32_t dsub, uint32_t x, uint32_t y, uint32_t z, struct obj *src, uint32_t ssub, const struct box *box) {
    LOCK; copy_region(dst, dsub, x, y, src, ssub, box);
}
static MS void c_CopyResource(void *self, struct obj *dst, struct obj *src) { LOCK; copy_region(dst, 0, 0, 0, src, 0, NULL); }
static MS void c_UpdateSubresource(void *self, struct obj *res, uint32_t sub, const struct box *box, const void *data, uint32_t pitch, uint32_t slice) {
    LOCK;
    if (!res || !data) return;
    if (res->kind == K_BUF) {
        struct buf *b = (struct buf *)res;
        uint32_t at = box ? box->l : 0, n = box ? box->r - box->l : b->size;
        buf_write(b, at, data, n);
        return;
    }
    struct tex *t = (struct tex *)res;
    uint32_t m = sub % t->mips, x = box ? box->l : 0, y = box ? box->t : 0,
             w = box ? box->r - box->l : (t->w >> m ? t->w >> m : 1), h = box ? box->b - box->t : (t->h >> m ? t->h >> m : 1);
    tex_upload(t, sub, x, y, w, h, data, pitch);
}
static MS void c_ClearRenderTargetView(void *self, struct view *v, const float *c) {
    LOCK;
    if (!v || !v->tex) return;
    transfer_begin();
    VkClearColorValue cv; memcpy(cv.float32, c, 16);
    VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, v->tex->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
    barrier();
}
static MS void c_ClearDepthStencilView(void *self, struct view *v, uint32_t flags, float depth, uint8_t stencil) {
    LOCK;
    if (!v || !v->tex) return;
    transfer_begin();
    VkClearDepthStencilValue cv = {depth, stencil};
    VkImageSubresourceRange r = {0, 0, 1, 0, 1};
    if (flags & 1) r.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if ((flags & 2) && v->tex->vf == VK_FORMAT_D32_SFLOAT_S8_UINT) r.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (r.aspectMask) vkCmdClearDepthStencilImage(cmd, v->tex->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
    barrier();
}
static MS void c_GenerateMips(void *self, struct view *v) {
    LOCK;
    if (!v || !v->tex) return;
    struct tex *t = v->tex;
    transfer_begin();
    for (uint32_t m = 1; m < t->mips; m++) {
        int sw = t->w >> (m - 1), sh = t->h >> (m - 1), dw = t->w >> m, dh = t->h >> m;
        VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 0, 1}, .srcOffsets = {{0, 0, 0}, {sw ? sw : 1, sh ? sh : 1, 1}},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1}, .dstOffsets = {{0, 0, 0}, {dw ? dw : 1, dh ? dh : 1, 1}}};
        vkCmdBlitImage(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, t->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
        barrier();
    }
}
static MS void c_ResolveSubresource(void *self, struct tex *d, uint32_t dsub, struct tex *s, uint32_t ssub, uint32_t format) {
    LOCK;
    if (!d || !s) return;
    transfer_begin();
    VkImageResolve r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dsub % d->mips, 0, 1},
                        .extent = {s->w, s->h, 1}};
    vkCmdResolveImage(cmd, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    barrier();
}
static MS void c_ClearState(void *self) { LOCK; end_rendering(); memset(&S, 0, sizeof S); }
static MS void c_Flush(void *self) { }

static void *const vt_ctx[] = {
    SLOTS(STUBENT) UNKNOWN,
    [7] = c_VSSetConstantBuffers, [8] = c_PSSetShaderResources, [9] = c_PSSetShader, [10] = c_PSSetSamplers, [11] = c_VSSetShader,
    [12] = c_DrawIndexed, [13] = c_Draw, [14] = c_Map, [15] = c_Unmap, [16] = c_PSSetConstantBuffers, [17] = c_IASetInputLayout,
    [18] = c_IASetVertexBuffers, [19] = c_IASetIndexBuffer, [20] = c_DrawIndexedInstanced, [21] = c_DrawInstanced,
    [24] = c_IASetPrimitiveTopology, [25] = c_VSSetShaderResources, [26] = c_VSSetSamplers, [27] = c_Begin, [28] = c_End, [29] = c_GetData,
    [33] = c_OMSetRenderTargets, [35] = c_OMSetBlendState, [36] = c_OMSetDepthStencilState, [43] = c_RSSetState, [44] = c_RSSetViewports,
    [45] = c_RSSetScissorRects, [46] = c_CopySubresourceRegion, [47] = c_CopyResource, [48] = c_UpdateSubresource,
    [50] = c_ClearRenderTargetView, [53] = c_ClearDepthStencilView, [54] = c_GenerateMips, [57] = c_ResolveSubresource,
    [89] = c_OMGetRenderTargets, [110] = c_ClearState, [111] = c_Flush,
};

// ---------------------------------------------------------------- resources' own methods
static MS void r_GetDevice(void *self, void **out) { dev_obj.ref++; *out = &dev_obj; }
static MS void t_GetType(void *self, uint32_t *t) { *t = 3; }
static MS void t_GetDesc(struct tex *t, struct tdesc *d) { *d = (struct tdesc){t->w, t->h, t->mips, t->layers, t->format, t->samples, 0, t->usage, t->bind, 0, 0}; }
static MS void b_GetType(void *self, uint32_t *t) { *t = 1; }
static MS void b_GetDesc(struct buf *b, struct bdesc *d) { *d = (struct bdesc){b->size, b->usage, b->bind, b->cpu, 0, 0}; }
static MS void v_GetResource(struct view *v, void **out) { struct obj *r = v->tex ? &v->tex->o : &v->buf->o; r->ref++; *out = r; }
static void *const vt_tex[] = { SLOTS(STUBENT) UNKNOWN, [3] = r_GetDevice, [7] = t_GetType, [10] = t_GetDesc };
static void *const vt_buf[] = { SLOTS(STUBENT) UNKNOWN, [3] = r_GetDevice, [7] = b_GetType, [10] = b_GetDesc };
static void *const vt_view[] = { SLOTS(STUBENT) UNKNOWN, [3] = r_GetDevice, [7] = v_GetResource };
static void *const vt_misc[] = { SLOTS(STUBENT) UNKNOWN, [3] = r_GetDevice };

// ---------------------------------------------------------------- swap chain
volatile unsigned sr_frames, sr_in_present;   // for the status lines (sr_core.c)
struct scdesc { uint32_t w, h, rn, rd, format, order, scaling, samples, quality, usage, count, pad; void *window; int32_t windowed; uint32_t effect, flags; };
static struct swap { struct obj o; struct scdesc d; struct tex *back; uint64_t frames; } swapchain;
static void make_back(void) {
    swapchain.back = tex_new(swapchain.d.w, swapchain.d.h, 1, 1, swapchain.d.format, 1, 0, 0x20 | 8, 0);
}
static MS HR s_Present(struct swap *s, uint32_t interval, uint32_t flags) {
    if (flags & 1) return S_OK;                              // DXGI_PRESENT_TEST
    LOCK;
    begin();
    submit_wait();
    sr_in_present = 1;
    ut_ps5_gpu_present(s->back->img, s->back->w, s->back->h);
    sr_in_present = 0; sr_frames++;
    if ((++s->frames % 600) == 1) LOG("frame %llu presented, %d pipelines", (unsigned long long)s->frames, npipes);
    return S_OK;
}
static MS HR s_GetBuffer(struct swap *s, uint32_t i, const void *iid, void **out) { s->back->o.ref++; *out = s->back; return S_OK; }
static MS HR s_GetDesc(struct swap *s, struct scdesc *d) { *d = s->d; return S_OK; }
static MS HR s_ResizeBuffers(struct swap *s, uint32_t count, uint32_t w, uint32_t h, uint32_t format, uint32_t flags) {
    LOCK;
    submit_wait();
    if (w) s->d.w = w;
    if (h) s->d.h = h;
    if (format) s->d.format = format;
    make_back();             // the old one lives on while a view holds it
    return S_OK;
}
static MS HR s_ok(void *self) { return S_OK; }
static void *const vt_swap[] = { SLOTS(STUBENT) UNKNOWN, [8] = s_Present, [9] = s_GetBuffer, [10] = s_ok, [12] = s_GetDesc, [13] = s_ResizeBuffers };

// ---------------------------------------------------------------- entry
static int gpu_init(int w, int h) {
    static int done;
    if (done) return 1;
    if (!ut_ps5_gpu_open(&G, w, h)) return 0;
#define LI(n) n = (PFN_##n)G.gipa(G.instance, #n);
    VKI(LI)
#define LD(n) n = (PFN_##n)vkGetDeviceProcAddr(G.device, #n); if (!n) { LOG("missing %s", #n); return 0; }
    VKD(LD)
    vkGetPhysicalDeviceMemoryProperties(G.physical, &memprops);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(G.physical, &pp);
    ubo_align = pp.limits.minUniformBufferOffsetAlignment;
    LOG("Vulkan %u.%u on %s", VK_API_VERSION_MAJOR(pp.apiVersion), VK_API_VERSION_MINOR(pp.apiVersion), pp.deviceName);
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&lock, &a);
    VkCommandPool pool;
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = G.family};
    CHK(vkCreateCommandPool(G.device, &pi, NULL, &pool));
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    CHK(vkAllocateCommandBuffers(G.device, &ai, &cmd));
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHK(vkCreateFence(G.device, &fi, NULL, &fence));
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
    CHK(vkCreateQueryPool(G.device, &qi, NULL, &stamps));
    stamp_ns = pp.limits.timestampPeriod;
    VkSamplerCreateInfo sc = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    CHK(vkCreateSampler(G.device, &sc, NULL, &default_sampler));
    dummy_tex = tex_new(1, 1, 1, 1, 28, 1, 0, 8, 0);
    dummy_view.iv = image_view(dummy_tex, 28, 0, 0, 1, 0, 1);
    dummy_buf = hbuf_new(65536); memset(dummy_buf.map, 0, 65536);
    VkBufferViewCreateInfo bv = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = dummy_buf.buf, .format = VK_FORMAT_R32_UINT, .range = 65536};
    CHK(vkCreateBufferView(G.device, &bv, NULL, &dummy_bview));
    dev_obj = (struct obj){vt_dev, 1, K_DEV}; ctx_obj = (struct obj){vt_ctx, 1, K_CTX};
    done = 1;
    return 1;
}

MS HR sr_D3D11CreateDeviceAndSwapChain(void *adapter, uint32_t driver, void *soft, uint32_t flags, const uint32_t *levels, uint32_t nlevels, uint32_t sdk,
                                      const struct scdesc *desc, void **swap, void **device, uint32_t *level, void **ctx) {
    if (getenv("SR_NO_GPU") || access("/app0/data/nogpu", F_OK) == 0 || !desc || !gpu_init(desc->w, desc->h)) return E_FAIL;
    swapchain.o = (struct obj){vt_swap, 1, K_SWAP};
    swapchain.d = *desc;
    LOG("swap chain %ux%u format %u samples %u", desc->w, desc->h, desc->format, desc->samples);
    make_back();
    if (swap) *swap = &swapchain;
    if (device) { dev_obj.ref++; *device = &dev_obj; }
    if (ctx) { ctx_obj.ref++; *ctx = &ctx_obj; }
    if (level) *level = 0xb000;
    return S_OK;
}
