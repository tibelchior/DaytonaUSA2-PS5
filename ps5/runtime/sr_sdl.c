// SDL2 for the exe: wrappers for everything it imports (generated, sr_sdl_gen.c) plus the ones that need more than a call-through:
// callbacks the exe hands over in the Microsoft convention, the window system the exe must not use for Direct3D, and haptics.
#include <unistd.h>
#include "sr_rt.h"
#include <SDL.h>
#include <SDL_syswm.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

extern const sr_shim_t sr_shims_sdl_gen[];

// ---- callbacks -----------------------------------------------------------------------------------------------------
typedef struct { MS Uint32 (*cb)(Uint32, void *); void *param; } timer_ctx;
static Uint32 timer_tramp(Uint32 interval, void *p) { timer_ctx *c = p; return c->cb(interval, c->param); }
static MS SDL_TimerID w_AddTimer(Uint32 interval, MS Uint32 (*cb)(Uint32, void *), void *param) {
    timer_ctx *c = malloc(sizeof *c); c->cb = cb; c->param = param;
    return SDL_AddTimer(interval, timer_tramp, c);
}

// ---- audio: the console's SDL opens one audio device only, the exe opens several (front-end sounds, the game's mixer): one real device,
// the exe's devices are clients whose output (a callback, or a queue they are fed through SDL_QueueAudio) is summed into it. -------------
#define VMAX 6
#define VBASE 0x7100
typedef struct {
    int used, paused;
    MS void (*cb)(void *, Uint8 *, int); void *user;       // callback client
    Uint8 *q; size_t qn, qcap;                              // queue client
} vdev_t;
static vdev_t vd[VMAX];
static SDL_AudioDeviceID real_dev;
static SDL_AudioSpec real_spec;
static pthread_mutex_t amx = PTHREAD_MUTEX_INITIALIZER;     // held while a client runs; SDL_LockAudioDevice takes it too
static pthread_once_t amx_once = PTHREAD_ONCE_INIT;
static pthread_mutexattr_t amx_attr;
static void amx_init(void) { pthread_mutexattr_init(&amx_attr); pthread_mutexattr_settype(&amx_attr, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&amx, &amx_attr); }

static void mix_cb(void *ud, Uint8 *out, int len) {
    (void)ud;
    static Uint8 *tmp; static int tmpn;
    if (tmpn < len) { free(tmp); tmp = malloc(len); tmpn = len; }
    memset(out, real_spec.silence, len);
    pthread_mutex_lock(&amx);
    for (int i = 0; i < VMAX; i++) {
        vdev_t *v = &vd[i];
        if (!v->used || v->paused) continue;
        memset(tmp, real_spec.silence, len);
        if (v->cb) v->cb(v->user, tmp, len);
        else { size_t n = v->qn < (size_t)len ? v->qn : (size_t)len; memcpy(tmp, v->q, n); memmove(v->q, v->q + n, v->qn - n); v->qn -= n; }
        if (real_spec.format == AUDIO_F32SYS) { float *o = (float *)out, *t = (float *)tmp; for (int k = 0; k < len / 4; k++) o[k] += t[k]; }
        else { int16_t *o = (int16_t *)out, *t = (int16_t *)tmp; for (int k = 0; k < len / 2; k++) { int x = o[k] + t[k]; o[k] = x > 32767 ? 32767 : x < -32768 ? -32768 : x; } }
    }
    pthread_mutex_unlock(&amx);
}
static MS SDL_AudioDeviceID w_OpenAudioDevice(const char *dev, int cap, const SDL_AudioSpec *want, SDL_AudioSpec *got, int allowed) {
    pthread_once(&amx_once, amx_init);
    if (cap) return 0;
    pthread_mutex_lock(&amx);
    if (!real_dev) {
        SDL_AudioSpec w = *want, g;
        w.callback = mix_cb; w.userdata = NULL;
        real_dev = SDL_OpenAudioDevice(dev, 0, &w, &g, 0);
        if (!real_dev) { pthread_mutex_unlock(&amx); sr_log("[sr] the real audio device would not open: %s", SDL_GetError()); return 0; }
        real_spec = g;
        SDL_PauseAudioDevice(real_dev, 0);
        sr_log("[sr] audio: one real device, %d Hz, %d channels, format %#x, %d frames", g.freq, g.channels, g.format, g.samples);
    }
    int i = 0;
    while (i < VMAX && vd[i].used) i++;
    if (i == VMAX) { pthread_mutex_unlock(&amx); return 0; }
    memset(&vd[i], 0, sizeof vd[i]);
    vd[i].used = 1; vd[i].paused = 1;
    if (want->callback) { vd[i].cb = (MS void (*)(void *, Uint8 *, int))want->callback; vd[i].user = want->userdata; }
    pthread_mutex_unlock(&amx);
    if (got) { *got = real_spec; got->callback = want->callback; got->userdata = want->userdata; }
    (void)allowed;
    return VBASE + i;
}
static vdev_t *vdev(SDL_AudioDeviceID id) { return (id >= VBASE && id < VBASE + VMAX && vd[id - VBASE].used) ? &vd[id - VBASE] : NULL; }
static MS void w_PauseAudioDevice(SDL_AudioDeviceID id, int pause) { vdev_t *v = vdev(id); if (v) { pthread_mutex_lock(&amx); v->paused = pause; pthread_mutex_unlock(&amx); } }
static MS void w_CloseAudioDevice(SDL_AudioDeviceID id) { vdev_t *v = vdev(id); if (v) { pthread_mutex_lock(&amx); free(v->q); memset(v, 0, sizeof *v); pthread_mutex_unlock(&amx); } }
static MS SDL_AudioStatus w_GetAudioDeviceStatus(SDL_AudioDeviceID id) { vdev_t *v = vdev(id); return !v ? SDL_AUDIO_STOPPED : v->paused ? SDL_AUDIO_PAUSED : SDL_AUDIO_PLAYING; }
static MS void w_LockAudioDevice(SDL_AudioDeviceID id) { (void)id; pthread_once(&amx_once, amx_init); pthread_mutex_lock(&amx); }
static MS void w_UnlockAudioDevice(SDL_AudioDeviceID id) { (void)id; pthread_mutex_unlock(&amx); }
static MS int w_QueueAudio(SDL_AudioDeviceID id, const void *data, Uint32 len) {
    vdev_t *v = vdev(id); if (!v) return -1;
    pthread_mutex_lock(&amx);
    if (v->qn + len > v->qcap) { v->qcap = (v->qn + len) * 2; v->q = realloc(v->q, v->qcap); }
    memcpy(v->q + v->qn, data, len); v->qn += len;
    pthread_mutex_unlock(&amx);
    return 0;
}
static MS Uint32 w_GetQueuedAudioSize(SDL_AudioDeviceID id) { vdev_t *v = vdev(id); return v ? (Uint32)v->qn : 0; }

typedef struct { MS int (*fn)(void *); void *data; } thread_ctx;
static int thread_tramp(void *p) { thread_ctx c = *(thread_ctx *)p; free(p); return c.fn(c.data); }
static MS SDL_Thread *w_CreateThread(MS int (*fn)(void *), const char *name, void *data) {
    thread_ctx *c = malloc(sizeof *c); c->fn = fn; c->data = data;
    return SDL_CreateThread(thread_tramp, name, c);
}

// ---- window system ---------------------------------------------------------------------------------------------------
static MS char *w_GetBasePath(void) {
    char *p = SDL_malloc(strlen(sr_game_dir) + 2);
    sprintf(p, "%s/", sr_game_dir);
    return p;
}
static MS SDL_bool w_GetWindowWMInfo(SDL_Window *w, SDL_SysWMinfo *info) { (void)w; (void)info; return SDL_FALSE; }   // no HWND: no Direct3D
// the exe asks for an accelerated renderer; the console only has SDL's software renderer
static MS SDL_Renderer *w_CreateRenderer(SDL_Window *w, int index, Uint32 flags) {
    return SDL_CreateRenderer(w, index, flags & ~(Uint32)(SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC));
}
extern void sr_frame_hook(SDL_Renderer *r);
static MS void w_RenderPresent(SDL_Renderer *r) {
    static int n; static struct timespec t0; struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
    if (n == 0) t0 = t1;
    if (n < 3 || n % 120 == 0) sr_log("[sr] frame %d presented at %ld ms", n, (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000));
    n++; sr_frame_hook(r); SDL_RenderPresent(r);
}

static MS SDL_RWops *w_RWFromFile(const char *file, const char *mode) {
    char *p = sr_resolve(file, strpbrk(mode, "wa+") != NULL);
    SDL_RWops *r = SDL_RWFromFile(p, mode); free(p); return r;
}

// ---- picture size ----------------------------------------------------------------------------------------------------
// The exe draws its 3D at the size of its window, which it would take as 90 % of a desktop. With the GPU renderer the window is
// the picture instead: 3840x2160 unless data/output (or SR_OUTPUT on the test host) names 720, 1080 or 1440.
int sr_output_height(void) {
    static int h = -1;
    if (h >= 0) return h;
    h = 2160;
    const char *e = getenv("SR_OUTPUT");
    FILE *f = e ? NULL : fopen("/app0/data/output", "r");
    int v = e ? atoi(e) : 0;
    if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
    if (v == 720 || v == 1080 || v == 1440 || v == 2160) h = v;
    if (getenv("SR_NO_GPU") || access("/app0/data/nogpu", F_OK) == 0) h = 0;    // the CPU renderer keeps the exe's own size
    sr_log("[sr] picture height %d", h);
    return h;
}
static void picture(int *w, int *h) { if (sr_output_height()) { *h = sr_output_height(); *w = *h * 16 / 9; } }
static MS SDL_Window *w_CreateWindow(const char *title, int x, int y, int w, int h, Uint32 flags) {
    picture(&w, &h);
    return SDL_CreateWindow(title, x, y, w, h, flags & ~(Uint32)(SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP));
}
static MS void w_SetWindowSize(SDL_Window *win, int w, int h) { picture(&w, &h); SDL_SetWindowSize(win, w, h); }
static MS int w_SetWindowFullscreen(SDL_Window *win, Uint32 flags) { return sr_output_height() ? 0 : SDL_SetWindowFullscreen(win, flags); }
static MS int w_GetDisplayUsableBounds(int display, SDL_Rect *r) {
    int rc = SDL_GetDisplayUsableBounds(display, r);
    if (sr_output_height() && r) { r->x = r->y = 0; picture(&r->w, &r->h); rc = 0; }
    return rc;
}

// the virtual pad stands for a DualSense: the menus then show PlayStation button pictures
static MS SDL_GameControllerType w_GameControllerGetType(SDL_GameController *c) { (void)c; return SDL_CONTROLLER_TYPE_PS5; }

// ---- haptics: the console has none ---------------------------------------------------------------------------------------------
static MS int hap_fail(void) { return -1; }
static MS void *hap_null(void) { return NULL; }
static MS int hap_zero(void) { return 0; }
static MS void hap_void(void) {}

const sr_shim_t sr_shims_sdl[] = {
    {"SDL_AddTimer", w_AddTimer}, {"SDL_OpenAudioDevice", w_OpenAudioDevice}, {"SDL_PauseAudioDevice", w_PauseAudioDevice},
    {"SDL_CloseAudioDevice", w_CloseAudioDevice}, {"SDL_GetAudioDeviceStatus", w_GetAudioDeviceStatus}, {"SDL_LockAudioDevice", w_LockAudioDevice},
    {"SDL_UnlockAudioDevice", w_UnlockAudioDevice}, {"SDL_QueueAudio", w_QueueAudio}, {"SDL_GetQueuedAudioSize", w_GetQueuedAudioSize}, {"SDL_CreateThread", w_CreateThread},
    {"SDL_GetBasePath", w_GetBasePath}, {"SDL_GetWindowWMInfo", w_GetWindowWMInfo}, {"SDL_CreateRenderer", w_CreateRenderer},
    {"SDL_RenderPresent", w_RenderPresent}, {"SDL_RWFromFile", w_RWFromFile},
    {"SDL_CreateWindow", w_CreateWindow}, {"SDL_SetWindowSize", w_SetWindowSize}, {"SDL_SetWindowFullscreen", w_SetWindowFullscreen},
    {"SDL_GetDisplayUsableBounds", w_GetDisplayUsableBounds},
    {"SDL_GameControllerGetType", w_GameControllerGetType},
    {"SDL_HapticClose", hap_void}, {"SDL_HapticDestroyEffect", hap_void}, {"SDL_HapticNewEffect", hap_fail},
    {"SDL_HapticNumEffects", hap_zero}, {"SDL_HapticOpenFromJoystick", hap_null}, {"SDL_HapticQuery", hap_zero},
    {"SDL_HapticRunEffect", hap_fail}, {"SDL_HapticSetAutocenter", hap_fail}, {"SDL_HapticSetGain", hap_fail},
    {"SDL_HapticStopEffect", hap_fail}, {"SDL_HapticUpdateEffect", hap_fail}, {"SDL_JoystickIsHaptic", hap_zero},
    {NULL, NULL}};

