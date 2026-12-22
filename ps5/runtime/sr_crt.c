// The msvcrt functions the exe imports, in the Microsoft convention, over the platform's C library.
// Differences it has to bridge: `long` is 32 bits there, wchar_t is 16 bits, FILE is opaque but stdin/stdout/stderr come
// from __iob_func, printf's argument list is a Microsoft va_list, and fpos_t is 64 bits.
#define _GNU_SOURCE
#include "sr_rt.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

// ---- stdio -----------------------------------------------------------------------------------------------------------
// A FILE* the exe sees is ours: its own stdio code (mingw's vfprintf) reaches into the structure (flags at +0x18, a critical section at +0x30),
// so the libc's FILE must not be handed out.
typedef struct { char pad[0x30]; void *lock; FILE *real; } sr_file;
static char g_iob[3 * 48];
static MS void *crt_iob_func(void) { return g_iob; }
static FILE *F(void *f) {
    char *p = f;
    if (p >= g_iob && p < g_iob + sizeof g_iob) {
        switch ((p - g_iob) / 48) { case 0: return stdin; case 1: return stdout; default: return stderr; }
    }
    return ((sr_file *)f)->real;
}
static void *wrapf(FILE *r) {
    if (!r) return NULL;
    sr_file *w = calloc(1, sizeof *w); w->real = r; return w;
}
static const char *fixmode(const char *m, char *out) {   // drop msvcrt-only flags (t, N, S, R, T, D, c, n, ccs=)
    char *o = out;
    for (; *m && o < out + 15; m++) {
        if (strchr("rwab+", *m)) *o++ = *m;
        else if (*m == ',') break;
    }
    *o = 0;
    return out;
}
static int wmode(const char *m) { return strpbrk(m, "wa+") != NULL; }
static MS void *crt_fopen(const char *p, const char *m) {
    char mm[16], *path = sr_resolve(p, wmode(m));
    void *f = wrapf(fopen(path, fixmode(m, mm)));
    if (sr_trace) sr_log("[crt] fopen(%s, %s) = %p", path, m, f);
    free(path); return f;
}
static MS void *crt_freopen(const char *p, const char *m, void *f) {
    char mm[16], *path = sr_resolve(p, wmode(m));
    if (F(f) == stderr || F(f) == stdout) { free(path); return f; }
    FILE *n = freopen(path, fixmode(m, mm), F(f)); free(path); if (!n) return NULL; ((sr_file *)f)->real = n; return f;
}
static MS void *crt_wfopen(const wc16 *p, const wc16 *m) {
    char *up = sr_w2u(p), *mode = sr_w2u(m), mm[16], *path = sr_resolve(up, wmode(mode)); free(up);
    void *f = wrapf(fopen(path, fixmode(mode, mm))); free(path); free(mode); return f;
}
static MS int crt_wfopen_s(void **out, const wc16 *p, const wc16 *m) {
    void *f = crt_wfopen(p, m);
    *out = f;
    return f ? 0 : (errno ? errno : 2);
}
static MS void *crt_wfreopen(const wc16 *p, const wc16 *m, void *f) {
    char *up = sr_w2u(p), *mode = sr_w2u(m), mm[16], *path = sr_resolve(up, wmode(mode)); free(up);
    if (F(f) == stderr || F(f) == stdout) {   // the exe sends its log to a file (or NUL) this way: the console has no use for that, keep the streams as they are
        if (sr_trace) { fprintf(stderr, "[crt] wfreopen(%s) on a standard stream ignored\n", path); fflush(stderr); }
        free(path); free(mode); return f;
    }
    FILE *n = freopen(path, fixmode(mode, mm), F(f)); free(path); free(mode); if (!n) return NULL; ((sr_file *)f)->real = n; return f;
}
static MS int crt_wfreopen_s(void **out, const wc16 *p, const wc16 *m, void *f) {
    void *r = crt_wfreopen(p, m, f); *out = r; return r ? 0 : (errno ? errno : 2);
}
static MS int crt_fclose(void *f) { if (sr_trace) sr_log("[crt] fclose(%p)", f); int r = fclose(F(f)); if ((char *)f < g_iob || (char *)f >= g_iob + sizeof g_iob) free(f); return r; }
static MS int crt_feof(void *f) { return feof(F(f)); }
static MS int crt_ferror(void *f) { return ferror(F(f)); }
static MS int crt_fflush(void *f) { return fflush(f ? F(f) : NULL); }
static MS int crt_fgetc(void *f) { return fgetc(F(f)); }
static MS int crt_getc(void *f) { return fgetc(F(f)); }
static MS int crt_ungetc(int c, void *f) { return ungetc(c, F(f)); }
static MS char *crt_fgets(char *b, int n, void *f) { return fgets(b, n, F(f)); }
static MS int crt_fputc(int c, void *f) { return fputc(c, F(f)); }
static MS int crt_fputs(const char *s, void *f) { return fputs(s, F(f)); }
static MS size_t crt_fread(void *b, size_t s, size_t n, void *f) { size_t r = fread(b, s, n, F(f)); return r; }
static MS size_t crt_fwrite(const void *b, size_t s, size_t n, void *f) { return fwrite(b, s, n, F(f)); }
static MS int crt_fseek(void *f, int32_t off, int w) {  return fseek(F(f), off, w); }
static MS int32_t crt_ftell(void *f) { return (int32_t)ftell(F(f)); }
static MS void crt_rewind(void *f) { rewind(F(f)); }
static MS int crt_fgetpos(void *f, int64_t *pos) { long long p = ftello(F(f));  if (p < 0) return -1; *pos = p; return 0; }
static MS int crt_fsetpos(void *f, const int64_t *pos) {  return fseeko(F(f), (off_t)*pos, SEEK_SET); }
static MS int crt_setvbuf(void *f, char *b, int mode, size_t n) { return setvbuf(F(f), b, mode, n); }
static MS void *crt_tmpfile(void) {   // the console's libc has no tmpfile: a uniquely named file in the data folder, removed at exit by the OS or the next run
    static int n; char name[1100];
    snprintf(name, sizeof name, "%s/tmp%d_%d.tmp", sr_data_dir, (int)getpid(), __atomic_add_fetch(&n, 1, __ATOMIC_SEQ_CST));
    FILE *f = fopen(name, "w+b");
    if (f) unlink(name);
    return wrapf(f);
}
static MS int crt_fileno(void *f) { return fileno(F(f)); }
static MS int64_t crt_filelengthi64(int fd) {
    struct stat st; return fstat(fd, &st) == 0 ? (int64_t)st.st_size : -1;
}
static MS int crt_remove(const char *p) { char *q = sr_resolve(p, 1); int r = remove(q); free(q); return r; }
static MS int crt_rename(const char *a, const char *b) {
    char *p = sr_resolve(a, 1), *q = sr_resolve(b, 1); int r = rename(p, q); free(p); free(q); return r;
}
static MS int crt_mkdir(const char *p) { char *q = sr_resolve(p, 1); int r = mkdir(q, 0755); free(q); return r; }
static MS int crt_putenv(const char *s) { return putenv(strdup(s)); }
extern char sr_code[];
static MS void crt_perror(const char *s) { perror(s); }
static MS char *crt_getenv(const char *s) { char *r = getenv(s); if (sr_trace) sr_log("[crt] getenv(%s) = %s", s, r ? r : "(null)"); return r; }

// ---- printf ---------------------------------------------------------------------------------------------------------------
typedef struct { char *p; size_t n, cap; } sb_t;
static void sb_put(sb_t *o, const char *s, size_t n) {
    if (o->n + n + 1 > o->cap) { o->cap = (o->n + n + 1) * 2; o->p = realloc(o->p, o->cap); }
    memcpy(o->p + o->n, s, n); o->n += n; o->p[o->n] = 0;
}
static void ms_format(sb_t *o, const char *fmt, __builtin_ms_va_list ap) {
    while (*fmt) {
        if (*fmt != '%') { const char *e = strchr(fmt, '%'); size_t n = e ? (size_t)(e - fmt) : strlen(fmt); sb_put(o, fmt, n); fmt += n; continue; }
        fmt++;
        if (*fmt == '%') { sb_put(o, "%", 1); fmt++; continue; }
        char spec[64]; int sl = 0; spec[sl++] = '%';
        while (*fmt && strchr("-+ #0", *fmt) && sl < 8) spec[sl++] = *fmt++;
        if (*fmt == '*') { int w = __builtin_va_arg(ap, int); sl += snprintf(spec + sl, 12, "%d", w); fmt++; }
        else while (isdigit((unsigned char)*fmt) && sl < 20) spec[sl++] = *fmt++;
        if (*fmt == '.') {
            spec[sl++] = *fmt++;
            if (*fmt == '*') { int p = __builtin_va_arg(ap, int); if (p < 0) sl--; else sl += snprintf(spec + sl, 12, "%d", p); fmt++; }
            else while (isdigit((unsigned char)*fmt) && sl < 30) spec[sl++] = *fmt++;
        }
        int sz = 0, wide = 0;                                  // sz: 0 int, 1 short, 2 char, 4 64-bit
        if (!strncmp(fmt, "I64", 3)) { sz = 4; fmt += 3; }
        else if (!strncmp(fmt, "I32", 3)) { fmt += 3; }
        else if (*fmt == 'I') { sz = 4; fmt++; }
        else if (fmt[0] == 'l' && fmt[1] == 'l') { sz = 4; fmt += 2; }
        else if (*fmt == 'l') { wide = 1; fmt++; }               // long is 32 bits; with s or c it means wide
        else if (fmt[0] == 'h' && fmt[1] == 'h') { sz = 2; fmt += 2; }
        else if (*fmt == 'h') { sz = 1; fmt++; }
        else if (*fmt == 'z' || *fmt == 'j' || *fmt == 't') { sz = 4; fmt++; }
        else if (*fmt == 'L') { fmt++; }
        else if (*fmt == 'w') { wide = 1; fmt++; }
        char c = *fmt ? *fmt++ : 0, tmp[512];
        spec[sl] = 0;
        char f2[80];
        switch (c) {
        case 'd': case 'i': {
            long long v = sz == 4 ? __builtin_va_arg(ap, long long) : (long long)__builtin_va_arg(ap, int);
            if (sz == 1) v = (short)v; else if (sz == 2) v = (signed char)v;
            snprintf(f2, sizeof f2, "%sll%c", spec, c); snprintf(tmp, sizeof tmp, f2, v); sb_put(o, tmp, strlen(tmp)); break; }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v = sz == 4 ? __builtin_va_arg(ap, unsigned long long) : (unsigned long long)__builtin_va_arg(ap, unsigned);
            if (sz == 1) v = (unsigned short)v; else if (sz == 2) v = (unsigned char)v;
            snprintf(f2, sizeof f2, "%sll%c", spec, c); snprintf(tmp, sizeof tmp, f2, v); sb_put(o, tmp, strlen(tmp)); break; }
        case 'c': { int v = __builtin_va_arg(ap, int); snprintf(f2, sizeof f2, "%sc", spec); snprintf(tmp, sizeof tmp, f2, v); sb_put(o, tmp, strlen(tmp)); break; }
        case 'S': wide = 1; /* fallthrough */
        case 's': {
            if (wide) {
                const wc16 *w = __builtin_va_arg(ap, const wc16 *);
                char *u = w ? sr_w2u(w) : strdup("(null)");
                size_t need = strlen(u) + 512; char *t = malloc(need); snprintf(f2, sizeof f2, "%ss", spec); snprintf(t, need, f2, u);
                sb_put(o, t, strlen(t)); free(t); free(u);
            } else {
                const char *s = __builtin_va_arg(ap, const char *); if (!s) s = "(null)";
                snprintf(f2, sizeof f2, "%ss", spec);
                size_t need = strlen(s) + 512; char *t = malloc(need); snprintf(t, need, f2, s);
                sb_put(o, t, strlen(t)); free(t);
            }
            break; }
        case 'p': { void *v = __builtin_va_arg(ap, void *); snprintf(tmp, sizeof tmp, "%016llX", (unsigned long long)(uintptr_t)v); sb_put(o, tmp, strlen(tmp)); break; }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v = __builtin_va_arg(ap, double);
            snprintf(f2, sizeof f2, "%s%c", spec, c); snprintf(tmp, sizeof tmp, f2, v); sb_put(o, tmp, strlen(tmp)); break; }
        case 'n': (void)__builtin_va_arg(ap, void *); break;
        default: sb_put(o, "%", 1); if (c) sb_put(o, &c, 1); break;
        }
    }
}
static MS int crt_vfprintf(void *f, const char *fmt, __builtin_ms_va_list ap) {
    sb_t o = {0}; ms_format(&o, fmt, ap);
    size_t n = o.n; if (o.p) fwrite(o.p, 1, n, F(f)); free(o.p); return (int)n;
}
static MS int crt_fprintf(void *f, const char *fmt, ...) {
    __builtin_ms_va_list ap; __builtin_ms_va_start(ap, fmt);
    sb_t o = {0}; ms_format(&o, fmt, ap); __builtin_ms_va_end(ap);
    size_t n = o.n; if (o.p) fwrite(o.p, 1, n, F(f)); free(o.p); return (int)n;
}

// ---- memory, strings --------------------------------------------------------------------------------------------------------
// SR_HEAPCHK=1: guard bytes around every allocation made by the exe, checked at free/realloc, to find who overruns a buffer
static int heapchk = -1;
typedef struct { uint64_t magic, size, caller, pad; } hdr_t;
#define HMAGIC 0x5352484541504348ull
extern char sr_code[];
static void *hc_alloc(size_t n, int zero, void *caller) {
    char *b = malloc(sizeof(hdr_t) + n + 32); if (!b) return NULL;
    hdr_t *h = (hdr_t *)b; h->magic = HMAGIC; h->size = n; h->caller = (uint64_t)caller;
    if (zero) memset(b + sizeof(hdr_t), 0, n);
    memset(b + sizeof(hdr_t) + n, 0xA5, 32);
    return b + sizeof(hdr_t);
}
static void hc_check(void *p, const char *what, void *caller) {
    hdr_t *h = (hdr_t *)((char *)p - sizeof(hdr_t));
    if (h->magic != HMAGIC) { fprintf(stderr, "[heap] %s of a pointer %p that is not ours (double free?) from rva %#lx\n", what, p, (unsigned long)((char *)caller - sr_code + 0x1000)); fflush(stderr); return; }
    unsigned char *t = (unsigned char *)p + h->size;
    for (int i = 0; i < 32; i++) if (t[i] != 0xA5) {
        fprintf(stderr, "[heap] OVERRUN of a %lu-byte block (allocated from rva %#lx), found at %s from rva %#lx, guard byte %d = %#x\n", (unsigned long)h->size,
                (unsigned long)(h->caller - (uint64_t)sr_code + 0x1000), what, (unsigned long)((char *)caller - sr_code + 0x1000), i, t[i]); fflush(stderr); break;
    }
}
static MS void *crt_malloc(size_t n) {
    if (n >= (32u << 20)) sr_log("[sr] malloc(%zu MB)", n >> 20);
    if (heapchk < 0) heapchk = getenv("SR_HEAPCHK") != NULL;
    return heapchk ? hc_alloc(n, 0, __builtin_return_address(0)) : malloc(n);
}
static MS void *crt_calloc(size_t a, size_t b) { return heapchk > 0 ? hc_alloc(a * b, 1, __builtin_return_address(0)) : calloc(a, b); }
static MS void crt_free(void *p) {
    if (!p) return;
    if (heapchk > 0) { hc_check(p, "free", __builtin_return_address(0)); hdr_t *h = (hdr_t *)((char *)p - sizeof(hdr_t)); if (h->magic == HMAGIC) { h->magic = 0; free(h); } return; }
    free(p);
}
static MS void *crt_realloc(void *p, size_t n) {
    if (heapchk > 0) {
        void *q = hc_alloc(n, 0, __builtin_return_address(0));
        if (p) { hc_check(p, "realloc", __builtin_return_address(0)); hdr_t *h = (hdr_t *)((char *)p - sizeof(hdr_t)); memcpy(q, p, h->size < n ? h->size : n); h->magic = 0; free(h); }
        return q;
    }
    return realloc(p, n);
}
static MS void *crt_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static MS void *crt_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static MS void *crt_memset(void *d, int c, size_t n) { return memset(d, c, n); }
static MS int crt_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static MS size_t crt_strlen(const char *s) { return strlen(s); }
static MS int crt_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static MS int crt_strncmp(const char *a, const char *b, size_t n) { return strncmp(a, b, n); }
static MS char *crt_strncpy(char *d, const char *s, size_t n) { return strncpy(d, s, n); }
static MS char *crt_strncat(char *d, const char *s, size_t n) { return strncat(d, s, n); }
static MS char *crt_strchr(const char *s, int c) { return strchr(s, c); }
static MS char *crt_strrchr(const char *s, int c) { return strrchr(s, c); }
static MS char *crt_strstr(const char *a, const char *b) { return strstr(a, b); }
static MS char *crt_strpbrk(const char *a, const char *b) { return strpbrk(a, b); }
static MS size_t crt_strspn(const char *a, const char *b) { return strspn(a, b); }
static MS size_t crt_strcspn(const char *a, const char *b) { return strcspn(a, b); }
static MS char *crt_strdup(const char *s) { return strdup(s); }
static MS char *crt_strerror(int e) { return strerror(e); }
static MS int crt_isalnum(int c) { return isalnum(c); }
static MS int crt_isspace(int c) { return isspace(c); }
static MS int crt_isxdigit(int c) { return isxdigit(c); }
static MS int crt_tolower(int c) { return tolower(c); }
static MS int crt_atoi(const char *s) { return atoi(s); }
static MS int32_t crt_atol(const char *s) { return (int32_t)atol(s); }
static MS double crt_atof(const char *s) { return atof(s); }
static MS int32_t crt_strtol(const char *s, char **e, int b) {
    long v = strtol(s, e, b);
    if (v > INT_MAX) { errno = ERANGE; return INT_MAX; }
    if (v < INT_MIN) { errno = ERANGE; return INT_MIN; }
    return (int32_t)v;
}
static MS uint32_t crt_strtoul(const char *s, char **e, int b) {
    unsigned long v = strtoul(s, e, b);
    if (v > UINT_MAX) { errno = ERANGE; return UINT_MAX; }
    return (uint32_t)v;
}
static MS int64_t crt_strtoi64(const char *s, char **e, int b) { return strtoll(s, e, b); }
static MS uint64_t crt_strtoui64(const char *s, char **e, int b) { return strtoull(s, e, b); }
static MS double crt_acos(double x) { return acos(x); }
static MS double crt_asin(double x) { return asin(x); }
static MS double crt_atan(double x) { return atan(x); }
static MS double crt_tan(double x) { return tan(x); }
static MS double crt_hypot(double x, double y) { return hypot(x, y); }

// the exe's libm routines are patched to these (tools/mkimage.py, LIBM)
#include <math.h>
#define M1(n, f) MS double sr_m_##n(double a) { return f(a); }
#define M1F(n, f) MS float sr_m_##n(float a) { return f(a); }
MS double sr_m_pow(double a, double b) { return pow(a, b); }
M1(exp, exp) M1(log, log) M1(log2, log2) M1(sin, sin) M1(cos, cos) M1(cbrt, cbrt)
M1F(logf, logf) M1F(sinf, sinf) M1F(cosf, cosf)
MS double sr_m_atan2(double a, double b) { return atan2(a, b); }
MS float sr_m_atan2f(float a, float b) { return atan2f(a, b); }
MS double sr_m_fmod(double a, double b) { return fmod(a, b); }
MS float sr_m_fmodf(float a, float b) { return fmodf(a, b); }
MS double sr_m_ldexp(double a, int e) { return ldexp(a, e); }
MS double sr_m_frexp(double a, int *e) { return frexp(a, e); }
MS double sr_m_hypot(double a, double b) { return hypot(a, b); }
MS float sr_m_log2f(float x) {   // per-pixel mip level in the soft 3D: exponent + a 7th-order series (error < 1e-7), no libm call
    union { float f; uint32_t u; } v = {x};
    uint32_t u = v.u; int e = (u >> 23) & 255;
    if ((u >> 31) || e == 0 || e == 255) return log2f(x);
    v.u = (u & 0x7fffff) | 0x3f800000;
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; e++; }
    float t = (m - 1.0f) / (m + 1.0f), t2 = t * t;
    return (float)(e - 127) + t * (2.8853900818f + t2 * (0.9617966939f + t2 * (0.5770780164f + t2 * 0.4121985831f)));
}
MS float sr_m_acosf(float a) { return acosf(a); }
MS float sr_m_asinf(float a) { return asinf(a); }
MS void sr_m_sincos(double a, double *s, double *c) { *s = sin(a); *c = cos(a); }
MS void sr_m_sincosf(float a, float *s, float *c) { *s = sinf(a); *c = cosf(a); }
MS long sr_m_lrint(double a) { return (long)lrint(a); }

// wide strings (16-bit)
static MS size_t crt_wcslen(const wc16 *s) { return sr_w16len(s); }
static MS wc16 *crt_wcscpy(wc16 *d, const wc16 *s) { size_t n = sr_w16len(s) + 1; memcpy(d, s, n * 2); return d; }
static MS wc16 *crt_wcscat(wc16 *d, const wc16 *s) { crt_wcscpy(d + sr_w16len(d), s); return d; }
static MS wc16 *crt_wcsdup(const wc16 *s) { size_t n = sr_w16len(s) + 1; wc16 *d = malloc(n * 2); memcpy(d, s, n * 2); return d; }
static MS int crt_wcsicmp(const wc16 *a, const wc16 *b) {
    for (;; a++, b++) {
        int x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}
static MS int64_t crt_wtoi64(const wc16 *s) { char *u = sr_w2u(s); int64_t v = strtoll(u, NULL, 10); free(u); return v; }
static MS int crt_wstat64(const wc16 *name, uint8_t *st) {
    char *u = sr_w2u(name), *p = sr_resolve(u, 0); free(u); struct stat s; int r = stat(p, &s); free(p);
    if (r) return -1;
    memset(st, 0, 56);
    *(uint16_t *)(st + 6) = (uint16_t)(S_ISDIR(s.st_mode) ? 0x4000 | 0x1ff : 0x8000 | 0x1b6);
    *(int16_t *)(st + 8) = 1;
    *(int64_t *)(st + 24) = (int64_t)s.st_size;
    *(int64_t *)(st + 32) = (int64_t)s.st_atime; *(int64_t *)(st + 40) = (int64_t)s.st_mtime; *(int64_t *)(st + 48) = (int64_t)s.st_ctime;
    return 0;
}

// ---- time ----------------------------------------------------------------------------------------------------------------------
static MS int64_t crt_time64(int64_t *t) { time_t v = time(NULL); if (t) *t = v; return v; }
// Microsoft's struct tm is nine ints (36 bytes); the libc's is bigger (gmtoff, zone): never hand it the exe's buffer
static void tm_from_ms(struct tm *o, const int *m) { memset(o, 0, sizeof *o); o->tm_sec = m[0]; o->tm_min = m[1]; o->tm_hour = m[2]; o->tm_mday = m[3]; o->tm_mon = m[4]; o->tm_year = m[5]; o->tm_wday = m[6]; o->tm_yday = m[7]; o->tm_isdst = m[8]; }
static void tm_to_ms(int *m, const struct tm *t) { m[0] = t->tm_sec; m[1] = t->tm_min; m[2] = t->tm_hour; m[3] = t->tm_mday; m[4] = t->tm_mon; m[5] = t->tm_year; m[6] = t->tm_wday; m[7] = t->tm_yday; m[8] = t->tm_isdst; }
static MS void *crt_localtime64(const int64_t *t) {
    static __thread int ms[9]; time_t v = (time_t)*t; struct tm r;
    if (!localtime_r(&v, &r)) return NULL;
    tm_to_ms(ms, &r); return ms;
}
static MS int64_t crt_mktime64(int *t) { struct tm r; tm_from_ms(&r, t); time_t v = mktime(&r); tm_to_ms(t, &r); return (int64_t)v; }
static MS int crt_utime64(const char *p, const void *t) { (void)p; (void)t; return 0; }
static MS int32_t crt_clock(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    static int64_t t0; int64_t ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (!t0) t0 = ms;
    return (int32_t)(ms - t0);
}

// ---- process, locale, misc ------------------------------------------------------------------------------------------------------
static int g_argc = 1;
static char *g_argv[] = {"daytona2.exe", NULL};
static char *g_envp[] = {NULL};
static MS int crt_getmainargs(int *argc, char ***argv, char ***env, int wild, void *si) {
    (void)wild; (void)si; *argc = g_argc; *argv = g_argv; *env = g_envp; return 0;
}
static MS int crt_set_app_type(int t) { (void)t; return 0; }
static MS void crt_amsg_exit(int n) { sr_log("[sr] _amsg_exit(%d)", n); fflush(NULL); abort(); }
static MS void crt_initterm(MS void (**a)(void), MS void (**b)(void)) { for (; a < b; a++) if (*a) (*a)(); }
static MS void *crt_onexit(void *f) { return f; }
static MS void crt_cexit(void) { fflush(NULL); }
static MS void crt_exit(int c) { sr_log("[sr] the exe called exit(%d)", c); fflush(NULL); exit(c); }
static MS void crt_exit_now(int c) { sr_log("[sr] the exe called _exit(%d)", c); fflush(NULL); _exit(c); }
static MS void crt_abort(void) { sr_log("[sr] the exe called abort()"); fflush(NULL); abort(); }
static MS void crt_setusermatherr(void *f) { (void)f; }
static MS void *crt_signal(int s, void *h) { (void)s; (void)h; return NULL; }
static MS int *crt_errno(void) { return &errno; }
static MS unsigned crt_lc_codepage(void) { return 0; }
static MS int crt_mb_cur_max(void) { return 1; }
static struct lconv g_lc;
static MS void *crt_localeconv(void) {
    static char dot[] = ".", empty[] = "";
    g_lc.decimal_point = dot; g_lc.thousands_sep = empty; g_lc.grouping = empty;
    return &g_lc;
}
static pthread_mutex_t g_locks[64]; static int g_lock_init;
static pthread_mutex_t g_lock_init_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *lockp(int n) {
    pthread_mutex_lock(&g_lock_init_m);
    if (!g_lock_init) {
        pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        for (int i = 0; i < 64; i++) pthread_mutex_init(&g_locks[i], &a);
        g_lock_init = 1;
    }
    pthread_mutex_unlock(&g_lock_init_m);
    return &g_locks[n & 63];
}
static MS void crt_lock(int n) { if (sr_trace) sr_log("[crt] _lock(%d)", n); pthread_mutex_lock(lockp(n)); }
static MS void crt_unlock(int n) { if (sr_trace) sr_log("[crt] _unlock(%d)", n); int r = pthread_mutex_unlock(lockp(n)); if (r && sr_trace) sr_log("[crt] unlock error %d", r); }

// qsort calling a Microsoft-convention comparator: a plain merge sort (no qsort_r: its signature differs between libcs)
typedef MS int (*cmp_t)(const void *, const void *);
static void msort(char *a, char *tmp, size_t n, size_t sz, cmp_t cmp) {
    if (n < 2) return;
    size_t h = n / 2;
    msort(a, tmp, h, sz, cmp); msort(a + h * sz, tmp, n - h, sz, cmp);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) { if (cmp(a + i * sz, a + j * sz) <= 0) memcpy(tmp + k++ * sz, a + i++ * sz, sz); else memcpy(tmp + k++ * sz, a + j++ * sz, sz); }
    while (i < h) memcpy(tmp + k++ * sz, a + i++ * sz, sz);
    while (j < n) memcpy(tmp + k++ * sz, a + j++ * sz, sz);
    memcpy(a, tmp, n * sz);
}
static MS void crt_qsort(void *base, size_t n, size_t sz, cmp_t cmp) {
    if (n < 2 || !sz) return;
    char *tmp = malloc(n * sz); msort(base, tmp, n, sz, cmp); free(tmp);
}

// data imports: the IAT slot holds the variable's address
static char **g_initenv = g_envp, **g_environ = g_envp;
static int g_commode, g_fmode;

const sr_shim_t sr_shims_crt[] = {
    {"perror", crt_perror},
    {"__iob_func", crt_iob_func}, {"fopen", crt_fopen}, {"freopen", crt_freopen}, {"_wfopen", crt_wfopen}, {"_wfopen_s", crt_wfopen_s},
    {"_wfreopen", crt_wfreopen}, {"_wfreopen_s", crt_wfreopen_s}, {"fclose", crt_fclose}, {"feof", crt_feof}, {"ferror", crt_ferror},
    {"fflush", crt_fflush}, {"fgetc", crt_fgetc}, {"getc", crt_getc}, {"ungetc", crt_ungetc}, {"fgets", crt_fgets}, {"fputc", crt_fputc},
    {"fputs", crt_fputs}, {"fread", crt_fread}, {"fwrite", crt_fwrite}, {"fseek", crt_fseek}, {"ftell", crt_ftell}, {"rewind", crt_rewind},
    {"fgetpos", crt_fgetpos}, {"fsetpos", crt_fsetpos}, {"setvbuf", crt_setvbuf}, {"tmpfile", crt_tmpfile}, {"_fileno", crt_fileno},
    {"_filelengthi64", crt_filelengthi64}, {"remove", crt_remove}, {"rename", crt_rename}, {"_mkdir", crt_mkdir}, {"_putenv", crt_putenv},
    {"getenv", crt_getenv}, {"fprintf", crt_fprintf}, {"vfprintf", crt_vfprintf},
    {"malloc", crt_malloc}, {"calloc", crt_calloc}, {"realloc", crt_realloc}, {"free", crt_free}, {"memcpy", crt_memcpy},
    {"memmove", crt_memmove}, {"memset", crt_memset}, {"memcmp", crt_memcmp}, {"strlen", crt_strlen}, {"strcmp", crt_strcmp},
    {"strncmp", crt_strncmp}, {"strncpy", crt_strncpy}, {"strncat", crt_strncat}, {"strchr", crt_strchr}, {"strrchr", crt_strrchr},
    {"strstr", crt_strstr}, {"strpbrk", crt_strpbrk}, {"strspn", crt_strspn}, {"strcspn", crt_strcspn}, {"_strdup", crt_strdup},
    {"strerror", crt_strerror}, {"isalnum", crt_isalnum}, {"isspace", crt_isspace}, {"isxdigit", crt_isxdigit}, {"tolower", crt_tolower},
    {"atoi", crt_atoi}, {"atol", crt_atol}, {"atof", crt_atof}, {"strtol", crt_strtol}, {"strtoul", crt_strtoul},
    {"_strtoi64", crt_strtoi64}, {"_strtoui64", crt_strtoui64}, {"acos", crt_acos}, {"asin", crt_asin}, {"atan", crt_atan},
    {"tan", crt_tan}, {"_hypot", crt_hypot},
    {"wcslen", crt_wcslen}, {"wcscpy", crt_wcscpy}, {"wcscat", crt_wcscat}, {"_wcsdup", crt_wcsdup}, {"_wcsicmp", crt_wcsicmp},
    {"_wtoi64", crt_wtoi64}, {"_wstat64", crt_wstat64},
    {"_time64", crt_time64}, {"_localtime64", crt_localtime64}, {"_mktime64", crt_mktime64}, {"_utime64", crt_utime64}, {"clock", crt_clock},
    {"__getmainargs", crt_getmainargs}, {"__set_app_type", crt_set_app_type}, {"_amsg_exit", crt_amsg_exit}, {"_initterm", crt_initterm},
    {"_onexit", crt_onexit}, {"_cexit", crt_cexit}, {"exit", crt_exit}, {"_exit", crt_exit_now}, {"abort", crt_abort},
    {"signal", crt_signal}, {"__setusermatherr", crt_setusermatherr}, {"_errno", crt_errno}, {"___lc_codepage_func", crt_lc_codepage}, {"___mb_cur_max_func", crt_mb_cur_max},
    {"localeconv", crt_localeconv}, {"_lock", crt_lock}, {"_unlock", crt_unlock}, {"qsort", crt_qsort},
    {"__initenv", &g_initenv}, {"_environ", &g_environ}, {"_commode", &g_commode}, {"_fmode", &g_fmode},
    {NULL, NULL}};


// the exe's mingw emulated-TLS lookup (__emutls_get_address) costs GetLastError + TlsGetValue + SetLastError per access and the soft 3D loops call it
// constantly: replaced by a table per thread, found by pthread_self() (the runtime itself is built with -femulated-tls, so __thread would be as slow)
struct emutls_obj { size_t size, align; void *ptr; void *templ; };
#define EMT_N 512
struct emt_tab { pthread_t th; struct { struct emutls_obj *k; void *v; } e[EMT_N]; };
static struct emt_tab *emt_tabs[128]; static volatile int emt_n; static struct emt_tab *volatile emt_hint;
static pthread_mutex_t emt_lock = PTHREAD_MUTEX_INITIALIZER;
static struct emt_tab *emt_find(pthread_t me) {
    int n = __atomic_load_n(&emt_n, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) if (emt_tabs[i]->th == me) { emt_hint = emt_tabs[i]; return emt_tabs[i]; }
    pthread_mutex_lock(&emt_lock);
    n = emt_n;
    for (int i = 0; i < n; i++) if (emt_tabs[i]->th == me) { pthread_mutex_unlock(&emt_lock); return emt_tabs[i]; }
    if (n >= 128) abort();
    struct emt_tab *t = calloc(1, sizeof *t); t->th = me; emt_tabs[n] = t;
    __atomic_store_n(&emt_n, n + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&emt_lock);
    emt_hint = t; return t;
}
MS void *sr_m_emutls(struct emutls_obj *o) {
    pthread_t me = pthread_self();
    struct emt_tab *t = emt_hint;
    if (!t || t->th != me) t = emt_find(me);
    unsigned h = (unsigned)(((uintptr_t)o >> 4) * 2654435761u >> 12) & (EMT_N - 1);
    for (int n = 0; n < EMT_N; n++, h = (h + 1) & (EMT_N - 1)) {
        if (t->e[h].k == o) return t->e[h].v;
        if (!t->e[h].k) {
            void *p = NULL; size_t al = o->align < sizeof(void *) ? sizeof(void *) : o->align;
            if (posix_memalign(&p, al, o->size ? o->size : 1) != 0) abort();
            if (o->templ) memcpy(p, o->templ, o->size); else memset(p, 0, o->size);
            t->e[h].k = o; t->e[h].v = p; return p;
        }
    }
    abort();
}
