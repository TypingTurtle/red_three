// Sampling profiler (R2_PROFILE=<seconds>): samples the instruction pointer of the guest's
// host thread (all guest threads are fibers on it) about once a millisecond and, every
// <seconds>, logs the hottest host functions - generated f_XXXXXXXX and runtime code alike -
// resolved from the PDB through DbgHelp.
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
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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

std::unordered_map<u64, std::unordered_map<u64, u32>> s_callers;  // rip -> return address -> hits
struct Chain {
    u64 f[6];
};
std::unordered_map<u64, std::vector<Chain>> s_chains;  // rip -> caller chains (helpers only)

void report(const std::unordered_map<u64, u32>& hits, u64 total, int secs) {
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
    s_callers.clear();
    s_chains.clear();
    // where the time goes, roughly: guest code, guest memory/FP helpers, graphics, waiting
    {
        u32 cat[6] = {};  // game, memory, graphics (bridge), wait, other, graphics (Aurora)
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
        logf("prof", "game code %.1f%%, memory/psq %.1f%%, graphics bridge %.1f%% + Aurora %.1f%%, waiting %.1f%%, other %.1f%%",
             cat[0] / t, cat[1] / t, cat[2] / t, cat[5] / t, cat[3] / t, cat[4] / t);
    }
    std::vector<std::pair<std::string, u32>> v(byName.begin(), byName.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("prof", "--- %llu samples over %d s (top functions, self time) ---", (unsigned long long)total, secs);
    for (size_t i = 0; i < v.size() && i < 40; i++)
        logf("prof", "%5.1f%%  %s", 100.0 * v[i].second / double(total ? total : 1), v[i].first.c_str());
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
void stallWatchdog() {
    constexpr u64 kStall = kTbClock / 4, kInterim = 10 * kTbClock;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const u64 last = s_lastPresent.load(std::memory_order_relaxed);
        if (!last || tbHostNow() - last < kStall) continue;
        u64 reported = last;
        bool captured = false;
        while (s_lastPresent.load(std::memory_order_relaxed) == last) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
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
extern bool g_benchCsv;     // events.cpp: R2_BENCH_CSV set
extern u64 g_idleByEv[];    // events.cpp: idle time by the event waited for
static void benchCsv(u32 draws, u64 presentTb, u64 now) {
    static FILE* f = [] {
        const char* p = getenv("R2_BENCH_CSV");
        FILE* fp = p && *p ? fopen(p, "w") : nullptr;
        if (fp) fputs("retrace,host_s,frame_us,busy_us,present_us,draws,idle_vi_us,idle_ai_us,idle_dsp_us,idle_di_us,idle_aram_us,idle_other_us,idle_dec_us,idle_si_us,idle_exi_us\n", fp);
        return fp;
    }();
    if (!f) return;
    static u64 last = 0, lastIdle = 0, first = 0;
    if (!first) first = now;
    if (last) {
        const double us = 1e6 / double(kTbClock);
        const u64 frame = now - last, idle = g_idleTb - lastIdle;
        static u64 lastEv[EV_COUNT] = {};
        u64 d[EV_COUNT];
        for (int i = 0; i < EV_COUNT; i++) d[i] = g_idleByEv[i] - lastEv[i], lastEv[i] = g_idleByEv[i];
        const u64 other = d[EV_DEC] + d[EV_SI] + d[EV_EXI0] + d[EV_EXI1] + d[EV_EXI2];
        fprintf(f, "%u,%.3f,%.0f,%.0f,%.0f,%u,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f\n", viRetraceCount(),
                double(now - first) / double(kTbClock), double(frame) * us, double(frame > idle ? frame - idle : 0) * us,
                double(presentTb) * us, draws, double(d[EV_VI]) * us, double(d[EV_AI]) * us, double(d[EV_DSP]) * us,
                double(d[EV_DI]) * us, double(d[EV_ARAM]) * us, double(other) * us, double(d[EV_DEC]) * us, double(d[EV_SI]) * us,
                double(d[EV_EXI0] + d[EV_EXI1] + d[EV_EXI2]) * us);
        static u32 n = 0;
        if (++n % 120 == 0) fflush(f);
    }
    last = now, lastIdle = g_idleTb;
}

void diagFramePresented(u32 draws, u64 presentTb) {
    const u64 now = tbHostNow();
    s_lastPresent.store(now, std::memory_order_relaxed);
    benchCsv(draws, presentTb, now);
    PerfWindow& w = s_perf;
    if (!w.start) {
        w.start = w.last = now;
        w.idleAtStart = g_idleTb;
        return;
    }
    const u64 interval = now - w.last, period = u64(double(kTbClock) / viRate());
    w.last = now;
    w.frames++;
    if (interval > period + period / 2) w.slow++;
    w.longest = std::max(w.longest, interval);
    w.draws += draws;
    w.present += presentTb;
    if (now - w.start < 30 * kTbClock) return;
    const double secs = double(now - w.start) / double(kTbClock);
    const double busy = 100.0 * (1.0 - double(g_idleTb - w.idleAtStart) / double(now - w.start));
    logf("perf", "%.0f s: %.1f fps at %.0f Hz, %llu frames over %.1f ms, longest %.0f ms, %llu draws/frame, game thread "
                 "busy %.0f%% (presenting %.1f ms/frame), level %u, %s",
         secs, double(w.frames) / secs, viRate(), (unsigned long long)w.slow, 1500.0 / viRate(),
         double(w.longest) * 1000.0 / double(kTbClock), (unsigned long long)(w.draws / std::max<u64>(w.frames, 1)),
         std::clamp(busy, 0.0, 100.0), double(w.present) * 1000.0 / double(kTbClock) / double(std::max<u64>(w.frames, 1)),
         stallLevel(), audio::perfText().c_str());
    w = PerfWindow{};
    w.start = w.last = now;
    w.idleAtStart = g_idleTb;
}

void profilerStart() {
    const char* env = getenv("R2_PROFILE");
    if (!env || !*env) return;
#ifndef _WIN32
    logf("prof", "R2_PROFILE: the sampling profiler is Windows-only");
    return;
#else
    const int secs = atoi(env) > 0 ? atoi(env) : 5;
    HANDLE target = gameThreadHandle();
    std::thread([target, secs] {
        {
            std::lock_guard lock(s_symMu);
            symInit();
        }
        std::unordered_map<u64, u32> hits;
        u64 total = 0;
        ULONGLONG next = GetTickCount64() + ULONGLONG(secs) * 1000;
        for (;;) {
            Sleep(1);
            // Caller chain while the thread is stopped: RtlVirtualUnwind needs no allocation.
            u64 chain[7] = {};
            const bool ok = sampleStack(target, chain, 7);
            if (ok) {  // resolve only after resuming (sampleStack did): symbol lookup allocates
                hits[chain[0]]++;
                // the first caller outside the helper (memmove's own frames are skipped in report)
                s_callers[chain[0]][chain[1]]++;
                s_chains[chain[0]].push_back({chain[1], chain[2], chain[3], chain[4], chain[5], chain[6]});
                total++;
            }
            if (GetTickCount64() >= next) {
                report(hits, total, secs);
                hits.clear();
                total = 0;
                next += ULONGLONG(secs) * 1000;
            }
        }
    }).detach();
    logf("prof", "sampling every 1 ms, report every %d s", secs);
#endif
}

}  // namespace rt
