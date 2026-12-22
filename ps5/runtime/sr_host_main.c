// Linux x86-64 test driver: runs the exe's image against the system SDL2 (dummy video/audio) so the port's runtime can be
// exercised and traced without the console. SR_DUMP=<n> writes every n-th presented frame as /tmp/sr_frames/f<N>.ppm.
#define _GNU_SOURCE
#include "sr_imports.h"
#include "sr_rt.h"
#include <SDL.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <signal.h>
#include <ucontext.h>
#include <execinfo.h>

static int g_every, g_frames;
void sr_frame_hook(SDL_Renderer *r) {
    g_frames++;
    if (!g_every || g_frames % g_every) return;
    int w, h; SDL_GetRendererOutputSize(r, &w, &h);
    unsigned char *px = malloc((size_t)w * h * 4);
    if (SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, px, w * 4) != 0) { free(px); return; }
    mkdir("/tmp/sr_frames", 0755);
    char name[128]; snprintf(name, sizeof name, "/tmp/sr_frames/f%06d.ppm", g_frames);
    FILE *f = fopen(name, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; i++) { unsigned char *p = px + i * 4; fputc(p[2], f); fputc(p[1], f); fputc(p[0], f); }
        fclose(f);
    }
    free(px);
    fprintf(stderr, "[host] frame %d written (%dx%d)\n", g_frames, w, h);
}

// SR_PROFILE=1: sample the instruction pointer (SIGPROF, 1 kHz of CPU time) and print the busiest exe rvas at exit
#include <sys/time.h>
extern char sr_code[];
static unsigned g_hist[0x380000 >> 4];
static unsigned g_other, g_total;
static void prof(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si; ucontext_t *uc = ctx;
    uint64_t rip = uc->uc_mcontext.gregs[REG_RIP], b = (uint64_t)sr_code;
    g_total++;
    if (rip >= b && rip < b + SR_CODE_END - 0x1000) g_hist[(rip - b) >> 4]++; else g_other++;
}
static void prof_report(void) {
    fprintf(stderr, "[prof] %u samples, %u outside the exe's code (runtime, libc, SDL)\n", g_total, g_other);
    for (int k = 0; k < 60; k++) {
        unsigned best = 0, bi = 0;
        for (unsigned i = 0; i < sizeof g_hist / sizeof *g_hist; i++) if (g_hist[i] > best) { best = g_hist[i]; bi = i; }
        if (!best) break;
        fprintf(stderr, "[prof] %6u  rva %#x\n", best, (bi << 4) + 0x1000);
        g_hist[bi] = 0;
    }
}
int main(int argc, char **argv) {
    if (getenv("SR_PROFILE")) {
        struct sigaction pa; memset(&pa, 0, sizeof pa); pa.sa_sigaction = prof; pa.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGPROF, &pa, NULL);
        struct itimerval it = {{0, 1000}, {0, 1000}}; setitimer(ITIMER_PROF, &it, NULL);
        atexit(prof_report);
        signal(SIGTERM, (void (*)(int))exit);
    }
    setenv("SDL_VIDEODRIVER", "dummy", 0);
    setenv("SDL_AUDIODRIVER", "dummy", 0);
    sr_game_dir = argc > 1 ? argv[1] : (getenv("SR_GAME_DIR") ? getenv("SR_GAME_DIR") : ".");
    if (chdir(sr_game_dir) != 0) { perror("chdir"); return 2; }
    sr_game_dir = sr_data_dir = getcwd(NULL, 0);
    if (getenv("SR_DUMP")) g_every = atoi(getenv("SR_DUMP"));
    setvbuf(stderr, NULL, _IOLBF, 0);
    return sr_run(argv[0]);
}
