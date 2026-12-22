// Loader side of the runtime: binds the exe's import table, owns the two values the exe read from the Windows TEB,
// provides fibers and setjmp/longjmp in the Microsoft convention, and runs the exe's entry point on a big stack.
#define _GNU_SOURCE
#include "sr_rt.h"
#include <signal.h>
#include <sys/mman.h>
#include <errno.h>
#include <ucontext.h>
#include "sr_imports.h"   // generated: sr_imports[], SR_ENTRY_OFFSET
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int sr_trace;
const char *sr_game_dir = ".";
HIDDEN uint64_t sr_fake_teb[64] = {0, 1, 0};
HIDDEN void *sr_gs_teb = sr_fake_teb;      // the exe's startup reads TEB+8 (a thread id) from here
HIDDEN void *sr_gs_fiber = NULL;           // NtTib.FiberData: the current fiber's parameter

static FILE *g_log;
void sr_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
    static int lines;
    if (sr_trace && ++lines > 40000) { sr_trace = 0; fprintf(stderr, "[sr] trace off after 40000 lines\n"); }
}

// ---- imports the runtime has no function for: a pool of tiny stubs, each tells its index when called -----------------
#define POOL 512
__asm__(
    ".text\n.balign 16\n.globl sr_stub_pool\nsr_stub_pool:\n"
    ".rept 512\n.balign 16\ncall sr_stub_common\n.endr\n"
    ".balign 16\nsr_stub_common:\n"
    "  pop %rcx\n"                      // the return address of the stub's call: it names the stub
    "  sub $8, %rsp\n"                  // keep the Microsoft convention's 16-byte alignment (the caller's call pushed 8)
    "  sub $32, %rsp\n"
    "  jmp sr_missing\n");
extern char sr_stub_pool[];
static const char *g_missing_names[POOL];
HIDDEN MS void sr_missing(void *ret) {
    int i = (int)(((char *)ret - 5 - sr_stub_pool) / 16);
    sr_log("[sr] FATAL: the exe called the unimplemented import '%s'", (i >= 0 && i < POOL && g_missing_names[i]) ? g_missing_names[i] : "?");
    fflush(NULL);
    abort();
}

extern const sr_shim_t sr_shims_sdl_gen[];
static const sr_shim_t *const tables[] = {sr_shims_core, sr_shims_win, sr_shims_crt, sr_shims_sdl, sr_shims_sdl_gen, NULL};

static void *lookup(const char *name) {
    for (int t = 0; tables[t]; t++)
        for (const sr_shim_t *s = tables[t]; s->name; s++)
            if (!strcmp(s->name, name)) return s->fn;
    return NULL;
}

static int bind_imports(void) {
    int missing = 0, n = 0, pool = 0;
    for (int i = 0; sr_imports[i].name; i++) {
        void *fn = lookup(sr_imports[i].name);
        if (!fn) {
            if (pool >= POOL) { sr_log("[sr] too many missing imports"); return -1; }
            g_missing_names[pool] = sr_imports[i].name;
            fn = sr_stub_pool + 16 * pool++;
            sr_log("[sr] import not implemented: %s!%s", sr_imports[i].dll, sr_imports[i].name);
            missing++;
        }
        *(void **)(sr_rw3 + sr_imports[i].slot) = fn;
        n++;
    }
    sr_log("[sr] %d imports bound, %d unimplemented", n, missing);
    return 0;
}

// ---- fibers --------------------------------------------------------------------------------------------------------
typedef struct fiber {
    void *sp;                 // saved stack pointer while not running
    void *param;              // what GetFiberData() / NtTib.FiberData gives
    void *stack;
    size_t size;
    MS void (*start)(void *);
    int is_main;
} fiber_t;

static __thread fiber_t *t_current;      // the fiber the thread runs now (NULL: not converted)

__asm__(
    ".text\n.globl sr_switch\nsr_switch:\n"     // void sr_switch(void **save_sp, void *new_sp)  (System V)
    "  push %rbp\n  push %rbx\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  mov %rsp, (%rdi)\n"
    "  mov %rsi, %rsp\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n  pop %rbx\n  pop %rbp\n"
    "  ret\n"
    ".globl sr_fiber_boot\nsr_fiber_boot:\n"    // first run of a fiber: r12 = its record
    "  mov %r12, %rdi\n"
    "  call sr_fiber_main\n"
    "  ud2\n");
extern void sr_switch(void **save_sp, void *new_sp);
extern void sr_fiber_boot(void);

HIDDEN void sr_fiber_main(fiber_t *f) {
    f->start(f->param);
    sr_log("[sr] a fiber returned from its start routine");
    abort();
}

static MS void *w_CreateFiberEx(size_t commit, size_t reserve, uint32_t flags, MS void (*start)(void *), void *param) {
    (void)flags;
    fiber_t *f = calloc(1, sizeof *f);
    f->size = reserve > commit ? reserve : commit;      // the exe passes its stack size as the commit size
    if (!f->size) f->size = 1u << 20;
    if (sr_trace) sr_log("[win] CreateFiberEx commit %zu reserve %zu", commit, reserve);
    if (f->size < (256u << 10)) f->size = 256u << 10;
    f->stack = NULL;
    if (posix_memalign(&f->stack, 4096, f->size)) { free(f); return NULL; }
    f->start = start; f->param = param;
    uint64_t *top = (uint64_t *)((char *)f->stack + f->size);
    // layout popped by sr_switch: r15 r14 r13 r12 rbx rbp, then ret -> sr_fiber_boot; rsp must be 16-aligned at its first call
    top -= 2;                                    // alignment slack
    *--top = (uint64_t)sr_fiber_boot;
    *--top = 0;                                  // rbp
    *--top = 0;                                  // rbx
    *--top = (uint64_t)f;                        // r12
    *--top = 0; *--top = 0; *--top = 0;          // r13 r14 r15
    f->sp = top;
    return f;
}
static MS void *w_ConvertThreadToFiberEx(void *param, uint32_t flags) {
    (void)flags;
    fiber_t *f = calloc(1, sizeof *f);
    f->param = param; f->is_main = 1;
    t_current = f;
    sr_gs_fiber = f;                              // gs:0x20 is the current fiber handle (GetCurrentFiber)
    return f;
}
HIDDEN void *sr_current_fiber(void) { return t_current; }
__asm__(
    ".text\n.globl sr_get_fiber\nsr_get_fiber:\n"       // called from the exe's code in place of `mov %gs:0x20, %rax`: keeps every register but rax
    "  push %rcx\n  push %rdx\n  push %rsi\n  push %rdi\n  push %r8\n  push %r9\n  push %r10\n  push %r11\n  sub $8, %rsp\n"
    "  call sr_current_fiber\n"
    "  add $8, %rsp\n  pop %r11\n  pop %r10\n  pop %r9\n  pop %r8\n  pop %rdi\n  pop %rsi\n  pop %rdx\n  pop %rcx\n  ret\n");
static MS int w_IsThreadAFiber(void) { return t_current != NULL; }
static MS void w_SwitchToFiber(void *to) {
    fiber_t *f = to, *cur = t_current;
    if (!cur) { sr_log("[sr] SwitchToFiber from a thread that is no fiber"); abort(); }
    if (f == cur) return;
    t_current = f;
    sr_gs_fiber = f;
    sr_switch(&cur->sp, f->sp);
    // resumed: whoever switched to us set t_current / sr_gs_fiber
}
static MS void w_DeleteFiber(void *fb) {
    fiber_t *f = fb;
    if (!f || f == t_current) return;
    free(f->stack); free(f);
}

// ---- setjmp / longjmp for the exe's code: callee-saved registers in the Microsoft convention (buffer: 256 bytes) -------
__asm__(
    ".text\n.globl sr_setjmp\nsr_setjmp:\n"      // ms_abi: rcx = buffer
    "  mov %rbx, 0(%rcx)\n  mov %rbp, 8(%rcx)\n  mov %rdi, 16(%rcx)\n  mov %rsi, 24(%rcx)\n"
    "  mov %r12, 32(%rcx)\n  mov %r13, 40(%rcx)\n  mov %r14, 48(%rcx)\n  mov %r15, 56(%rcx)\n"
    "  lea 8(%rsp), %rax\n  mov %rax, 64(%rcx)\n"
    "  mov (%rsp), %rax\n  mov %rax, 72(%rcx)\n"
    "  movups %xmm6, 80(%rcx)\n  movups %xmm7, 96(%rcx)\n  movups %xmm8, 112(%rcx)\n  movups %xmm9, 128(%rcx)\n"
    "  movups %xmm10, 144(%rcx)\n  movups %xmm11, 160(%rcx)\n  movups %xmm12, 176(%rcx)\n  movups %xmm13, 192(%rcx)\n"
    "  movups %xmm14, 208(%rcx)\n  movups %xmm15, 224(%rcx)\n"
    "  xor %eax, %eax\n  ret\n"
    ".globl sr_longjmp\nsr_longjmp:\n"           // ms_abi: rcx = buffer, edx = value
    "  mov %edx, %eax\n  test %eax, %eax\n  jnz 1f\n  mov $1, %eax\n1:\n"
    "  mov 0(%rcx), %rbx\n  mov 8(%rcx), %rbp\n  mov 16(%rcx), %rdi\n  mov 24(%rcx), %rsi\n"
    "  mov 32(%rcx), %r12\n  mov 40(%rcx), %r13\n  mov 48(%rcx), %r14\n  mov 56(%rcx), %r15\n"
    "  movups 80(%rcx), %xmm6\n  movups 96(%rcx), %xmm7\n  movups 112(%rcx), %xmm8\n  movups 128(%rcx), %xmm9\n"
    "  movups 144(%rcx), %xmm10\n  movups 160(%rcx), %xmm11\n  movups 176(%rcx), %xmm12\n  movups 192(%rcx), %xmm13\n"
    "  movups 208(%rcx), %xmm14\n  movups 224(%rcx), %xmm15\n"
    "  mov 64(%rcx), %rsp\n  jmp *72(%rcx)\n");
extern char sr_setjmp[], sr_longjmp[];

const sr_shim_t sr_shims_core[] = {
    {"CreateFiberEx", w_CreateFiberEx}, {"ConvertThreadToFiberEx", w_ConvertThreadToFiberEx},
    {"IsThreadAFiber", w_IsThreadAFiber}, {"SwitchToFiber", w_SwitchToFiber}, {"DeleteFiber", w_DeleteFiber},
    {"_setjmp", sr_setjmp}, {"longjmp", sr_longjmp},
    {NULL, NULL}};

// ---- run ---------------------------------------------------------------------------------------------------------------
static int g_exit_code;
void sr_watch_thread(unsigned long start_rva);
static void *run_thread(void *arg) {
    (void)arg;
    typedef int (MS *entry_t)(void);
    entry_t entry = (entry_t)(sr_code + SR_ENTRY_OFFSET);
    { static char alt2[64 << 10]; stack_t s2 = {.ss_sp = alt2, .ss_size = sizeof alt2, .ss_flags = 0}; sigaltstack(&s2, NULL); }   // so a stack overflow can still be reported
    sr_fpu_init();
    sr_watch_thread(0);   // the exe's main thread
    g_exit_code = entry();
    return NULL;
}

// a crash report in the log: where the exe's code was (image rva) and which of its functions are on the stack
extern char sr_code[];
#ifdef __FreeBSD__
#define CTX_RIP(uc) ((uint64_t)(uc)->uc_mcontext.mc_rip)
#define CTX_RSP(uc) ((uint64_t)(uc)->uc_mcontext.mc_rsp)
#else
#define CTX_RIP(uc) ((uint64_t)(uc)->uc_mcontext.gregs[REG_RIP])
#define CTX_RSP(uc) ((uint64_t)(uc)->uc_mcontext.gregs[REG_RSP])
#endif
static void crash(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t rip = CTX_RIP(uc), rsp = CTX_RSP(uc), base = (uint64_t)sr_code;
    sr_log("\n[sr] CRASH signal %d addr %p rip %#lx (exe rva %#lx) rsp %#lx", sig, si->si_addr, (unsigned long)rip, (unsigned long)(rip - base + 0x1000), (unsigned long)rsp);
    uint64_t *sp = (uint64_t *)rsp;
    sr_log("[sr] sp[0..3] %#lx %#lx %#lx %#lx", (unsigned long)sp[0], (unsigned long)sp[1], (unsigned long)sp[2], (unsigned long)sp[3]);
    int shown = 0;
    for (int i = 0; i < 4096 && shown < 40; i++)
        if (sp[i] >= base && sp[i] < base + SR_CODE_END - 0x1000) { shown++; sr_log("[sr] stack[%d] = exe rva %#lx", i, (unsigned long)(sp[i] - base + 0x1000)); }
    fflush(stderr);
    signal(sig, SIG_DFL); raise(sig);
}

// ---- status lines (diagnosis of freezes): every second for two minutes, then every ten, the frames presented and where each
// of the game's threads is. A thread is asked with SIGUSR2; its handler notes rip and the exe's return addresses on its stack.
extern volatile unsigned sr_frames, sr_in_present;   // sr_d3d11.c
#define MAX_WATCH 16
static struct watch { pthread_t th; unsigned long start; volatile int seen; unsigned long rip, ret[6]; } g_watch[MAX_WATCH];
static int g_nwatch;
static unsigned long exe_rva(uint64_t a) { uint64_t b = (uint64_t)sr_code; return a >= b && a < b + SR_CODE_END - 0x1000 ? a - b + 0x1000 : 0; }
static void watch_sig(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si; ucontext_t *uc = ctx; pthread_t me = pthread_self();
    for (int i = 0; i < g_nwatch; i++) {
        struct watch *w = &g_watch[i];
        if (!pthread_equal(w->th, me)) continue;
        w->rip = CTX_RIP(uc); memset(w->ret, 0, sizeof w->ret);
        const uint64_t *sp = (const uint64_t *)CTX_RSP(uc);
        for (int k = 0, n = 0; k < 160 && n < 6; k++) { if (exe_rva(sp[k])) w->ret[n++] = exe_rva(sp[k]); if (((uintptr_t)(sp + k + 1) & 4095) == 0 && k > 64) break; }
        w->seen = 1;
    }
}
void sr_watch_thread(unsigned long start_rva) {   // called by a new game thread for itself
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (g_nwatch < MAX_WATCH) { g_watch[g_nwatch].th = pthread_self(); g_watch[g_nwatch].start = start_rva; g_nwatch++; }
    pthread_mutex_unlock(&m);
}
static pthread_mutex_t g_watch_m = PTHREAD_MUTEX_INITIALIZER;
void sr_unwatch_thread(void) {   // a thread about to end: it must not be signalled once gone
    pthread_mutex_lock(&g_watch_m);
    for (int i = 0; i < g_nwatch; i++) if (pthread_equal(g_watch[i].th, pthread_self())) g_watch[i].start = ~0ul;
    pthread_mutex_unlock(&g_watch_m);
}
static void *status_thread(void *arg) {
    (void)arg;
    sr_log("[status] code base %p, sr_log at %p", (void *)sr_code, (void *)&sr_log);
    for (int t = 1;; t++) {
        usleep(t < 100 ? 200000 : 1000000);   // five times a second for the first 20 s
        if (t > 220 && t % 10) continue;
        sr_log("[status] %d: %u frames presented%s", t, sr_frames, sr_in_present ? ", inside Present" : "");
        const int n = g_nwatch;
        if (t % 5) continue;
        for (int i = 0; i < n; i++) {
            struct watch *w = &g_watch[i];
            pthread_mutex_lock(&g_watch_m);
            if (w->start == ~0ul) { pthread_mutex_unlock(&g_watch_m); continue; }
            w->seen = 0;
            if (pthread_kill(w->th, SIGUSR2) != 0) { pthread_mutex_unlock(&g_watch_m); continue; }
            for (int k = 0; k < 50 && !w->seen; k++) usleep(1000);
            if (w->seen) sr_log("[status]   thread %#lx: rip %#lx (exe %#lx) from %#lx %#lx %#lx %#lx %#lx %#lx", w->start, w->rip,
                                exe_rva(w->rip), w->ret[0], w->ret[1], w->ret[2], w->ret[3], w->ret[4], w->ret[5]);
            else sr_log("[status]   thread %#lx: does not answer", w->start);
            pthread_mutex_unlock(&g_watch_m);
        }
    }
    return NULL;
}
static void status_start(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = watch_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGUSR2, &sa, NULL);
    pthread_t t; if (pthread_create(&t, NULL, status_thread, NULL) == 0) pthread_detach(t);
}

static void *heartbeat(void *arg) {
    (void)arg;
    for (int i = 1; i < 80; i++) { usleep(250000); sr_log("[sr] alive %d ms", i * 250); }
    return NULL;
}

// ---- on-console sampling profiler: touch data/sr_profile (or SR_PROFILE=1). SIGPROF at 1 kHz of CPU time; a report goes to the log every 10 s:
// busy cores, the busiest exe rvas, the busiest runtime/libc 256-byte blocks
#include <sys/time.h>
extern char sr_code[];
static unsigned p_hist[SR_CODE_END >> 4], p_total, p_other;
static unsigned p_pg[256]; static uint64_t p_pgaddr[256];
static void p_sig(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si; uint64_t rip = CTX_RIP((ucontext_t *)ctx), b = (uint64_t)sr_code;
    p_total++;
    if (rip >= b && rip < b + SR_CODE_END - 0x1000) p_hist[(rip - b) >> 4]++;
    else { p_other++; uint64_t pg = rip >> 8; unsigned h = (unsigned)((pg * 0x9E3779B1u) >> 8) & 255;
        for (int k = 0; k < 8; k++, h = (h + 1) & 255) { if (p_pgaddr[h] == pg || !p_pgaddr[h]) { p_pgaddr[h] = pg; p_pg[h]++; break; } } }
}
static void *p_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(10);
        unsigned t = p_total, o = p_other; p_total = p_other = 0;
        sr_log("[prof] %u cpu-ms in 10 s (%.2f cores busy), %u outside the exe's code; code base %p, runtime sr_log at %p", t, t / 10000.0, o, (void *)sr_code, (void *)&sr_log);
        for (int k = 0; k < 14; k++) {
            unsigned best = 0, bi = 0;
            for (unsigned i = 0; i < sizeof p_hist / sizeof *p_hist; i++) if (p_hist[i] > best) { best = p_hist[i]; bi = i; }
            if (!best) break;
            sr_log("[prof] %6u  rva %#x", best, (bi << 4) + 0x1000); p_hist[bi] = 0;
        }
        for (int k = 0; k < 10; k++) {
            unsigned best = 0, bi = 0;
            for (int i = 0; i < 256; i++) if (p_pg[i] > best) { best = p_pg[i]; bi = i; }
            if (!best) break;
            sr_log("[prof] %6u  other %#llx", best, (unsigned long long)(p_pgaddr[bi] << 8)); p_pg[bi] = 0;
        }
        memset(p_pgaddr, 0, sizeof p_pgaddr); memset(p_pg, 0, sizeof p_pg);
    }
    return NULL;
}
static void prof_start(void) {
    struct sigaction pa; memset(&pa, 0, sizeof pa); pa.sa_sigaction = p_sig; pa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK; sigaction(SIGPROF, &pa, NULL);
    struct itimerval it = {{0, 1000}, {0, 1000}};
    int r = setitimer(ITIMER_PROF, &it, NULL);
    sr_log("[prof] profiler on: setitimer = %d (errno %d)", r, r ? errno : 0);
    pthread_t t; if (pthread_create(&t, NULL, p_thread, NULL) == 0) pthread_detach(t);
}

int sr_run(const char *argv0) {
    if (getenv("SR_HEARTBEAT")) { pthread_t hb; if (pthread_create(&hb, NULL, heartbeat, NULL) == 0) pthread_detach(hb); }
    static char altstack[64 << 10]; stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack, .ss_flags = 0}; sigaltstack(&ss, NULL);
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    int sigs[] = {SIGSEGV, SIGABRT, SIGILL, SIGBUS, SIGFPE}; for (int i = 0; i < 5; i++) sigaction(sigs[i], &sa, NULL);
    (void)argv0;
    if (getenv("SR_PROFILE") || access("/app0/data/sr_profile", F_OK) == 0) prof_start();
    sr_trace = getenv("SR_TRACE") != NULL || access("/app0/data/sr_trace", F_OK) == 0;   // slow: every shim call goes to the log (first 40000 lines); touch data/sr_trace to enable
    // M3_OLD3D (the exe's banded real3d_render) draws nothing on the console (black 3D): only for experiments, via an empty data/old3d file
    if (access("/app0/data/old3d", F_OK) == 0) setenv("M3_OLD3D", "1", 0);
    setenv("M3_R3D_BAKED", "1", 0);           // the exe's precompiled Direct3D 11 shaders (there is no HLSL compiler here)
    setenv("M3_NO_HANG_WATCH", "1", 0);
    setenv("M3_DSP_LOOP", "plain", 0);       // the "compiled" DSP loop may generate code at run time: not allowed on the console      // the exe's watchdog thread suspends and inspects the main thread: not possible here
    {   // the console maps code execute-only; the exe reads some of its own code (constants in libm routines, maybe more): make it readable
        extern char sr_code[];
        uintptr_t lo = (uintptr_t)sr_code & ~(uintptr_t)4095, hi = ((uintptr_t)sr_code + SR_CODE_END - 0x1000 + 4095) & ~(uintptr_t)4095;
        int r = mprotect((void *)lo, hi - lo, PROT_READ | PROT_EXEC);
        sr_log("[sr] code at %p..%p: mprotect(read+exec) = %d (errno %d)", (void *)lo, (void *)hi, r, r ? errno : 0);
    }
    // the layout the linker gave the image must be the one the code was patched for
    if (bind_imports() != 0) return 1;
    if (access("/app0/data/status", F_OK) == 0) status_start();   // diagnosis of freezes: see README
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, run_thread, NULL) != 0) { sr_log("[sr] cannot start the game thread"); return 1; }
    pthread_join(th, NULL);
    return g_exit_code;
}
