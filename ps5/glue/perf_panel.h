/* Performance panel for the PS5 ports: frame rate, frame time, CPU and GPU time, and CPU / GPU graphs over the
 * last 10 s. L3+R3 switches it. One self-contained file: define PERF_PANEL_IMPLEMENTATION in exactly one C or C++
 * source before including it. For the Vulkan timestamp helper include vulkan.h first.
 *
 * The panel's look and its history (10 s, 120 columns, each keeping its peak) are adapted from the performance
 * overlay of r4dius/outrun2-decomp (src/enhancements/performance_overlay.cpp).
 *
 * Copyright (c) r4dius and contributors (outrun2-decomp), MIT License:
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
 * to permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of
 * the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
 * CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#ifndef PERF_PANEL_H
#define PERF_PANEL_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Input: call with the pad's stick clicks every poll. Pressing both switches the panel. Returns non-zero while both
 * are held: the caller then gives neither click to the game. */
int pp_pad(int l3, int r3);
void pp_show(int on);
int pp_visible(void);

/* What the panel says. Row 4: the video mode. Row 3: what the times are (a default fits when not set). */
void pp_set_video(const char *text);
void pp_set_note(const char *text);
/* Row 4 from the sizes: the API, the size the game renders at, the shape it is shown in and the display's height,
 * for example "Vulkan 640x480 4:3 on 2160p". shown_w, shown_h: the picture on the display; extra may be null. */
void pp_set_mode(const char *api, int render_w, int render_h, int shown_w, int shown_h, int display_h, const char *extra);
void pp_set_rate(unsigned hz); /* the frame budget, 60 unless set */
void pp_set_rgba(int rgba);    /* pixels as R,G,B,A bytes instead of B,G,R,A */

/* Measurements. pp_wait_ms: time the presenting thread spent blocked this frame (used only if the thread's CPU
 * clock cannot be read). pp_gpu_ms: the GPU time of a finished frame; without any call the panel says "n/a". */
double pp_now_ms(void);
void pp_wait_ms(double ms);
void pp_gpu_ms(double ms);
/* For several GPU submissions per frame: each adds its time, pp_frame() takes the sum. */
void pp_gpu_add(double ms);

/* Once for every real frame, on the thread that presents it. */
void pp_frame(void);
/* The panel for a display of this size, or null while hidden: w x h 32-bit pixels to be put at x, y (opaque). The
 * buffer is reused by the next call. */
const uint32_t *pp_image(int display_w, int display_h, int *x, int *y, int *w, int *h);
/* pp_frame() and pp_image() together. */
const uint32_t *pp_panel(int display_w, int display_h, int *x, int *y, int *w, int *h);

#ifdef VK_VERSION_1_0
/* GPU time from two timestamps in the presenter's command buffers, one pair per slot (frame in flight). */
#define PP_VK_SLOTS 8
typedef struct pp_vk_timer {
    VkDevice device;
    VkQueryPool pool;
    double period_ns;
    uint32_t written; /* bit per slot: both timestamps recorded */
    PFN_vkCmdResetQueryPool reset;
    PFN_vkCmdWriteTimestamp write;
    PFN_vkGetQueryPoolResults results;
    PFN_vkDestroyQueryPool destroy;
} pp_vk_timer;
/* period_ns: VkPhysicalDeviceLimits::timestampPeriod. Returns 0 if timestamps cannot be used. */
int pp_vk_timer_init(pp_vk_timer *t, VkDevice device, PFN_vkGetDeviceProcAddr get, double period_ns);
void pp_vk_timer_destroy(pp_vk_timer *t);
/* After the slot's fence has been waited for: hands the finished frame's time to pp_gpu_ms(). */
void pp_vk_timer_read(pp_vk_timer *t, unsigned slot);
double pp_vk_timer_take(pp_vk_timer *t, unsigned slot); /* the time in ms instead, -1 if there is none */
void pp_vk_timer_begin(pp_vk_timer *t, VkCommandBuffer cb, unsigned slot); /* outside a render pass */
void pp_vk_timer_end(pp_vk_timer *t, VkCommandBuffer cb, unsigned slot);

/* For a presenter that records its own command buffer: draws the panel onto the swapchain image. */
typedef struct pp_vk {
    VkDevice device;
    VkPhysicalDeviceMemoryProperties memory;
    pp_vk_timer timer; /* only with time_gpu */
    VkBuffer buffer[PP_VK_SLOTS];
    VkDeviceMemory buffer_memory[PP_VK_SLOTS];
    void *mapped[PP_VK_SLOTS];
    VkDeviceSize size[PP_VK_SLOTS];
    PFN_vkCreateBuffer create_buffer;
    PFN_vkDestroyBuffer destroy_buffer;
    PFN_vkGetBufferMemoryRequirements requirements;
    PFN_vkAllocateMemory allocate;
    PFN_vkFreeMemory free_memory;
    PFN_vkBindBufferMemory bind;
    PFN_vkMapMemory map;
    PFN_vkCmdPipelineBarrier barrier;
    PFN_vkCmdCopyBufferToImage copy;
} pp_vk;
/* get: the driver's vkGetInstanceProcAddr. time_gpu: measure these command buffers as the frame's GPU time (for a
 * game drawn by the CPU, where they are the title's GPU work; a GPU renderer measures its own and passes 0). */
int pp_vk_init(pp_vk *p, VkInstance instance, VkPhysicalDevice physical, VkDevice device, PFN_vkGetInstanceProcAddr get,
               int time_gpu);
/* slot: which frame in flight (0 with one command buffer); its previous submission has finished. */
void pp_vk_begin(pp_vk *p, VkCommandBuffer cb, unsigned slot); /* right after vkBeginCommandBuffer */
/* Once per presented frame, with the picture finished and the image in TRANSFER_DST_OPTIMAL (it stays so). */
void pp_vk_panel(pp_vk *p, VkCommandBuffer cb, unsigned slot, VkImage image, uint32_t width, uint32_t height,
                 VkFormat format);
void pp_vk_end(pp_vk *p, VkCommandBuffer cb, unsigned slot); /* right before vkEndCommandBuffer */
/* pp_vk_panel() without the frame sample, for ports that call pp_frame() themselves. */
void pp_vk_image(pp_vk *p, VkCommandBuffer cb, unsigned slot, VkImage image, uint32_t width, uint32_t height, VkFormat format);

/* For an engine whose swapchain the port does not own (DXVK, SDL_GPU, Godot): route its Vulkan function lookups
 * through the hook and the panel is drawn just before each present, in a small submission of its own that is only
 * made while the panel is shown.
 * pp_hook_install: the driver's vkGetInstanceProcAddr; sample: 1 = every present is a frame (pp_frame), 0 = the
 * port calls pp_frame() itself on its main thread.
 * pp_hook_lookup: what the engine gets as vkGetInstanceProcAddr. */
void pp_hook_install(PFN_vkGetInstanceProcAddr real, int sample);
PFN_vkVoidFunction pp_hook_lookup(VkInstance instance, const char *name);
#endif

#ifdef __cplusplus
}
#endif
#endif /* PERF_PANEL_H */

#if defined(PERF_PANEL_IMPLEMENTATION) && !defined(PERF_PANEL_IMPLEMENTED)
#define PERF_PANEL_IMPLEMENTED
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PP_CAPACITY 2400
#define PP_COLUMNS 120
#define PP_WINDOW_MS 10000.0
/* the panel in 640x480-line units */
#define PP_WIDTH 150.0f
#define PP_HEIGHT 79.0f
#define PP_LINE 6.0f
#define PP_TRACK 20.0f
#define PP_CPU_Y 31.0f
#define PP_GPU_LABEL_Y 52.0f
#define PP_GPU_Y 58.0f

typedef struct { float frame_ms, cpu_ms, gpu_ms; } pp_sample; /* gpu_ms < 0: not measured */
typedef struct { float cpu_ms, gpu_ms; unsigned samples, gpu_samples; } pp_column;

static struct pp_state {
    int on, held;
    unsigned rate;
    int rgba;
    char video[64], note[64];
    /* inputs */
    double gpu_ms, wait_ms;
    int have_gpu, cpu_fallback, summed;
    double gpu_sum;
    /* the last frame */
    double last_ms, last_cpu_ms;
    pthread_t thread;
    int started;
    /* history */
    pp_sample samples[PP_CAPACITY];
    unsigned next, count;
    double duration;
    pp_column graph[PP_COLUMNS], pending;
    double graph_time;
    unsigned long long graph_bucket;
    unsigned graph_next, graph_count;
    /* the picture */
    uint32_t *pixels;
    int pixels_w, pixels_h, width, height;
    unsigned text_age, graph_age;
    char text[4][64], cpu_label[24], gpu_label[24];
} pp; /* starts as all zeros */

static const unsigned char pp_font[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, {0x04,0x04,0x04,0x04,0x04,0x00,0x04,0x00}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00},
    {0x0a,0x0a,0x1f,0x0a,0x1f,0x0a,0x0a,0x00}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x19,0x1a,0x02,0x04,0x08,0x0b,0x13,0x00},
    {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x04,0x04,0x08,0x00,0x00,0x00,0x00,0x00}, {0x02,0x04,0x08,0x08,0x08,0x04,0x02,0x00},
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08,0x00}, {0x00,0x04,0x15,0x0e,0x15,0x04,0x00,0x00}, {0x00,0x04,0x04,0x1f,0x04,0x04,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x0c,0x04,0x08,0x00}, {0x00,0x00,0x00,0x1f,0x00,0x00,0x00,0x00}, {0x00,0x00,0x00,0x00,0x00,0x0c,0x0c,0x00},
    {0x01,0x01,0x02,0x04,0x08,0x10,0x10,0x00}, {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e,0x00}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e,0x00},
    {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f,0x00}, {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e,0x00}, {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02,0x00},
    {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e,0x00}, {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e,0x00}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08,0x00},
    {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e,0x00}, {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c,0x00}, {0x00,0x04,0x04,0x00,0x04,0x04,0x00,0x00},
    {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x02,0x04,0x08,0x10,0x08,0x04,0x02,0x00}, {0x00,0x00,0x1f,0x00,0x1f,0x00,0x00,0x00},
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08,0x00}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00},
    {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11,0x00}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e,0x00}, {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e,0x00},
    {0x1e,0x11,0x11,0x11,0x11,0x11,0x1e,0x00}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f,0x00}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10,0x00},
    {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f,0x00}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11,0x00}, {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e,0x00},
    {0x07,0x02,0x02,0x02,0x02,0x12,0x0c,0x00}, {0x11,0x12,0x14,0x18,0x14,0x12,0x11,0x00}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f,0x00},
    {0x11,0x1b,0x15,0x15,0x11,0x11,0x11,0x00}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11,0x00}, {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e,0x00},
    {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10,0x00}, {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d,0x00}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11,0x00},
    {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e,0x00}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04,0x00}, {0x11,0x11,0x11,0x11,0x11,0x11,0x0e,0x00},
    {0x11,0x11,0x11,0x11,0x11,0x0a,0x04,0x00}, {0x11,0x11,0x11,0x15,0x15,0x1b,0x11,0x00}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11,0x00},
    {0x11,0x11,0x0a,0x04,0x04,0x04,0x04,0x00}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f,0x00}, {0x0e,0x08,0x08,0x08,0x08,0x08,0x0e,0x00},
    {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x0e,0x02,0x02,0x02,0x02,0x02,0x0e,0x00}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x1f}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f,0x00},
    {0x10,0x10,0x1e,0x11,0x11,0x11,0x1e,0x00}, {0x00,0x00,0x0e,0x11,0x10,0x11,0x0e,0x00}, {0x01,0x01,0x0f,0x11,0x11,0x11,0x0f,0x00},
    {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e,0x00}, {0x06,0x09,0x08,0x1c,0x08,0x08,0x08,0x00}, {0x00,0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e},
    {0x10,0x10,0x1e,0x11,0x11,0x11,0x11,0x00}, {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e,0x00}, {0x02,0x00,0x06,0x02,0x02,0x02,0x12,0x0c},
    {0x10,0x10,0x12,0x14,0x18,0x14,0x12,0x00}, {0x0c,0x04,0x04,0x04,0x04,0x04,0x0e,0x00}, {0x00,0x00,0x1a,0x15,0x15,0x11,0x11,0x00},
    {0x00,0x00,0x1e,0x11,0x11,0x11,0x11,0x00}, {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e,0x00}, {0x00,0x00,0x1e,0x11,0x11,0x1e,0x10,0x10},
    {0x00,0x00,0x0f,0x11,0x11,0x0f,0x01,0x01}, {0x00,0x00,0x16,0x19,0x10,0x10,0x10,0x00}, {0x00,0x00,0x0f,0x10,0x0e,0x01,0x1e,0x00},
    {0x08,0x08,0x1c,0x08,0x08,0x09,0x06,0x00}, {0x00,0x00,0x11,0x11,0x11,0x11,0x0f,0x00}, {0x00,0x00,0x11,0x11,0x11,0x0a,0x04,0x00},
    {0x00,0x00,0x11,0x11,0x15,0x15,0x0a,0x00}, {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11,0x00}, {0x00,0x00,0x11,0x11,0x11,0x0f,0x01,0x0e},
    {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f,0x00}, {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x00},
    {0x0e,0x11,0x01,0x02,0x04,0x00,0x04,0x00}, {0x00,0x00,0x08,0x15,0x02,0x00,0x00,0x00}
};

int pp_pad(int l3, int r3) {
    const int both = l3 && r3;
    if (both && !pp.held) pp_show(!pp_visible());
    pp.held = both;
    return both;
}
void pp_show(int on) { __atomic_store_n(&pp.on, on, __ATOMIC_RELAXED); }
int pp_visible(void) { return __atomic_load_n(&pp.on, __ATOMIC_RELAXED); }
void pp_set_video(const char *text) { snprintf(pp.video, sizeof pp.video, "%s", text); }
void pp_set_note(const char *text) { snprintf(pp.note, sizeof pp.note, "%s", text); }
void pp_set_mode(const char *api, int render_w, int render_h, int shown_w, int shown_h, int display_h, const char *extra) {
    char shape[16] = "";
    if (!pp_visible()) return;
    if (shown_w > 0 && shown_h > 0) {
        const double r = (double)shown_w / (double)shown_h;
        if (fabs(r - 4.0 / 3.0) < 0.02)
            snprintf(shape, sizeof shape, " 4:3");
        else if (fabs(r - 16.0 / 9.0) < 0.03)
            snprintf(shape, sizeof shape, " 16:9");
        else if (fabs(r - 16.0 / 10.0) < 0.02)
            snprintf(shape, sizeof shape, " 16:10");
        else
            snprintf(shape, sizeof shape, " %.2f:1", r);
    }
    snprintf(pp.video, sizeof pp.video, "%s %dx%d%s on %dp%s%s", api, render_w, render_h, shape, display_h,
             extra ? " " : "", extra ? extra : "");
}
static unsigned pp_hz(void) { return pp.rate ? pp.rate : 60; }
void pp_set_rate(unsigned hz) {
    if (!hz || hz == pp_hz()) return;
    pp.rate = hz;
    pp.next = pp.count = 0;
    pp.duration = 0;
    memset(pp.graph, 0, sizeof pp.graph);
    memset(&pp.pending, 0, sizeof pp.pending);
    pp.graph_time = 0;
    pp.graph_bucket = 0;
    pp.graph_next = pp.graph_count = 0;
}
void pp_set_rgba(int rgba) { pp.rgba = rgba; }

double pp_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}
void pp_wait_ms(double ms) { pp.wait_ms += ms; }
void pp_gpu_add(double ms) {
    if (ms >= 0 && ms < 10000.0) {
        pp.gpu_sum += ms;
        pp.summed = 1;
    }
}
void pp_gpu_ms(double ms) {
    if (ms >= 0 && ms < 10000.0) {
        pp.gpu_ms = ms;
        pp.have_gpu = 1;
    }
}

/* the calling thread's processor time, or -1 */
static double pp_thread_cpu_ms(void) {
#ifdef CLOCK_THREAD_CPUTIME_ID
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0) return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
    return -1.0;
}

static const pp_sample *pp_at(unsigned i) { return &pp.samples[(pp.next + PP_CAPACITY - pp.count + i) % PP_CAPACITY]; }

static void pp_push(pp_sample s) {
    const double bucket_ms = PP_WINDOW_MS / PP_COLUMNS;
    pp.graph_time += s.frame_ms;
    const unsigned long long bucket = (unsigned long long)(pp.graph_time / bucket_ms);
    if (bucket > pp.graph_bucket) {
        unsigned long long elapsed = bucket - pp.graph_bucket, i;
        if (elapsed > PP_COLUMNS) {
            memset(pp.graph, 0, sizeof pp.graph);
            pp.graph_next = pp.graph_count = 0;
            memset(&pp.pending, 0, sizeof pp.pending);
            elapsed = PP_COLUMNS;
        }
        for (i = 0; i < elapsed; ++i) {
            pp.graph[pp.graph_next] = pp.pending;
            memset(&pp.pending, 0, sizeof pp.pending);
            pp.graph_next = (pp.graph_next + 1) % PP_COLUMNS;
            if (pp.graph_count < PP_COLUMNS) ++pp.graph_count;
        }
        pp.graph_bucket = bucket;
    }
    if (s.cpu_ms > pp.pending.cpu_ms) pp.pending.cpu_ms = s.cpu_ms;
    ++pp.pending.samples;
    if (s.gpu_ms >= 0) {
        if (s.gpu_ms > pp.pending.gpu_ms) pp.pending.gpu_ms = s.gpu_ms;
        ++pp.pending.gpu_samples;
    }
    if (pp.count == PP_CAPACITY) pp.duration -= pp_at(0)->frame_ms;
    pp.samples[pp.next] = s;
    pp.next = (pp.next + 1) % PP_CAPACITY;
    if (pp.count < PP_CAPACITY) ++pp.count;
    pp.duration += s.frame_ms;
    while (pp.count > 1 && pp.duration > PP_WINDOW_MS) { /* a duration, not a number of frames */
        pp.duration -= pp_at(0)->frame_ms;
        --pp.count;
    }
}

void pp_frame(void) {
    const double now = pp_now_ms(), cpu = pp_thread_cpu_ms();
    const pthread_t self = pthread_self();
    const int same = pp.started && pthread_equal(self, pp.thread);
    const double frame = now - pp.last_ms;
    if (pp.started && frame > 0) {
        pp_sample s;
        double busy;
        if (same && cpu >= 0 && pp.last_cpu_ms >= 0) {
            busy = cpu - pp.last_cpu_ms;
            pp.cpu_fallback = 0;
        } else {
            busy = frame - pp.wait_ms;
            if (cpu < 0) pp.cpu_fallback = 1;
        }
        if (busy < 0) busy = 0;
        if (busy > frame) busy = frame;
        s.frame_ms = (float)frame;
        s.cpu_ms = (float)busy;
        if (pp.summed) {
            pp.gpu_ms = pp.gpu_sum;
            pp.gpu_sum = 0;
            pp.have_gpu = 1;
        }
        s.gpu_ms = pp.have_gpu ? (float)pp.gpu_ms : -1.0f;
        pp_push(s);
    }
    pp.started = 1;
    pp.thread = self;
    pp.last_ms = now;
    pp.last_cpu_ms = cpu;
    pp.wait_ms = 0;
}

/* ---- drawing ---- */

typedef struct { float unit; int w, h; } pp_canvas;

static uint32_t pp_pixel(uint32_t rgb) {
    if (pp.rgba) rgb = ((rgb & 0xff) << 16) | (rgb & 0xff00) | ((rgb >> 16) & 0xff);
    return 0xff000000u | rgb;
}
static void pp_blend(const pp_canvas *c, int x, int y, uint32_t rgb, float a) {
    uint32_t *p;
    const uint32_t src = pp_pixel(rgb);
    uint32_t out = 0xff000000u;
    int shift;
    if (x < 0 || y < 0 || x >= c->w || y >= c->h || a <= 0.004f) return;
    p = &pp.pixels[y * c->w + x];
    if (a >= 0.996f) {
        *p = src;
        return;
    }
    for (shift = 0; shift < 24; shift += 8) {
        const float from = (float)((*p >> shift) & 0xff), to = (float)((src >> shift) & 0xff);
        out |= (uint32_t)(from + (to - from) * a + 0.5f) << shift;
    }
    *p = out;
}
static float pp_cover(float a, float b, int pixel) {
    const float lo = a > (float)pixel ? a : (float)pixel, hi = b < (float)pixel + 1 ? b : (float)pixel + 1;
    return hi > lo ? hi - lo : 0;
}
/* a rectangle in units, anti-aliased at its edges */
static void pp_rect(const pp_canvas *c, float x, float y, float w, float h, uint32_t rgb) {
    const float x0 = x * c->unit, y0 = y * c->unit, x1 = (x + w) * c->unit, y1 = (y + h) * c->unit;
    int px, py;
    for (py = (int)y0; py < (int)ceilf(y1); ++py)
        for (px = (int)x0; px < (int)ceilf(x1); ++px) pp_blend(c, px, py, rgb, pp_cover(x0, x1, px) * pp_cover(y0, y1, py));
}
static void pp_line(const pp_canvas *c, float x, float y, float xx, float yy, uint32_t rgb) {
    const float u = c->unit, ax = x * u, ay = y * u, bx = xx * u, by = yy * u, half = 0.38f * u;
    const float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
    int px, py;
    for (py = (int)floorf((ay < by ? ay : by) - half - 1); py <= (int)((ay > by ? ay : by) + half + 1); ++py)
        for (px = (int)floorf((ax < bx ? ax : bx) - half - 1); px <= (int)((ax > bx ? ax : bx) + half + 1); ++px) {
            const float qx = (float)px + 0.5f - ax, qy = (float)py + 0.5f - ay;
            float t = len2 > 0 ? (qx * dx + qy * dy) / len2 : 0, ex, ey, cover;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            ex = qx - t * dx;
            ey = qy - t * dy;
            cover = half + 0.5f - sqrtf(ex * ex + ey * ey);
            pp_blend(c, px, py, rgb, cover > 1 ? 1 : cover);
        }
}
/* text at (x, y) in units; a glyph cell is 4.5 x 6 units; cut at the panel's right edge */
static void pp_text(const pp_canvas *c, float x, float y, const char *s, uint32_t rgb) {
    const float dot = 0.75f * c->unit;
    for (; *s && x + 5 * 0.75f <= PP_WIDTH - 0.5f; ++s, x += 6 * 0.75f) {
        const unsigned ch = (unsigned char)*s;
        const float left = x * c->unit, top = y * c->unit;
        int px, py, row, col;
        if (ch <= 32 || ch > 126) continue;
        for (py = (int)top; py < (int)ceilf(top + 8 * dot); ++py)
            for (px = (int)left; px < (int)ceilf(left + 5 * dot); ++px) {
                float cover = 0;
                for (row = 0; row < 8; ++row) {
                    const float cy = pp_cover(top + (float)row * dot, top + (float)(row + 1) * dot, py);
                    if (cy <= 0) continue;
                    for (col = 0; col < 5; ++col)
                        if (pp_font[ch - 32][row] & (0x10 >> col))
                            cover += cy * pp_cover(left + (float)col * dot, left + (float)(col + 1) * dot, px);
                }
                pp_blend(c, px, py, rgb, cover > 1 ? 1 : cover);
            }
    }
}

#define PP_BACK 0x101926u
#define PP_WHITE 0xeef3f9u
#define PP_MUTED 0x93a5bau
#define PP_CPU 0xffc15cu
#define PP_GPU 0x51d6e8u
#define PP_RED 0xff6779u

/* the text averages the last 20 frames */
static void pp_update_text(int display_w, int display_h) {
    float frame = 0, cpu = 0, gpu = 0, budget = 1000.0f / (float)pp_hz();
    unsigned i, n = pp.count < 20 ? pp.count : 20, gpus = 0;
    for (i = pp.count - n; i < pp.count; ++i) {
        const pp_sample *s = pp_at(i);
        frame += s->frame_ms;
        cpu += s->cpu_ms;
        if (s->gpu_ms >= 0) {
            gpu += s->gpu_ms;
            ++gpus;
        }
    }
    if (n) {
        frame /= (float)n;
        cpu /= (float)n;
    }
    if (gpus) gpu /= (float)gpus;
    snprintf(pp.text[0], sizeof pp.text[0], "%.1f FPS   %.2f ms", frame > 0 ? 1000.0f / frame : 0.0f, frame);
    if (gpus) {
        snprintf(pp.text[1], sizeof pp.text[1], "CPU %.2f ms  GPU %.2f ms", cpu, gpu);
        snprintf(pp.gpu_label, sizeof pp.gpu_label, "GPU %.0f%%", gpu * 100.0f / budget);
    } else {
        snprintf(pp.text[1], sizeof pp.text[1], "CPU %.2f ms  GPU n/a", cpu);
        snprintf(pp.gpu_label, sizeof pp.gpu_label, "GPU n/a");
    }
    snprintf(pp.cpu_label, sizeof pp.cpu_label, "CPU %.0f%%", cpu * 100.0f / budget);
    snprintf(pp.text[2], sizeof pp.text[2], "%s",
             pp.cpu_fallback ? "CPU = frame minus waits" : pp.note[0] ? pp.note : "CPU / GPU frame time");
    if (pp.video[0])
        snprintf(pp.text[3], sizeof pp.text[3], "%s", pp.video);
    else
        snprintf(pp.text[3], sizeof pp.text[3], "Vulkan %dx%d", display_w, display_h);
}

static void pp_redraw(const pp_canvas *c) {
    const float budget = 1000.0f / (float)pp_hz();
    const float gx = 1.0f, gw = PP_WIDTH - 2.0f, step = gw / (float)(PP_COLUMNS - 1);
    pp_column columns[PP_COLUMNS];
    unsigned i;
    int track, p;
    const uint32_t back = pp_pixel(PP_BACK);
    for (p = 0; p < c->w * c->h; ++p) pp.pixels[p] = back;
    for (i = 0; i < 4; ++i) pp_text(c, 1.0f, 1.0f + (float)i * PP_LINE, pp.text[i], i < 2 ? PP_WHITE : PP_MUTED);
    pp_text(c, 1.0f, PP_CPU_Y - PP_LINE, pp.cpu_label, PP_CPU);
    pp_text(c, 1.0f, PP_GPU_LABEL_Y, pp.gpu_label, PP_GPU);
    memset(columns, 0, sizeof columns);
    for (i = 0; i < pp.graph_count; ++i)
        columns[PP_COLUMNS - pp.graph_count + i] = pp.graph[(pp.graph_next + PP_COLUMNS - pp.graph_count + i) % PP_COLUMNS];
    for (track = 0; track < 2; ++track) {
        const float gy = track ? PP_GPU_Y : PP_CPU_Y;
        float last = 0;
        int have = 0;
        pp_rect(c, gx, gy, gw, PP_TRACK, 0x080f18u);
        pp_rect(c, gx, gy, gw, 0.5f, 0x687385u);
        pp_rect(c, gx, gy + PP_TRACK * 0.5f, gw, 0.4f, 0x263447u);
        for (i = 0; i < PP_COLUMNS; ++i) {
            const pp_column *v = &columns[i];
            const float x = gx + (float)i * step;
            float percent, y, share;
            if (!(track ? v->gpu_samples : v->samples)) {
                have = 0;
                continue;
            }
            percent = (track ? v->gpu_ms : v->cpu_ms) * 100.0f / budget;
            share = percent < 0 ? 0 : percent > 100 ? 1 : percent / 100.0f;
            y = gy + PP_TRACK - share * PP_TRACK;
            if (percent > 100.0f) pp_rect(c, x, gy, step > 0.5f ? step : 0.5f, 1.5f, PP_RED);
            if (have) pp_line(c, x - step, last, x, y, track ? PP_GPU : PP_CPU);
            last = y;
            have = 1;
        }
    }
}

const uint32_t *pp_image(int display_w, int display_h, int *x, int *y, int *w, int *h) {
    pp_canvas c;
    unsigned refresh;
    int fresh = 0;
    if (!pp_visible()) {
        pp.width = 0; /* drawn anew when shown again */
        return 0;
    }
    c.unit = (float)display_h / 480.0f;
    c.w = (int)(PP_WIDTH * c.unit + 0.5f);
    c.h = (int)(PP_HEIGHT * c.unit + 0.5f);
    if (display_h < 240 || c.w + (int)(2 * c.unit) > display_w) return 0;
    if (c.w > pp.pixels_w || c.h > pp.pixels_h) {
        free(pp.pixels);
        pp.pixels = (uint32_t *)malloc((size_t)c.w * (size_t)c.h * 4);
        if (!pp.pixels) {
            pp.pixels_w = pp.pixels_h = 0;
            return 0;
        }
        pp.pixels_w = c.w;
        pp.pixels_h = c.h;
        pp.width = 0;
    }
    if (c.w != pp.width || c.h != pp.height) {
        pp.width = c.w;
        pp.height = c.h;
        fresh = 1;
    }
    /* the text 3 times a second, the graph 10 times a second; in between the picture is reused */
    refresh = (pp_hz() + 5) / 10;
    if (!refresh) refresh = 1;
    if (fresh || ++pp.text_age >= 20) {
        pp_update_text(display_w, display_h);
        pp.text_age = 0;
        fresh = 1;
    }
    if (fresh || ++pp.graph_age >= refresh) {
        pp_redraw(&c);
        pp.graph_age = 0;
    }
    /* at the middle of the left edge: games have their own information at the top and the bottom */
    *x = (int)(2 * c.unit + 0.5f);
    *y = (display_h - c.h) / 2;
    *w = c.w;
    *h = c.h;
    return pp.pixels;
}

const uint32_t *pp_panel(int display_w, int display_h, int *x, int *y, int *w, int *h) {
    pp_frame();
    return pp_image(display_w, display_h, x, y, w, h);
}

#ifdef VK_VERSION_1_0
int pp_vk_timer_init(pp_vk_timer *t, VkDevice device, PFN_vkGetDeviceProcAddr get, double period_ns) {
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)get(device, "vkCreateQueryPool");
    VkQueryPoolCreateInfo info;
    memset(t, 0, sizeof *t);
    t->reset = (PFN_vkCmdResetQueryPool)get(device, "vkCmdResetQueryPool");
    t->write = (PFN_vkCmdWriteTimestamp)get(device, "vkCmdWriteTimestamp");
    t->results = (PFN_vkGetQueryPoolResults)get(device, "vkGetQueryPoolResults");
    t->destroy = (PFN_vkDestroyQueryPool)get(device, "vkDestroyQueryPool");
    if (!create || !t->reset || !t->write || !t->results || !t->destroy || period_ns <= 0) return 0;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = 2 * PP_VK_SLOTS;
    if (create(device, &info, 0, &t->pool) != VK_SUCCESS) {
        t->pool = VK_NULL_HANDLE;
        return 0;
    }
    t->device = device;
    t->period_ns = period_ns;
    return 1;
}
void pp_vk_timer_destroy(pp_vk_timer *t) {
    if (t->pool != VK_NULL_HANDLE) t->destroy(t->device, t->pool, 0);
    memset(t, 0, sizeof *t);
}
double pp_vk_timer_take(pp_vk_timer *t, unsigned slot) {
    uint64_t v[2];
    if (t->pool == VK_NULL_HANDLE || slot >= PP_VK_SLOTS || !(t->written & (1u << slot))) return -1.0;
    if (t->results(t->device, t->pool, slot * 2, 2, sizeof v, v, sizeof v[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return -1.0;
    t->written &= ~(1u << slot);
    return v[1] >= v[0] ? (double)(v[1] - v[0]) * t->period_ns / 1e6 : -1.0;
}
void pp_vk_timer_read(pp_vk_timer *t, unsigned slot) {
    const double ms = pp_vk_timer_take(t, slot);
    if (ms >= 0) pp_gpu_ms(ms);
}
void pp_vk_timer_begin(pp_vk_timer *t, VkCommandBuffer cb, unsigned slot) {
    if (t->pool == VK_NULL_HANDLE || slot >= PP_VK_SLOTS) return;
    t->written &= ~(1u << slot);
    t->reset(cb, t->pool, slot * 2, 2);
    t->write(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, t->pool, slot * 2);
}
void pp_vk_timer_end(pp_vk_timer *t, VkCommandBuffer cb, unsigned slot) {
    if (t->pool == VK_NULL_HANDLE || slot >= PP_VK_SLOTS) return;
    t->write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, t->pool, slot * 2 + 1);
    t->written |= 1u << slot;
}

int pp_vk_init(pp_vk *p, VkInstance instance, VkPhysicalDevice physical, VkDevice device, PFN_vkGetInstanceProcAddr get,
               int time_gpu) {
    PFN_vkGetDeviceProcAddr device_get = (PFN_vkGetDeviceProcAddr)get(instance, "vkGetDeviceProcAddr");
    PFN_vkGetPhysicalDeviceMemoryProperties memory =
        (PFN_vkGetPhysicalDeviceMemoryProperties)get(instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceProperties properties =
        (PFN_vkGetPhysicalDeviceProperties)get(instance, "vkGetPhysicalDeviceProperties");
    memset(p, 0, sizeof *p);
    if (!device_get || !memory || !properties) return 0;
    p->create_buffer = (PFN_vkCreateBuffer)device_get(device, "vkCreateBuffer");
    p->destroy_buffer = (PFN_vkDestroyBuffer)device_get(device, "vkDestroyBuffer");
    p->requirements = (PFN_vkGetBufferMemoryRequirements)device_get(device, "vkGetBufferMemoryRequirements");
    p->allocate = (PFN_vkAllocateMemory)device_get(device, "vkAllocateMemory");
    p->free_memory = (PFN_vkFreeMemory)device_get(device, "vkFreeMemory");
    p->bind = (PFN_vkBindBufferMemory)device_get(device, "vkBindBufferMemory");
    p->map = (PFN_vkMapMemory)device_get(device, "vkMapMemory");
    p->barrier = (PFN_vkCmdPipelineBarrier)device_get(device, "vkCmdPipelineBarrier");
    p->copy = (PFN_vkCmdCopyBufferToImage)device_get(device, "vkCmdCopyBufferToImage");
    if (!p->create_buffer || !p->destroy_buffer || !p->requirements || !p->allocate || !p->free_memory || !p->bind ||
        !p->map || !p->barrier || !p->copy)
        return 0;
    memory(physical, &p->memory);
    p->device = device;
    if (time_gpu) {
        VkPhysicalDeviceProperties info;
        properties(physical, &info);
        pp_vk_timer_init(&p->timer, device, device_get, info.limits.timestampPeriod);
    }
    return 1;
}

void pp_vk_begin(pp_vk *p, VkCommandBuffer cb, unsigned slot) {
    pp_vk_timer_read(&p->timer, slot);
    pp_vk_timer_begin(&p->timer, cb, slot);
}
void pp_vk_end(pp_vk *p, VkCommandBuffer cb, unsigned slot) { pp_vk_timer_end(&p->timer, cb, slot); }

static int pp_vk_buffer(pp_vk *p, unsigned slot, VkDeviceSize size) {
    VkBufferCreateInfo info;
    VkMemoryRequirements req;
    VkMemoryAllocateInfo alloc;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t i;
    if (size <= p->size[slot]) return 1;
    if (p->buffer[slot] != VK_NULL_HANDLE) p->destroy_buffer(p->device, p->buffer[slot], 0);
    if (p->buffer_memory[slot] != VK_NULL_HANDLE) p->free_memory(p->device, p->buffer_memory[slot], 0);
    p->buffer[slot] = VK_NULL_HANDLE;
    p->buffer_memory[slot] = VK_NULL_HANDLE;
    p->size[slot] = 0;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = size;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (p->create_buffer(p->device, &info, 0, &p->buffer[slot]) != VK_SUCCESS) return 0;
    p->requirements(p->device, p->buffer[slot], &req);
    memset(&alloc, 0, sizeof alloc);
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    for (i = 0; i < p->memory.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (p->memory.memoryTypes[i].propertyFlags & want) == want) break;
    if (i == p->memory.memoryTypeCount) return 0;
    alloc.memoryTypeIndex = i;
    if (p->allocate(p->device, &alloc, 0, &p->buffer_memory[slot]) != VK_SUCCESS) return 0;
    if (p->bind(p->device, p->buffer[slot], p->buffer_memory[slot], 0) != VK_SUCCESS) return 0;
    if (p->map(p->device, p->buffer_memory[slot], 0, VK_WHOLE_SIZE, 0, &p->mapped[slot]) != VK_SUCCESS) return 0;
    p->size[slot] = size;
    return 1;
}

void pp_vk_panel(pp_vk *p, VkCommandBuffer cb, unsigned slot, VkImage image, uint32_t width, uint32_t height,
                 VkFormat format) {
    pp_frame();
    pp_vk_image(p, cb, slot, image, width, height, format);
}

void pp_vk_image(pp_vk *p, VkCommandBuffer cb, unsigned slot, VkImage image, uint32_t width, uint32_t height,
                 VkFormat format) {
    int x, y, w, h, i;
    const uint32_t *pixels;
    uint32_t *out;
    VkMemoryBarrier barrier;
    VkBufferImageCopy copy;
    pp_set_rgba(format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB);
    pixels = pp_image((int)width, (int)height, &x, &y, &w, &h);
    if (!pixels || !p->device || slot >= PP_VK_SLOTS || !pp_vk_buffer(p, slot, (VkDeviceSize)w * h * 4)) return;
    out = (uint32_t *)p->mapped[slot];
    if (format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
        const int bgr = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32; /* red in the low bits */
        for (i = 0; i < w * h; ++i) {
            const uint32_t c = pixels[i], r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
            out[i] = 0xc0000000u | ((bgr ? b : r) * 1023 / 255) << 20 | (g * 1023 / 255) << 10 | ((bgr ? r : b) * 1023 / 255);
        }
    } else {
        memcpy(out, pixels, (size_t)w * h * 4);
    }
    /* after the writes that made the picture */
    memset(&barrier, 0, sizeof barrier);
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    p->barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, 0, 0, 0);
    memset(&copy, 0, sizeof copy);
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageOffset.x = x;
    copy.imageOffset.y = y;
    copy.imageExtent.width = (uint32_t)w;
    copy.imageExtent.height = (uint32_t)h;
    copy.imageExtent.depth = 1;
    p->copy(cb, p->buffer[slot], image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
}

/* ---- the present hook ---- */

#define PP_HOOK_QUEUES 16
static struct pp_hook_state {
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    int sample;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    struct { VkQueue queue; uint32_t family; } queues[PP_HOOK_QUEUES];
    unsigned queue_count;
    /* the swapchain drawn on */
    VkSwapchainKHR swapchain;
    VkExtent2D extent;
    VkFormat format;
    VkImage images[PP_VK_SLOTS];
    uint32_t image_count;
    /* our objects, made at the first present with the panel shown */
    int ready;
    uint32_t family;
    VkCommandPool pool;
    VkCommandBuffer cb[PP_VK_SLOTS];
    VkFence fence[PP_VK_SLOTS];
    VkSemaphore semaphore[PP_VK_SLOTS];
    pp_vk draw;
} pp_hook;

#define PP_DEVICE(name) PFN_##name name = (PFN_##name)pp_hook.gdpa(pp_hook.device, #name)
#define PP_INSTANCE(name) PFN_##name name = (PFN_##name)pp_hook.gipa(pp_hook.instance, #name)

void pp_hook_install(PFN_vkGetInstanceProcAddr real, int sample) {
    pp_hook.gipa = real;
    pp_hook.sample = sample;
}

static void pp_hook_remember(VkQueue queue, uint32_t family) {
    unsigned i;
    for (i = 0; i < pp_hook.queue_count; ++i)
        if (pp_hook.queues[i].queue == queue) return;
    if (pp_hook.queue_count < PP_HOOK_QUEUES) {
        pp_hook.queues[pp_hook.queue_count].queue = queue;
        pp_hook.queues[pp_hook.queue_count++].family = family;
    }
}

static void pp_hook_release(void) {
    unsigned i;
    if (!pp_hook.ready) return;
    {
        PP_DEVICE(vkWaitForFences);
        PP_DEVICE(vkDestroyFence);
        PP_DEVICE(vkDestroySemaphore);
        PP_DEVICE(vkDestroyCommandPool);
        for (i = 0; i < PP_VK_SLOTS; ++i) {
            if (pp_hook.fence[i] != VK_NULL_HANDLE) {
                vkWaitForFences(pp_hook.device, 1, &pp_hook.fence[i], VK_TRUE, 1000000000ull);
                vkDestroyFence(pp_hook.device, pp_hook.fence[i], 0);
            }
            if (pp_hook.semaphore[i] != VK_NULL_HANDLE) vkDestroySemaphore(pp_hook.device, pp_hook.semaphore[i], 0);
            pp_hook.fence[i] = VK_NULL_HANDLE;
            pp_hook.semaphore[i] = VK_NULL_HANDLE;
        }
        vkDestroyCommandPool(pp_hook.device, pp_hook.pool, 0);
        for (i = 0; i < PP_VK_SLOTS; ++i) {
            if (pp_hook.draw.buffer[i] != VK_NULL_HANDLE) pp_hook.draw.destroy_buffer(pp_hook.device, pp_hook.draw.buffer[i], 0);
            if (pp_hook.draw.buffer_memory[i] != VK_NULL_HANDLE) pp_hook.draw.free_memory(pp_hook.device, pp_hook.draw.buffer_memory[i], 0);
        }
        memset(&pp_hook.draw, 0, sizeof pp_hook.draw);
    }
    pp_hook.ready = 0;
}

static int pp_hook_prepare(uint32_t family) {
    VkCommandPoolCreateInfo pool;
    VkCommandBufferAllocateInfo buffers;
    VkFenceCreateInfo fence;
    VkSemaphoreCreateInfo semaphore;
    unsigned i;
    if (pp_hook.ready) return pp_hook.family == family;
    {
        PP_DEVICE(vkCreateCommandPool);
        PP_DEVICE(vkAllocateCommandBuffers);
        PP_DEVICE(vkCreateFence);
        PP_DEVICE(vkCreateSemaphore);
        if (!pp_vk_init(&pp_hook.draw, pp_hook.instance, pp_hook.physical, pp_hook.device, pp_hook.gipa, 0)) return 0;
        memset(&pool, 0, sizeof pool);
        pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool.queueFamilyIndex = family;
        if (vkCreateCommandPool(pp_hook.device, &pool, 0, &pp_hook.pool) != VK_SUCCESS) return 0;
        pp_hook.ready = 1;
        pp_hook.family = family;
        memset(&buffers, 0, sizeof buffers);
        buffers.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        buffers.commandPool = pp_hook.pool;
        buffers.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        buffers.commandBufferCount = PP_VK_SLOTS;
        memset(&fence, 0, sizeof fence);
        fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        memset(&semaphore, 0, sizeof semaphore);
        semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkAllocateCommandBuffers(pp_hook.device, &buffers, pp_hook.cb) != VK_SUCCESS) {
            pp_hook_release();
            return 0;
        }
        for (i = 0; i < PP_VK_SLOTS; ++i)
            if (vkCreateFence(pp_hook.device, &fence, 0, &pp_hook.fence[i]) != VK_SUCCESS ||
                vkCreateSemaphore(pp_hook.device, &semaphore, 0, &pp_hook.semaphore[i]) != VK_SUCCESS) {
                pp_hook_release();
                return 0;
            }
    }
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL pp_hook_present(VkQueue queue, const VkPresentInfoKHR *info) {
    PP_DEVICE(vkQueuePresentKHR);
    uint32_t k, image = 0, family = 0;
    unsigned i;
    int found = 0, known = 0;
    if (pp_hook.sample) pp_frame();
    if (!pp_visible() || pp_hook.swapchain == VK_NULL_HANDLE || info->waitSemaphoreCount > 8)
        return vkQueuePresentKHR(queue, info);
    for (k = 0; k < info->swapchainCount; ++k)
        if (info->pSwapchains[k] == pp_hook.swapchain) {
            image = info->pImageIndices[k];
            found = 1;
        }
    for (i = 0; i < pp_hook.queue_count; ++i)
        if (pp_hook.queues[i].queue == queue) {
            family = pp_hook.queues[i].family;
            known = 1;
        }
    if (!found || !known || image >= pp_hook.image_count || !pp_hook_prepare(family)) return vkQueuePresentKHR(queue, info);
    {
        PP_DEVICE(vkWaitForFences);
        PP_DEVICE(vkResetFences);
        PP_DEVICE(vkResetCommandBuffer);
        PP_DEVICE(vkBeginCommandBuffer);
        PP_DEVICE(vkEndCommandBuffer);
        PP_DEVICE(vkCmdPipelineBarrier);
        PP_DEVICE(vkQueueSubmit);
        const VkCommandBuffer cb = pp_hook.cb[image];
        VkCommandBufferBeginInfo begin;
        VkImageMemoryBarrier barrier;
        VkSubmitInfo submit;
        VkPresentInfoKHR present;
        VkPipelineStageFlags stages[8];
        if (vkWaitForFences(pp_hook.device, 1, &pp_hook.fence[image], VK_TRUE, 1000000000ull) != VK_SUCCESS)
            return vkQueuePresentKHR(queue, info);
        memset(&begin, 0, sizeof begin);
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandBuffer(cb, 0);
        if (vkBeginCommandBuffer(cb, &begin) != VK_SUCCESS) return vkQueuePresentKHR(queue, info);
        memset(&barrier, 0, sizeof barrier);
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = pp_hook.images[image];
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &barrier);
        pp_vk_image(&pp_hook.draw, cb, image, pp_hook.images[image], pp_hook.extent.width, pp_hook.extent.height,
                    pp_hook.format);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, 0, 0, 0, 1, &barrier);
        if (vkEndCommandBuffer(cb) != VK_SUCCESS) return vkQueuePresentKHR(queue, info);
        for (k = 0; k < 8; ++k) stages[k] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        memset(&submit, 0, sizeof submit);
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = info->waitSemaphoreCount;
        submit.pWaitSemaphores = info->pWaitSemaphores;
        submit.pWaitDstStageMask = stages;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cb;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &pp_hook.semaphore[image];
        vkResetFences(pp_hook.device, 1, &pp_hook.fence[image]);
        if (vkQueueSubmit(queue, 1, &submit, pp_hook.fence[image]) != VK_SUCCESS) return vkQueuePresentKHR(queue, info);
        present = *info;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &pp_hook.semaphore[image];
        return vkQueuePresentKHR(queue, &present);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL pp_hook_create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                                               const VkAllocationCallbacks *allocator,
                                                               VkSwapchainKHR *swapchain) {
    PP_DEVICE(vkCreateSwapchainKHR);
    PP_DEVICE(vkGetSwapchainImagesKHR);
    PP_INSTANCE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    VkSwapchainCreateInfoKHR changed = *info;
    VkSurfaceCapabilitiesKHR caps;
    VkResult result;
    int usable = 0;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR &&
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pp_hook.physical, info->surface, &caps) == VK_SUCCESS &&
        (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        changed.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        usable = 1;
    }
    pp_hook_release();
    result = vkCreateSwapchainKHR(device, &changed, allocator, swapchain);
    pp_hook.swapchain = VK_NULL_HANDLE;
    if (result == VK_SUCCESS && usable) {
        uint32_t count = PP_VK_SLOTS;
        if (vkGetSwapchainImagesKHR(device, *swapchain, &count, pp_hook.images) == VK_SUCCESS) {
            pp_hook.image_count = count;
            pp_hook.swapchain = *swapchain;
            pp_hook.extent = info->imageExtent;
            pp_hook.format = info->imageFormat;
        }
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL pp_hook_destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain,
                                                            const VkAllocationCallbacks *allocator) {
    PP_DEVICE(vkDestroySwapchainKHR);
    if (swapchain == pp_hook.swapchain) {
        pp_hook_release();
        pp_hook.swapchain = VK_NULL_HANDLE;
    }
    vkDestroySwapchainKHR(device, swapchain, allocator);
}

static VKAPI_ATTR void VKAPI_CALL pp_hook_get_queue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
    PP_DEVICE(vkGetDeviceQueue);
    vkGetDeviceQueue(device, family, index, queue);
    if (*queue) pp_hook_remember(*queue, family);
}
static VKAPI_ATTR void VKAPI_CALL pp_hook_get_queue2(VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *queue) {
    PP_DEVICE(vkGetDeviceQueue2);
    vkGetDeviceQueue2(device, info, queue);
    if (*queue) pp_hook_remember(*queue, info->queueFamilyIndex);
}

static VKAPI_ATTR void VKAPI_CALL pp_hook_destroy_device(VkDevice device, const VkAllocationCallbacks *allocator) {
    PP_DEVICE(vkDestroyDevice);
    if (device == pp_hook.device) {
        pp_hook_release();
        pp_hook.swapchain = VK_NULL_HANDLE;
        pp_hook.queue_count = 0;
        pp_hook.device = VK_NULL_HANDLE;
    }
    vkDestroyDevice(device, allocator);
}

static PFN_vkVoidFunction pp_hook_wrapper(const char *name) {
    if (!strcmp(name, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)pp_hook_present;
    if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)pp_hook_create_swapchain;
    if (!strcmp(name, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)pp_hook_destroy_swapchain;
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)pp_hook_get_queue;
    if (!strcmp(name, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)pp_hook_get_queue2;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)pp_hook_destroy_device;
    return 0;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL pp_hook_device_lookup(VkDevice device, const char *name) {
    PFN_vkVoidFunction fn = pp_hook.gdpa(device, name);
    PFN_vkVoidFunction mine = fn && device == pp_hook.device ? pp_hook_wrapper(name) : 0;
    return mine ? mine : fn;
}

static VKAPI_ATTR VkResult VKAPI_CALL pp_hook_create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                                            const VkAllocationCallbacks *allocator, VkDevice *device) {
    PP_INSTANCE(vkCreateDevice);
    const VkResult result = vkCreateDevice(physical, info, allocator, device);
    if (result == VK_SUCCESS) {
        pp_hook_release();
        pp_hook.physical = physical;
        pp_hook.device = *device;
        pp_hook.swapchain = VK_NULL_HANDLE;
        pp_hook.queue_count = 0;
        pp_hook.gdpa = (PFN_vkGetDeviceProcAddr)pp_hook.gipa(pp_hook.instance, "vkGetDeviceProcAddr");
    }
    return result;
}

PFN_vkVoidFunction pp_hook_lookup(VkInstance instance, const char *name) {
    PFN_vkVoidFunction fn, mine;
    if (!pp_hook.gipa) return 0;
    fn = pp_hook.gipa(instance, name);
    if (!fn) return fn;
    if (instance) pp_hook.instance = instance;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)pp_hook_lookup;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)pp_hook_create_device;
    if (!strcmp(name, "vkGetDeviceProcAddr")) {
        pp_hook.gdpa = (PFN_vkGetDeviceProcAddr)fn;
        return (PFN_vkVoidFunction)pp_hook_device_lookup;
    }
    mine = pp_hook_wrapper(name);
    return mine ? mine : fn;
}
#endif

#ifdef __cplusplus
}
#endif
#endif /* PERF_PANEL_IMPLEMENTATION */
