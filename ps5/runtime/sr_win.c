// The Windows API the exe imports (kernel32, user32, ws2_32, winhttp, winrt, d3d9/d3d11), over POSIX.
// The networking and Direct3D entry points fail on purpose: the exe then runs offline with its own software renderer.
#define _GNU_SOURCE
#include "sr_rt.h"
extern char sr_code[];
#include <ctype.h>
#include <dirent.h>
#include <sched.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef uint32_t DWORD;
typedef int32_t BOOL;
typedef void *HANDLE;
#define TRUE 1
#define FALSE 0

// ---- strings -------------------------------------------------------------------------------------------------------
size_t sr_w16len(const wc16 *s) { size_t n = 0; while (s[n]) n++; return n; }

static char *w2u(const wc16 *s, size_t n) {
    char *o = malloc(n * 3 + 1), *p = o;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
        }
        if (c < 0x80) *p++ = (char)c;
        else if (c < 0x800) { *p++ = (char)(0xC0 | c >> 6); *p++ = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { *p++ = (char)(0xE0 | c >> 12); *p++ = (char)(0x80 | (c >> 6 & 63)); *p++ = (char)(0x80 | (c & 63)); }
        else { *p++ = (char)(0xF0 | c >> 18); *p++ = (char)(0x80 | (c >> 12 & 63)); *p++ = (char)(0x80 | (c >> 6 & 63)); *p++ = (char)(0x80 | (c & 63)); }
    }
    *p = 0;
    return o;
}
char *sr_w2u(const wc16 *s) { return w2u(s, sr_w16len(s)); }
void sr_path(char *p) {
    if (!strncmp(p, "\\\\?\\", 4)) memmove(p, p + 4, strlen(p + 4) + 1);
    for (; *p; p++) if (*p == '\\') *p = '/';
}
char *sr_w2u_path(const wc16 *s) { char *u = sr_w2u(s); sr_path(u); return u; }

const char *sr_data_dir = ".", *sr_ro_dir = NULL;
// Relative paths are relative to the data folder (the console has no working directory). A file that is to be read and is not in the
// data folder is looked for in the read-only folder (the title's own files), so the ROM zips can ship inside the title.
char *sr_resolve(const char *in, int write) {
    if (!strcasecmp(in, "NUL") || !strcasecmp(in, "NUL:")) return strdup(getenv("SR_NUL_FILE") ? getenv("SR_NUL_FILE") : "/dev/null");   // the exe silences its stderr with it
    char *p = strdup(in);
    sr_path(p);
    if (isalpha((unsigned char)p[0]) && p[1] == ':') memmove(p, p + 2, strlen(p + 2) + 1);   // C:/x -> /x
    char *r;
    if (p[0] == '/') r = p;
    else {
        size_t n = strlen(sr_data_dir) + strlen(p) + 2;
        r = malloc(n); snprintf(r, n, "%s/%s", sr_data_dir, p); free(p);
    }
    if (!write && sr_ro_dir && access(r, F_OK) != 0) {
        size_t dl = strlen(sr_data_dir);
        if (!strncmp(r, sr_data_dir, dl) && r[dl] == '/') {
            size_t n = strlen(sr_ro_dir) + strlen(r + dl) + 1;
            char *alt = malloc(n); snprintf(alt, n, "%s%s", sr_ro_dir, r + dl);
            if (access(alt, F_OK) == 0) { free(r); return alt; }
            free(alt);
        }
    }
    return r;
}
wc16 *sr_u2w(const char *s) {
    size_t n = strlen(s);
    wc16 *o = malloc((n + 1) * sizeof(wc16)), *p = o;
    for (size_t i = 0; i < n;) {
        uint32_t c = (unsigned char)s[i++];
        if (c >= 0xF0 && i + 2 < n + 0) { c = (c & 7) << 18 | (s[i] & 63) << 12 | (s[i + 1] & 63) << 6 | (s[i + 2] & 63); i += 3; }
        else if (c >= 0xE0 && i + 1 < n + 0) { c = (c & 15) << 12 | (s[i] & 63) << 6 | (s[i + 1] & 63); i += 2; }
        else if (c >= 0xC0 && i < n) { c = (c & 31) << 6 | (s[i] & 63); i += 1; }
        if (c >= 0x10000) { c -= 0x10000; *p++ = (wc16)(0xD800 + (c >> 10)); *p++ = (wc16)(0xDC00 + (c & 1023)); }
        else *p++ = (wc16)c;
    }
    *p = 0;
    return o;
}

// ---- last error, handles ---------------------------------------------------------------------------------------------
static __thread DWORD t_err;
static MS DWORD w_GetLastError(void) { return t_err; }
static MS void w_SetLastError(DWORD e) { t_err = e; }
static void err_from_errno(void) {
    switch (errno) {
    case ENOENT: t_err = 2; break;      // ERROR_FILE_NOT_FOUND
    case ENOTDIR: t_err = 3; break;
    case EACCES: case EPERM: case EROFS: t_err = 5; break;
    case EEXIST: t_err = 80; break;     // ERROR_FILE_EXISTS
    default: t_err = 31;
    }
}

enum { H_FILE = 1, H_THREAD, H_PSEUDO };
typedef struct {
    int kind, fd;
    pthread_t th; int started, done, detached, go;
    DWORD code;
    MS DWORD (*start)(void *); void *arg;
    pthread_mutex_t m; pthread_cond_t c;
} H;
#define INVALID_HANDLE ((HANDLE)(intptr_t)-1)

static H g_proc = {H_PSEUDO}, g_thr = {H_PSEUDO};
static MS HANDLE w_GetCurrentProcess(void) { return &g_proc; }
static MS HANDLE w_GetCurrentThread(void) { return &g_thr; }
static MS DWORD w_GetCurrentProcessId(void) { return (DWORD)getpid(); }
static MS DWORD w_GetCurrentThreadId(void) { return (DWORD)(uintptr_t)pthread_self(); }

static MS BOOL w_DuplicateHandle(HANDLE sp, HANDLE h, HANDLE tp, HANDLE *out, DWORD acc, BOOL inh, DWORD opt) {
    (void)sp; (void)tp; (void)acc; (void)inh; (void)opt;
    *out = h;                                  // pseudo-handles: the same object
    return TRUE;
}
static MS BOOL w_CloseHandle(HANDLE h) {
    H *x = h;
    if (!x || x == INVALID_HANDLE) return FALSE;
    if (x->kind == H_FILE) { close(x->fd); free(x); }
    else if (x->kind == H_THREAD) {
        pthread_mutex_lock(&x->m);
        if (x->done) { pthread_mutex_unlock(&x->m); pthread_join(x->th, NULL); free(x); }
        else { x->detached = 1; pthread_detach(x->th); pthread_mutex_unlock(&x->m); }
    }
    return TRUE;
}

// ---- threads -----------------------------------------------------------------------------------------------------------
void sr_watch_thread(unsigned long start_rva);
void sr_unwatch_thread(void);
static void *thread_main(void *p) {
    H *h = p;
    sr_fpu_init();
    if (getenv("SR_THREAD_DELAY")) sleep(atoi(getenv("SR_THREAD_DELAY")));
    pthread_mutex_lock(&h->m);
    while (!h->go) pthread_cond_wait(&h->c, &h->m);
    pthread_mutex_unlock(&h->m);
    sr_watch_thread((unsigned long)((char *)h->start - sr_code + 0x1000));
    DWORD r = h->start(h->arg);
    sr_unwatch_thread();
    pthread_mutex_lock(&h->m);
    h->code = r; h->done = 1;
    int det = h->detached;
    pthread_cond_broadcast(&h->c);
    pthread_mutex_unlock(&h->m);
    if (det) free(h);       // closed while running: nobody else will
    return NULL;
}
static H *thread_new(MS DWORD (*start)(void *), void *arg, DWORD flags, DWORD *tid) {
    sr_log("[sr] thread start routine at exe rva %#lx", (unsigned long)((char *)start - sr_code + 0x1000));
    H *h = calloc(1, sizeof *h);
    h->kind = H_THREAD; h->start = start; h->arg = arg; h->go = !(flags & 4);
    pthread_mutex_init(&h->m, NULL); pthread_cond_init(&h->c, NULL);
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8u << 20);
    if (pthread_create(&h->th, &at, thread_main, h) != 0) { free(h); return NULL; }
    if (tid) *tid = (DWORD)(uintptr_t)h->th;
    return h;
}
static MS HANDLE w_CreateThread(void *sa, size_t stack, MS DWORD (*start)(void *), void *arg, DWORD flags, DWORD *tid) {
    (void)sa; (void)stack;
    return thread_new(start, arg, flags, tid);
}
static MS uintptr_t w__beginthreadex(void *sa, unsigned stack, MS unsigned (*start)(void *), void *arg, unsigned flags, unsigned *tid) {
    (void)sa; (void)stack;
    return (uintptr_t)thread_new((MS DWORD(*)(void *))start, arg, flags, tid);
}
void sr_unwatch_thread(void);
static MS void w__endthreadex(unsigned code) { (void)code; sr_unwatch_thread(); pthread_exit(NULL); }
static MS DWORD w_ResumeThread(HANDLE h) {
    H *x = h;
    if (!x || x->kind != H_THREAD) return (DWORD)-1;
    pthread_mutex_lock(&x->m); x->go = 1; pthread_cond_broadcast(&x->c); pthread_mutex_unlock(&x->m);
    return 1;
}
static MS DWORD w_SuspendThread(HANDLE h) { (void)h; return (DWORD)-1; }
static MS BOOL w_SetThreadPriority(HANDLE h, int p) { (void)h; (void)p; return TRUE; }
static MS BOOL w_GetThreadContext(HANDLE h, void *ctx) { (void)h; (void)ctx; return FALSE; }
static MS BOOL w_GetThreadTimes(HANDLE h, uint64_t *c, uint64_t *e, uint64_t *k, uint64_t *u) {
    (void)h; *c = *e = *k = *u = 0; return TRUE;
}
static MS DWORD w_WaitForSingleObject(HANDLE h, DWORD ms) {
    H *x = h;
    if (!x || x->kind != H_THREAD) return 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&x->m);
    while (!x->done) {
        if (ms == 0xFFFFFFFFu) pthread_cond_wait(&x->c, &x->m);
        else if (pthread_cond_timedwait(&x->c, &x->m, &ts) != 0) { pthread_mutex_unlock(&x->m); return 0x102; }
    }
    pthread_mutex_unlock(&x->m);
    return 0;
}

// ---- TLS -----------------------------------------------------------------------------------------------------------------
static pthread_key_t g_keys[1088]; static int g_nkeys;
static pthread_mutex_t g_tls_m = PTHREAD_MUTEX_INITIALIZER;
static MS DWORD w_TlsAlloc(void) {
    pthread_mutex_lock(&g_tls_m);
    DWORD r = 0xFFFFFFFFu;
    if (g_nkeys < 1088 && pthread_key_create(&g_keys[g_nkeys], NULL) == 0) r = (DWORD)g_nkeys++;
    pthread_mutex_unlock(&g_tls_m);
    return r;
}
static MS void *w_TlsGetValue(DWORD i) { return i < (DWORD)g_nkeys ? pthread_getspecific(g_keys[i]) : NULL; }
static MS BOOL w_TlsSetValue(DWORD i, void *v) { return i < (DWORD)g_nkeys && pthread_setspecific(g_keys[i], v) == 0; }

// ---- locks (the exe's structures hold a pointer to ours, made on first use) ------------------------------------------------
static void *lazy(void **slot, int recursive, int cond) {
    void *p = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (p) return p;
    void *n;
    if (cond) { pthread_cond_t *c = malloc(sizeof *c); pthread_cond_init(c, NULL); n = c; }
    else {
        pthread_mutex_t *m = malloc(sizeof *m);
        pthread_mutexattr_t a; pthread_mutexattr_init(&a);
        if (recursive) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(m, &a); n = m;
    }
    void *expect = NULL;
    if (__atomic_compare_exchange_n(slot, &expect, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return n;
    free(n);
    return expect;
}
static MS void w_InitializeCriticalSection(void **cs) { cs[0] = NULL; lazy(cs, 1, 0); }
static MS void w_DeleteCriticalSection(void **cs) { (void)cs; }
static MS void w_EnterCriticalSection(void **cs) { pthread_mutex_lock(lazy(cs, 1, 0)); }
static MS void w_LeaveCriticalSection(void **cs) { pthread_mutex_unlock(lazy(cs, 1, 0)); }
static MS void w_InitializeSRWLock(void **l) { *l = NULL; }
static MS void w_AcquireSRWLockExclusive(void **l) { pthread_mutex_lock(lazy(l, 0, 0)); }
static MS void w_ReleaseSRWLockExclusive(void **l) { pthread_mutex_unlock(lazy(l, 0, 0)); }
static MS uint8_t w_TryAcquireSRWLockExclusive(void **l) { return pthread_mutex_trylock(lazy(l, 0, 0)) == 0; }
static MS void w_InitializeConditionVariable(void **c) { *c = NULL; }
static MS void w_WakeConditionVariable(void **c) { pthread_cond_signal(lazy(c, 0, 1)); }
static MS void w_WakeAllConditionVariable(void **c) { pthread_cond_broadcast(lazy(c, 0, 1)); }
static BOOL cv_wait(void **c, pthread_mutex_t *m, DWORD ms) {
    pthread_cond_t *cv = lazy(c, 0, 1);
    if (sr_trace) sr_log("[win] cv_wait cv=%p m=%p ms=%u", (void *)cv, (void *)m, ms);
    if (ms == 0xFFFFFFFFu) { int r = pthread_cond_wait(cv, m); if (sr_trace) sr_log("[win] cv_wait returned %d", r); return TRUE; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    if (pthread_cond_timedwait(cv, m, &ts) != 0) { t_err = 1460; return FALSE; }
    return TRUE;
}
static MS BOOL w_SleepConditionVariableCS(void **c, void **cs, DWORD ms) { return cv_wait(c, lazy(cs, 1, 0), ms); }
static MS BOOL w_SleepConditionVariableSRW(void **c, void **l, DWORD ms, DWORD flags) { (void)flags; return cv_wait(c, lazy(l, 0, 0), ms); }

// ---- time ----------------------------------------------------------------------------------------------------------------
static uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static MS BOOL w_QueryPerformanceCounter(int64_t *v) { *v = (int64_t)now_ns(); return TRUE; }
static MS BOOL w_QueryPerformanceFrequency(int64_t *v) { *v = 1000000000ll; return TRUE; }
static MS uint64_t w_GetTickCount64(void) { return now_ns() / 1000000ull; }
static MS void w_GetSystemTimeAsFileTime(uint64_t *ft) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    *ft = ((uint64_t)ts.tv_sec * 10000000ull) + (uint64_t)ts.tv_nsec / 100 + 116444736000000000ull;
}
static MS void w_Sleep(DWORD ms) { if (ms == 0) sched_yield(); else usleep((useconds_t)ms * 1000); }

// ---- process, module, strings ----------------------------------------------------------------------------------------------
static MS DWORD w_GetActiveProcessorCount(uint16_t g) { (void)g; return 6; }
static MS BOOL w_GetComputerNameA(char *b, DWORD *n) { if (*n < 4) return FALSE; strcpy(b, "PS5"); *n = 3; return TRUE; }
static char g_exe[1024];
static void exe_path(void) { if (!g_exe[0]) snprintf(g_exe, sizeof g_exe, "%s/daytona2.exe", sr_game_dir); }
static MS void *w_GetModuleHandleA(const char *n) { (void)n; return sr_hdr; }
static MS void *w_GetModuleHandleW(const wc16 *n) { (void)n; return sr_hdr; }
static MS BOOL w_GetModuleHandleExW(DWORD f, const wc16 *n, void **h) { (void)f; (void)n; *h = sr_hdr; return TRUE; }
static MS DWORD w_GetModuleFileNameA(void *m, char *b, DWORD n) { (void)m; exe_path(); snprintf(b, n, "%s", g_exe); return (DWORD)strlen(b); }
static MS DWORD w_GetModuleFileNameW(void *m, wc16 *b, DWORD n) {
    (void)m; exe_path();
    wc16 *w = sr_u2w(g_exe); size_t l = sr_w16len(w);
    if (l >= n) l = n ? n - 1 : 0;
    memcpy(b, w, l * 2); if (n) b[l] = 0; free(w);
    return (DWORD)l;
}
static MS void *w_GetProcAddress(void *m, const char *n) { (void)m; (void)n; return NULL; }
static MS void *w_LoadLibraryA(const char *n) { sr_log("[sr] LoadLibrary(%s): refused", n); return NULL; }
static wc16 g_cmdline[] = {'s','c','u','d','r','a','c','e','.','e','x','e',0};
static MS wc16 *w_GetCommandLineW(void) { return g_cmdline; }
static MS BOOL w_SetEnvironmentVariableA(const char *n, const char *v) { return v ? setenv(n, v, 1) == 0 : unsetenv(n) == 0; }
static MS int w_MultiByteToWideChar(unsigned cp, DWORD fl, const char *s, int n, wc16 *o, int on) {
    (void)cp; (void)fl;
    size_t len = n < 0 ? strlen(s) + 1 : (size_t)n;
    char *t = malloc(len + 1); memcpy(t, s, len); t[len] = 0;
    wc16 *w = sr_u2w(t); free(t);
    int wl = (int)sr_w16len(w) + (n < 0 ? 1 : 0);
    if (n >= 0 && (size_t)n > 0 && s[n - 1] == 0) wl = (int)sr_w16len(w) + 1;
    if (on == 0) { free(w); return wl; }
    if (wl > on) { free(w); t_err = 122; return 0; }
    memcpy(o, w, (size_t)wl * 2); free(w);
    return wl;
}
static MS int w_WideCharToMultiByte(unsigned cp, DWORD fl, const wc16 *w, int n, char *o, int on, const char *def, int *used) {
    (void)cp; (void)fl; (void)def; if (used) *used = 0;
    size_t len = n < 0 ? sr_w16len(w) + 1 : (size_t)n;
    char *u = w2u(w, len);
    int ul = (int)strlen(u);
    if (n >= 0 && len && w[len - 1] == 0) ul = (int)len > 0 ? ul : ul;   // an explicit terminator in the count
    int need = ul + ((n < 0 || (len && w[len - 1] == 0)) ? 1 : 0);
    if (on == 0) { free(u); return need; }
    if (need > on) { free(u); t_err = 122; return 0; }
    memcpy(o, u, (size_t)need); free(u);
    return need;
}
static MS BOOL w_IsDBCSLeadByteEx(unsigned cp, uint8_t b) { (void)cp; (void)b; return FALSE; }
static MS BOOL w_VirtualProtect(void *a, size_t s, DWORD n, DWORD *old) { (void)a; (void)s; (void)n; if (old) *old = 0x04; return TRUE; }
static MS size_t w_VirtualQuery(const void *a, void *info, size_t n) { (void)a; (void)info; (void)n; return 0; }
static MS DWORD w_RtlCaptureStackBackTrace(DWORD s, DWORD n, void **b, DWORD *h) { (void)s; (void)n; (void)b; if (h) *h = 0; return 0; }
static MS void *w_RtlLookupFunctionEntry(uint64_t pc, uint64_t *base, void *hist) { (void)pc; (void)hist; *base = 0; return NULL; }
static MS void *w_SetUnhandledExceptionFilter(void *f) { (void)f; return NULL; }
static MS BOOL w_CreateProcessW(void *a, void *b, void *c, void *d, BOOL e, DWORD f, void *g, void *h, void *i, void *j) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; t_err = 5; return FALSE;
}

// ---- files -----------------------------------------------------------------------------------------------------------------
static HANDLE file_open(const char *path, DWORD access, DWORD disp) {
    int fl = 0;
    int rd = (access & 0x80000000u) != 0, wr = (access & 0x40000000u) != 0;
    fl = wr ? (rd ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disp) {
    case 1: fl |= O_CREAT | O_EXCL; break;
    case 2: fl |= O_CREAT | O_TRUNC; break;
    case 3: break;
    case 4: fl |= O_CREAT; break;
    case 5: fl |= O_TRUNC; break;
    }
    int fd = open(path, fl, 0644);
    if (sr_trace) sr_log("[win] CreateFile(%s, access %#x, disp %u) = %d", path, access, disp, fd);
    if (fd < 0) { err_from_errno(); return INVALID_HANDLE; }
    H *h = calloc(1, sizeof *h); h->kind = H_FILE; h->fd = fd;
    if (disp == 4 || disp == 2) t_err = 0;
    return h;
}
static MS HANDLE w_CreateFileW(const wc16 *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD fl, HANDLE t) {
    (void)share; (void)sa; (void)fl; (void)t;
    char *u = sr_w2u(name), *p = sr_resolve(u, (access & 0x40000000u) != 0); free(u); HANDLE h = file_open(p, access, disp); free(p); return h;
}
static MS HANDLE w_CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD fl, HANDLE t) {
    (void)share; (void)sa; (void)fl; (void)t;
    char *p = sr_resolve(name, (access & 0x40000000u) != 0); HANDLE h = file_open(p, access, disp); free(p); return h;
}
static MS BOOL w_WriteFile(HANDLE h, const void *b, DWORD n, DWORD *w, void *ov) {
    (void)ov; H *x = h;
    ssize_t r = write(x->fd, b, n);
    if (r < 0) { err_from_errno(); if (w) *w = 0; return FALSE; }
    if (w) *w = (DWORD)r;
    return TRUE;
}
static MS DWORD w_GetFileSize(HANDLE h, DWORD *hi) {
    H *x = h; struct stat st;
    if (fstat(x->fd, &st) != 0) return 0xFFFFFFFFu;
    if (hi) *hi = (DWORD)((uint64_t)st.st_size >> 32);
    return (DWORD)st.st_size;
}
static MS DWORD w_SetFilePointer(HANDLE h, int32_t lo, int32_t *hi, DWORD method) {
    H *x = h;
    int64_t off = (int64_t)lo; if (hi) off |= (int64_t)*hi << 32;
    off_t r = lseek(x->fd, off, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) return 0xFFFFFFFFu;
    if (hi) *hi = (int32_t)((uint64_t)r >> 32);
    return (DWORD)r;
}
static MS BOOL w_SetEndOfFile(HANDLE h) { H *x = h; return ftruncate(x->fd, lseek(x->fd, 0, SEEK_CUR)) == 0; }
static MS BOOL w_FlushFileBuffers(HANDLE h) { H *x = h; return fsync(x->fd) == 0; }
static MS DWORD w_GetFileAttributesW(const wc16 *name) {
    char *u = sr_w2u(name), *p = sr_resolve(u, 0); free(u); struct stat st; int r = stat(p, &st);
    if (sr_trace) sr_log("[win] GetFileAttributes(%s) = %d", p, r);
    free(p);
    if (r != 0) { err_from_errno(); return 0xFFFFFFFFu; }
    return S_ISDIR(st.st_mode) ? 0x10 : 0x80;
}
static MS BOOL w_SetFileAttributesW(const wc16 *name, DWORD a) { (void)name; (void)a; return TRUE; }
static MS BOOL w_CreateDirectoryW(const wc16 *name, void *sa) {
    (void)sa; char *u = sr_w2u(name), *p = sr_resolve(u, 1); free(u); int r = mkdir(p, 0755); free(p);
    if (r != 0) { err_from_errno(); return FALSE; }
    return TRUE;
}
static MS BOOL w_DeleteFileW(const wc16 *name) { char *u = sr_w2u(name), *p = sr_resolve(u, 1); free(u); int r = unlink(p); free(p); if (r) err_from_errno(); return r == 0; }
static MS BOOL w_MoveFileExW(const wc16 *a, const wc16 *b, DWORD fl) {
    (void)fl; char *ua = sr_w2u(a), *ub = sr_w2u(b), *p = sr_resolve(ua, 1), *q = sr_resolve(ub, 1); free(ua); free(ub); int r = rename(p, q); free(p); free(q);
    if (r) err_from_errno();
    return r == 0;
}

// FindFirstFileW / FindNextFileW over opendir
typedef struct { DIR *d; char pat[260]; char dir[1024]; } FindH;
static int wild(const char *p, const char *s) {
    for (; *p; p++, s++) {
        if (*p == '*') { while (p[1] == '*') p++; if (!p[1]) return 1; for (; *s; s++) if (wild(p + 1, s)) return 1; return wild(p + 1, s); }
        if (!*s || (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s))) return 0;
    }
    return *s == 0;
}
static int find_fill(FindH *f, uint8_t *data) {
    struct dirent *e;
    while ((e = readdir(f->d))) {
        if (!wild(f->pat, e->d_name)) continue;
        char full[1400]; snprintf(full, sizeof full, "%s/%s", f->dir, e->d_name);
        struct stat st; if (stat(full, &st) != 0) continue;
        memset(data, 0, 592);
        *(DWORD *)data = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
        *(DWORD *)(data + 28) = (DWORD)((uint64_t)st.st_size >> 32);
        *(DWORD *)(data + 32) = (DWORD)st.st_size;
        wc16 *w = sr_u2w(e->d_name); size_t l = sr_w16len(w); if (l > 259) l = 259;
        memcpy(data + 44, w, l * 2); ((wc16 *)(data + 44))[l] = 0; free(w);
        return 1;
    }
    return 0;
}
static MS HANDLE w_FindFirstFileW(const wc16 *name, uint8_t *data) {
    char *u = sr_w2u(name), *p = sr_resolve(u, 0); free(u);
    FindH *f = calloc(1, sizeof *f);
    char *slash = strrchr(p, '/');
    if (slash) { *slash = 0; snprintf(f->dir, sizeof f->dir, "%s", p); snprintf(f->pat, sizeof f->pat, "%s", slash + 1); }
    else { snprintf(f->dir, sizeof f->dir, "."); snprintf(f->pat, sizeof f->pat, "%s", p); }
    free(p);
    f->d = opendir(f->dir[0] ? f->dir : "/");
    if (!f->d) { err_from_errno(); free(f); return INVALID_HANDLE; }
    if (!find_fill(f, data)) { closedir(f->d); free(f); t_err = 2; return INVALID_HANDLE; }
    return f;
}
static MS BOOL w_FindNextFileW(HANDLE h, uint8_t *data) { if (find_fill(h, data)) return TRUE; t_err = 18; return FALSE; }
static MS BOOL w_FindClose(HANDLE h) { FindH *f = h; closedir(f->d); free(f); return TRUE; }

// ---- user32 -----------------------------------------------------------------------------------------------------------------
static MS int w_MessageBoxA(void *w, const char *t, const char *c, unsigned f) { (void)w; (void)f; sr_log("[sr] MessageBox: %s: %s", c ? c : "", t ? t : ""); return 1; }
static MS intptr_t w_DialogBoxIndirectParamW(void *i, void *t, void *p, void *f, intptr_t l) { (void)i; (void)t; (void)p; (void)f; (void)l; return -1; }
static MS BOOL w_EndDialog(void *h, intptr_t r) { (void)h; (void)r; return TRUE; }
static MS BOOL w_EnumDisplaySettingsA(const char *d, DWORD m, void *dm) { (void)d; (void)m; (void)dm; return FALSE; }
extern void sr_D3D11CreateDeviceAndSwapChain(void);
static MS BOOL w_GetClientRect(void *h, int32_t *r) { (void)h; r[0] = r[1] = r[2] = r[3] = 0; return FALSE; }
static MS BOOL w_GetWindowRect(void *h, int32_t *r) { (void)h; r[0] = r[1] = r[2] = r[3] = 0; return FALSE; }
static MS DWORD w_GetDlgItemTextW(void *h, int id, wc16 *b, int n) { (void)h; (void)id; if (n) b[0] = 0; return 0; }
static MS BOOL w_SetDlgItemTextW(void *h, int id, const wc16 *t) { (void)h; (void)id; (void)t; return TRUE; }
static MS void *w_GetMenu(void *h) { (void)h; return NULL; }

// Daytona's window hook (it looks for its own window to subclass it): there is no window here
static MS DWORD w_GetTickCount(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (DWORD)((uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static MS intptr_t w_no_window(void) { return 0; }

// ---- networking and Direct3D: refused, so the exe stays offline and on its own renderer ---------------------------------------
static MS int w_WSAStartup(unsigned short v, void *d) { (void)v; (void)d; return 10091; }   // WSASYSNOTREADY
static MS int w_WSAGetLastError(void) { return 10093; }                                      // WSANOTINITIALISED
static MS intptr_t w_sock_fail(void) { return -1; }
static MS void *w_null(void) { return NULL; }
static MS int32_t w_E_FAIL(void) { return (int32_t)0x80004005; }
static MS BOOL w_false(void) { return FALSE; }
static MS int w_zero(void) { return 0; }
static MS uint32_t w_htonl(uint32_t v) { return __builtin_bswap32(v); }
static MS uint16_t w_htons(uint16_t v) { return __builtin_bswap16(v); }

const sr_shim_t sr_shims_win[] = {
    {"GetTickCount", w_GetTickCount}, {"CallWindowProcA", w_no_window}, {"DefWindowProcA", w_no_window}, {"FindWindowExA", w_no_window},
    {"GetWindowLongPtrA", w_no_window}, {"GetWindowThreadProcessId", w_no_window}, {"IsWindow", w_no_window}, {"PostMessageA", w_no_window},
    {"SetWindowLongPtrA", w_no_window},
    {"GetLastError", w_GetLastError}, {"SetLastError", w_SetLastError},
    {"GetCurrentProcess", w_GetCurrentProcess}, {"GetCurrentThread", w_GetCurrentThread},
    {"GetCurrentProcessId", w_GetCurrentProcessId}, {"GetCurrentThreadId", w_GetCurrentThreadId},
    {"DuplicateHandle", w_DuplicateHandle}, {"CloseHandle", w_CloseHandle},
    {"CreateThread", w_CreateThread}, {"_beginthreadex", w__beginthreadex}, {"_endthreadex", w__endthreadex},
    {"ResumeThread", w_ResumeThread}, {"SuspendThread", w_SuspendThread}, {"SetThreadPriority", w_SetThreadPriority},
    {"GetThreadContext", w_GetThreadContext}, {"GetThreadTimes", w_GetThreadTimes}, {"WaitForSingleObject", w_WaitForSingleObject},
    {"TlsAlloc", w_TlsAlloc}, {"TlsGetValue", w_TlsGetValue}, {"TlsSetValue", w_TlsSetValue},
    {"InitializeCriticalSection", w_InitializeCriticalSection}, {"DeleteCriticalSection", w_DeleteCriticalSection},
    {"EnterCriticalSection", w_EnterCriticalSection}, {"LeaveCriticalSection", w_LeaveCriticalSection},
    {"InitializeSRWLock", w_InitializeSRWLock}, {"AcquireSRWLockExclusive", w_AcquireSRWLockExclusive},
    {"ReleaseSRWLockExclusive", w_ReleaseSRWLockExclusive}, {"TryAcquireSRWLockExclusive", w_TryAcquireSRWLockExclusive},
    {"InitializeConditionVariable", w_InitializeConditionVariable}, {"WakeConditionVariable", w_WakeConditionVariable},
    {"WakeAllConditionVariable", w_WakeAllConditionVariable}, {"SleepConditionVariableCS", w_SleepConditionVariableCS},
    {"SleepConditionVariableSRW", w_SleepConditionVariableSRW},
    {"QueryPerformanceCounter", w_QueryPerformanceCounter}, {"QueryPerformanceFrequency", w_QueryPerformanceFrequency},
    {"GetTickCount64", w_GetTickCount64}, {"GetSystemTimeAsFileTime", w_GetSystemTimeAsFileTime}, {"Sleep", w_Sleep},
    {"GetActiveProcessorCount", w_GetActiveProcessorCount}, {"GetComputerNameA", w_GetComputerNameA},
    {"GetModuleHandleA", w_GetModuleHandleA}, {"GetModuleHandleW", w_GetModuleHandleW}, {"GetModuleHandleExW", w_GetModuleHandleExW},
    {"GetModuleFileNameA", w_GetModuleFileNameA}, {"GetModuleFileNameW", w_GetModuleFileNameW},
    {"GetProcAddress", w_GetProcAddress}, {"LoadLibraryA", w_LoadLibraryA}, {"GetCommandLineW", w_GetCommandLineW},
    {"SetEnvironmentVariableA", w_SetEnvironmentVariableA}, {"MultiByteToWideChar", w_MultiByteToWideChar},
    {"WideCharToMultiByte", w_WideCharToMultiByte}, {"IsDBCSLeadByteEx", w_IsDBCSLeadByteEx},
    {"VirtualProtect", w_VirtualProtect}, {"VirtualQuery", w_VirtualQuery},
    {"RtlCaptureStackBackTrace", w_RtlCaptureStackBackTrace}, {"RtlLookupFunctionEntry", w_RtlLookupFunctionEntry},
    {"SetUnhandledExceptionFilter", w_SetUnhandledExceptionFilter}, {"CreateProcessW", w_CreateProcessW},
    {"CreateFileW", w_CreateFileW}, {"CreateFileA", w_CreateFileA}, {"WriteFile", w_WriteFile}, {"GetFileSize", w_GetFileSize},
    {"SetFilePointer", w_SetFilePointer}, {"SetEndOfFile", w_SetEndOfFile}, {"FlushFileBuffers", w_FlushFileBuffers},
    {"GetFileAttributesW", w_GetFileAttributesW}, {"SetFileAttributesW", w_SetFileAttributesW},
    {"CreateDirectoryW", w_CreateDirectoryW}, {"DeleteFileW", w_DeleteFileW}, {"MoveFileExW", w_MoveFileExW},
    {"FindFirstFileW", w_FindFirstFileW}, {"FindNextFileW", w_FindNextFileW}, {"FindClose", w_FindClose},
    {"MessageBoxA", w_MessageBoxA}, {"DialogBoxIndirectParamW", w_DialogBoxIndirectParamW}, {"EndDialog", w_EndDialog},
    {"EnumDisplaySettingsA", w_EnumDisplaySettingsA}, {"GetClientRect", w_GetClientRect}, {"GetWindowRect", w_GetWindowRect},
    {"GetDlgItemTextW", w_GetDlgItemTextW}, {"SetDlgItemTextW", w_SetDlgItemTextW}, {"GetMenu", w_GetMenu},
    {"WSAStartup", w_WSAStartup}, {"WSAGetLastError", w_WSAGetLastError},
    {"accept", w_sock_fail}, {"bind", w_sock_fail}, {"closesocket", w_sock_fail}, {"connect", w_sock_fail},
    {"getaddrinfo", w_sock_fail}, {"freeaddrinfo", w_zero}, {"ioctlsocket", w_sock_fail}, {"listen", w_sock_fail},
    {"recv", w_sock_fail}, {"recvfrom", w_sock_fail}, {"select", w_sock_fail}, {"send", w_sock_fail}, {"sendto", w_sock_fail},
    {"setsockopt", w_sock_fail}, {"socket", w_sock_fail}, {"htonl", w_htonl}, {"ntohl", w_htonl}, {"htons", w_htons}, {"ntohs", w_htons},
    {"WinHttpOpen", w_null}, {"WinHttpConnect", w_null}, {"WinHttpOpenRequest", w_null}, {"WinHttpCloseHandle", w_false},
    {"WinHttpCrackUrl", w_false}, {"WinHttpQueryHeaders", w_false}, {"WinHttpReadData", w_false}, {"WinHttpReceiveResponse", w_false},
    {"WinHttpSendRequest", w_false}, {"WinHttpSetTimeouts", w_false},
    {"RoInitialize", w_E_FAIL}, {"RoUninitialize", w_zero}, {"RoGetActivationFactory", w_E_FAIL}, {"WindowsCreateStringReference", w_E_FAIL},
    {"D3D11CreateDeviceAndSwapChain", sr_D3D11CreateDeviceAndSwapChain}, {"Direct3DCreate9", w_null},
    {NULL, NULL}};
