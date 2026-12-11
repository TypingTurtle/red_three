// Sampling profiler (R2_PROFILE=<seconds>): samples the instruction pointer of the guest's
// host thread (all guest threads are fibers on it) about once a millisecond and, every
// <seconds>, logs the hottest host functions - generated f_XXXXXXXX and runtime code alike -
// resolved from the PDB through DbgHelp. R2_PROFILE_THREAD=game|gp|both picks the thread(s):
// game (default) the guest's host thread; gp the GP thread (R2_PERF_GPTHREAD, gx_fifo.cpp: the
// bridge runs there at level 3); both: one sampler stops each in turn, two tables.
//
// Always on, for the session log (main.cpp): every 30 s a "perf" line (frame rate, slow frames,
// draws, how busy the game thread was), and stall reports - when no frame is presented for
// 250 ms, a watchdog samples the game thread's call stack every 5 ms until frames come again
// (or every 10 s while they do not) and logs where it was.
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "hw/gx_fifo.h"
#include "hw/musyx_dsp.h"
#include "mods.h"
#include "runtime.h"
#include "game.h"

namespace rt {
// the game's "level" byte for stall reports (game.h; 0 when not known)
static unsigned stallLevel() {
    return game::kGame.stallLevelAddr ? unsigned(peekGuest32(game::kGame.stallLevelAddr) >> 24) : 0u;
}

namespace {

#ifdef _WIN32
struct Sym {
    std::string name;
    u64 start = 0;
};

// DbgHelp is single-threaded: the profiler and the stall watchdog take this around lookups.
std::mutex s_symMu;

void symInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    });
}

// Resolves an address to its function; caches whole functions by start address. s_symMu held.
const Sym& resolve(u64 rip) {
    static std::unordered_map<u64, Sym> byRip;
    auto it = byRip.find(rip);
    if (it != byRip.end()) return it->second;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    Sym s;
    if (SymFromAddr(GetCurrentProcess(), rip, &disp, si)) {
        s.name = si->Name;
        s.start = rip - disp;
    } else {
        // no symbols (a system or driver DLL): its module and offset
        char b[MAX_PATH + 32];
        HMODULE mod = nullptr;
        char path[MAX_PATH] = "";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(rip), &mod) &&
            GetModuleFileNameA(mod, path, sizeof path)) {
            const char* base = strrchr(path, '\\');
            snprintf(b, sizeof b, "%s+%llx", base ? base + 1 : path, (unsigned long long)(rip - u64(mod)));
        } else {
            snprintf(b, sizeof b, "?%llx", (unsigned long long)rip);
        }
        s.name = b;
    }
    return byRip.emplace(rip, std::move(s)).first->second;
}

// Library leaf functions are attributed to their caller too (the return address on the stack
// at the sample), e.g. "memmove <- rt::aramDma".
bool isLeafHelper(const std::string& n) {
    return n == "memmove" || n == "memcpy" || n == "memset" || n == "memcmp" || n.rfind("XXH", 0) == 0 ||
           n.rfind("NtWait", 0) == 0 || n.rfind("ZwWait", 0) == 0 || n.rfind("WaitFor", 0) == 0 ||
           n.rfind("SleepConditionVariable", 0) == 0 || n.rfind("RtlSleepConditionVariable", 0) == 0 ||
           n.find("SRWLock") != std::string::npos || n.rfind("_NLG", 0) == 0 || n.rfind("std::_Atomic", 0) == 0 ||
           n == "strchr" || n == "RtlRaiseStatus" || n.rfind("NtAlert", 0) == 0 ||
           // system calls (device I/O, registry, files): who made them
           n.rfind("Nt", 0) == 0 || n.rfind("Zw", 0) == 0 || n == "DeviceIoControl";
}

struct Chain {
    u64 f[6];
};
// One sampled thread's counts for the current report period.
struct ProfThread {
    const char* tag = "";  // "" (one thread, as before) or "game " / "GP " in front of each line
    std::unordered_map<u64, u32> hits;                                 // rip -> samples
    std::unordered_map<u64, std::unordered_map<u64, u32>> callers;     // rip -> return address -> hits
    std::unordered_map<u64, std::vector<Chain>> chains;                // rip -> caller chains (helpers only)
    u64 total = 0;
};

void report(ProfThread& pt, int secs) {
    const std::unordered_map<u64, u32>& hits = pt.hits;
    const u64 total = pt.total;
    const char* tag = pt.tag;
    auto& s_chains = pt.chains;
    std::lock_guard lock(s_symMu);
    std::unordered_map<std::string, u32> byName;
    for (auto& [rip, n] : hits) {
        const std::string& name = resolve(rip).name;
        if (isLeafHelper(name)) {
            if (auto it = s_chains.find(rip); it != s_chains.end()) {
                for (const Chain& ch : it->second) {
                    std::string label = name;
                    int shown = 0;
                    for (u64 f : ch.f) {
                        if (!f) break;
                        const std::string& fn = resolve(f).name;
                        if (isLeafHelper(fn)) continue;
                        label += " <- " + fn;
                        if (++shown == 4) break;
                    }
                    byName[label]++;
                }
                continue;
            }
        }
        byName[name] += n;
    }
    pt.callers.clear();
    s_chains.clear();
    // where the time goes, roughly: guest code, guest memory/FP helpers, graphics, waiting
    {
        u32 cat[6] = {};  // game, memory, graphics (bridge), wait, other, graphics (Aurora)
        // the bridge's per-draw path apart: onCommand's own time (its per-draw checks, inlined
        // helpers) vs. prepareArrays, prepareTextures and texture hashing (XXH*, by its caller)
        u32 onCmd = 0, arrays = 0, textures = 0, hashing = 0;
        for (auto& [name, n] : byName) {
            const auto has = [&name](const char* p) { return name.find(p) != std::string::npos; };
            if (name.rfind("XXH", 0) == 0) hashing += n;
            else if (has("gfx::") && has("prepareArrays")) arrays += n;
            else if (has("gfx::") && has("prepareTextures")) textures += n;
            else if (has("gfx::") && has("onCommand")) onCmd += n;
        }
        for (auto& [name, n] : byName) {
            const auto has = [&name](const char* p) { return name.find(p) != std::string::npos; };
            int c = 4;
            if (name.rfind("NtWait", 0) == 0 || name.rfind("ZwWait", 0) == 0 || name.rfind("WaitFor", 0) == 0 || has("idleWait")) c = 3;
            else if (name.rfind("rt::f_", 0) == 0) c = 0;
            else if (has("aurora::") || has("dawn") || has("wgpu")) c = 5;
            else if (has("gfx::") || has("gxFifo") || has("rt::gx") || name.rfind("XXH", 0) == 0 || has("cmdLength") || has("cpRun"))
                c = 2;
            else if (name.rfind("rt::rd", 0) == 0 || name.rfind("rt::wr", 0) == 0 || name.rfind("rt::psq", 0) == 0 || has("noteAccess") ||
                     has("tlb") || has("Tlb") || has("vm"))
                c = 1;
            cat[c] += n;
        }
        const double t = double(total ? total : 1) / 100.0;
        logf("prof", "%sgame code %.1f%%, memory/psq %.1f%%, graphics bridge %.1f%% + Aurora %.1f%%, waiting %.1f%%, other %.1f%%",
             tag, cat[0] / t, cat[1] / t, cat[2] / t, cat[5] / t, cat[3] / t, cat[4] / t);
        logf("prof", "%sbridge per draw: onCommand self %.1f%%, prepareArrays %.1f%%, prepareTextures %.1f%%, hashing %.1f%%",
             tag, onCmd / t, arrays / t, textures / t, hashing / t);
    }
    std::vector<std::pair<std::string, u32>> v(byName.begin(), byName.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("prof", "%s--- %llu samples over %d s (top functions, self time) ---", tag, (unsigned long long)total, secs);
    for (size_t i = 0; i < v.size() && i < 40; i++)
        logf("prof", "%s%5.1f%%  %s", tag, 100.0 * v[i].second / double(total ? total : 1), v[i].first.c_str());
    pt.hits.clear();
    pt.total = 0;
}

// Up to n return addresses from a stopped thread's context. A bad frame (code without unwind
// data, a stack that does not look like one) ends the walk instead of crashing.
__declspec(noinline) void unwind(const CONTEXT& start, u64* chain, int n) {
    CONTEXT uc = start;
    __try {
        for (int d = 0; d < n; d++) {
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(uc.Rip, &imageBase, nullptr);
            if (!fe) {  // leaf: the return address is on top of the stack
                uc.Rip = *reinterpret_cast<const DWORD64*>(uc.Rsp);
                uc.Rsp += 8;
            } else {
                void* handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, uc.Rip, fe, &uc, &handlerData, &establisher, nullptr);
            }
            if (!uc.Rip) break;
            chain[d] = uc.Rip;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The game thread's current function and up to n - 1 callers (nothing allocated while it is
// stopped: it may hold the heap's lock).
bool sampleStack(HANDLE thread, u64* chain, int n) {
    if (SuspendThread(thread) == DWORD(-1)) return false;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    const bool ok = GetThreadContext(thread, &ctx);
    if (ok) {
        chain[0] = ctx.Rip;
        unwind(ctx, chain + 1, n - 1);
    }
    ResumeThread(thread);
    return ok;
}

HANDLE gameThreadHandle() {
    static HANDLE h = [] {
        HANDLE t = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t, 0, FALSE, DUPLICATE_SAME_ACCESS);
        return t;
    }();
    return h;
}

// The GP thread's handle (profilerGpThread, from the GP thread itself; null until it starts)
std::atomic<HANDLE> s_gpThread{nullptr};

// --- stall reports ------------------------------------------------------------------------
std::atomic<u64> s_lastPresent{0};  // time base of the last presented frame (0: none yet)
constexpr int kStallDepth = 24;
struct StallSample {
    u64 f[kStallDepth];
};

void stallReport(const std::vector<StallSample>& samples, double ms, bool ongoing) {
    std::lock_guard lock(s_symMu);
    symInit();
    std::unordered_map<std::string, u32> byChain;
    for (const StallSample& s : samples) {
        std::string label;
        int shown = 0;
        for (int i = 0; i < kStallDepth && s.f[i]; i++) {
            const std::string& name = resolve(s.f[i]).name;
            if (i > 0 && isLeafHelper(name)) continue;
            if (!label.empty()) label += " <- ";
            label += name;
            if (++shown == 8) break;
        }
        byChain[label]++;
    }
    std::vector<std::pair<std::string, u32>> v(byChain.begin(), byChain.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("stall", "%s %.0f ms without a new frame (level %u); the game thread in %zu samples:",
         ongoing ? "still waiting:" : "frames again after", ms, stallLevel(), samples.size());
    for (size_t i = 0; i < v.size() && i < 4; i++)
        logf("stall", "  %3.0f%%  %s", 100.0 * v[i].second / double(samples.size()), v[i].first.c_str());
    // R2_STALL_DETAIL=1: also every function by the share of samples it is on the stack in
    // (inclusive: what a routine and the ones it calls took), the deepest 14 frames
    static const bool detail = envFlag("R2_STALL_DETAIL");
    if (!detail) return;
    std::unordered_map<std::string, u32> inclusive;
    for (const StallSample& s : samples) {
        std::vector<std::string> seen;
        for (int i = 0; i < kStallDepth && s.f[i]; i++) {
            const std::string& name = resolve(s.f[i]).name;
            if (std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
            seen.push_back(name);
            inclusive[name]++;
        }
    }
    std::vector<std::pair<std::string, u32>> w(inclusive.begin(), inclusive.end());
    std::sort(w.begin(), w.end(), [](auto& a, auto& b) { return a.second > b.second; });
    for (size_t i = 0; i < w.size() && i < 40; i++)
        logf("stall", "    incl %3.0f%%  %s", 100.0 * w[i].second / double(samples.size()), w[i].first.c_str());
}

#else
// Linux: no host stack samples (the stall is reported with its length and the level)
std::atomic<u64> s_lastPresent{0};
#endif

// A freeze capture: what the game is waiting for, written from the watchdog's own thread while no
// frame comes (F10 cannot reach the frozen game thread, and a frame dump needs frames).
// logs/freeze_<seconds since start>.txt: the event table, interrupts, the retrace.
void writeFreezeCapture(const char* why, double stalledMs) {
    const std::string dir = mods::userDir() + "/logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);  // (a fresh user folder has none yet)
    char name[96];
    snprintf(name, sizeof name, "/freeze_%.0f.txt", double(tbHostNow()) / double(kTbClock));
    const std::string path = dir + name;
    FILE* f = fopen(path.c_str(), "w");
    if (!f) {
        logf("stall", "freeze capture: cannot write %s", path.c_str());
        return;
    }
    fprintf(f, "Red Three freeze capture (%s): %.0f ms without a new frame, level %u\n", why, stalledMs, stallLevel());
    fprintf(f, "%s%s%s%s", eventsState().c_str(), hwState().c_str(), gxFifoState().c_str(), peState().c_str());
    // The game's threads (the OS's active-thread list at 0x800000DC, linked at +0x2FC): what each
    // waits on. State 1 ready, 2 running, 4 waiting (queue: the thread queue it sleeps on).
    fprintf(f, "guest threads (current %08X):\n", peekGuest32(0x800000E4));
    u32 t = peekGuest32(0x800000DC);
    for (int i = 0; t && i < 64; i++, t = peekGuest32(t + 0x2FC)) {
        fprintf(f, "  %08X state %u prio %u suspend %u queue %08X\n", t, peekGuest32(t + 0x2C8) >> 16,
                peekGuest32(t + 0x2D0), peekGuest32(t + 0x2CC), peekGuest32(t + 0x2DC));
    }
    fputs(diHistory().c_str(), f);
    fprintf(f, "The game thread's stacks are in the session log (the stall lines).\n");
    fclose(f);
    logf("stall", "freeze capture (%s) written to %s", why, path.c_str());
}

#ifdef _WIN32
void stallWatchdog(HANDLE thread) {
    // 250 ms without a frame (R2_STALL_MS=<ms>: another threshold, e.g. 100 for shorter hitches)
    static const u64 kStall = [] {
        const char* e = getenv("R2_STALL_MS");
        const double ms = e ? atof(e) : 250.0;
        return u64((ms >= 30.0 ? ms : 250.0) * double(kTbClock) / 1000.0);
    }();
    constexpr u64 kInterim = 10 * kTbClock;     // a longer one is reported every 10 s meanwhile
    for (;;) {
        Sleep(20);
        const u64 last = s_lastPresent.load(std::memory_order_relaxed);
        if (!last || tbHostNow() - last < kStall) continue;
        std::vector<StallSample> samples;
        u64 reported = last;
        bool captured = false;
        while (s_lastPresent.load(std::memory_order_relaxed) == last) {
            StallSample s{};
            if (sampleStack(thread, s.f, kStallDepth)) samples.push_back(s);
            static const bool detail = envFlag("R2_STALL_DETAIL");  // (every millisecond)
            Sleep(detail ? 1 : 5);
            const u64 now = tbHostNow();
            // F10 in a freeze (2 s without a frame), read from the keyboard directly while this
            // process's window is in front; and once by itself 10 s in (twice a session at most)
            if (!captured && now - last >= 2 * kTbClock) {
                static u32 autoCaptures = 0;
                DWORD pid = 0;
                if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &pid);
                const bool f10 = pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_F10) & 0x8000);
                if (f10 || (now - last >= kInterim && autoCaptures < 2)) {
                    if (!f10) autoCaptures++;
                    writeFreezeCapture(f10 ? "F10" : "10 s", double(now - last) * 1000.0 / double(kTbClock));
                    captured = true;
                }
            }
            if (now - reported >= kInterim && s_lastPresent.load(std::memory_order_relaxed) == last) {
                stallReport(samples, double(now - last) * 1000.0 / double(kTbClock), true);
                samples.clear();
                reported = now;
            }
        }
        const u64 next = s_lastPresent.load(std::memory_order_relaxed);
        if (!samples.empty()) stallReport(samples, double(next - last) * 1000.0 / double(kTbClock), false);
    }
}
#else
#ifdef __ANDROID__
// Android: the game runs and no frame has come at all (the reports below start with the first
// frame). Every 10 s the log says whether the game thread still reaches safepoints and where its
// last one was. The first emulator run of the desktop's APK (December 10) showed a black window
// for three minutes with nothing in the log: a game thread going round a loop and one that is
// held somewhere looked the same. A slow first start (a slow phone, shaders) can take more than
// 10 s to its first frame and is fine, so the freeze capture waits for a whole minute without one.
void noFirstFrame() {
    static u64 since = 0, reported = 0, safeAt = 0;
    static u32 lines = 0;
    const u64 safe = __atomic_load_n(&g_safepoints, __ATOMIC_RELAXED);
    if (!safe) return;  // (the launcher, the disc picker, shaders: the game has not started)
    const u64 now = tbHostNow();
    if (!since) since = reported = now, safeAt = safe;
    if (now - reported < 10 * kTbClock || lines >= 30) return;
    const u32 pc = g_lastSafepointPc, msr = g_lastSafepointMsr;
    logf("stall", "no frame yet, %.0f s after the game started: %llu safepoints in the last %.0f s, the last at guest pc %08X "
                  "with interrupts %s (none: the game thread is held; many at one pc: it goes round a loop there; "
                  "a slow first start can take this long)",
         double(now - since) / double(kTbClock), (unsigned long long)(safe - safeAt), double(now - reported) / double(kTbClock), pc,
         (msr & 0x8000) ? "on" : "off");
    lines++;
    static bool captured = false;
    if (!captured && now - since >= 60 * kTbClock) {
        captured = true;
        writeFreezeCapture("no first frame for a minute", double(now - since) * 1000.0 / double(kTbClock));
    }
    reported = now;
    safeAt = safe;
}
#endif
void stallWatchdog() {
    constexpr u64 kStall = kTbClock / 4, kInterim = 10 * kTbClock;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
#ifdef __ANDROID__
        if (hostBackgroundPark()) continue;  // (in the background, no frames are due)
        if (!s_lastPresent.load(std::memory_order_relaxed)) noFirstFrame();
#endif
        const u64 last = s_lastPresent.load(std::memory_order_relaxed);
        if (!last || tbHostNow() - last < kStall) continue;
        u64 reported = last;
        bool captured = false;
        while (s_lastPresent.load(std::memory_order_relaxed) == last) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
#ifdef __ANDROID__
            hostBackgroundPark();
#endif
            const u64 now = tbHostNow();
            static u32 autoCaptures = 0;
            if (!captured && now - last >= kInterim && autoCaptures < 2) {
                autoCaptures++;
                writeFreezeCapture("10 s", double(now - last) * 1000.0 / double(kTbClock));
                captured = true;
            }
            if (now - reported >= kInterim && s_lastPresent.load(std::memory_order_relaxed) == last) {
                logf("stall", "still waiting: %.0f ms without a new frame (level %u)", double(now - last) * 1000.0 / double(kTbClock),
                     stallLevel());
                reported = now;
            }
        }
        const u64 next = s_lastPresent.load(std::memory_order_relaxed);
        logf("stall", "frames again after %.0f ms without a new frame (level %u; idle skip so far %.0f ms)",
             double(next - last) * 1000.0 / double(kTbClock), stallLevel(), double(g_warpTb) * 1000.0 / double(kTbClock));
    }
}
#endif

// --- the 30-second perf line ---------------------------------------------------------------
struct PerfWindow {
    u64 start = 0, last = 0, frames = 0, slow = 0, longest = 0, draws = 0, idleAtStart = 0, present = 0;
    u64 gpExec = 0, gpSync = 0, gpJob = 0, gpKicksReg = 0, gpKicksBurst = 0, gpWait = 0;  // (GpPerf, gx_fifo.h)
    u64 timerCpuAtStart = 0, lateAtStart = 0, lateNAtStart = 0;  // (events.cpp timer thread, hw.cpp onVi)
};
PerfWindow s_perf;

}  // namespace

u64 g_idleTb = 0;  // events.cpp idleWait: time the game thread spent waiting for the next event

void diagStart() {
#ifdef _WIN32
    std::thread(stallWatchdog, gameThreadHandle()).detach();
#else
    std::thread(stallWatchdog).detach();
#endif
}

u64 diagLastPresentTb() { return s_lastPresent.load(std::memory_order_relaxed); }

// Benchmark CSV (R2_BENCH_CSV=<file>, test only): one line a presented frame - retrace count,
// host time since the previous frame, the game thread's busy part of it (not waiting for an
// event), the time spent presenting, and draws. Summarize with tools/bench/summarize.py.
// The gp_* columns are the GP's share (gx_fifo.h GpPerf): the *_us ones only with R2_GP_PERF=1
// (0 otherwise), the counts always. gp_readsync_us is outside gp_exec_us (the CPU reading the
// GP's status); gp_sync_us and gp_job_us are inside it. vi_late_us: how late the retraces since
// the previous frame fired, on average (hw.cpp onVi); timer_cpu_us: CPU time the event timer
// thread used since the previous frame (events.cpp; R2_TIMER_SPIN_US).
extern bool g_benchCsv;     // events.cpp: R2_BENCH_CSV set
extern u64 g_idleByEv[];    // events.cpp: idle time by the event waited for
extern std::atomic<u64> g_viLateTotTb, g_viLateN, g_viLatePeakTb;  // hw.cpp onVi: retrace lateness
static void benchCsv(u32 draws, u64 presentTb, u64 now, const GpPerf& gp) {
    static FILE* f = [] {
        const char* p = getenv("R2_BENCH_CSV");
        FILE* fp = p && *p ? fopen(p, "w") : nullptr;
        if (fp) fputs("retrace,host_s,frame_us,busy_us,present_us,draws,idle_vi_us,idle_ai_us,idle_dsp_us,idle_di_us,idle_aram_us,idle_other_us,idle_dec_us,idle_si_us,idle_exi_us,"
                  "gp_exec_us,gp_sync_us,gp_job_us,gp_handoff_us,gp_readsync_us,gp_kicks_reg,gp_kicks_burst,gp_bytes_reg,"
                  "gp_bytes_burst,gp_syncs,gp_readsyncs,gp_jobs,gp_wait_us,gp_stops_waited,gp_stops_hold,gp_stops_settle,"
                  "gp_stops_settleheld,gp_stops_hold_cpw,gp_jobmain_us,gp_kicks_skipped,gp_bp_ahead,gp_bp_ahead_held,gp_runs_nostop,gp_runs_fallback,vi_late_us,timer_cpu_us\n", fp);
        return fp;
    }();
    if (!f) return;
    static u64 last = 0, lastIdle = 0, first = 0, lastLate = 0, lastLateN = 0, lastTimerCpu = 0;
    if (!first) first = now;
    const u64 lateTot = g_viLateTotTb.load(std::memory_order_relaxed), lateN = g_viLateN.load(std::memory_order_relaxed);
    const u64 timerCpu = timerThreadCpuUs();
    if (last) {
        const double us = 1e6 / double(kTbClock);
        const u64 frame = now - last, idle = g_idleTb - lastIdle;
        static u64 lastEv[EV_COUNT] = {};
        u64 d[EV_COUNT];
        for (int i = 0; i < EV_COUNT; i++) d[i] = g_idleByEv[i] - lastEv[i], lastEv[i] = g_idleByEv[i];
        const u64 other = d[EV_DEC] + d[EV_SI] + d[EV_EXI0] + d[EV_EXI1] + d[EV_EXI2];
        fprintf(f, "%u,%.3f,%.0f,%.0f,%.0f,%u,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%u,%u,%llu,%llu,%u,%u,%u,%.0f,%u,%u,%u,%u,%u,%.0f,%u,%u,%u,%u,%u,%.0f,%llu\n", viRetraceCount(),
                double(now - first) / double(kTbClock), double(frame) * us, double(frame > idle ? frame - idle : 0) * us,
                double(presentTb) * us, draws, double(d[EV_VI]) * us, double(d[EV_AI]) * us, double(d[EV_DSP]) * us,
                double(d[EV_DI]) * us, double(d[EV_ARAM]) * us, double(other) * us, double(d[EV_DEC]) * us, double(d[EV_SI]) * us,
                double(d[EV_EXI0] + d[EV_EXI1] + d[EV_EXI2]) * us, double(gp.execTb) * us, double(gp.syncTb) * us,
                double(gp.jobTb) * us, double(gp.handoffTb) * us, double(gp.readSyncTb) * us, gp.kicksReg, gp.kicksBurst,
                (unsigned long long)gp.bytesReg, (unsigned long long)gp.bytesBurst, gp.syncs, gp.readSyncs, gp.jobs,
                double(gp.waitTb) * us, gp.stopsWaited, gp.stopsHold, gp.stopsSettle, gp.stopsSettleHeld, gp.stopsHoldCpw,
                double(gp.jobMainTb) * us, gp.kicksSkipped, gp.bpAhead, gp.bpAheadHeld, gp.runsNoStop, gp.runsFallback,
                lateN > lastLateN ? double(lateTot - lastLate) * us / double(lateN - lastLateN) : 0.0,
                (unsigned long long)(timerCpu - lastTimerCpu));
        static u32 n = 0;
        if (++n % 120 == 0) fflush(f);
    }
    last = now, lastIdle = g_idleTb, lastLate = lateTot, lastLateN = lateN, lastTimerCpu = timerCpu;
}

void diagFramePresented(u32 draws, u64 presentTb) {
    const u64 now = tbHostNow();
    s_lastPresent.store(now, std::memory_order_relaxed);
    const GpPerf gp = gpPerfTake();
    benchCsv(draws, presentTb, now, gp);
    vmStatsFrame();  // (R2_VM_STATS)
    PerfWindow& w = s_perf;
    if (!w.start) {
        w.start = w.last = now;
        w.idleAtStart = g_idleTb;
        w.timerCpuAtStart = timerThreadCpuUs();
        w.lateAtStart = g_viLateTotTb.load(std::memory_order_relaxed), w.lateNAtStart = g_viLateN.load(std::memory_order_relaxed);
        g_viLatePeakTb.store(0, std::memory_order_relaxed);
        return;
    }
    const u64 interval = now - w.last, period = u64(double(kTbClock) / viRate());
    w.last = now;
    w.frames++;
    if (interval > period + period / 2) w.slow++;
    w.longest = std::max(w.longest, interval);
    w.draws += draws;
    w.present += presentTb;
    w.gpExec += gp.execTb, w.gpSync += gp.syncTb + gp.readSyncTb, w.gpJob += gp.jobTb;
    w.gpKicksReg += gp.kicksReg, w.gpKicksBurst += gp.kicksBurst, w.gpWait += gp.waitTb;
    if (now - w.start < 30 * kTbClock) return;
    const double secs = double(now - w.start) / double(kTbClock);
    const double busy = 100.0 * (1.0 - double(g_idleTb - w.idleAtStart) / double(now - w.start));
    const double perFrame = 1000.0 / double(kTbClock) / double(std::max<u64>(w.frames, 1));
    char gpText[160];
    if (gpPerfTimers())
        snprintf(gpText, sizeof gpText, ", GP %.2f ms/frame (Aurora waits %.2f, main jobs %.2f, game waited %.2f), %llu+%llu kicks/frame",
                 double(w.gpExec) * perFrame, double(w.gpSync) * perFrame, double(w.gpJob) * perFrame, double(w.gpWait) * perFrame,
                 (unsigned long long)(w.gpKicksReg / std::max<u64>(w.frames, 1)),
                 (unsigned long long)(w.gpKicksBurst / std::max<u64>(w.frames, 1)));
    else
        snprintf(gpText, sizeof gpText, ", GP %llu+%llu kicks/frame", (unsigned long long)(w.gpKicksReg / std::max<u64>(w.frames, 1)),
                 (unsigned long long)(w.gpKicksBurst / std::max<u64>(w.frames, 1)));
    // the event timer thread's CPU time and how late retraces fired (R2_TIMER_SPIN_US)
    char timerText[128];
    {
        const u64 cpu = timerThreadCpuUs(), lateTot = g_viLateTotTb.load(std::memory_order_relaxed),
                  lateN = g_viLateN.load(std::memory_order_relaxed), peak = g_viLatePeakTb.exchange(0, std::memory_order_relaxed);
        snprintf(timerText, sizeof timerText, ", timer thread %.1f ms/s CPU, retraces late avg %.3f ms max %.2f ms",
                 double(cpu - w.timerCpuAtStart) / 1000.0 / secs,
                 lateN > w.lateNAtStart ? double(lateTot - w.lateAtStart) * 1000.0 / double(kTbClock) / double(lateN - w.lateNAtStart) : 0.0,
                 double(peak) * 1000.0 / double(kTbClock));
    }
    logf("perf", "%.0f s: %.1f fps at %.0f Hz, %llu frames over %.1f ms, longest %.0f ms, %llu draws/frame, game thread "
                 "busy %.0f%% (presenting %.1f ms/frame), level %u, %s%s%s%s",
         secs, double(w.frames) / secs, viRate(), (unsigned long long)w.slow, 1500.0 / viRate(),
         double(w.longest) * 1000.0 / double(kTbClock), (unsigned long long)(w.draws / std::max<u64>(w.frames, 1)),
         std::clamp(busy, 0.0, 100.0), double(w.present) * 1000.0 / double(kTbClock) / double(std::max<u64>(w.frames, 1)),
         stallLevel(), audio::perfText().c_str(), gpText, timerText, vmStatsText().c_str());
    w = PerfWindow{};
    w.start = w.last = now;
    w.idleAtStart = g_idleTb;
    w.timerCpuAtStart = timerThreadCpuUs();
    w.lateAtStart = g_viLateTotTb.load(std::memory_order_relaxed), w.lateNAtStart = g_viLateN.load(std::memory_order_relaxed);
}

// R2_PROFILE_THREAD (read once): 1 game (default), 2 GP, 3 both
static int profileThreads() {
    static const int m = [] {
        const char* e = getenv("R2_PROFILE_THREAD");
        if (!e || !*e || !strcmp(e, "game")) return 1;
        if (!strcmp(e, "gp")) return 2;
        if (!strcmp(e, "both")) return 3;
        logf("prof", "R2_PROFILE_THREAD=%s not known (game, gp or both): game", e);
        return 1;
    }();
    return m;
}

// gx_fifo.cpp gpThreadMain, on the GP thread as it starts: its handle for the profiler.
void profilerGpThread() {
#ifdef _WIN32
    if (!(profileThreads() & 2)) return;
    const char* env = getenv("R2_PROFILE");
    if (!env || !*env) return;
    HANDLE t = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t, 0, FALSE, DUPLICATE_SAME_ACCESS))
        s_gpThread.store(t, std::memory_order_release);
#endif
}

void profilerStart() {
    const char* env = getenv("R2_PROFILE");
    if (!env || !*env) return;
#ifndef _WIN32
    logf("prof", "R2_PROFILE: the sampling profiler is Windows-only");
    return;
#else
    const int secs = atoi(env) > 0 ? atoi(env) : 5;
    const int which = profileThreads();
    HANDLE target = gameThreadHandle();
    std::thread([target, secs, which] {
        {
            std::lock_guard lock(s_symMu);
            symInit();
        }
        // [0] the game thread, [1] the GP thread (its handle appears once it has started)
        ProfThread pts[2];
        if (which == 3) pts[0].tag = "game ", pts[1].tag = "GP ";
        else if (which == 2) pts[1].tag = "GP ";
        ULONGLONG next = GetTickCount64() + ULONGLONG(secs) * 1000;
        for (;;) {
            Sleep(1);
            for (int k = 0; k < 2; k++) {
                if (!(which & (1 << k))) continue;
                HANDLE h = k == 0 ? target : s_gpThread.load(std::memory_order_acquire);
                if (!h) continue;  // (no GP thread yet, or none at this level)
                ProfThread& pt = pts[k];
                // Caller chain while the thread is stopped: RtlVirtualUnwind needs no allocation.
                u64 chain[7] = {};
                const bool ok = sampleStack(h, chain, 7);
                if (ok) {  // resolve only after resuming (sampleStack did): symbol lookup allocates
                    pt.hits[chain[0]]++;
                    // the first caller outside the helper (memmove's own frames are skipped in report)
                    pt.callers[chain[0]][chain[1]]++;
                    pt.chains[chain[0]].push_back({chain[1], chain[2], chain[3], chain[4], chain[5], chain[6]});
                    pt.total++;
                }
            }
            if (GetTickCount64() >= next) {
                for (int k = 0; k < 2; k++) {
                    if (!(which & (1 << k))) continue;
                    if (k == 1 && !pts[1].total) {
                        logf("prof", "GP --- no samples over %d s (no GP thread: R2_PERF_GPTHREAD off or not started) ---", secs);
                        continue;
                    }
                    report(pts[k], secs);
                }
                next += ULONGLONG(secs) * 1000;
            }
        }
    }).detach();
    logf("prof", "sampling every 1 ms, report every %d s%s", secs,
         which == 3 ? " (game and GP threads)" : which == 2 ? " (GP thread)" : "");
#endif
}

}  // namespace rt
