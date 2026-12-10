// Profile-guided optimization, the instrumented build only (CMake -DR2_PGO_GEN=ON compiles this
// file; no other build has it). The profile runtime (clang_rt.profile) writes its counters at
// exit, but the game never exits normally: quit() ends the process at once (TerminateProcess /
// _exit, main.cpp), and a timed test run is stopped from outside. So this writes them itself:
//   - every R2_PGO_WRITE_SECS seconds (default 30; 0: never), to <file>.tmp and then renamed
//     over <file>, so a run stopped at any moment leaves the last complete profile behind;
//   - at retrace R2_PGO_QUIT_AT=<n> (R2_INPUT's and the bench CSV's retrace count), once more,
//     and then the game quits (a bench route: the end of its steady range).
// The file: red_three-<process id>.profraw in the working folder, or LLVM_PROFILE_FILE when that
// is set (its %p / %m patterns as the profile runtime expands them; written in place, no rename).
// Merge them into the profile R2_PGO_USE takes: llvm-profdata merge -o red_three.profdata *.profraw
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include <SDL3/SDL_events.h>

#include "gfx/gx_bridge.h"
#include "runtime.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);

namespace {

// (the profile runtime keeps the pointer: static storage)
char s_file[64], s_tmp[80];
bool s_ownName = false;  // our own file name (no LLVM_PROFILE_FILE): written to .tmp, then renamed

bool writeProfile() {
    if (!s_ownName) return __llvm_profile_write_file() == 0;
    __llvm_profile_set_filename(s_tmp);
    const bool ok = __llvm_profile_write_file() == 0;
    __llvm_profile_set_filename(s_file);
    if (!ok) return false;
#ifdef _WIN32
    return MoveFileExA(s_tmp, s_file, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(s_tmp, s_file) == 0;
#endif
}

// The end of a training run, as quit(0) does it (main.cpp), but logged and checked: a training
// copy once logged "quitting" and stayed running (Dec 5, z1). quit() is [[noreturn]], so a
// TerminateProcess that failed and returned would run on into whatever code follows; here it
// is reported and the process is ended another way. If "ending the process" is the last line
// and the process is still listed, it is stuck in the system (a thread in a driver call that
// can't be interrupted), not in the game.
[[noreturn]] void endProcess() {
    rt::gfx::markSessionClean();
    rt::logf("pgo", "ending the process");
    fflush(stdout);
    fflush(stderr);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
    rt::logf("pgo", "TerminateProcess returned (error %lu): ExitProcess", GetLastError());
    ExitProcess(0);
#else
    _exit(0);
#endif
}

struct PgoStart {
    PgoStart() {
        const char* env = getenv("LLVM_PROFILE_FILE");
        if (!env || !*env) {
#ifdef _WIN32
            const unsigned pid = unsigned(GetCurrentProcessId());
#else
            const unsigned pid = unsigned(getpid());
#endif
            snprintf(s_file, sizeof s_file, "red_three-%u.profraw", pid);
            snprintf(s_tmp, sizeof s_tmp, "%s.tmp", s_file);
            __llvm_profile_set_filename(s_file);  // (also what an exit through atexit would write)
            s_ownName = true;
        }
        const char* w = getenv("R2_PGO_WRITE_SECS");
        const int secs = w && *w ? atoi(w) : 30;
        const char* q = getenv("R2_PGO_QUIT_AT");
        const unsigned quitAt = q && *q ? unsigned(atoi(q)) : 0;
        if (secs <= 0 && !quitAt) return;
        std::thread([secs, quitAt] {
            using clock = std::chrono::steady_clock;
            auto next = clock::now() + std::chrono::seconds(secs > 0 ? secs : 1);
            bool logged = false;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (quitAt && rt::viRetraceCount() >= quitAt) {
                    const bool ok = writeProfile();
                    rt::logf("pgo", "retrace %u (R2_PGO_QUIT_AT): profile %s %s, quitting", quitAt,
                             s_ownName ? s_file : "(LLVM_PROFILE_FILE)", ok ? "written" : "NOT written");
                    // As a player closing the window: the game's own thread quits at its next
                    // event poll (pollEvents -> quitToDesktop), not this side thread while the
                    // graphics thread may be mid-submit. Not quit 10 s later (no event polling,
                    // or stuck): ended from here.
                    SDL_Event ev{};
                    ev.type = SDL_EVENT_QUIT;
                    const bool pushed = SDL_PushEvent(&ev);
                    rt::logf("pgo", "%s", pushed ? "asked the game to quit (as closing the window)"
                                                 : "could not ask the game to quit");
                    if (pushed) std::this_thread::sleep_for(std::chrono::seconds(10));
                    if (pushed) rt::logf("pgo", "still running 10 s after asking to quit");
                    endProcess();
                }
                if (secs > 0 && clock::now() >= next) {
                    const bool ok = writeProfile();
                    if (!logged || !ok)
                        rt::logf("pgo", "profile %s %s (every %d s)", s_ownName ? s_file : "(LLVM_PROFILE_FILE)",
                                 ok ? "written" : "NOT written", secs);
                    logged = true;
                    next = clock::now() + std::chrono::seconds(secs);
                }
            }
        }).detach();
    }
} s_pgoStart;

}  // namespace
