// Guest time base, decrementer and timed device events.
//
// Device state is only touched on the guest thread. A host timer thread sleeps (on a
// high-resolution waitable timer) until the earliest scheduled event and then raises
// g_irqPending; the guest polls it at loop
// back-edges (safepoint), runs due events there and takes interrupts if enabled.
#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#else
#include <pthread.h>
#include <sys/prctl.h>
#include <time.h>
#include <condition_variable>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "runtime.h"
#include "hw/gx_fifo.h"
#include "settings.h"

namespace rt {

void (*g_eventHandlers[EV_COUNT])() = {};
u64 g_timerFlags = 0;  // times the timer thread raised g_irqPending (R2_GX_LOG)
volatile u32 g_irqLine = 0;

namespace {
#ifdef _WIN32
LARGE_INTEGER s_qpcFreq, s_qpcStart;
#else
timespec s_start{};
#endif
u64 s_due[EV_COUNT];  // 0 = not scheduled
std::mutex s_mu;
std::atomic<u64> s_earliest{~0ull};
// Idle skip (idleWait): time the guest clock was moved ahead of the host's
std::atomic<u64> s_warp{0};

u64 s_decBaseTb = 0;
u32 s_decValue = 0;
bool s_decPending = false;

void recomputeEarliest() {
    u64 e = ~0ull;
    for (u64 d : s_due)
        if (d && d < e) e = d;
    s_earliest = e;
}

// The timer thread sleeps on a high-resolution waitable timer. Ordinary sleeps (condition
// variables, Sleep) follow the system tick, and Windows 11 ignores timeBeginPeriod(1) for
// processes without a visible window (headless runs, windows behind others): retraces then
// fired a 15.6 ms tick late while the game idled waiting for them (the intro ran at ~1/3 speed).
#ifdef _WIN32
HANDLE s_timer = nullptr;   // high-resolution waitable timer
HANDLE s_wakeEv = nullptr;  // schedule() changed the earliest event
HANDLE s_guestEv = nullptr; // g_irqPending was raised (wakes an idle guest)

void wakeTimer() {
    if (s_wakeEv) SetEvent(s_wakeEv);
}
void signalGuest() { SetEvent(s_guestEv); }
void waitGuest(u32 ms) { WaitForSingleObject(s_guestEv, ms); }
void cpuRelax() { YieldProcessor(); }

void sleepUs(u64 us, bool wakeable) {
    LARGE_INTEGER due;
    due.QuadPart = -LONGLONG(us * 10);  // relative, 100 ns units
    const bool armed = SetWaitableTimer(s_timer, &due, 0, nullptr, nullptr, FALSE) != 0;
    HANDLE hs[2] = {s_timer, s_wakeEv};
    // Never without a limit: a high-resolution timer that did not fire left this thread asleep
    // for good (a 1.9 ms timer, a dump taken minutes later): no event ran again, the game waited
    // for a retrace forever (Hoth, 2026-11-24). The limit only matters when the timer fails.
    const DWORD limitMs = DWORD(us / 1000) + 5;
    if (WaitForMultipleObjects(wakeable ? 2 : 1, hs, FALSE, limitMs) == WAIT_TIMEOUT) [[unlikely]] {
        static u32 misses = 0;
        if (misses++ < 5)
            logf("events", "the event timer did not fire (%llu us, armed %d, error %lu); woke after %lu ms instead",
                 (unsigned long long)us, armed, armed ? 0ul : GetLastError(), limitMs);
    }
}
#else
// Linux: auto-reset events from a mutex and a condition variable; the timer thread asks for a
// 1 us timer slack (the default 50 us would make every retrace late by that much).
#ifdef __ANDROID__
// Android: on a CLOCK_MONOTONIC condition variable. libc++ built for API 29 times cv.wait_for on
// the wall clock: a clock change (network time) mid-wait stalled the timer thread and the game.
struct Event {
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv;
    bool set = false;
    Event() {
        pthread_condattr_t a;
        pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&cv, &a);
        pthread_condattr_destroy(&a);
    }
    void signal() {
        pthread_mutex_lock(&m);
        set = true;
        pthread_mutex_unlock(&m);
        pthread_cond_signal(&cv);
    }
    void wait(u64 us) {
        timespec d;
        clock_gettime(CLOCK_MONOTONIC, &d);
        d.tv_sec += time_t(us / 1000000);
        d.tv_nsec += long(us % 1000000) * 1000;
        if (d.tv_nsec >= 1000000000) {
            d.tv_sec++;
            d.tv_nsec -= 1000000000;
        }
        pthread_mutex_lock(&m);
        while (!set)
            if (pthread_cond_timedwait(&cv, &m, &d) != 0) break;  // (ETIMEDOUT)
        set = false;
        pthread_mutex_unlock(&m);
    }
};
#else
struct Event {
    std::mutex m;
    std::condition_variable cv;
    bool set = false;
    void signal() {
        {
            std::lock_guard lk(m);
            set = true;
        }
        cv.notify_one();
    }
    void wait(u64 us) {
        std::unique_lock lk(m);
        cv.wait_for(lk, std::chrono::microseconds(us), [this] { return set; });
        set = false;
    }
};
#endif
Event s_wakeEv, s_guestEv;
void wakeTimer() { s_wakeEv.signal(); }
void signalGuest() { s_guestEv.signal(); }
void waitGuest(u32 ms) { s_guestEv.wait(u64(ms) * 1000); }
#if defined(__aarch64__)
void cpuRelax() { asm volatile("yield"); }
#else
void cpuRelax() { __builtin_ia32_pause(); }
#endif

void sleepUs(u64 us, bool wakeable) {
    if (wakeable) {
        s_wakeEv.wait(us);
        return;
    }
    timespec ts{time_t(us / 1000000), long(us % 1000000) * 1000};
    while (nanosleep(&ts, &ts) != 0) {
    }
}
#endif

void raisePending() {
    // Sequentially consistent (an xchg on x86, once per wake): ordered after the mail a GP thread
    // posted just before, against the safepoint's clear-then-check (threads.cpp safepoint).
    __atomic_store_n(&g_irqPending, 1u, __ATOMIC_SEQ_CST);
    signalGuest();
}

// R2_TIMER_SPIN_US=<us> (test): how long before an event the timer thread stops sleeping and
// spins. Waits longer than twice this sleep until <us> before the event, shorter ones are pure
// spin. Default 150 (sleep when more than 300 us away), the long-standing behavior.
u64 timerSpinUs() {
    static const u64 us = [] {
        const char* e = getenv("R2_TIMER_SPIN_US");
        if (!e || !*e) return u64(150);
        char* end = nullptr;
        const long v = strtol(e, &end, 10);
        return u64(end != e && v >= 0 ? (v > 5000 ? 5000 : v) : 150);
    }();
    return us;
}

#ifdef __ANDROID__
// The app in the background (hostBackground): helper threads park in hostBackgroundPark, and
// the guest clock stands still (tbNow) so nothing is overdue on return. Android only (its
// lifecycle watch, main.cpp): elsewhere none of this exists, as in 0.3.2.
std::atomic<bool> s_bg{false};
std::mutex s_bgMu;
std::condition_variable s_bgCv;
// (a seqlock: s_bgGen odd while in the background, changed after the stores below)
std::atomic<u64> s_bgGen{0};
std::atomic<u64> s_frozenTb{0};  // in the background: tbNow's value less the warp
std::atomic<u64> s_bgNs{0};      // time spent in the background, left out of tbNow
u64 s_bgStartNs = 0;
#endif

// The timer thread's own CPU time (timerThreadCpuUs), for the perf line and the bench CSV.
#ifdef _WIN32
std::atomic<HANDLE> s_timerThread{nullptr};
#else
std::atomic<bool> s_timerClockSet{false};
clockid_t s_timerClock{};
#endif

void timerThread() {
#ifdef _WIN32
    {
        HANDLE t = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t, 0, FALSE, DUPLICATE_SAME_ACCESS))
            s_timerThread.store(t, std::memory_order_release);
    }
#else
    if (pthread_getcpuclockid(pthread_self(), &s_timerClock) == 0) s_timerClockSet.store(true, std::memory_order_release);
#endif
    const u64 spinUs = timerSpinUs();
    if (spinUs != 150) logf("events", "R2_TIMER_SPIN_US=%llu: the timer thread sleeps until %llu us before an event, then spins",
                            (unsigned long long)spinUs, (unsigned long long)spinUs);
    for (;;) {
#ifdef __ANDROID__
        if (hostBackgroundPark()) continue;  // (only Android goes to the background: hostBackground)
#endif
        const u64 e = s_earliest.load();
        const u64 now = tbNow();
        if (e <= now) {
            raisePending();
            g_timerFlags++;
            // the guest runs the event at its next safepoint (and reschedules); check again soon,
            // or as soon as it schedules something earlier. (Not wakeable, this sleep - about
            // half a millisecond on Windows - came after every event: Rebel Strike streams its
            // texture pool in thousands of 4 KiB disc reads, each waiting for the last one's
            // completion event, and the picture held still for half a second at a time.)
            sleepUs(200, true);
            continue;
        }
        if (e == ~0ull) {
            sleepUs(50000, true);
            continue;
        }
        const u64 waitUs = (e - now) * 1000000 / kTbClock;
        if (waitUs > 2 * spinUs) sleepUs(waitUs - spinUs, true);  // wake a little early, then spin
        else
#ifdef __ANDROID__
            while (tbNow() < e && s_earliest.load() == e && !s_bg.load(std::memory_order_relaxed)) cpuRelax();
#else
            while (tbNow() < e && s_earliest.load() == e) cpuRelax();  // (the loop as in 0.3.2: Windows' profile)
#endif
    }
}
}  // namespace

#ifdef _WIN32
u64 tbNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const u64 d = u64(t.QuadPart - s_qpcStart.QuadPart);
    const u64 f = u64(s_qpcFreq.QuadPart);
    return (d / f) * kTbClock + (d % f) * kTbClock / f + s_warp.load(std::memory_order_relaxed);
}

void eventsInit() {
    QueryPerformanceFrequency(&s_qpcFreq);
    QueryPerformanceCounter(&s_qpcStart);
    timeBeginPeriod(1);
    s_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!s_timer) s_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);  // before Windows 10 1803
    s_wakeEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    s_guestEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(timerThread).detach();
}
#else
namespace {
u64 hostNs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return u64(t.tv_sec - s_start.tv_sec) * 1000000000ull + u64(t.tv_nsec) - u64(s_start.tv_nsec);
}
u64 tbOfNs(u64 ns) { return (ns / 1000000000ull) * kTbClock + (ns % 1000000000ull) * kTbClock / 1000000000ull; }
}  // namespace

u64 tbNow() {
#ifdef __ANDROID__
    for (;;) {
        const u64 g = s_bgGen.load(std::memory_order_acquire);
        if (g & 1) return s_frozenTb.load(std::memory_order_acquire) + s_warp.load(std::memory_order_relaxed);
        const u64 ns = hostNs() - s_bgNs.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s_bgGen.load(std::memory_order_relaxed) == g) return tbOfNs(ns) + s_warp.load(std::memory_order_relaxed);
    }
#else
    return tbOfNs(hostNs()) + s_warp.load(std::memory_order_relaxed);
#endif
}

void eventsInit() {
    clock_gettime(CLOCK_MONOTONIC, &s_start);
#ifdef __ANDROID__
    // What a clock read costs on this device, for the log. Everything the game times goes through
    // tbNow: with a fast clock (the kernel answers without a system call) a read takes well under
    // 100 ns. An emulator or a kernel whose clock source needs a system call or a trip to the
    // hypervisor takes microseconds, and the SDK's AI clock measurement at boot (hw.cpp
    // aiProbeCount) only passes when a handful of reads fit into 7 us.
    {
        // (the slowest of the reads too: on an idle process the average can understate what a
        // read costs later, beside the timer thread)
        constexpr int kReads = 256;
        timespec a{}, b{}, prev{}, t{}, res{};
        double slowest = 0.0;
        clock_gettime(CLOCK_MONOTONIC, &a);
        prev = a;
        for (int i = 0; i < kReads; i++) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            const double d = double(t.tv_sec - prev.tv_sec) * 1e9 + double(t.tv_nsec - prev.tv_nsec);
            if (d > slowest) slowest = d;
            prev = t;
        }
        clock_gettime(CLOCK_MONOTONIC, &b);
        clock_getres(CLOCK_MONOTONIC, &res);
        const double ns = (double(b.tv_sec - a.tv_sec) * 1e9 + double(b.tv_nsec - a.tv_nsec)) / double(kReads);
        logf("clock", "a clock read takes %.0f ns here, the slowest of %d %.0f ns (resolution %ld ns)%s", ns, kReads, slowest,
             long(res.tv_nsec), ns >= 500.0 ? ": slow, the game's own time measurements will read long" : "");
    }
#endif
    std::thread([] {
        prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
        timerThread();
    }).detach();
}
#endif

void schedule(int id, u64 at) {
    if (!at) at = 1;
    bool dueNow;
    {
        std::lock_guard lk(s_mu);
        s_due[id] = at;
        const u64 before = s_earliest.load();
        recomputeEarliest();
        if (s_earliest.load() < before) wakeTimer();
        dueNow = at <= tbNow();
    }
    // already due: the guest's next safepoint runs it, not the timer thread's next pass (up to
    // 0.2 ms later; from the Red Two Plus fork) * Ported from Red Two (fee44ce, MIT, Copyright (c)
    // 2026 fhclimited)
    if (dueNow) raisePending();
}

void unschedule(int id) {
    std::lock_guard lk(s_mu);
    s_due[id] = 0;
    recomputeEarliest();
}

bool scheduled(int id) { return s_due[id] != 0; }

void wakeGuest() { raisePending(); }

u64 g_idleWaits = 0;  // R2_GX_LOG statistics

u64 tbHostNow() { return tbNow() - s_warp.load(std::memory_order_relaxed); }

#ifdef __ANDROID__
void hostBackground(bool on) {
    {
        std::lock_guard lk(s_bgMu);
        if (s_bg.load() == on) return;
        // The clock stops 1 ms ahead (a reader that had just passed the check stays behind it)
        // and goes on from there: the paused time, less that 1 ms, is left out from then on.
        constexpr u64 kAheadNs = 1000000;
        if (on) {
            s_bgStartNs = hostNs();
            s_frozenTb.store(tbOfNs(s_bgStartNs + kAheadNs - s_bgNs.load()), std::memory_order_relaxed);
            s_bgGen.fetch_add(1, std::memory_order_release);  // (odd: readers take s_frozenTb)
        } else {
            const u64 away = hostNs() - s_bgStartNs;
            s_bgNs.store(s_bgNs.load() + away - kAheadNs, std::memory_order_relaxed);  // (modulo 2^64: back within 1 ms too)
            s_bgGen.fetch_add(1, std::memory_order_release);  // (even: readers take the new offset)
            logf("events", "back from the background after %.1f s: the guest clock stood still meanwhile", double(away) / 1e9);
        }
        s_bg = on;
    }
    if (!on) {
        s_bgCv.notify_all();
        wakeTimer();
    }
}

bool hostBackgroundPark() {
    if (!s_bg.load(std::memory_order_relaxed)) return false;
    std::unique_lock lk(s_bgMu);
    s_bgCv.wait(lk, [] { return !s_bg.load(); });
    return true;
}
#endif

u64 timerThreadCpuUs() {
#ifdef _WIN32
    HANDLE h = s_timerThread.load(std::memory_order_acquire);
    FILETIME c, x, k, u;
    if (!h || !GetThreadTimes(h, &c, &x, &k, &u)) return 0;
    const u64 t = ((u64(k.dwHighDateTime) << 32) | k.dwLowDateTime) + ((u64(u.dwHighDateTime) << 32) | u.dwLowDateTime);
    return t / 10;  // (100 ns units)
#else
    if (!s_timerClockSet.load(std::memory_order_acquire)) return 0;
    timespec t;
    if (clock_gettime(s_timerClock, &t) != 0) return 0;
    return u64(t.tv_sec) * 1000000ull + u64(t.tv_nsec) / 1000ull;
#endif
}

u64 g_warpTb = 0;  // total idle skip (R2_GX_LOG / the session log)
u64 g_benchViWanted = 0;  // R2_BENCH_UNCAP: when the held retrace would be due (hw.cpp onVi)
bool g_benchCsv = getenv("R2_BENCH_CSV") && *getenv("R2_BENCH_CSV");
u64 g_idleByEv[EV_COUNT] = {};  // (R2_BENCH_CSV) the game thread's waits by the event waited for
// R2_BENCH_UNCAP=<retrace>: uncapped from that retrace on (1: from the start). Start it after
// the mission has loaded: frames outrunning the game's own loader crashed a menu load (a guest
// race between its load fiber and the main loop that 60 Hz pacing never exposes).
bool benchUncap() {
    static const u32 from = getenv("R2_BENCH_UNCAP") ? u32(atoi(getenv("R2_BENCH_UNCAP"))) : 0;
    return from && viRetraceCount() >= from;
}

// Idle skip: while the game shows nothing new - the VI is off (a video mode switch) or no frame
// has come for a while (loading at a cut into a cutscene) - and it only waits for the next timed
// event (retraces, disc and ARAM completions), the guest clock jumps to that event. On Rebel
// Strike's cuts the game thread idled ~85% of the 0.13 s pause, most of it in the frame flip's
// VIWaitForRetrace loop (0x80009F68) across the mode switch. Frames keep their own pace: only
// time nobody sees is skipped. Part of "Fast loading"; R2_NO_IDLE_SKIP=1 turns it off.
static bool idleSkip(u64 now) {
    static const bool off = getenv("R2_NO_IDLE_SKIP") && atoi(getenv("R2_NO_IDLE_SKIP"));
    if (off) return false;
    // Skipping a cinematic other than a movie (hle_game_glre64.cpp): nothing is shown, so every
    // wait jumps to the next event. A cutscene runs to its end by the clock - its streamed speech and music - so
    // the faster retraces alone left the game thread idle half the time: 35 s for one of a playtester's.
    // Benchmark (R2_BENCH_UNCAP=1, test only): the 60 cap lifted without changing what a frame
    // simulates. The guest clock jumps over the wait for the next retrace, so each frame still advances the game by
    // one 59.94 Hz retrace of guest time, but frames come as fast as the host can make them;
    // sound is muted (it can't keep pace). Off by default; never in normal play.
    if (benchUncap()) {
        static bool once = false;
        if (!once) once = true, setAudioSpeed(1.0, true), logf("bench", "uncapped: retraces on demand, one a frame; sound muted (normal speed)");
        // The retrace is held (hw.cpp onVi schedules it far ahead): it comes only when the game
        // waits for it, so each frame sees exactly one retrace however long it took (the game's
        // time step stays 1/59.94 s, as at full speed). Disc, ARAM and DSP completions keep
        // their host-time pace (jumping over those too crashed a menu load: a guest race).
        const u64 w = g_benchViWanted;
        if (!w) return false;
        // R2_PERF_GPTHREAD=3: not while the GP thread still has work. Jumping to the retrace then
        // gave the game several retraces a frame and the runs stopped being comparable; the GP's
        // mail (wakeGuest) ends the wait when it parks.
        if (gpBusy()) return false;
        const u64 e = s_earliest.load();
        if (e != ~0ull && e < w && s_due[EV_VI] != e) {  // another event first
            // the audio interrupts (AI DMA blocks, the DSP's mixes) come every few ms of guest
            // time: waiting for them at host pace held uncapped frames near 68 fps on the test PC.
            // Sound is muted, so they jump too; disc, ARAM and the rest keep their pace.
            if (e <= now || (s_due[EV_AI] != e && s_due[EV_DSP] != e)) return false;
            g_warpTb += e - now;
            s_warp.fetch_add(e - now, std::memory_order_relaxed);
            return true;
        }
        if (w > now) {
            g_warpTb += w - now;
            s_warp.fetch_add(w - now, std::memory_order_relaxed);
        }
        g_benchViWanted = 0;
        schedule(EV_VI, tbNow());
        return true;
    }
    if (cinematicSkip() && secondsSinceMovieRead() > 2.0) {  // (not through a movie: it starved its stream)
        const u64 e = s_earliest.load();
        if (e == ~0ull || e <= now) return false;
        g_warpTb += e - now;
        s_warp.fetch_add(e - now, std::memory_order_relaxed);
        return true;
    }
    if (!settings::get().fastDisc) return false;
    const u64 e = s_earliest.load();
    if (e == ~0ull || e <= now) return false;
    const u64 ms = kTbClock / 1000;
    if (e - now > 50 * ms) return false;  // (a long wait is the game's own, not a load)
    const u64 last = diagLastPresentTb(), host = tbHostNow();
    const bool viOff = viXfbLines() == 0;
    if (!viOff && (!last || host - last < 40 * ms)) return false;
    // at most 150 ms per stretch without frames (the sound queue takes the burst)
    static u64 stretchLast = 0, stretchWarp = 0;
    if (stretchLast != last) stretchLast = last, stretchWarp = 0;
    if (stretchWarp + (e - now) > 150 * ms) return false;
    stretchWarp += e - now;
    g_warpTb += e - now;
    s_warp.fetch_add(e - now, std::memory_order_relaxed);
    return true;
}

void idleWait(Ctx& c, u32 pc) {
    if (!g_irqPending && !g_irqLine && idleSkip(tbNow())) {
        g_irqPending = 1;  // the event is due now: run it at this poll
    }
    if (!g_irqPending && !g_irqLine) {
        g_idleWaits++;
        // The timer thread signals when an event is due; the timeout only bounds a missed wake.
        const u64 t0 = tbNow();
        int kind = -1;  // what the wait is for (the benchmark CSV's idle breakdown)
        if (g_benchCsv) {
            const u64 e = s_earliest.load();
            for (int id = 0; id < EV_COUNT && e != ~0ull; id++)
                if (s_due[id] == e) { kind = id; break; }
        }
        waitGuest(4);
        const u64 dt = tbNow() - t0;
        g_idleTb += dt;  // (the session log's "game thread busy")
        if (kind >= 0) g_idleByEv[kind] += dt;
    }
    poll(c, pc);
}

void runDueEvents() {
    const u64 now = tbNow();
    for (int id = 0; id < EV_COUNT; id++) {
        bool fire = false;
        {
            std::lock_guard lk(s_mu);
            if (s_due[id] && s_due[id] <= now) {
                s_due[id] = 0;
                recomputeEarliest();
                fire = true;
            }
        }
        if (fire && g_eventHandlers[id]) g_eventHandlers[id]();
    }
}

// For a freeze capture (profiler.cpp): the event table as the timer sees it, from any thread
std::string eventsState() {
    static const char* names[EV_COUNT] = {"VI", "DEC", "DI", "AI", "ARAM", "DSP", "SI", "EXI0", "EXI1", "EXI2"};
    const u64 now = tbNow(), e = s_earliest.load();
    char line[160];
    std::string out;
    snprintf(line, sizeof line, "events: now %llu, earliest %s%.3f ms, irq pending %u, line %u, timer raised %llu, idle skip %.0f ms\n",
             (unsigned long long)now, e == ~0ull ? "none " : "", e == ~0ull ? 0.0 : (double(e) - double(now)) * 1000.0 / double(kTbClock),
             unsigned(g_irqPending), unsigned(g_irqLine), (unsigned long long)g_timerFlags, double(g_warpTb) * 1000.0 / double(kTbClock));
    out += line;
    for (int id = 0; id < EV_COUNT; id++) {
        const u64 d = s_due[id];
        if (!d) continue;
        snprintf(line, sizeof line, "  %-5s due in %.3f ms%s\n", names[id], (double(d) - double(now)) * 1000.0 / double(kTbClock),
                 d <= now ? " (overdue)" : "");
        out += line;
    }
    return out;
}

// --- decrementer ----------------------------------------------------------------------
static void onDec() {
    s_decPending = true;
    g_irqLine |= 2;
    wakeGuest();
}

void decWrite(u32 v) {
    s_decBaseTb = tbNow();
    s_decValue = v;
    if (!g_eventHandlers[EV_DEC]) g_eventHandlers[EV_DEC] = onDec;
    if (v & 0x80000000u) onDec();
    else schedule(EV_DEC, s_decBaseTb + v + 1);
}

u32 decRead() { return s_decValue - u32(tbNow() - s_decBaseTb); }
bool decPending() { return s_decPending; }
void decAck() {
    s_decPending = false;
    g_irqLine &= ~2u;
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "savestate.h"
namespace rt {
void eventsSaveState(state::Writer& w) {
    w.section("EVNT");
    {
        std::lock_guard lk(s_mu);
        w.pod(s_due);
    }
    w.pod(s_decBaseTb);
    w.pod(s_decValue);
    w.pod(s_decPending);
}

void eventsLoadState(state::Reader& r) {
    r.section("EVNT");
    u64 due[EV_COUNT];
    r.pod(due);
    r.pod(s_decBaseTb);
    r.pod(s_decValue);
    r.pod(s_decPending);
    s_decBaseTb = r.time(s_decBaseTb);
    {
        std::lock_guard lk(s_mu);
        for (int i = 0; i < EV_COUNT; i++) s_due[i] = r.time(due[i]);
        recomputeEarliest();
    }
    wakeTimer();
    if (!g_eventHandlers[EV_DEC]) g_eventHandlers[EV_DEC] = onDec;
    if (s_decPending) g_irqLine |= 2;
    else g_irqLine &= ~2u;
    g_irqPending = 1;
}
}  // namespace rt
