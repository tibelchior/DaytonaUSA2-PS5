// Runtime of the Daytona USA 2 port: what the Windows exe finds behind its import table.
// The exe's code runs unchanged (Microsoft x64 calling convention); every import is one of the functions below,
// written in the ms_abi convention and calling the platform's own (System V) libraries.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <ctype.h>

#define MS __attribute__((ms_abi))
#define HIDDEN __attribute__((visibility("hidden")))

typedef struct { const char *name; void *fn; } sr_shim_t;   // fn: the function, or for a data import the variable's address

// each source file lists its shims in one of these; sr_bind() looks an import up in all of them
extern const sr_shim_t sr_shims_win[], sr_shims_crt[], sr_shims_sdl[], sr_shims_core[];

extern int sr_trace;                                 // SR_TRACE=1: log file and SDL calls
void sr_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// UTF-16 <-> UTF-8 (the exe's wide strings are 16-bit)
typedef uint16_t wc16;
size_t sr_w16len(const wc16 *s);
char *sr_w2u(const wc16 *s);                         // malloc'd, backslashes turned into slashes when path != 0
char *sr_w2u_path(const wc16 *s);
wc16 *sr_u2w(const char *s);                         // malloc'd
void sr_path(char *p);                               // Windows path -> host path, in place

// the exe's image, as the linker placed it
extern char sr_hdr[], sr_code[], sr_rw1[], sr_bss[], sr_rw3[];
extern void *sr_gs_teb, *sr_gs_fiber;

int sr_run(const char *argv0);                       // bind the imports and run the exe's entry point; returns its exit code
extern const char *sr_game_dir;                      // where the exe's "program folder" is: what it sees as its own folder
extern const char *sr_data_dir;                      // where relative paths and everything the exe writes go
extern const char *sr_ro_dir;                        // read-only folder tried when a file to read is not in sr_data_dir (or NULL)
char *sr_resolve(const char *path, int write);       // Windows-style or host path -> malloc'd host path (see sr_win.c)

// ASCII character classes of our own: the console's libc has no thread-local rune locale for the headers' macros to use
#undef isalpha
#undef isdigit
#undef isalnum
#undef isspace
#undef isxdigit
#undef tolower
static inline int sr_isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int sr_isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static inline int sr_isspace(int c) { return c == ' ' || (c >= 9 && c <= 13); }
static inline int sr_isxdigit(int c) { return sr_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline int sr_tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
#define isdigit sr_isdigit
#define isalpha sr_isalpha
#define isalnum(c) (sr_isalpha(c) || sr_isdigit(c))
#define isspace sr_isspace
#define isxdigit sr_isxdigit
#define tolower sr_tolower

// floating-point state of a Windows x64 thread: x87 53-bit with every exception masked, SSE with every exception masked. The console may
// hand a thread unmasked exceptions, which the exe's libm (x87) trips over.
static inline void sr_fpu_init(void) {
    static const unsigned short cw = 0x27f; unsigned int mx = 0x1f80;
    __asm__ volatile("fninit\n fldcw %0\n ldmxcsr %1" : : "m"(cw), "m"(mx));
}
