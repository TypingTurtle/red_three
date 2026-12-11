// Audio catch-up bookkeeping test (tools/ai_catchup_test/run.sh): the real hw.cpp (onAi,
// aiCatchUpPending / aiCatchUpStep, aiClockText) with stubs for the rest of the runtime, a
// simulated clock and a model of the game's AI interrupt handler. The guest thread's safepoint
// is modeled as threads.cpp has it (due events, the pending interrupt, then the catch-up loop of
// up to 24 blocks); the host's sound queue as audio.cpp keeps it (playback starts at a 50 ms
// cushion, a gap when a block finds less than 2 ms queued). The game thread hitches <ms> every
// <every ms> (R2_TEST_HITCH's pattern; issue #21), when no safepoint runs.
// Usage: ai_catchup_test <case> - prints one result line, exits 1 on a failed check.
//   hitch:  25 ms every 330 ms for 30 s; with catch-up: no block skipped, no gap, every block
//           played; with R2_AI_CATCHUP=0 (run.sh): blocks skipped and gaps (the old behavior)
//   stall:  a 200 ms stall (past 16 blocks): the clock resyncs and counts the blocks skipped
//   skip:   at 2x audio speed (a skipped cinematic) aiCatchUpPending stays false
//   bound:  a 70 ms backlog (14 blocks) starts at one safepoint; 150 ms (past 16) resyncs
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "runtime.h"
#include "game.h"
#include "settings.h"
#include "hw/gx_fifo.h"
#include "hw/musyx_dsp.h"
#include "gfx/gx_bridge.h"
#include "mods.h"
#include "achievements.h"

namespace rt {
volatile u32 g_irqPending = 0;
volatile u32 g_irqLine = 0;
bool g_detLoops = false;  // (the deterministic clock: never on here)
void detAdvanceOn(u64) {}
bool deterministic() { return false; }
u64 g_benchViWanted = 0;
void (*g_eventHandlers[EV_COUNT])() = {};

static u64 s_now = 1000;  // the simulated clock (time base units)
static u64 s_due[EV_COUNT] = {};
static std::vector<u8> s_mem(32u << 20);
static bool s_verbose = getenv("AI_TEST_VERBOSE") != nullptr;

u64 tbNow() { return s_now; }
void schedule(int id, u64 at) { s_due[id] = at ? at : 1; }
void unschedule(int id) { s_due[id] = 0; }
u8* physPtr(u32 phys, u32 len) { return phys + u64(len) <= s_mem.size() ? s_mem.data() + phys : nullptr; }
bool envFlag(const char* n) { const char* v = getenv(n); return v && *v && atoi(v) != 0; }
void logf(const char* tag, const char* fmt, ...) {
    if (!s_verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%s] ", tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    abort();
}
void watchHost(u32, u32, const char*) {}
bool benchUncap() { return false; }
bool cinematicSkip() { return false; }
void viFrameHook() {}
bool discRead(u64, void*, u32) { return false; }
std::string discFileAt(u64) { return {}; }
bool discIsMovie(u64) { return false; }
void gxInit() {}
void gxFifoWrite(u32, int) {}
u16 gxCpRead(u32) { return 0; }
void gxCpWrite(u32, u16) {}
u32 gxPiRead(u32) { return 0; }
void gxPiWrite(u32, u32) {}
void gpViChanged() {}
bool musyxDspMail(u32, u32&) { return false; }
namespace gfx { u32 efbPeekZ(u32, u32) { return 0; } }
namespace mods { void codesFrame() {} std::string userDir() { return "."; } }
namespace ra { void frame() {} }
namespace input { void rumble(int, u32) {} }
namespace settings { Settings& get() { static Settings s; return s; } }

// The host's sound queue, as audio.cpp keeps it (no rate correction: it is +-0.5%)
static double s_queuedMs = 0.0;
static bool s_playing = false;
static u64 s_lastDrain = 0, s_pushed = 0, s_gaps = 0;
static void drain() {
    if (s_playing) {
        s_queuedMs -= double(s_now - s_lastDrain) * 1000.0 / double(kTbClock);
        if (s_queuedMs < 0) s_queuedMs = 0;
    }
    s_lastDrain = s_now;
}
namespace audio {
void push(const u8*, u32 frames, u32 rate) {
    drain();
    s_pushed++;
    s_queuedMs += frames * 1000.0 / rate;
    if (s_playing && s_queuedMs - frames * 1000.0 / rate < 2.0) {  // ran dry before this block
        s_gaps++;
        s_playing = false;
    }
    if (!s_playing && s_queuedMs >= 50.0) s_playing = true;
}
}  // namespace audio
}  // namespace rt

using namespace rt;

namespace {
constexpr u64 kMs = kTbClock / 1000;
constexpr u32 kBufs = 0x00500000;  // MusyX's four 0x280-byte AI blocks (physical)
u32 s_nextBuf = 1;
u64 s_irqs = 0;

void wr16(u32 off, u16 v) { ioWrite(0xCC005000u + off, v, 2); }
void wrBe32(u32 phys, u32 v) {
    u8* p = physPtr(phys, 4);
    p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v);
}
// the game's AI handler: acknowledges AIDINT and gives the DMA MusyX's next block
void handleIrq() {
    s_irqs++;
    const u32 a = kBufs + 0x280 * s_nextBuf;
    s_nextBuf = (s_nextBuf + 1) & 3;
    wr16(0x0A, u16((1 << 4) | (1 << 3)));  // CSR: AIDMSK kept, AIDINT acknowledged
    wr16(0x30, u16(a >> 16));
    wr16(0x32, u16(a));
}
// threads.cpp safepoint (interrupts on): due events, the pending interrupt, the catch-up loop;
// returns how many blocks the catch-up loop started
int safepoint() {
    for (int id = 0; id < EV_COUNT; id++)
        if (s_due[id] && s_due[id] <= s_now) {
            s_due[id] = 0;
            if (g_eventHandlers[id]) g_eventHandlers[id]();
        }
    if (piPending()) handleIrq();
    int started = 0;
    for (int n = 0; n < 24 && aiCatchUpPending(); n++) {
        if (piPending()) {
            handleIrq();
            continue;
        }
        if (!aiCatchUpStep()) break;
        started++;
        if (piPending()) handleIrq();
    }
    return started;
}
void start() {
    setenv("R2_NO_CARD", "1", 1);
    hwInit();
    wrBe32(game::kGame.salAIBufferBase & 0x01FFFFFF, 0x80000000u | kBufs);
    ioWrite(0xCC003004u, PI_DSP, 4);  // PI mask: the DSP interrupt
    ioWrite(0xCC006C00u, 0x40, 4);     // AI: the DMA at 32 kHz (5 ms blocks of 0x280 bytes)
    wr16(0x0A, u16(1 << 4));           // CSR: AIDMSK
    wr16(0x30, u16(kBufs >> 16));
    wr16(0x32, u16(kBufs));
    wr16(0x36, u16(0x8000 | 20));  // start: 20 x 32 bytes
    s_lastDrain = s_now;
}
// runs the guest for ms of simulated time: a safepoint every 0.1 ms, none during a hitch
int run(double ms, double hitchMs, double everyMs, u64* hitches = nullptr) {
    const u64 end = s_now + u64(ms * kMs), step = kMs / 10;
    u64 nextHitch = everyMs > 0 ? s_now + u64(everyMs * kMs) : ~0ull;
    int maxStarted = 0;
    while (s_now < end) {
        if (s_now >= nextHitch) {
            s_now += u64(hitchMs * kMs);
            nextHitch += u64(everyMs * kMs);
            if (hitches) ++*hitches;
        }
        const int n = safepoint();
        if (n > maxStarted) maxStarted = n;
        s_now += step;
    }
    return maxStarted;
}
u64 skippedIn(const std::string& t) {
    const size_t i = t.rfind(", ");
    return i == std::string::npos ? ~0ull : strtoull(t.c_str() + i + 2, nullptr, 10);
}
int fails = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        fails++;
    }
}
}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "hitch";
    const char* env = getenv("R2_AI_CATCHUP");
    const bool catchUp = !env || atoi(env) != 0;
    start();
    if (mode == "hitch") {
        run(1000, 0, 0);  // settle, the cushion fills
        aiClockText();
        const u64 p0 = s_pushed, g0 = s_gaps, t0 = s_now;
        u64 hitches = 0;
        run(30000, 25, 330, &hitches);
        const std::string clock = aiClockText();
        const u64 blocks = s_pushed - p0, gaps = s_gaps - g0, expect = (s_now - t0) / (5 * kMs);
        printf("%s: %llu hitches, %llu blocks (%llu due), %llu gaps, %s\n", catchUp ? "catch-up" : "old way",
               (unsigned long long)hitches, (unsigned long long)blocks, (unsigned long long)expect, (unsigned long long)gaps,
               clock.c_str());
        if (catchUp) {
            check(skippedIn(clock) == 0, "catch-up: no block skipped");
            check(gaps == 0, "catch-up: no gap");
            check(blocks + 2 >= expect && blocks <= expect + 2, "catch-up: every block played");
        } else {
            check(skippedIn(clock) > 0, "old way: blocks skipped (the issue reproduces)");
            check(gaps > 0, "old way: gaps (the issue reproduces)");
        }
    } else if (mode == "stall") {
        run(500, 0, 0);
        aiClockText();
        s_now += 200 * kMs;  // past 16 blocks (80 ms): resync
        run(20, 0, 0);
        const std::string clock = aiClockText();
        printf("stall 200 ms: %s\n", clock.c_str());
        const u64 sk = skippedIn(clock);
        check(sk >= 38 && sk <= 41, "200 ms stall: ~40 blocks skipped");
    } else if (mode == "skip") {
        run(200, 0, 0);
        setAudioSpeed(2.0, false);
        run(50, 0, 0);
        s_now += 30 * kMs;
        const bool pending = aiCatchUpPending();
        printf("2x audio speed, 30 ms late: catch-up pending %d\n", int(pending));
        check(!pending, "no catch-up at 2x audio speed");
        setAudioSpeed(1.0, false);
        check(aiCatchUpPending() == catchUp, "catch-up again at normal speed");
    } else if (mode == "bound") {
        run(200, 0, 0);
        s_now += 150 * kMs;  // 30 blocks due, past the 16-block window: the first resyncs the clock
        int n = safepoint();
        printf("150 ms backlog: %d blocks at one safepoint\n", n);
        check(n == 0, "past 16 blocks: resync, nothing to catch up");
        // within the 16-block window (70 ms = 14 blocks): all of them start at once
        run(50, 0, 0);
        s_now += 70 * kMs;
        n = safepoint();
        printf("70 ms backlog: %d blocks at one safepoint\n", n);
        check(!catchUp || (n >= 12 && n <= 15), "a 70 ms backlog catches up at one safepoint");
    } else {
        fprintf(stderr, "cases: hitch stall skip bound\n");
        return 2;
    }
    return fails ? 1 : 0;
}
