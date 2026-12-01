// Full CPU speed on SteamOS: see cpu_speed.h. * Ported from Red Two (fdee314, MIT, Copyright (c)
// 2026 fhclimited).
//
// Measured on a Steam Deck OLED by Red Two (SteamOS 3.8.28): under "powersave" with the energy
// preference "balance_performance" a busy core ran at 2.41 GHz, with "performance" at 3.48 GHz.
// Rebel Strike's time step stays 1/59.94 s whatever the clock, so the difference is the frame
// rate in the busiest places (game speed and timing don't change), and the battery: the cores
// stay at their highest clock while the game runs.
//
// Note: amd-pstate keeps the energy preference "performance" after the governor goes back to
// "powersave" (until the next boot or another change); that is the kernel's, not ours to undo
// (it takes root).
#include "cpu_speed.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "runtime.h"
#include "settings.h"

namespace rt::cpuspeed {
namespace {

std::string s_original;  // the governor found at start, while ours is set ("": nothing to give back)
std::string s_status = "not on SteamOS";

#if defined(__linux__) && !defined(__ANDROID__)
constexpr const char* kSteamosctl = "/usr/bin/steamosctl";

std::string readLine(const char* path) {
    std::string s;
    if (FILE* f = fopen(path, "r")) {
        char b[128];
        if (fgets(b, sizeof b, f)) s = b;
        fclose(f);
    }
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}
std::string governor() { return readLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"); }
std::string energyPreference() { return readLine("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference"); }

bool haveSteamosctl() { return access(kSteamosctl, X_OK) == 0; }

// steamosctl set-cpu-scaling-governor <gov>: steamos-manager (the session's D-Bus) sets it for
// every core. The program runs without the AppImage's library path (its own libraries only).
bool setGovernor(const std::string& gov) {
    std::vector<std::string> env;
    for (char** e = environ; *e; e++)
        if (strncmp(*e, "LD_LIBRARY_PATH=", 16) && strncmp(*e, "LD_PRELOAD=", 11)) env.emplace_back(*e);
    std::vector<char*> envp;
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);
    const char* argv[] = {kSteamosctl, "set-cpu-scaling-governor", gov.c_str(), nullptr};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);  // (its errors stay on stderr: the log)
    pid_t pid = 0;
    const int err = posix_spawn(&pid, kSteamosctl, &fa, nullptr, const_cast<char* const*>(argv), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (err) {
        logf("pc", "CPU governor %s: steamosctl did not start (%s)", gov.c_str(), strerror(err));
        return false;
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0 && governor() == gov;
    if (!ok) logf("pc", "CPU governor %s: steamosctl failed (status %d; governor now %s)", gov.c_str(), st, governor().c_str());
    return ok;
}
#endif

}  // namespace

bool available() {
#if defined(__linux__) && !defined(__ANDROID__)
    static const bool have = haveSteamosctl() && !governor().empty();
    return have;
#else
    return false;
#endif
}

std::string statusText() { return s_status; }

void apply(bool on) {
#if defined(__linux__) && !defined(__ANDROID__)
    if (!available()) return;
    const std::string gov = governor();
    if (on) {
        if (gov == "performance") {
            s_status = s_original.empty() ? "already at full speed" : "full speed";
            return;
        }
        if (setGovernor("performance")) {
            if (s_original.empty()) s_original = gov;
            s_status = "full speed";
            logf("pc", "CPU governor %s -> performance while the game runs (setting Full CPU speed; energy preference %s)",
                 gov.c_str(), energyPreference().c_str());
        } else {
            s_status = "could not change it";
        }
    } else {
        if (s_original.empty()) {
            s_status = gov == "performance" ? "full speed (set outside the game)" : "as SteamOS sets it";
            return;
        }
        if (setGovernor(s_original)) {
            logf("pc", "CPU governor back to %s (energy preference %s)", s_original.c_str(), energyPreference().c_str());
            s_original.clear();
            s_status = "as SteamOS sets it";
        }
    }
#else
    (void)on;
#endif
}

void init() {
#if defined(__linux__) && !defined(__ANDROID__)
    const std::string gov = governor(), epp = energyPreference();
    const std::string maxKhz = readLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq");
    if (!gov.empty())
        logf("pc", "CPU policy: governor %s, energy preference %s, highest clock %d MHz%s", gov.c_str(),
             epp.empty() ? "-" : epp.c_str(), atoi(maxKhz.c_str()) / 1000, available() ? " (SteamOS)" : "");
    // a restart (execv) hands over the governor the first image found
    if (const char* r = getenv("R2_CPU_GOVERNOR_RESTORE"); r && *r) {
        s_original = r;
        unsetenv("R2_CPU_GOVERNOR_RESTORE");
    }
    if (!available()) return;
    s_status = "as SteamOS sets it";
    apply(settings::get().fullCpuSpeed);
#endif
}

void restore(bool forRestart) {
#if defined(__linux__) && !defined(__ANDROID__)
    if (s_original.empty()) return;
    if (forRestart) {
        setenv("R2_CPU_GOVERNOR_RESTORE", s_original.c_str(), 1);
        return;
    }
    if (setGovernor(s_original)) logf("pc", "CPU governor back to %s", s_original.c_str());
    s_original.clear();
#else
    (void)forRestart;
#endif
}

}  // namespace rt::cpuspeed
