// Launch glue for the installed title. The console mounts the title folder as /app0:
//   /app0/pc/    the ROM sets (dayto2pe.zip, daytona2.zip, scud.zip) and the exe's ui/ folder, read only
//   /app0/data/  everything the port writes: daytona2.ini, the backup/settings files, daytona2.log (the one log: launcher,
//                runtime, game, presenter, controller, sound; the previous run is daytona2.prev.log)
// If /app0/data cannot be written, /data/daytona2 is used instead. The exe sees the data folder as its own folder; what it reads
// and is not there comes from /app0/pc (sr_resolve in the runtime).
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>

#include <SDL.h>

#include <fcntl.h>
#include <pthread.h>
#include <ucontext.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int sr_run(const char *argv0);
extern "C" const char *sr_game_dir, *sr_data_dir, *sr_ro_dir;
extern "C" int sceSystemServiceLoadExec(const char *path, char *const argv[]);
extern "C" void ut_ps5_log(const char *text);
extern "C" void ut_ps5_input_start(void);
extern "C" const char *ut_ps5_game_dir(void);
extern "C" int __real_main(int argc, char **argv);

namespace {
std::string g_data = "/app0/data";

bool writable(const std::string &dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string probe = dir + "/.write-test";
    if (FILE *f = std::fopen(probe.c_str(), "w")) {
        std::fclose(f);
        std::remove(probe.c_str());
        return true;
    }
    return false;
}

// One log for everything: stdout and stderr go to <data>/daytona2.log from the first instruction on; the previous run is kept.
void open_log() {
    const std::string log = g_data + "/daytona2.log";
    std::rename(log.c_str(), (g_data + "/daytona2.prev.log").c_str());
    if (!std::freopen(log.c_str(), "a", stderr)) return;
    setvbuf(stderr, nullptr, _IOLBF, 0);
    if (std::freopen(log.c_str(), "a", stdout)) setvbuf(stdout, nullptr, _IOLBF, 0);
}

void crash(int sig, siginfo_t *info, void *ctx) {
    char text[256];
    const ucontext_t *uc = static_cast<const ucontext_t *>(ctx);
    const int n = std::snprintf(text, sizeof text, "\n[ps5-launch] CRASH: signal %d, fault address %p, code %d, rip %p, rsp %p, ref %p\n", sig,
                                info ? info->si_addr : nullptr, info ? info->si_code : 0, uc ? (void *)uc->uc_mcontext.mc_rip : nullptr,
                                uc ? (void *)uc->uc_mcontext.mc_rsp : nullptr, (void *)&ut_ps5_game_dir);
    if (n > 0) (void)!write(fileno(stderr), text, size_t(n));
    if (uc) {   // words at the top of the stack: the return address of the bad call is among the first
        const unsigned long *sp = reinterpret_cast<const unsigned long *>(uc->uc_mcontext.mc_rsp);
        for (int i = 0; i < 48; i++) {
            const int m = std::snprintf(text, sizeof text, "[ps5-launch] stack[%d] %lx\n", i, sp[i]);
            if (m > 0) (void)!write(fileno(stderr), text, size_t(m));
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void install_crash_handlers() {
    struct sigaction sa = {};
    sa.sa_sigaction = crash;
    sa.sa_flags = SA_SIGINFO;
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);
    std::set_terminate([] {
        std::fprintf(stderr, "[ps5-launch] CRASH: uncaught C++ exception, terminating\n");
        std::abort();
    });
}
}  // namespace

// The console's getcwd() jumps to a bad address, and chdir() into the writable folder is refused: the title has no working
// directory to report, so the link wraps getcwd (--wrap=getcwd) and answers with the data folder.
extern "C" char *__wrap_getcwd(char *buf, size_t size) {
    const std::string &dir = g_data;
    if (!buf) {
        buf = static_cast<char *>(std::malloc(dir.size() + 1));
        if (!buf) return nullptr;
    } else if (size < dir.size() + 1) {
        errno = ERANGE;
        return nullptr;
    }
    std::memcpy(buf, dir.c_str(), dir.size() + 1);
    return buf;
}

extern "C" const char *ut_ps5_game_dir(void) { return "/app0/pc"; }
extern "C" const char *ut_ps5_data_dir(void) { return g_data.c_str(); }
extern "C" void ut_ps5_kb_draw(void *, int, int, int) {}   // (no on-screen keyboard in this title)
extern "C" void sr_frame_hook(void *) {}                   // (the host driver dumps frames here)

// Every exit, from anywhere, asks the system to close the title instead of ending the process (which shows an error screen).
extern "C" void __wrap_exit(int code) {
    ut_ps5_log("[ps5-launch] exit requested, asking the system to close the title");
    std::fflush(nullptr);
    usleep(300 * 1000);
    const int rc = sceSystemServiceLoadExec("exit", nullptr);
    std::fprintf(stderr, "[ps5] the system did not close the title: %d\n", rc);
    usleep(1500 * 1000);
    _exit(code);
}

// The title's entry point (app_crt.cpp calls "main", the link wraps it).
extern "C" int __wrap_main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (!writable(g_data)) g_data = "/data/daytona2";
    std::error_code ec;
    std::filesystem::create_directories(g_data, ec);
    open_log();
    install_crash_handlers();
    const std::time_t now = std::time(nullptr);
    std::fprintf(stderr, "[ps5-launch] Daytona USA 2 PS5 starting, %s", std::ctime(&now));
    std::fprintf(stderr, "[ps5-launch] data folder %s, game folder %s\n", g_data.c_str(), ut_ps5_game_dir());
    for (const char *f : {"dayto2pe.zip", "daytona2.zip", "scud.zip", "ui/Background.png"})
        std::fprintf(stderr, "[ps5-launch] %s/%s %s\n", ut_ps5_game_dir(), f,
                     std::filesystem::exists(std::string(ut_ps5_game_dir()) + "/" + f, ec) ? "present" : "MISSING");
    sr_game_dir = sr_data_dir = g_data.c_str();
    sr_ro_dir = ut_ps5_game_dir();
    // No window system: SDL's dummy drivers, with frames and sound routed by the patched SDL (ps5_present.cpp, ps5_io.cpp).
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIODRIVER, "dummy");
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    // settings the exe reads from its environment (daytona2.env next to it is read by the exe itself)
    ut_ps5_input_start();
    std::fprintf(stderr, "[ps5-launch] entering the game\n");
    const int code = sr_run("daytona2.exe");
    ut_ps5_log("[ps5-launch] game finished, asking the system to close the title");
    std::fflush(nullptr);
    usleep(500 * 1000);
    const int rc = sceSystemServiceLoadExec("exit", nullptr);
    std::fprintf(stderr, "[ps5] the system did not close the title: %d\n", rc);
    usleep(1500 * 1000);
    _exit(code);
}
