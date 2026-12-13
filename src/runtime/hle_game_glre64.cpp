// Game-side hooks for Rebel Strike (every release: GLRE64, and the European discs GLRP64, GLRF64,
// GLRD64): the game's cameras widened for the display (hle_ViewportAspect), the hold-to-skip for
// cutscenes and the passcode unlocks (unlocks::, below). Rogue Leader's other cheats
// (invincibility, infinite bombs, ...) are not here yet.
// The game addresses this file uses come from game_addr.h (kAddr: this release's column), and the
// generated functions it calls from game_fns.h (gfn::<name>: this release's f_<address>) or from
// funcs.h (orig_<name>: a hooked function's own body). The addresses in its comments are the USA
// release's (GLRE64); the other releases' are in those two tables.
#include "funcs.h"
#include "game.h"
#include "game_fns.h"
#if __has_include("netplay.h")  // (the Experimental line's netplay; a tree without it has none to skip)
#include "netplay.h"
#define R2_ASSIST_NETPLAY 1
#else
#define R2_ASSIST_NETPLAY 0
#endif
#include "ds5_triggers.h"
#include "hotas.h"
#include "stick_hold.h"
#include "runtime.h"
#include "savestate.h"
#include "settings.h"
#include "hle_perf.h"
#include "hw/gx_fifo.h"
#include "vr/openxr.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_set>
#include <thread>
#include <utility>
#include <vector>

namespace rt {
// The game's addresses: this release's column of game_addr.h.
using game::kAddr;

// Hold B to skip a cutscene. Rebel Strike lets Start skip only some cutscenes (the launch
// scenes before Destrillion and Dubrillion play to the end), so holding B for a second in a
// letterboxed cinematic (the VI scans out fewer than 400 lines there, 448 in play) or a movie
// (frames of one textured quad: the opening movie) runs the game
// flat out to the scene's own end, as Rogue Leader's skip does (hle_game_gswe64.cpp): retraces at
// kSkipHz, nothing drawn (gx_bridge.cpp), the audio clock as fast and muted, disc reads faster so
// streamed audio keeps up. The game's logic is untouched, so the scene ends the way it would
// have: the skip stops after kFullFrames frames that are not letterboxed, or after kMaxSkip
// seconds whatever happens. A held press can't start it by accident, so it is always on.
// While B is held the screen shows how long is left (gfx::cinematicHoldProgress, menu.cpp).
constexpr int kSkipHz = 600;
constexpr double kHoldSeconds = 1.0;
constexpr int kFullFrames = 30;
constexpr double kMaxSkip = 180.0;
constexpr double kStallSeconds = 3.0;  // a skip that makes no progress for this long is called off (hleFrame)
static bool s_skip = false;
static bool s_skipMovie = false;  // skipping while a movie plays (ended from hleFrame)
static u32 s_r13 = 0;              // the game's small-data base (from its camera update)
static u32 s_sceneFrames = 0;      // frames a real-time cutscene's time has been moving (hle_ViewportAspect)
static u32 s_sceneLast = 0;        // hleFrame's frame count when hle_ViewportAspect last saw one
static u32 s_hleFrames = 0;
static u32 s_hzCamera = 0;         // the last camera the camera update saw (R2_HZ_LOG; hle_ViewportAspect)
static u32 s_sceneSeen = 0, s_sceneSeenFlags = 0, s_sceneSeenTime = 0;  // the scene noteScene last saw (the skip's progress lines)
static float s_holdProgress = 0.f;
bool cinematicSkip() { return s_skip; }
static std::atomic<bool> s_moviePlaying{false};  // hleFrame: a movie is streaming (its frames bare)
bool moviePlaying() { return s_moviePlaying.load(std::memory_order_relaxed); }
static bool s_cinematic = false;  // a letterboxed cinematic, a movie or a real-time cutscene is shown (hleFrame)
bool cinematicShown() {
    const u32 lines = viXfbLines();
    return s_cinematic || (lines > 0 && lines < 400);
}
// (VR, gx_bridge.cpp vrLayersFrame: a movie stays on the flat screen; the in-engine cinematics -
// letterboxed scenes, deaths, a real-time cutscene in a mission - can be drawn in 3D)
static bool s_movie = false;
bool movieShown() { return s_movie; }
float cinematicHoldProgress() { return s_skip ? 0.f : s_holdProgress; }

static void endSkippedMovie(u32 r13);  // (below)
static void armNoFade(u32 scene);      // (below: no fade-out after a skipped cutscene)
static void skipNoFade();

static void unlocksFrame();  // (below)
static void hangarFrame();
static void timeOfDayFrame();

// VR (gx_bridge.cpp, vrLayersFrame): the HUD's panels are on (a mission in play, or paused)
static bool s_hudPanels = false;
bool hudPanelsOn() { return s_hudPanels; }

// Widescreen: the HUD's corner pieces at the screen's edges (settings hud_edges, as Rogue
// Leader's flight HUD: hle_game_gswe64.cpp). The HUD's 4:3 panels - radar, weapon box, shield
// ring and its figure, the wingman D-pad, their flashes - are drawn by 0x7F59DC2C (called from
// 0x7F3A8FF0 with its state at 0x7F863F50) only while the byte at +0x10 is set and the one at
// +0x12 is clear; Aurora then moves each 2D piece clearly on one side, and each off-centre
// camera (the figure's, the radar's), to that edge (AuroraSetHudAnchoring). Not in letterboxed
// cinematics or while one is skipped.
static void hudEdgesFrame() {
    constexpr u32 kHudPanels = kAddr.hudPanelState;
    const auto& s = settings::get();
    const u32 lines = viXfbLines();
    // (bss in the game's virtual memory: not mapped at boot, and the retrace must not take the
    // game's page fault)
    const bool panels = vmMapped(kHudPanels) && rd8(kHudPanels + 0x10) != 0 && rd8(kHudPanels + 0x12) == 0;
    s_hudPanels = panels;
    gfx::setHudAnchoring(s.hudEdges && settings::aspectValue(settings::aspectInUse()) != 4.f / 3.f && panels && !s_skip &&
                         !(lines > 0 && lines < 400));
}


// Issue #9 (crash in Triumph of the Rebellion, wide view): the renderer's matrix streams (the
// stream objects of 0x7F3A93B4: a master reserved from the GPU ring buffer, sub-streams carved
// out of it in fixed slots) fill a 4 KiB half of the locked cache and DMA it out whole
// (0x7F3A9570: LCStoreBlocks of 128 lines). When the ring is nearly full the master's
// reservation is cut to the space left, but the sub-streams' slots are not, so in a heavy frame
// a slot can lie past the reservation; when that reservation is the last one before the ring's
// end, the next 4 KiB store runs past the ring (a 0x177000-byte heap block, 0x81576CE0 in
// Endor) into the next heap block's header, and the game's per-frame heap walk (mallinfo,
// 0x80005DA8) then followed a matrix float as a pointer. With the game's own 4:3 culling the
// ring rarely gets that full; the wide view draws ~20,000 draws a frame there. A locked cache
// DMA store that starts inside the ring is cut at the ring's end (what lies past it is the
// heap's, never the stream's): the ring itself keeps the game's behavior. The ring object is the
// game's (r13 - 0x7FE0, made by 0x8000AAB0): +0x34 base, +0x44 size.
// Since v0.3.2 the ring has room past its end for such a store (hle_GpuRingCreate below: a pad the
// ring is never told about); this cut stays as the backstop, for stores past the pad.
// R2_NO_RING_CLAMP=1 turns the cut off (tests: R2_TEST_RING_CLAMP below).
// (The object lives in the VM heap: read only when its page is mapped, which never runs the
// game's pager; otherwise the bounds last read, taken again at every retrace.)
static constexpr u32 kRingObjPtr = kAddr.sdaBase - kAddr.sdaGpuRing;
static u32 s_ringLo = 0, s_ringHi = 0;
// The ring's end in use (+0x40). 0x8000A7A4 lends the ring's last bytes to another user (the
// pool set up by 0x7F37DE2C: +0x40 shrinks by that much and the ring wraps there) until
// 0x8000A824 takes them back (+0x40 = +0x44 again); +0x44 never changes.
static u32 s_ringUseHi = 0;
// Bytes past the ring's end (+0x44) that are the ring's but that it is never told about
// (hle_GpuRingCreate: the 0.3.2 fix); a matrix stream's store that runs into them is let through.
static u32 s_ringPad = 0;

// Issue #9's fix (v0.3.2): the ring is made by 0x8000AAB0 (GpuRingCreate, from the level load
// 0x7F313448 with the size in the level's descriptor +0x90) as a 0x78-byte object and a buffer of
// that size from the main heap (0x80004330, flags 6); 0x8000AB4C (GpuRingDestroy) frees it. The
// matrix stream flush stores a whole 4 KiB block before it checks that the stream is full, so a
// store can run up to 0x1000 bytes past its reservation, and past the ring when the reservation is
// the ring's last. R2_RING picks what the ring gets:
//   ext (default): the ring lives in MEM1's extension (0x81800020, kMem1Ext: mapped, saved in
//     states; no Rebel Strike code uses it otherwise), twice the level's size (R2_RING_SCALE=<n>),
//     at most 8 MiB less a 0x4000-byte pad after its end that the ring is never told about. The
//     game's own heap buffer shrinks to a 0x1000-byte stub, kept at kRingHdr + 0 so a save state
//     carries it, and put back before the game frees it.
//   pad: the ring stays in the heap, its buffer 0x1000 bytes longer than the ring is told.
//   off: as v0.3.1 (the heap buffer at the game's size, stores cut at its end).
// The header at kRingHdr (guest memory, so states carry it): +0 the stub (ext), +4 kRingMagic,
// +8 the ring base it describes, +0xC the pad, +0x10 the game's size, +0x14 the mode.
static constexpr u32 kRingHdr = 0x80000000u + kMem1Size, kRingExtBase = kRingHdr + 0x20u;
static constexpr u32 kRingMagic = 0x52335247u;  // "R3RG"
static constexpr u32 kRingExtPad = 0x4000u, kRingHeapPad = 0x1000u;
enum RingMode : u32 { kRingOff = 0, kRingExt = 1, kRingPad = 2 };

static bool ringBounds(u32& lo, u32& hi) {
    const u32 ring = rd32(kRingObjPtr);
    bool ok = false;
    if (ring && ((ring - 0x80000000u < kMem1Size - 0x48u) || (isVm(ring) && vmMapped(ring) && vmMapped(ring + 0x47)))) {
        const u32 base = rd32(ring + 0x34), size = rd32(ring + 0x44), use = rd32(ring + 0x40);
        if (base - 0x80000000u < kMem1Mapped && !(base & 0x1F) && size && !(size & 0x7FF) && size <= kMem1Size) {
            s_ringLo = base & 0x01FFFFFFu, s_ringHi = s_ringLo + size;
            s_ringUseHi = use && use <= size ? s_ringLo + use : s_ringHi;
            u32 pad = 0;
            if (rd32(kRingHdr + 4) == kRingMagic && rd32(kRingHdr + 8) == base) pad = std::min(rd32(kRingHdr + 0xC), kRingExtPad);
            if (s_ringHi + pad > kMem1Mapped) pad = kMem1Mapped - s_ringHi;
            s_ringPad = pad;
            ok = true;
        }
    } else if (!ring) {
        s_ringLo = s_ringHi = s_ringUseHi = s_ringPad = 0;
    }
    lo = s_ringLo, hi = s_ringHi;
    return ok || s_ringHi;
}

// (diagnostic, R2_HEAP_CHECK) ring changes: made, moved, its end lent out and taken back
static void ringLogFrame() {
    if (!g_heapCheck) return;
    static u32 lastLo = 0, lastHi = 0, lastUse = 0;
    static int n = 0;
    if ((s_ringLo == lastLo && s_ringHi == lastHi && s_ringUseHi == lastUse) || n >= 40) return;
    n++;
    char lent[48] = "";
    if (s_ringUseHi < s_ringHi) snprintf(lent, sizeof lent, " (its last bytes lent out: 0x%08X)", kAddr.ringLendFn);
    logf("ring", "GPU ring %08X-%08X (%X bytes, pad %X), in use to %08X%s", s_ringLo, s_ringHi, s_ringHi - s_ringLo, s_ringPad,
         s_ringUseHi, lent);
    lastLo = s_ringLo, lastHi = s_ringHi, lastUse = s_ringUseHi;
}

// whether a guest word can be read here without running the game's pager
static bool peekable(u32 a) {
    return (a - 0x80000000u < kMem1Mapped - 4u) || (isVm(a) && vmMapped(a) && vmMapped(a + 3));
}

// The matrix streams' flush (0x7F3A9570) issues its store from 0x7F3A95D8 (LCStoreBlocks 0x80021B7C
// is a leaf: lr is the return address, r31 the stream). A stream object: +0 its manager (the
// master stream is the manager's +0x14, the others are its sub-streams), +8 the element stride
// (0 once full), +0xC its reservation (the master's from the ring), +0x10 where the next store
// goes, +0x14 the reservation's end, +0x3A the bytes a store advances (0x1000 for the master).
static constexpr u32 kStreamFlushLr = kAddr.streamFlushLr;

u32 lockedCacheStoreLimit(u32 mem, u32 bytes) {
    static const bool off = envFlag("R2_NO_RING_CLAMP");
    if (off) return bytes;
    u32 lo, hi;
    if (!ringBounds(lo, hi)) return bytes;
    const u32 p = mem & 0x01FFFFFFu;
    const Ctx& c = curCtx();
    if (c.lr == kStreamFlushLr) {
        // A stream whose reservation is in the ring stores only into the ring, and only into the
        // part in use (+0x40): past it are the bytes lent to another user (and the heap past +0x44).
        // A store that starts past that is dropped whole: before, only stores starting inside the
        // ring were cut, so one starting past its end still went into the heap block after it.
        const u32 st = c.r[31];
        u32 res = 0;
        if (peekable(st + 0xC)) res = rd32(st + 0xC) & 0x01FFFFFFu;
        if (res >= lo && res < hi) {
            const bool lent = s_ringUseHi > lo && s_ringUseHi < hi;
            const u32 end = lent ? s_ringUseHi : hi;
            // (the pad past the ring's end takes what runs past it; the bytes lent out do not)
            const u32 limit = lent ? end : hi + s_ringPad;
            if (p >= lo && p + bytes <= end) return bytes;
            const bool mapped = peekable(st + 0x3C);
            if (p >= lo && p + bytes <= limit) {
                static int n = 0;
                if (n++ < 20)
                    logf("ring", "matrix stream %08X: store to %08X (%X bytes) runs %X bytes past the GPU ring's end %08X: "
                         "absorbed by its pad (to %08X); stream reservation %08X-%08X, next %08X",
                         st, mem, bytes, p + bytes - end, hi, limit, mapped ? rd32(st + 0xC) : 0,
                         mapped ? rd32(st + 0x14) : 0, mapped ? rd32(st + 0x10) : 0);
                return bytes;
            }
            static int n = 0;
            if (n++ < 20) {
                logf("ring", "matrix stream %08X: store to %08X (%X bytes) %s the GPU ring %08X-%08X (in use to %08X, pad to %08X): "
                     "%s; stream reservation %08X-%08X, next %08X, stride %d",
                     st, mem, bytes, p >= limit ? "starts past" : p < lo ? "starts before" : "runs past", lo, hi, end, limit,
                     p >= limit || p < lo ? "dropped" : "cut", mapped ? rd32(st + 0xC) : 0, mapped ? rd32(st + 0x14) : 0,
                     mapped ? rd32(st + 0x10) : 0, mapped ? s16(rd16(st + 8)) : 0);
            }
            if (p >= limit || p < lo) return 0;
            return limit - p;
        }
        // a sub-stream (its own heap block, 0x7F3A985C): reported only, if it ever leaves its slot
        if (g_heapCheck && peekable(st + 0x14)) {
            const u32 slotEnd = rd32(st + 0x14) & 0x01FFFFFFu;
            static int n = 0;
            if (p + bytes > slotEnd && n++ < 20)
                logf("ring", "matrix sub-stream %08X: store to %08X (%X bytes) past its slot's end %08X (reservation %08X)", st,
                     mem, bytes, rd32(st + 0x14), rd32(st + 0xC));
        }
        return bytes;
    }
    if (p < lo || p >= hi || p + bytes <= hi) return bytes;
    if (p + bytes <= hi + s_ringPad) {
        static int n = 0;
        if (n++ < 20)
            logf("ring", "locked cache DMA store to %08X (%X bytes) runs %X bytes past the GPU ring's end %08X: absorbed by its pad",
                 mem, bytes, p + bytes - hi, hi);
        return bytes;
    }
    static int n = 0;
    if (n++ < 5)
        logf("ring", "locked cache DMA store to %08X (%X bytes) cut at the GPU ring's pad end %08X (%X bytes past it dropped)",
             mem, bytes, hi + s_ringPad, p + bytes - hi - s_ringPad);
    return hi + s_ringPad - p;
}

// R2_TEST_RING_CLAMP=1 (tests): once the ring exists, a 128-line locked cache store is issued to
// 0x20 bytes before its end (its pad's end when it has one) (as the game's 0x7F3A9570 does), with the ring's last 0x20 bytes and
// the 0x1000 bytes after it saved and put back; logs "ring clamp test: PASS" when the memory
// past the ring's end is unchanged (with R2_NO_RING_CLAMP=1 the same test shows the overrun).
static void ringClampTestFrame() {
    static const bool on = envFlag("R2_TEST_RING_CLAMP");
    static bool done = false;
    if (!on || done) return;
    u32 lo, hi;
    if (!ringBounds(lo, hi)) return;
    static int wait = 0;
    if (wait++ < 120) return;  // (a couple of seconds into the mission: the ring in use)
    done = true;
    hi += s_ringPad;  // (what the clamp lets through: the ring and its pad, hle_GpuRingCreate)
    u8* end = physPtr(hi - 0x20, 0x1020);
    if (!end) {
        logf("test", "ring clamp test: no memory past the ring's pad end %08X to test with", hi);
        return;
    }
    u8 saved[0x1020];
    memcpy(saved, end, sizeof saved);
    memset(end + 0x20, 0x5A, 0x1000);  // a pattern past the end, to see whether it is written
    Ctx& c = curCtx();
    const u32 u = mfspr(c, 922), l = mfspr(c, 923);
    mtspr(c, 922, (hi - 0x20) & 0x0FFFFFE0u);  // 128 lines: length fields 0
    mtspr(c, 923, kLockedCache | 2);           // store from the locked cache's start, trigger
    bool untouched = true;
    for (u32 i = 0x20; i < 0x1020; i++) untouched &= end[i] == 0x5A;
    memcpy(end, saved, sizeof saved);
    mtspr(c, 922, u);
    mtspr(c, 923, l & ~3u);  // (no trigger)
    logf("test", "ring clamp test (ring %08X-%08X): %s", lo, hi, untouched ? "PASS: nothing written past the ring's end" : "FAIL: the store ran past the ring's end");
}

// The ring's mode (R2_RING: ext, the default; pad; off) and R2_RING_SCALE (ext: the ring's size as
// a multiple of the level's, 1 to 4, default 2)
static RingMode ringMode() {
    static const RingMode m = [] {
        const char* e = getenv("R2_RING");
        if (e && (!strcmp(e, "off") || !strcmp(e, "0"))) return kRingOff;
        if (e && !strcmp(e, "pad")) return kRingPad;
        return kRingExt;
    }();
    return m;
}
static double ringScale() {
    static const double s = [] {
        const char* e = getenv("R2_RING_SCALE");
        const double v = e ? atof(e) : 2.0;
        return v >= 1.0 && v <= 4.0 ? v : 2.0;
    }();
    return s;
}

static void spanLevelReport();  // (below: the map span table's rows this level)

// 0x8000AAB0 (size r3), from the level load 0x7F313448 (0x7F3136F8). Run with interrupts off
// (the original turns them on again at its end, and installs the ring's GX callback 0x8000AA84).
void hle_GpuRingCreate(Ctx& c) {
    const u32 lr = c.lr, size = c.r[3];
    RingMode mode = ringMode();
    if (size == 0 || size > kMem1Size / 2 || (size & 0x1F)) mode = kRingOff;  // (not a size this fix knows)
    u32 ringSize = size;
    if (mode == kRingExt) {
        constexpr u32 kCap = (kMem1Ext - 0x20u - kRingExtPad) & ~0x7FFu;
        ringSize = std::min<u32>(u32(double(size) * ringScale()) & ~0x7FFu, kCap);
        if (ringSize < size) mode = kRingPad;  // (cannot happen with Rebel Strike's sizes)
    }
    c.lr = lr;
    gfn::OSDisableInterrupts(c);  // OSDisableInterrupts
    const u32 msr = c.r[3];
    wr32(kRingHdr + 4, 0);  // (the header describes no ring until it is set below)
    c.r[3] = mode == kRingExt ? 0x1000u : mode == kRingPad ? size + kRingHeapPad : size;
    c.lr = lr;
    orig_GpuRingCreate(c);
    // (the object is the game's, in MEM1 or its virtual memory: read and written as its code does,
    // on the game thread)
    const u32 ring = rd32(c.r[13] - kAddr.sdaGpuRing);
    const bool ringOk = ring - 0x80000000u < kMem1Size - 0x78u || isVm(ring);
    u32 base = ringOk ? rd32(ring + 0x34) : 0, pad = 0;
    if (!ringOk || !base) {
        logf("ring", "GPU ring not made (object %08X, buffer %08X, %s): left as it is", ring, base,
             mode == kRingExt ? "ext" : mode == kRingPad ? "pad" : "off");
        mode = kRingOff;
    } else if (mode == kRingExt) {
        // the ring as 0x8000A744 resets it, at the new base (+0x2C/+0x30 are 0 already)
        wr32(kRingHdr + 0, base);  // the stub the game's heap gave (hle_GpuRingDestroy)
        base = kRingExtBase, pad = kRingExtPad;
        wr32(ring + 0x34, base);
        wr32(ring + 0x38, base);
        wr32(ring + 0x3C, base);
        wr32(ring + 0x40, ringSize);
        wr32(ring + 0x44, ringSize);
        // (the bytes the ring and its pad start with, as a fresh heap block: no stale data)
        if (u8* h = physPtr(base & 0x01FFFFFFu, ringSize + pad)) memset(h, 0, ringSize + pad);
    } else if (mode == kRingPad) {
        pad = kRingHeapPad;
        wr32(ring + 0x40, size);
        wr32(ring + 0x44, size);
        wr32(kRingHdr + 0, 0);
    }
    if (mode != kRingOff) {
        wr32(kRingHdr + 8, base);
        wr32(kRingHdr + 0xC, pad);
        wr32(kRingHdr + 0x10, size);
        wr32(kRingHdr + 0x14, mode);
        wr32(kRingHdr + 4, kRingMagic);
    }
    c.r[3] = msr;
    c.lr = lr;
    gfn::OSRestoreInterrupts(c);  // OSRestoreInterrupts
    c.lr = lr;
    const u32 end = base + (mode == kRingOff ? size : mode == kRingPad ? size : ringSize);
    static int logged = 0;
    if (logged++ < 64) {
        char stub[40] = "";
        if (mode == kRingExt) snprintf(stub, sizeof stub, ", heap stub %08X+1000", rd32(kRingHdr));
        logf("ring", "GPU ring %08X-%08X (%s, game size %X); pad %X after it%s", base, end,
             mode == kRingExt ? "ext" : mode == kRingPad ? "pad" : "off", size, pad, stub);
    }
}

// 0x8000AB4C, from the level's end (0x7F315D54): the game frees +0x34, so it gets the heap stub
// back first when the ring is in the extension (whatever R2_RING says now: a state saved with it).
void hle_GpuRingDestroy(Ctx& c) {
    const u32 lr = c.lr;
    spanLevelReport();
    gfn::OSDisableInterrupts(c);  // OSDisableInterrupts (the original's own turn them off and back to off)
    const u32 msr = c.r[3];
    const u32 ring = rd32(c.r[13] - kAddr.sdaGpuRing);
    bool freeBuffer = true;
    if ((ring - 0x80000000u < kMem1Size - 0x78u || isVm(ring)) && rd32(ring + 0x34) == kRingExtBase) {
        const u32 stub = rd32(kRingHdr);
        if (rd32(kRingHdr + 4) == kRingMagic && rd32(kRingHdr + 8) == kRingExtBase && stub - 0x80000000u < kMem1Size) {
            wr32(ring + 0x34, stub);
        } else {
            // (no stub to give back: the original without its free of the buffer, never the
            // extension's address to the game's heap; the stub's 0x1000 bytes stay lost)
            logf("ring", "GPU ring in the extension without its heap stub (header %08X %08X): buffer not freed",
                 rd32(kRingHdr + 4), stub);
            freeBuffer = false;
        }
    }
    wr32(kRingHdr + 4, 0);
    wr32(kRingHdr, 0);
    if (freeBuffer) {
        c.lr = lr;
        orig_GpuRingDestroy(c);
    } else {
        c.r[3] = 0, c.lr = kAddr.ringDestroyRetGxCallback;
        gfn::RingCallbackOff(c);  // (the GX callback off)
        c.r[3] = 0, c.lr = kAddr.ringDestroyRetSecond;
        gfn::RingDestroySecond(c);
        c.r[3] = ring, c.lr = kAddr.ringDestroyRetFreeObject;
        gfn::FreeObject(c);  // the object
        wr32(c.r[13] - kAddr.sdaGpuRing, 0);
    }
    c.r[3] = msr;
    c.lr = lr;
    gfn::OSRestoreInterrupts(c);  // OSRestoreInterrupts
    c.lr = lr;
}

// Crash in versus "Death Star Rampage" with the wide view at 21:9 ("guest read of unmapped
// address 3F800000", lr 7F35E8E8, ~20 s into the match; never with the wide view off). The
// per-frame loop 0x7F35DEF0 (from 0x7F35F858) walks the map cells under the view: its cell
// iterator TileCellNext (0x7F35F294) steps a frustum outline rasterised over the map (the span
// table of the view object, +0xD0..) and returns each cell's column and row in the words r3 and
// r4 point to. Nothing clamps the rows to the map: the 21:9 frustum reached row 159 of a 157x157
// map (descriptor r21 of the loop: +0x30 width, +0x34 height, +0x38 bytes), the byte read past
// the map (0x91) gave tile type 17 of 14, and the type record 17 * 0x58 past the type table
// (0x8126DEC0) lay in the view object, whose frustum corner 1.0f was then followed as a pointer.
// The iterator now passes over cells outside the map (as cells of type 31, which the loop
// skips); in the map nothing changes. R2_NO_CELL_CLAMP=1 turns it off.
static double displayAspectNow();  // (below: the aspect setGameAspect gave)
static constexpr u32 kTileLoopRet = kAddr.tileLoopRet;  // (the iterator's only call, in 0x7F35DEF0)
// The map span table's use this level (hle_ViewMapRows, spanLevelReport)
static s32 s_spanPeak = 0, s_spanRoom = 0, s_spanGameRoom = 0;
static float s_spanAngleTan = 0.f;  // tan of the angle the game sized them for (VR: vrCullRoom)
static u32 s_spanExtra = 0;
static bool s_spanLevel = false;
void hle_TileCellNext(Ctx& c) {
    static const bool off = envFlag("R2_NO_CELL_CLAMP");
    const u32 map = c.r[21];  // (the loop's map descriptor, kept in r21 across the call)
    auto readable = [](u32 a) { return a - 0x80000000u < kMem1Size - 0x40u || (isVm(a) && vmMapped(a) && vmMapped(a + 0x3B)); };
    // The view's span table (+0xD0: a min/max column pair per row) has room for +0xCC rows, worked
    // out when the level loads from the game's own field of view (0x7F35CCE4 via 0x7F20C4CC, made
    // larger by hle_ViewMapRows). The rasteriser (0x7F35D950) writes +0xC8 + 1 rows with no check
    // against it, so a widened view whose outline crosses more rows writes the pairs past the
    // table, into what the level's block keeps after it (the 48:9 crash: a column pair
    // -1809..1425, F8EF0591, as an object index). Logged here, after the fact (the rows are known
    // by the time the cells are walked); the most rows a level used go to spanLevelReport.
    if (const u32 view = c.r[8]; c.lr == kTileLoopRet && readable(view) && readable(view + 0xC8)) {
        const s32 rows = s32(rd32(view + 0xC8)) + 1, room = s32(rd32(view + 0xCC));
        if (rows > s_spanPeak && rows < 0x100000) s_spanPeak = rows;
        static s32 most = 0;
        static int logged = 0;
        if (room > 0 && rows > room && rows > most && logged < 12) {
            most = rows;
            logged++;
            logf("wide", "map span table of view %08X overflowed: %d rows for room for %d (display %.3f)", view, rows, room,
                 displayAspectNow());
        }
    }
    if (off || c.lr != kTileLoopRet || !readable(map)) return orig_TileCellNext(c);
    const s32 w = s32(rd32(map + 0x30)), h = s32(rd32(map + 0x34));
    if (w <= 0 || h <= 0 || w > 0x1000 || h > 0x1000) return orig_TileCellNext(c);
    const u32 lr = c.lr, colAt = c.r[3], rowAt = c.r[4];
    u32 args[6];
    for (int i = 0; i < 6; i++) args[i] = c.r[3 + i];
    for (int n = 0;; n++) {
        for (int i = 0; i < 6; i++) c.r[3 + i] = args[i];
        c.lr = lr;
        orig_TileCellNext(c);
        if (c.r[3] == 0 || n > 0x10000) return;
        const s32 col = s32(rd32(colAt)), row = s32(rd32(rowAt));
        if (col >= 0 && col < w && row >= 0 && row < h) return;
        static int logged = 0;
        if (logged++ < 3)
            logf("wide", "map cell (%d, %d) outside the %dx%d map (%08X) passed over", col, row, w, h, map);
    }
}

// The 48:9 crash's cause (v0.3.2 fix): at level load 0x7F35CCE4 asks 0x7F20C4CC (ViewMapRows,
// from 0x7F35CD98) how many map rows a view's outline can cross with the game's own field of
// view, N, and sizes one heap block by it (0x80004330 at 0x7F35CE28, kept at r13-0x6B10): per
// view 0x254 bytes, then each view's span table of 4N bytes (+0xD0; N at +0xCC) and two bitmaps.
// The rasteriser 0x7F35D950 writes +0xC8 + 1 rows through +0xD0 and never reads +0xCC, and the
// rows grow with the view's width (about 4x at 48:9), so a wide view wrote over the next view's
// data. ViewMapRows' answer is made R2_SPAN_SCALE times larger (default 8; 1: as the game) for
// that call only (its return 0x7F35CD9C): the block and every table grow with it. Its other
// callers (0x7F358338, 0x7F361A0C) get the game's answer unless R2_SPAN_ALL=1.
static constexpr u32 kSpanSizeRet = kAddr.spanSizeRet;
static u32 spanScale() {
    static const u32 s = [] {
        const char* e = getenv("R2_SPAN_SCALE");
        const int v = e ? atoi(e) : 8;
        return u32(v >= 1 && v <= 32 ? v : 8);
    }();
    return s;
}

// once per level (its end, or the next level's load): the most rows a view's span table took
static void spanLevelReport() {
    if (!s_spanLevel) return;
    s_spanLevel = false;
    static int logged = 0;
    if (logged++ < 64)
        logf("wide", "span rows peak %d of room %d (game's room %d), block +%X bytes (display %.3f)", s_spanPeak, s_spanRoom,
             s_spanGameRoom, s_spanExtra, displayAspectNow());
}

void hle_ViewMapRows(Ctx& c) {
    const u32 lr = c.lr;
    orig_ViewMapRows(c);
    c.lr = lr;
    static const bool all = envFlag("R2_SPAN_ALL");
    const bool sizing = lr == kSpanSizeRet;
    if (!sizing && !all) return;
    const u32 n = c.r[3];
    u32 scale = spanScale();
    // VR (R2_VR_TERRAIN_ROOM=1, terrainRoom below): n already comes from the angle widened for the
    // headset's culling, so the span scale shrinks by as much - the two do not stack (73.8 degrees
    // times 8 laid out 14 times the game's rows). headCullNow holds the volume to what the rows have.
    const u32 angleBits = rd32(kAddr.terrainRowsAngle);
    float a = 0.f;
    memcpy(&a, &angleBits, 4);
    if (angleBits != 0x3F8BA058u && a > 1.091f && a < 1.5f) {
        scale = u32(std::max(1L, std::lround(double(scale) * 1.921 / std::tan(double(a)))));
        static int logged = 0;
        if (logged++ < 2) logf("wide", "map span tables: VR terrain room widened the angle to %.1f degrees: span scale %u (not %u)", double(a) * 57.29578, scale, spanScale());
    }
    if (s32(n) <= 0 || n > 0x4000) {
        static int logged = 0;
        if (logged++ < 4) logf("wide", "map rows %d from 0x%08X (lr %08X): left as the game's", s32(n), kAddr.viewMapRowsFn, lr);
        return;
    }
    const u32 rows = n * scale;
    c.r[3] = rows;
    if (!sizing) return;
    spanLevelReport();  // (a level that loads without the last one's end: its report first)
    const u32 views = c.r[29];  // (0x7F35CCE4's view count, kept in r29 across the call)
    s_spanLevel = true;
    s_spanPeak = 0;
    s_spanRoom = s32(rows), s_spanGameRoom = s32(n);
    s_spanAngleTan = a > 0.5f && a < 1.5f ? std::tan(a) : 1.921f;
    s_spanExtra = views && views <= 16 ? views * 4u * (rows - n) : 0;
    static int logged = 0;
    if (logged++ < 64)
        logf("wide", "map span tables: room for %u rows a view (the game's %u x %u), %u views, block +%X bytes", rows, n, scale,
             views, s_spanExtra);
}

// (diagnostic, R2_HEAP_CHECK=1) The game's main heap, a dlmalloc 2.7 (malloc_state at 0x8005FC64,
// made by 0x80005FBC: +4 ten fast bins (linked by +8), +0x2C top, +0x2C + 8 * i bin i (fd +8,
// bk +0xC), +888 the region's base, +896 its size; a chunk: +4 size | 1 previous in use, +8 fd,
// +0xC bk). The game's per-frame free-memory count (0x80004D54 -> mallinfo 0x80005DA8) walks the
// bins and dies on a broken link (FATAL at lr 80006238): issue #9 and the Endor AT-ST crashes.
// Checked at every retrace (chunks from the base to the top, every bin's fd/bk, the fast bins);
// the first break is logged with the chunk in front of it and with every DMA, dcbz or other host
// write that touched the broken chunk since the last good check (cpu.cpp, heapWritesTouching).
// None there means a guest store broke it.
// R2_HEAP_CHECK=2: also right after each host write on the game thread that lands on a chunk
// boundary or a free chunk (the chunks the last full check saw are kept to find them): the first
// write after which the heap is broken is named as it happens, with the guest call chain.
namespace heapcheck {
constexpr u32 kAv = kAddr.heapMallocState;
bool s_failed = false, s_suspect = false;
u64 s_lastGoodTb = 0;
u32 s_frames = 0;
std::vector<u32> s_chunks;  // chunk starts at the last good full check (physical)
u32 s_base = 0, s_end = 0;  // the region (physical)
std::thread::id s_gameThread;

bool okAddr(u32 a) { return a - 0x80000000u < kMem1Mapped - 0x10u; }

void dumpAt(const char* what, u32 a, u32 len) {
    for (u32 o = 0; o < len; o += 16) {
        if (!okAddr(a + o)) return;
        u32 w[4];
        float f[4];
        for (int i = 0; i < 4; i++) w[i] = rd32(a + o + 4 * i), memcpy(&f[i], &w[i], 4);
        logf("heap", "  %s %08X: %08X %08X %08X %08X  (%g %g %g %g)", what, a + o, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
    }
}

// the whole heap; on a break: why (and bad, the chunk at fault), else the chunk starts
bool fullCheck(char* why, size_t whyLen, u32& bad, std::vector<u32>* chunks) {
    why[0] = 0;
    bad = 0;
    const u32 base = rd32(kAv + 888), size = rd32(kAv + 896), top = rd32(kAv + 0x2C);
    if (!base || !size || !top || !okAddr(base) || !okAddr(top)) return true;  // (not made yet)
    const u32 end = base + size;
    s_base = base & 0x01FFFFFFu, s_end = end & 0x01FFFFFFu;
    auto inHeap = [&](u32 q) { return q >= base && q < end && !(q & 7) && okAddr(q); };
    if (chunks) chunks->clear();
    u32 p = (base + 7) & ~7u, n = 0;
    while (p != top && n++ < 4000000) {
        const u32 sz = rd32(p + 4) & ~3u;
        if (!inHeap(p) || sz < 16 || (sz & 7) || p + sz > end || p + sz > top) {
            snprintf(why, whyLen, "chunk %08X has size word %08X (heap walk)", p, rd32(p + 4));
            bad = p;
            return false;
        }
        if (chunks) chunks->push_back(p & 0x01FFFFFFu);
        p += sz;
    }
    if (chunks) chunks->push_back(top & 0x01FFFFFFu);
    for (u32 i = 1; i <= 95; i++) {
        const u32 b = kAv + 0x2C + 8 * i;
        u32 q = rd32(b + 0xC), last = b, k = 0;
        while (q != b && k++ < 4000000) {
            if (!inHeap(q)) {
                snprintf(why, whyLen, "bin %u: chunk %08X has bk %08X", i, last, q);
                bad = last;
                return false;
            }
            if (rd32(q + 8) != last) {
                snprintf(why, whyLen, "bin %u: chunk %08X (bk of %08X) has fd %08X, size word %08X, bk %08X", i, q, last,
                         rd32(q + 8), rd32(q + 4), rd32(q + 0xC));
                bad = q;
                return false;
            }
            last = q, q = rd32(q + 0xC);
        }
    }
    for (u32 i = 0; i < 10; i++) {
        u32 q = rd32(kAv + 4 + 4 * i), last = kAv + 4 + 4 * i, k = 0;
        while (q && k++ < 4000000) {
            if (!inHeap(q)) {
                snprintf(why, whyLen, "fast bin %u: chunk %08X has fd %08X", i, last, q);
                bad = last;
                return false;
            }
            last = q, q = rd32(q + 8);
        }
    }
    return true;
}

void report(const char* why, u32 bad, const char* when) {
    s_failed = true;
    std::string chain = guestBacktrace();
    while (!chain.empty() && chain.back() == '\n') chain.pop_back();
    logf("heap", "HEAP CORRUPT (heap %08X, retrace %u, %s): %s; %s", kAv, s_frames, when, why, chain.c_str());
    if (bad && okAddr(bad)) dumpAt("chunk", bad, 0x20);
    // the chunk in front of it (the walk's last good one before the bad address)
    const u32 base = rd32(kAv + 888), end = base + rd32(kAv + 896);
    u32 before = 0;
    for (u32 c = (base + 7) & ~7u, m = 0; bad && c < bad && m++ < 4000000 && okAddr(c);) {
        const u32 sz = rd32(c + 4) & ~3u;
        if (sz < 16 || c + sz > end || c + sz > bad) break;
        before = c, c += sz;
    }
    if (before) {
        const u32 sz = rd32(before + 4) & ~3u;
        logf("heap", "  chunk before it: %08X, size word %08X (%s)", before, rd32(before + 4),
             before + sz == bad ? "ends at it" : "does not end at it");
        dumpAt("before", before, std::min(sz, 0x20u));
        if (sz > 0x20) dumpAt("before end", before + sz - 0x20, 0x20);
    }
    // who touched it: the chunk's first 16 bytes (prev_size, size, fd, bk) and the word read
    if (bad) {
        const u32 pb = bad & 0x01FFFFFFu;
        const auto ws = heapWritesTouching(pb, pb + 0x10, s_lastGoodTb, 24);
        if (ws.empty())
            logf("heap", "  no DMA, dcbz or other host write touched %08X-%08X since the last good check (%.3f s): a guest "
                 "store did", bad, bad + 0x10, double(s_lastGoodTb) / double(kTbClock));
        for (const auto& w : ws) logf("heap", "  written by: %s", w.c_str());
        // and what else wrote near it (the 4 KiB around)
        const auto near = heapWritesTouching(pb > 0x1000 ? pb - 0x1000 : 0, pb + 0x1000, s_lastGoodTb, 16);
        for (const auto& w : near) logf("heap", "  near it: %s", w.c_str());
    }
    u32 lo, hi;
    if (ringBounds(lo, hi))
        logf("heap", "  GPU ring %08X-%08X, in use to %08X%s", lo, hi, s_ringUseHi,
             bad && (bad & 0x01FFFFFFu) >= hi && (bad & 0x01FFFFFFu) < hi + 0x2000 ? " (the broken chunk is just past it)" : "");
}

void frame() {
    if (!g_heapCheck || s_failed) return;
    if (s_frames++ == 0) s_gameThread = std::this_thread::get_id();
    char why[200];
    u32 bad;
    const u64 tb = tbNow();
    if (fullCheck(why, sizeof why, bad, &s_chunks)) {
        s_lastGoodTb = tb;
        static u32 shown = 0;
        if (shown < 1 && s_frames > 600 && s_end) {
            shown++;
            logf("heap", "heap check on: heap %08X region %08X-%08X, %zu chunks", kAv, s_base | 0x80000000u, s_end | 0x80000000u,
                 s_chunks.size());
        }
        s_suspect = false;
        return;
    }
    // (the retrace can come in the middle of the game's malloc or free, with a list half done:
    // reported when the next retrace finds it broken too, or at a FATAL before that)
    if (!s_suspect) {
        s_suspect = true;
        return;
    }
    report(why, bad, "at the retrace");
}

// main.cpp, on a FATAL: the report now, if the retraces have not made it
void heapCheckOnFatal() {
    if (!g_heapCheck || s_failed) return;
    char why[200];
    u32 bad;
    if (fullCheck(why, sizeof why, bad, nullptr)) {
        logf("heap", "heap check at the FATAL: heap %08X looks fine", kAv);
        return;
    }
    report(why, bad, "at the FATAL");
}

// R2_HEAP_CHECK=2: the chunk headers inside or next to [phys, phys + len) still make sense?
bool localOk(u32 phys, u32 len) {
    if (s_chunks.empty() || phys + len <= s_base || phys >= s_end) return true;
    auto it = std::upper_bound(s_chunks.begin(), s_chunks.end(), phys);
    if (it != s_chunks.begin()) --it;
    const u32 top = rd32(kAv + 0x2C) & 0x01FFFFFFu;
    for (u32 p = *it, n = 0; p < phys + len && n < 64; n++) {
        if (p == top) return true;
        const u32 sz = rd32(0x80000000u | (p + 4)) & ~3u;
        if (sz < 16 || (sz & 7) || p + sz > s_end) return false;
        const u32 next = p + sz;
        // p free in a bin (fast bin chunks keep the next one's previous-in-use bit): its links agree
        if (next != top && next + 8 <= s_end && !(rd32(0x80000000u | (next + 4)) & 1)) {
            const u32 fd = rd32(0x80000000u | (p + 8)), bk = rd32(0x80000000u | (p + 0xC));
            const u32 pv = 0x80000000u | p;
            auto linkOk = [&](u32 q) { return (q - (0x80000000u | s_base) < s_end - s_base && !(q & 7)) || q - kAv < 0x400u; };
            if (!linkOk(fd) || !linkOk(bk) || rd32(fd + 0xC) != pv || rd32(bk + 8) != pv) return false;
        }
        p = next;
    }
    return true;
}
}  // namespace heapcheck

void heapCheckOnFatal() { heapcheck::heapCheckOnFatal(); }

void heapCheckAfterWrite(u32 phys, u32 len, const char* who) {
    using namespace heapcheck;
    if (s_failed || std::this_thread::get_id() != s_gameThread) return;
    if (localOk(phys, len)) return;
    char why[200];
    u32 bad;
    if (fullCheck(why, sizeof why, bad, &s_chunks)) {
        s_lastGoodTb = tbNow();  // (the chunks moved since the last full check: all fine)
        return;
    }
    char when[160];
    snprintf(when, sizeof when, "right after a %s to %08X+%X", who, phys, len);
    report(why, bad, when);
}

static u32 s_aimFrames = 0;  // frames, for the aiming options (below)
// The European discs' refresh rate. They boot at 60 Hz (EURGB60: main.cpp, hw.cpp), and the game
// switches itself to 50 Hz (PAL 640x528) when the player picks it: in the options' video row, or
// on the 50/60 Hz screen the front end shows when B is held on controller 1 at its first tick (the
// console's own way in; docs/REGIONS.md). Either way it calls SetRefreshRate (0x7F2071AC), which
// writes hz (r13 - sdaRefreshHz) as 50.0 or 59.94 and its time step from it. The retrace follows
// the game: 50 Hz while hz reads 50.0, the settings' rate otherwise, so the game runs at its own
// speed. A cutscene skip runs its own rate and comes back to playRate(). USA: always the settings'
// (settings::playRate: the fps setting, or R2_GAME_HZ's rate when that test switch is set).
static bool s_hz50 = false;
static double playRate() { return game::kPal && s_hz50 ? 50.0 : settings::playRate(); }
static void palRateFrame() {
    if constexpr (game::kPal) {
        float hz = 0.f;
        const u32 bits = rd32(kAddr.sdaBase - kAddr.sdaRefreshHz);
        memcpy(&hz, &bits, 4);
        const bool hz50 = hz == 50.f;
        if (hz50 != s_hz50) {
            s_hz50 = hz50;
            logf("vi", "the game switched to %s: retraces at %g Hz%s", hz50 ? "50 Hz (PAL)" : "60 Hz (EURGB60)", playRate(),
                 s_skip ? " after the cutscene skip" : "");
            if (!s_skip) viSetRate(playRate());
        } else if (hz50 && !s_skip && viRate() != 50.0) {
            viSetRate(50);  // (the menu's apply sets the settings' rate)
        }
    }
}

// R2_HZ_LOG=1 (test only, off by default; issue #17): one "hz" line each time the game clock's time
// (*(u32*)0x800A0DA0 +4) passes a whole second, so runs at different rates can be compared at the
// same game time: the frame count (+0), the game time, the host seconds since the first line, N,
// the game's R and P, the 60 Hz count the time readers see, and the position of the last camera
// the camera update saw (camera +0/+4/+8: the translation it writes into its matrix at +0x184),
// with the frame before it (time and position) to interpolate to the whole second. Reads only.
static u32 frameCount60(u32 frame);  // (below: the 60 Hz frame count at R2_GAME_HZ)
static void hzLogFrame() {
    static const bool on = envFlag("R2_HZ_LOG");
    if (!on) return;
    constexpr u32 kClockPtr = kAddr.sdaBase - kAddr.sdaGameClock, kRate = kAddr.sdaBase - kAddr.sdaRefreshHz,
                  kPeriod = kAddr.sdaBase - kAddr.sdaRefreshPeriod;
    if (!peekable(kClockPtr)) return;
    const u32 clk = rd32(kClockPtr);
    if (!peekable(clk) || !peekable(clk + 8)) return;
    struct Sample {
        u32 frame = 0;
        float t = 0, x = 0, y = 0, z = 0;
    };
    static Sample prev;
    Sample s;
    s.frame = rd32(clk);
    if (s.frame == prev.frame) return;  // (hleFrame runs once a retrace; this once a game frame)
    s.t = bflt(rd32(clk + 4));
    const u32 cam = s_hzCamera;
    if (cam && peekable(cam) && peekable(cam + 8)) s.x = bflt(rd32(cam)), s.y = bflt(rd32(cam + 4)), s.z = bflt(rd32(cam + 8));
    if (s_skip || std::floor(s.t) == std::floor(prev.t) || !(s.t > 0.f)) {
        prev = s;
        return;
    }
    static u64 t0 = 0;
    const u64 host = tbHostNow();
    if (!t0) t0 = host;
    const int n = settings::gameHz();
    logf("hz", "game %.0f s: frame %u time %.4f host %.3f N %d R %.3f P %.6f f60 %u cam %.3f %.3f %.3f prev frame %u time %.4f cam %.3f %.3f %.3f",
         std::floor(double(s.t)), s.frame, double(s.t), double(host - t0) / double(kTbClock), n ? n : 60,
         peekable(kRate) ? double(bflt(rd32(kRate))) : 0.0, peekable(kPeriod) ? double(bflt(rd32(kPeriod))) : 0.0,
         n ? frameCount60(s.frame) : s.frame, double(s.x), double(s.y), double(s.z), prev.frame, double(prev.t), double(prev.x),
         double(prev.y), double(prev.z));
    prev = s;
}

// --- The mission timer (settings mission_timer / R2_MISSION_TIMER=1; drawn by gfx/menu.cpp) ---
// It shows the game's own mission clock, the one the results screen's completion time and the
// time medal come from (USA, read from the generated code):
// - The stats manager at kAddr.playerObjects (0x7F845158) holds four pointers to per-player
//   records (0x7F84516C + 0xAC * i, set by 0x7F433A58); +0x10 is a frame count of its own.
// - StatsUpdate 0x7F4335A0(manager, f1 = the frame's delta) adds the delta to each player's
//   record +0x28 (f32 seconds) for every player the player manager has (r13 - 0x790C +0x4DD0).
//   The level update 0x7F3225A8 calls it only when the level is not paused (its r4) and the scene
//   manager plays no scene (0x7F38EF08(level + 4) == 0): the clock stops in pause and cutscenes.
// - StatsReset 0x7F433404 zeroes +0x28 (and every other stat) for all four records; the level's
//   start 0x7F31A568 calls it the first time the level runs (level +0x6E8 set by the factory
//   0x7F31ACE8), so a mission's start and a restart (the level built again) start from 0.
// - The results screen's stats 0x7F5E4290 take (int) record[player] +0x28 as the completion time
//   in whole seconds (player 0's when the screen shows one shared line); the medal check
//   0x7F4F1BF4 compares player 0's +0x28 with the mission's time requirement.
// So player 1's record +0x28 is the mission clock; the timer shows it truncated to whole seconds,
// as the results screen does. Europe and Japan: the same manager address from the table (mapped
// from their main.dols with the rest of the VR line's entries); the record's +0x28 was not read in their
// code, so the timer is off there (settings::kMissionTimerVerified) until a run proves it.
// Shown only in a mission: the HUD's panels on (play or the pause screen; hudEdgesFrame), not in a
// hangar (levels 11-14), not in a cinematic, a movie or a skip (the clock is stopped there anyway;
// hidden is the least in the way), not while the F1 menu is open (menu.cpp). Reads only; with the
// setting off nothing here runs.
static std::atomic<bool> s_timerShow{false};
static std::atomic<float> s_timerSeconds{0.f};
bool missionTimerShown(float* seconds) {
    const bool show = s_timerShow.load(std::memory_order_relaxed);
    if (show && seconds) *seconds = s_timerSeconds.load(std::memory_order_relaxed);
    return show;
}
bool missionTimerOn() {
    if constexpr (!settings::kMissionTimerVerified) return false;  // (Europe, Japan: +0x28 not read there)
    static const bool forced = envFlag("R2_MISSION_TIMER");  // (a test build: on whatever the setting says)
    return forced || settings::get().missionTimer;
}
static void timerText(char* out, size_t n, double t) {  // m:ss, h:mm:ss from an hour; whole seconds (the results screen's)
    const long s = t > 0.0 ? long(t) : 0;
    if (s >= 3600) snprintf(out, n, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else snprintf(out, n, "%ld:%02ld", s / 60, s % 60);
}
static void missionTimerFrame() {
    const bool on = missionTimerOn();
    // R2_TIMER_LOG=1 (test): the clock against the results screen's completion time (see the lines)
    static const bool logOn = envFlag("R2_TIMER_LOG");
    if (!on) {
        s_timerShow.store(false, std::memory_order_relaxed);
        return;
    }
    constexpr u32 kManager = kAddr.playerObjects, kLevelNow = kAddr.sceneRowValue;
    // (bss in the game's virtual memory: not mapped at boot, and the retrace must not take the
    // game's page fault)
    float t = -1.f;
    if (vmMapped(kManager)) {
        const u32 rec = rd32(kManager);
        // (the static constructor 0x7F433A58 points record 0 at the manager +0x14; any other value -
        // not set up yet, or memory that is not this table - reads nothing rather than a stray float)
        if (rec == kManager + 0x14u && vmMapped(rec + 0x28)) {
            const float v = bflt(rd32(rec + 0x28));
            if (std::isfinite(v) && v >= 0.f && v < 360000.f) t = v;
        }
    }
    const s32 level = vmMapped(kLevelNow) ? s32(rd32(kLevelNow)) : -1;
    const bool hangar = level >= 11 && level <= 14;
    const bool cut = cinematicShown() || movieShown() || s_skip || moviePlaying();
    const bool show = t >= 0.f && s_hudPanels && !hangar && !cut;
    s_timerSeconds.store(t >= 0.f ? t : 0.f, std::memory_order_relaxed);
    s_timerShow.store(show, std::memory_order_relaxed);
    if (!logOn) return;
    // The log: when the clock goes back (a mission's start or a restart), when the timer shows or
    // hides (and why), every 10 s of the clock while shown, and once the clock has stood still for
    // 3 s after the timer hid (the mission's end: the value the results screen shows). Each line has
    // the clock, the timer's text and the results screen's own figure ((int) seconds), and as a
    // cross-check the game's global clock (r13 - 0x7B00 +4, the frame's delta summed, paused only by
    // the pause screen) over the frames in which the mission clock moved.
    static float prev = -1.f;
    static bool shown = false;
    static s32 prevLevel = -2;
    static double globalSum = 0.0;  // the global clock's steps over the frames the mission clock moved
    static u32 moved = 0;           // those frames
    static float prevGlobal = -1.f;
    static u64 stillSince = 0;
    static bool settledLogged = true;
    static float lastTen = 0.f;
    float global = -1.f;
    {
        constexpr u32 kClockPtr = kAddr.sdaBase - kAddr.sdaGameClock;
        const u32 clk = peekable(kClockPtr) ? rd32(kClockPtr) : 0;
        if (clk && peekable(clk + 4)) global = bflt(rd32(clk + 4));
    }
    const u64 now = tbNow();
    char text[32];
    timerText(text, sizeof text, t);
    const auto line = [&](const char* what) {
        logf("timer", "%s: level %d, the game's mission clock %.3f s, timer %s, results screen %ld s, clock moved in %u frames, "
                      "the global clock's steps over them %.3f s",
             what, int(level), double(t), text, t > 0.f ? long(t) : 0L, moved, globalSum);
    };
    if (level != prevLevel) {
        logf("timer", "level now %d%s", int(level), hangar ? " (a hangar: no timer)" : "");
        prevLevel = level;
    }
    if (t >= 0.f && prev >= 0.f && t + 0.25f < prev) {
        logf("timer", "the game's mission clock went back from %.3f to %.3f s (a mission's start or restart; StatsReset)", double(prev),
             double(t));
        globalSum = 0.0, moved = 0, lastTen = 0.f;
    }
    if (t >= 0.f && prev >= 0.f && t > prev) {
        moved++;
        if (global >= 0.f && prevGlobal >= 0.f && global > prevGlobal) globalSum += double(global - prevGlobal);
        stillSince = now;
    }
    if (show != shown) {
        line(show ? "shown" : s_hudPanels ? (hangar ? "hidden (a hangar)" : "hidden (a cinematic, movie or skip)")
                                          : "hidden (the HUD is off: menus, loading, results)");
        shown = show;
        if (!show) settledLogged = false, stillSince = now;
    }
    // while shown: the clock standing still for 1 s (the pause screen) and moving again
    static bool heldLogged = false;
    static u64 heldTb = 0;
    if (show && t >= 0.f && prev >= 0.f && t == prev) {
        if (!heldTb) heldTb = now;
        if (!heldLogged && double(now - heldTb) / double(kTbClock) >= 1.0) {
            heldLogged = true;
            line("stood still 1 s while shown (the pause screen)");
        }
    } else if (show && t > prev) {
        if (heldLogged) {
            const double held = double(now - heldTb) / double(kTbClock);
            char what[96];
            snprintf(what, sizeof what, "moving again after %.2f s (the guest's clock) standing still", held);
            line(what);
        }
        heldLogged = false, heldTb = 0;
    }
    if (!show) heldLogged = false, heldTb = 0;
    if (show && t >= lastTen + 10.f) {
        lastTen = std::floor(t / 10.f) * 10.f;
        line("running");
    }
    if (!show && !settledLogged && t >= 0.f && double(now - stillSince) / double(kTbClock) >= 3.0) {
        settledLogged = true;
        line("stood still 3 s while hidden (at a mission's end: the results screen's completion time)");
    }
    prev = t, prevGlobal = global;
}

static void camLogFrame();   // (R2_VR_CAM_LOG: below)
static void playModeFrame(); // (the flight stick's throttle lever: below)
static void ds5Frame();      // (a DualSense's adaptive triggers: below)
static void pauseAssistFrame();  // (each player's own auto roll / auto level in the game's pause menu: below)
static void chaseFrame();    // (R2_VR_CHASE_SCALE: below)
void hleFrame() {
    palRateFrame();
    s_aimFrames++;  // (first: counted whatever returns early below)
    {
        u32 lo, hi;
        ringBounds(lo, hi);  // (issue #9: the GPU ring's bounds, taken while its object is mapped)
    }
    ringLogFrame();
    heapcheck::frame();
    ringClampTestFrame();
    camLogFrame();
    chaseFrame();
    unlocksFrame();
    hangarFrame();
    timeOfDayFrame();
    hudEdgesFrame();
    missionTimerFrame();  // (after hudEdgesFrame: the HUD's panels this frame)
    hzLogFrame();
    playModeFrame();
    ds5Frame();
    pauseAssistFrame();
    static const bool off = envFlag("R2_NO_HOLD_SKIP");
    if (off) return;
    skipNoFade();  // (also once the skip itself has stopped: the transition can come later)
    static u64 lastTb = 0;
    const u64 tb = tbNow();
    const double real = lastTb ? std::min(std::max(double(tb - lastTb) / double(kTbClock), 0.0), 0.25) : 1.0 / 60.0;
    lastTb = tb;
    const u32 lines = viXfbLines();
    // A movie (the opening one plays full frame, 450 lines): the game draws each picture as one
    // textured quad, so a run of frames with at most two draws is one - while the disc is
    // streaming a movie file. Loading and results screens are as bare: counted as movies, a skip
    // ran on past the end of Hoth's last movie for over a minute (most likely into a screen that
    // waits for a press, not drawn while skipping) until a press ended it.
    static int bareFrames = 0;
    bareFrames = gfx::lastFrameDraws() <= 2 ? bareFrames + 1 : 0;
    const bool movie = bareFrames >= 30 && secondsSinceMovieRead() < 2.0;
    s_moviePlaying.store(movie, std::memory_order_relaxed);  // (movies on the middle screen: gx_bridge.cpp)
    static bool wasMovie = false;
    if (movie != wasMovie) {
        logf("skip", "movie %s", movie ? "playing" : "over");
        wasMovie = movie;
    }
    // A real-time cutscene shown full frame (the front end's opening, the characters dancing on a
    // lit floor) is neither letterboxed nor a movie: its scene object is playing (seen by the
    // camera update within the last few frames)
    s_hleFrames++;
    // (on by default: the menus play no such scene, so holding B to go back starts no skip there
    // (tested headless: main menu, Select Game, and B held in flight); R2_SCENE_SKIP=0 turns it off)
    static const bool sceneSkip = [] {
        const char* v = getenv("R2_SCENE_SKIP");
        return !v || !*v || strcmp(v, "0") != 0;
    }();
    const bool scene = sceneSkip && s_sceneFrames >= 30 && s_hleFrames - s_sceneLast < 10;
    const bool cinematic = (lines > 0 && lines < 400) || movie || scene;
    s_cinematic = cinematic;
    s_movie = movie;
    s_skipMovie = s_skip && movie;
    if (s_skipMovie && s_r13) [[unlikely]] endSkippedMovie(s_r13);
    static u32 lastLines = 0;
    if (lines != lastLines) {
        logf("skip", "VI scans out %u lines (%s)", lines, lines > 0 && lines < 400 ? "letterboxed cinematic" : "full frame");
        lastLines = lines;
    }
    const bool b = (padState(0).buttons & 0x0200) != 0 && !gfx::menuOpen();  // PAD_BUTTON_B
    static double held = 0;
    static bool waitRelease = false;  // (after a cancelled skip: B let go before a new hold counts)
    if (!s_skip) {
        if (waitRelease) waitRelease = b;
        held = cinematic && b && !waitRelease ? held + real : 0;
        s_holdProgress = float(std::min(held / kHoldSeconds, 1.0));
        if (held >= kHoldSeconds) {
            s_skip = true;
            gpViChanged();  // (R2_PERF_GPTHREAD=3: the GP's VI snapshot holds the skip)
            held = 0;
            s_holdProgress = 0.f;
            logf("skip", "B held: skipping to the end of the cutscene");
            viSetRate(kSkipHz);
            setDvdBoost(50.0);
            setAudioSpeed(8.0, true);
        }
        return;
    }
    // The game's own skip where it has one: A tapped through the skip (pressed 4 frames of every 12)
    // ends a cutscene that A skips at once, faster than running it out; one that A doesn't skip
    // just keeps running out. Only while the cinematic or movie is on screen, so the presses
    // stop with it.
    static u32 pulse = 0;
    // (not through movies: A doesn't end them, and taps running on past a movie's end reached the
    // menus that came after it)
    static const bool stallTest = envFlag("R2_SKIP_STALL_TEST");  // (no taps either: hle_ViewportAspect)
    g_injectButtons = cinematic && !movie && !stallTest && (pulse++ % 12) < 4 ? 0x0100 : 0;  // PAD_BUTTON_A
    static int fullFrames = 0;
    static double skipping = 0, lastReport = 0;
    fullFrames = cinematic ? 0 : fullFrames + 1;
    skipping += real;
    // Every 2 s of a skip: what it is waiting for (a playtest's first co-op mission sat 22 s letterboxed
    // before its cutscene's clock started; the scene's state and the disc show why next time)
    if (skipping - lastReport >= 2.0) {
        lastReport = skipping;
        float t = 0.f;
        memcpy(&t, &s_sceneSeenTime, 4);
        logf("skip", "%.0f s in: %s, scene %08X%s at frame %.0f, %u draws last frame, last movie read %.1f s ago",
             skipping, movie ? "movie" : cinematic ? "letterboxed" : "full frame", s_sceneSeen,
             s_sceneSeen && (s_sceneSeenFlags & 0x20000000u) ? " (time frozen)" : "", s_sceneSeen ? t : 0.f,
             gfx::lastFrameDraws(), std::min(secondsSinceMovieRead(), 999.0));
    }
    // The safety net: a skip that gets nowhere is called off. Progress is anything the skip waits
    // on moving: the scene's clock, another scene, the picture's height, a movie streaming or a
    // frame that is no longer a cinematic's. Nothing for kStallSeconds (and as many retraces as
    // 1 s at kSkipHz, so a slow machine's few frames are not taken for a stall): every setting the
    // skip changed goes back and the game plays on from where it is, as if B had never been held.
    static u32 progScene = 0, progTime = 0, progLines = 0, stallFrames = 0;
    static bool progMovie = false;
    static double stalled = 0;
    const bool progress = !stallTest && (s_sceneSeen != progScene || s_sceneSeenTime != progTime || lines != progLines ||
                          movie != progMovie || !cinematic || secondsSinceMovieRead() < 1.0);
    progScene = s_sceneSeen, progTime = s_sceneSeenTime, progLines = lines, progMovie = movie;
    if (progress) stalled = 0, stallFrames = 0;
    else stalled += real, stallFrames++;
    const bool stall = stalled >= kStallSeconds && stallFrames >= u32(kSkipHz);
    if (stall) {
        float t = 0.f;
        memcpy(&t, &s_sceneSeenTime, 4);
        logf("skip", "no progress for %.1f s (scene %08X%s at frame %.0f): skip called off, back to play",
             stalled, s_sceneSeen, s_sceneSeen && (s_sceneSeenFlags & 0x20000000u) ? " (time frozen)" : "", t);
        gfx::toast("THIS PART CAN'T BE SKIPPED");
        waitRelease = true;
    }
    if (stall || fullFrames >= kFullFrames || skipping > kMaxSkip) {
        if (!stall) logf("skip", "back to play after %.1f s%s", skipping, skipping > kMaxSkip ? " (time limit)" : "");
        stalled = 0;
        stallFrames = 0;
        progScene = progTime = progLines = 0;
        progMovie = false;
        held = 0;
        s_holdProgress = 0.f;
        if (s_skip) gpViChanged();
        s_skip = false;
        s_skipMovie = false;
        g_injectButtons = 0;
        fullFrames = 0;
        skipping = 0;
        lastReport = 0;
        viSetRate(playRate());
        setDvdBoost(1.0);
        setAudioSpeed(1.0, false);
    }
}

// Widescreen at the source. Aurora widens perspective projections on a wider target, but the
// game culled with its own 4:3 view volume: at 21:9 the ground and objects at the screen's sides
// were missing (issue #1). The camera update (0x7F3AA460, camera r3) takes its aspect (+0x90 =
// this * the camera's factor +0x8C) from ViewportAspect (0x7F3AF42C; viewport r3): the viewport's
// size times the screen's pixel aspect (a 512-wide mission viewport, stretched 1.249 by the VI, is
// 4:3). From it and the fov come the tangents +0x6C/+0x70, the projection (0x7F20B5F0, the
// SDK's MTXPerspective from tan(fovY/2)) and the culling volume (0x7F3AA824: side planes from
// the tangents). So for the two callers that set up 3D cameras - the camera update and
// 0x7F5BC93C, which builds its own projection from it - ViewportAspect answers the display's
// aspect: the game renders and culls for it, and Aurora, told that projection is already wide,
// leaves it alone. A letterboxed frame (cinematics: 304 lines) keeps the game's own, which
// Aurora opens as before.
// On by default (setting wide_culling, Display page; R2_WIDE_CULLING=0/1/2 overrides: 1 the camera
// update, 2 both callers). It used to be off: with the wider volume the game crashed in the first mission frame
// ("invalid alpha comp 16711935" from its display-list drawing, 0x80008EB8 < 0x7F3B021C): most
// likely one of its fixed-size per-frame buffers overflowing with the extra objects, as Rogue
// Leader's terrain tables did (hle_game_gswe64.cpp). It was a 9th texgen: hle_GXSetTexCoordGen2 below.
static std::atomic<float> s_displayAspect{4.f / 3.f};
static double displayAspectNow() { return s_displayAspect.load(std::memory_order_relaxed); }

void setGameAspect(double aspect) {
    const float previous = s_displayAspect.exchange(float(aspect), std::memory_order_relaxed);
    if (previous != float(aspect)) logf("wide", "game camera aspect: the display's, %.4f", aspect);
}

constexpr u32 kCameraUpdateRet = kAddr.cameraUpdateRet;  // 0x7F3AA47C in the camera update (camera r31)
constexpr u32 kSceneCameraRet = kAddr.sceneCameraRet;   // 0x7F5BC93C: its aspect goes straight to MTXPerspective

static void endSkippedCutscene(Ctx& c);  // (below)
static void noteScene(Ctx& c);

// The lines the frame being drawn is shown at. While the game switches video modes (at each cut
// to and from a 304-line cinematic) the VI scans out nothing for about 0.1 s, and the frames drawn
// meanwhile are shown at their own height (gx_bridge.cpp). Taken for 4:3 frames, a cinematic's
// first frames had their camera widened as gameplay's is (aspect 2.105 to 2.994 at 1.9:1): the
// Emperor's hologram and co-op cutscenes opened zoomed out for a few frames, then jumped. The
// camera's own aspect tells which picture those frames are: 4:3 stretched by 480 / lines in a
// letterboxed one. (Only up to a 253-line picture: a split screen's half, 512x224 at 8:3, is not
// a letterboxed frame.)
static u32 pictureLines(double aspect) {
    if (const u32 lines = viXfbLines()) return lines;
    const double stretch = aspect / (4.0 / 3.0);
    if (!(stretch > 1.05 && stretch < 1.9)) return 0;
    const u32 lines = u32(std::lround(480.0 / stretch));
    static int logged = 0;
    if (logged < 6 && ++logged) logf("wide", "VI off (mode switch): camera of aspect %.4f taken as a %u-line picture", aspect, lines);
    return lines;
}

// The terrain's span arrays (Rogue Leader's TerrainSpans, hle_game_gswe64.cpp, in Rebel Strike's
// form). TerrainSetup (0x7F35CCE4; its terrain at r13-0x6B0C) gives each terrain view (596-byte
// records at r13-0x6B10, rd8(terrain+0xA4) x rd16(terrain+0x14) of them) room for a number of grid
// rows (view +0xCC; the spans at +0xD0, 4 bytes a row), from TerrainRows (0x7F20C4CC): the
// footprint of a view 62.5 degrees to each side (the angle is the constant at 0x7F687CA8; its
// tangent T = 1.921) out to the view distance D, in cells: max(D sqrt(1 + T^2), 2 T D) / cell + 2.
// Every frame TerrainSpans (0x7F35D950) rasterizes the view's footprint onto the grid and writes
// one (left, right) pair per row it covers (+0xC8: rows - 1), with no bound. The display's
// widening fits in that room; a headset's need not (the culling widened up to 4x sideways and 4x
// up and down): the spans then run past their array into what follows it in the same block (the
// visible-cell bit sets, the next view's spans).
// terrainRoom: with a headset (or the VR culling tests) the angle becomes the widest the culling
// can reach, before a mission lays its terrain out, so the rows get room for it.
// terrainSpanCheck: logs the most rows any view used against its room each time that grows, and
// any view that wrote past its room.
static void terrainSpanCheck(u32 r13) {
    const u32 terrain = rd32(r13 - kAddr.sdaTerrain), views = rd32(r13 - kAddr.sdaTerrainViews);
    if (terrain < 0x80000000u || terrain >= 0x81800000u || views < 0x80000000u || views >= 0x81800000u) return;
    const u32 n = u32(rd8(terrain + 0xA4)) * rd16(terrain + 0x14);
    static u32 seenTerrain = 0;
    static double most = 0.0;
    static u64 lastOver = 0;
    if (terrain != seenTerrain) {
        seenTerrain = terrain, most = 0.0;
        logf("wide", "tile map terrain at %08X: %u views, room for %d grid rows each", terrain, n, s32(rd32(views + 0xCC)));
    }
    for (u32 i = 0; i < n && i < 64; i++) {
        const u32 v = views + i * 596u;
        const s32 room = s32(rd32(v + 0xCC)), used = s32(rd32(v + 0xC8)) + 1;
        if (room <= 0 || room > 100000 || used <= 0 || used > 100000) continue;
        const double share = double(used) / double(room);
        if (used > room && (!lastOver || tbNow() - lastOver > 10 * kTbClock)) {
            lastOver = tbNow();
            logf("wide", "terrain view %u covers %d grid rows, its span array has room for %d: OVERFLOW", i, used, room);
        }
        if (share > most + 0.05) {
            most = share;
            logf("wide", "terrain spans: view %u covers %d of its %d rows (%.0f%%)", i, used, room, share * 100.0);
        }
    }
}

// Culling where the head looks (vr::xr::cullView), only in play: a cutscene or a menu on the VR
// screen is the game's own picture, culled for the game's own camera.
// The volume stays within the room the terrain's span arrays were laid out for: a head turned fast
// asked for a margin of up to 15 degrees more, and a volume that wide made the terrain's spans run
// past their arrays (Hoth from a save state: a garbage display list, "fifo::write_data: buffer size
// overflow"). The room (vrCullRoom): the angle TerrainRows used (the game's 62.5 degrees, or
// terrainRoom's wider one) times the rows each view really got against the game's own answer for
// that angle - 0.3.2 lays the tables out 8x (hle_ViewMapRows), so the volume is no longer held to
// 0.9 x tan 62.5 = 1.73 (a level sized this run whose view +0xCC still holds that room; anything
// else, a save state from another build included, keeps the game's room and the old hold). On
// 0.3.2's 8x the eyes' own volume (about 1.4 x 1.1, hypot 1.8) was cut to 1.36 x 1.06 every frame
// with the hold: the edges of the eyes culled. Without terrain (space) nothing is held.
// The test switch R2_VR_CULL_FAR=<k> (1-4) moves the culling volume's far distance (+0x98) out k
// times for the call (VR, culling where the head looks), the room shrinking by as much: whether a
// band under the horizon is ground beyond the game's culling distance (37158 of the tester's
// Dec 7 session: nothing under the horizon past ~600 units, the sky dome's rim above it).
constexpr u32 kTerrainRowsAngle = kAddr.terrainRowsAngle, kTerrainRowsAngleBits = 0x3F8BA058u;  // 1.0908 rad (62.5 degrees)
static float vrCullFar() {
    static const float k = [] {
        const char* e = getenv("R2_VR_CULL_FAR");
        const float f = e && *e ? float(atof(e)) : 1.f;
        if (f > 1.f && f <= 4.f) logf("vr", "R2_VR_CULL_FAR=%g: the culling volume's far distance that many times the game's (tests)", f);
        return f > 1.f && f <= 4.f ? f : 1.f;
    }();
    return k;
}
// The rows each view of the terrain got against the game's own answer (1: the game's, or not known;
// 0: no terrain), and the tangent of the angle they were sized for.
static float vrRowsFactor(float& t) {
    const u32 bits = rd32(kTerrainRowsAngle);
    float angle;
    memcpy(&angle, &bits, 4);
    t = angle > 0.5f && angle < 1.5f ? std::tan(angle) : 1.921f;
    if (!s_r13) return 1.f;
    const u32 terrain = rd32(s_r13 - kAddr.sdaTerrain), views = rd32(s_r13 - kAddr.sdaTerrainViews);
    const bool mapped = terrain >= 0x80000000u && terrain < 0x81800000u && views >= 0x80000000u && views < 0x81800000u;
    if (!mapped || rd8(terrain + 0xA4) == 0 || rd16(terrain + 0x14) == 0) return 0.f;
    const s32 room = s32(rd32(views + 0xCC));
    if (s_spanGameRoom > 0 && s_spanRoom > s_spanGameRoom && room == s_spanRoom && s_spanAngleTan > 0.f) {
        t = s_spanAngleTan;  // (the angle at sizing, not now)
        return float(room) / float(s_spanGameRoom);
    }
    return 1.f;
}
// R2_VR_CULL_FAR as it may apply now: not past the rows' room (a k times farther volume needs k
// times the rows; the game's own room has none to spare, so the switch is ignored there)
static float vrCullFarNow() {
    const float k = vrCullFar();
    if (k <= 1.f) return 1.f;
    float t;
    const float f = vrRowsFactor(t);
    if (f == 0.f || f / k >= 1.f) return k;
    static int n = 0;
    if (n++ < 2) logf("vr", "R2_VR_CULL_FAR=%g ignored: the terrain's rows have %.2fx the game's room", k, f);
    return 1.f;
}
// The widest tangent (hypot of the volume's two) the terrain's rows have room for; 0: no terrain.
static float vrCullRoom(float* rowsFactor = nullptr) {
    float t;
    float factor = vrRowsFactor(t);
    if (factor == 0.f) {
        if (rowsFactor) *rowsFactor = 0.f;
        return 0.f;
    }
    factor /= vrCullFarNow();  // (>= 1: vrCullFarNow)
    if (rowsFactor) *rowsFactor = factor;
    // the game's rows: max(D sqrt(1 + t^2), 2 t D) / cell + 2; a volume turned any way with tangents
    // whose hypot is h covers at most 2 D sqrt(1 + h^2) / cell of them
    if (factor <= 1.f) return 0.9f * t;
    return 0.9f * std::sqrt(std::max(1.f, factor * t * factor * t - 1.f));
}
// Held within vrCullRoom; returns the factor applied (1: none).
static float vrCullHold(float& tanX, float& tanY) {
    const float most = vrCullRoom(), wide = std::hypot(tanX, tanY);
    if (most <= 0.f || wide <= most) return 1.f;
    const float k = most / wide;
    tanX *= k, tanY *= k;
    static int n = 0;
    if (n++ < 3) logf("vr", "culling where the head looks: volume held to %.2f x %.2f (the terrain's rows have room for tangent %.2f)", tanX, tanY, most);
    return k;
}
static bool headCullNow(vr::CullView& out) {
    if (!gfx::vrInPlay() || !vr::xr::cullView(out)) return false;
    vrCullHold(out.tanX, out.tanY);
    return true;
}
// A camera whose culling copy can be turned with the head (hle_CullingVolume): the camera update
// copies it fresh each frame (+0x3F4 clear: the culling not held) and builds the volume from it
// alone (+0x3F8 clear; otherwise 0x7F3AAB90 rebuilds the planes after the volume from the copy).
static bool cullTurnable(u32 camera) { return rd32(camera + 0x3F8) == 0 && rd32(camera + 0x3F4) == 0; }

// What the culling did with the scene's camera this frame, for F10's dump (VrCullDiag, runtime.h;
// game thread, copied in the frame's main job: gx_bridge.cpp vrSampleOnMain). Only with VR asked for.
static VrCullDiag s_cullDiag;
static bool vrCullDiagOn() {
    static const bool on = vr::xr::wanted() || getenv("R2_STEREO_TEST") != nullptr;
    return on;
}
VrCullDiag vrCullDiagNow() { return s_cullDiag; }
// On this line the widening the headset needs by default is vrCullRoom's: the hold follows the rows
// 0.3.2's 8x span scale gives every view (hle_ViewMapRows), room for the eyes' whole volume. The
// angle's widening below stays opt-in (R2_VR_TERRAIN_ROOM=1, with VR culling) - a test of the older
// line's way; with it the span scale shrinks by the angle's widening, so the two do not stack.
static bool terrainRoom() {
    static const u32 want = [] {
        const bool on = envFlag("R2_VR_TERRAIN_ROOM");
        const bool vrCulling = vr::xr::wanted() || getenv("R2_VR_REACH_TEST") || getenv("R2_VR_CULL") || getenv("R2_STEREO_TEST");
        if (!vrCulling || !on) return 0u;
        // the widest footprint: sideways the cap times the widest display's aspect (1.9) times the
        // flight camera's vertical tangent (0.364), up and down 4x that tangent; 10% more
        const char* e = getenv("R2_VR_CULL_MAX");
        double cap = e && *e && atof(e) >= 1.0 ? atof(e) : 4.0;
        if (const char* f = getenv("R2_VR_CULL"); f && atof(f) > cap) cap = atof(f);
        const double tx = cap * 1.9 * 0.364, ty = 4.0 * 0.364;
        const double t = std::clamp(1.1 * std::sqrt(tx * tx + ty * ty), 1.921, 20.0);
        const float angle = float(std::atan(t));
        u32 bits;
        memcpy(&bits, &angle, 4);
        logf("wide", "VR: terrain rows laid out for a view %.1f degrees to each side (the game's 62.5; tangent %.2f, was 1.92)",
             double(angle) * 57.29578, t);
        return bits;
    }();
    if (want && rd32(kTerrainRowsAngle) == kTerrainRowsAngleBits) wr32(kTerrainRowsAngle, want);
    return want != 0;
}

static const bool s_vrScreenWiden = envFlag("R2_VR_SCREEN_WIDEN");  // (A/B: hle_ViewportAspect)

// --- VR two-player, stage 0 (R2_VR_2P_LOG=1, a test switch, off by default) ---------------------
// docs/VR_TWO_PLAYER_DESIGN.md, section 1 ("Routing") and section 6, stage 0: logging only. The
// frame's camera update (0x7F3A8DEC) runs CameraUpdate for every view before anything is drawn;
// its ViewportAspect call tells the bridge (gfx/gx_bridge.cpp, viewOwner) which view's camera
// this is and how many views the frame has: a BP write to the unused register 0x7E, as the HUD
// hooks' brackets (the bridge takes it out of the stream: nothing reaches Aurora). Without the
// switch nothing here runs: no guest reads, no writes. The view records' addresses are in every
// release's column (game_addr.h). Game thread only (guest fibers on one host thread).
static bool vr2pLog() {
    static const bool on = envFlag("R2_VR_2P_LOG");
    return on;
}
static void gatherBp(u32 v);  // (below)

// Once per level and view: the camera's tangents and the +0x60 flag the design asks for (which
// field of view is the input: +0x60 set, the vertical +0x68; clear, the horizontal +0x64). Read
// before this update recomputes them: the values of the camera's last update (the same camera
// every frame in play; a first update's zeros are skipped).
static void vr2pCameraLog(u32 view, u32 count, u32 camera) {
    if (!(camera >= 0x7E000000u && camera < 0x81800000u && (isMem1(camera) || (vmMapped(camera) && vmMapped(camera + 0x94)))))
        return;
    static s32 level = -2;
    static u32 logged[6] = {};
    static int lines = 0;
    const s32 no = vmMapped(kAddr.sceneRowValue) ? s32(rd32(kAddr.sceneRowValue)) : -1;
    if (no != level) {
        level = no;
        for (u32& l : logged) l = 0;
    }
    if (view >= 6 || logged[view] == camera || lines >= 400) return;
    const float tanX = bflt(rd32(camera + 0x6C)), tanY = bflt(rd32(camera + 0x70));
    if (!(tanY > 0.05f && tanY < 5.f && tanX > 0.05f && tanX < 20.f)) return;
    logged[view] = camera;
    lines++;
    logf("vr2p", "level %d: view %u of %u, camera %08X: tanX %.4f tanY %.4f (%.1f x %.1f degrees), aspect %.4f, +0x60 %08X, "
         "fov inputs +0x64 %.4f +0x68 %.4f%s",
         int(no), view, count, camera, double(tanX), double(tanY), 2.0 * std::atan(double(tanX)) * 57.29578,
         2.0 * std::atan(double(tanY)) * 57.29578, double(bflt(rd32(camera + 0x90))), rd32(camera + 0x60),
         double(bflt(rd32(camera + 0x64))), double(bflt(rd32(camera + 0x68))), lines == 400 ? " (last report)" : "");
}

// the view marker: 0x7E5C5300 | count << 4 | view (view 0xF: not a view's camera, e.g. a pre-pass's)
static void vr2pViewMark(u32 camera) {
    constexpr u32 kViewports = kAddr.viewports, kViewportCount = kAddr.viewportCount;
    if (!vmMapped(kViewports) || !vmMapped(kViewportCount)) return;
    const u32 count = std::min<u32>(rd8(kViewportCount), 6u);  // (the records end where the count is)
    u32 view = 0xF;
    for (u32 i = 0; i < count; i++)
        if (rd32(kViewports + 16 * i + 4) == camera) {
            view = i;
            break;
        }
    gatherBp(0x7E5C5300u | (count << 4) | view);
    if (view < count) vr2pCameraLog(view, count, camera);
}

// --- VR two-player, stage 1: player 2's camera for a whole window (R2_VR_2P=window) -----------
// docs/VR_TWO_PLAYER_DESIGN.md section 2 ("Player 2") and section 6, stage 1. R2_VR_2P=window is a
// test value: VR off, player 2's view fills the game's window and player 1's draws are dropped
// (gfx/gx_bridge.cpp, vr2pRouting). The game is told the truth about player 2's shape: the camera
// update of a camera whose viewport is the frame's bottom half (player 2's, 200-240 lines high,
// starting below its own height) gets the aspect of the whole frame (the half's times its height
// over the frame's: 224 / 450), widened to the window as one-player's camera is with wide culling
// (always for this camera, whatever the setting), and the field of view R2_VR_2P_FOV times the
// half's vertical angle (default 1.33: the half's 30 degrees become one-player flight's 40).
// CameraUpdate (0x7F3AA460) then derives the tangents, the projection and the culling volume from
// them, so the picture and the culling agree by construction. The view's pre-pass camera
// (0x7F3A9044, drawn into the same half) is updated the same way, so its picture still lines up
// with the scene. Only while the bridge saw the in-play split layout in the last frame
// (gfx::vr2pWindowPlay): out of play (menus, the ship select, movies) the cameras stay the game's.
// The field of view is changed in the camera's input for this update only: written here (the
// update reads it after ViewportAspect returns) and put back at the next of hle_CullingVolume
// (later in the same update) or the next camera update. Nothing of it is in a save state.
static bool vr2pWindow() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_2P");
        if (!(e && strcmp(e, "window") == 0)) return false;
        // (stage 1 is the flat test only: with VR or the stereo test it stays off)
        if (vr::xr::wanted() || getenv("R2_STEREO_TEST")) {
            logf("vr2p", "R2_VR_2P=window ignored: it is the flat test (VR off); VR or R2_STEREO_TEST is on");
            return false;
        }
        return true;
    }();
    static const bool coop2mP2 = gfx::coop2mPlayerAlone() == 2;  // (coop2m stage 1: R2_COOP_2M=p2 is this path)
    return on || coop2mP2;
}
// >>> coop2m stage 1 (two-monitor co-op, R2_COOP_2M=p1, a test: VR off): player 1's camera gets the
// window's shape as the window test gives player 2's - the top half's camera (viewport top under 16
// lines, 200-240 high) takes the whole frame's aspect (the bridge sends player 1's half as rows
// 0 .. player 2's bottom), widened to the window, and the field of view R2_COOP_2M_FOV (default
// 1.33). Decided by the bridge (gfx::coop2mPlayerAlone), once.
static bool coop2mP1() {
    static const bool on = gfx::coop2mPlayerAlone() == 1;
    return on;
}
static bool coop2m() {
    static const bool on = gfx::coop2mPlayerAlone() != 0;
    return on;
}
// <<< coop2m stage 1
// >>> coop2m stage 2 (R2_COOP_2M=1, VR off): BOTH cameras shaped, each for its own picture - player
// 1's (the top half) for the main window's picture as stage 1's =p1, player 2's (the bottom half)
// for the band (gfx::vr2pBandAspect: the second window's shape, or R2_COOP_2M_BAND's). Neither is
// shaped before the band has a size, so the two always agree with the frame's routing.
static bool coop2mBoth() {
    static const bool on = gfx::coop2mPlayerAlone() == 3;
    return on;
}
// <<< coop2m stage 2
// Stage 2 (R2_VR_2P=1 with VR or the stereo test, gfx/gx_bridge.cpp vr2pAtlas): player 2's camera
// is shaped as in stage 1, for the window (the band Aurora draws their view into is the window's
// shape: gfx::vr2pBandAspect). Player 1's camera is left to one-player VR's code below.
static bool vr2pAtlas() {
    static const bool on = gfx::vr2pAtlasOn();
    return on;
}
// player 2's camera gets the window's shape (stages 1 and 2)
static bool vr2pShape() { return vr2pWindow() || vr2pAtlas() || coop2mP1() || coop2mBoth(); }  // (coop2m stage 1: =p1 too; stage 2: =1)
// the view markers and the HUD brackets' half (stage 0) are written for the window test too
static bool vr2pMarks() { return vr2pLog() || vr2pShape(); }
// Stage 6: the setting vr_two_player_fov (percent; the F1 menu's VR page) is read at every camera
// update, so a change applies at once (the camera's input is written and put back within one
// update, from what it was: a change between the two cannot leave it altered). R2_VR_2P_FOV (a
// factor) overrides it for the whole run.
static float vr2pFovFactor() {
    // >>> coop2m stage 1: R2_COOP_2M_FOV (a factor, 0.5-2.5), else 1.33; the VR settings are not read
    if (coop2m()) [[unlikely]] {
        // (coop2m stage 5: R2_COOP_2M_FOV, when set, for the whole run (logged when the setting differs);
        // else the setting coop_two_monitors_fov in percent, read at every camera update so a change in
        // the F1 menu applies at once - as vr_two_player_fov above; the default 133 is stage 1's 1.33)
        static const float env = [] {
            const char* e = getenv("R2_COOP_2M_FOV");
            const float v = e && *e ? float(atof(e)) : 0.f;
            const int pct = settings::get().coopTwoMonitorsFov;
            if (e && *e && pct != 133) logf("coop2m", "R2_COOP_2M_FOV=%s overrides the setting (coop_two_monitors_fov=%d)", e, pct);
            const float r = v >= 0.5f && v <= 2.5f ? v : e && *e ? 1.33f : 0.f;
            if (r > 0.f)
                logf("coop2m", "field of view x%.2f for %s (R2_COOP_2M_FOV)", double(r),
                     coop2mBoth() ? "each player's own picture" : "the player alone in the window");
            return r;
        }();
        if (env > 0.f) return env;
        const int pct = settings::get().coopTwoMonitorsFov;  // (an int the menu writes on the main thread; read whole)
        const float f = pct >= 100 && pct <= 200 ? float(pct) / 100.f : 1.33f;
        static float last = 0.f;  // (game thread)
        if (f != last) [[unlikely]] {
            logf("coop2m", "field of view x%.2f for %s (%s coop_two_monitors_fov=%d%s)", double(f),
                 coop2mBoth() ? "each player's own picture" : "the player alone in the window", last > 0.f ? "now: the setting" : "the setting",
                 pct, last > 0.f ? "; from this camera update" : "; R2_COOP_2M_FOV overrides");
            last = f;
        }
        return f;
    }
    // <<< coop2m stage 1
    static const float env = [] {
        const char* e = getenv("R2_VR_2P_FOV");
        const float v = e && *e ? float(atof(e)) : 0.f;
        if (e && *e) logf("vr2p", "R2_VR_2P_FOV=%s overrides the setting (vr_two_player_fov=%d)", e, settings::get().vrTwoPlayerFov);
        return v >= 0.5f && v <= 2.5f ? v : e && *e ? 1.33f : 0.f;
    }();
    if (env > 0.f) return env;
    const int pct = settings::get().vrTwoPlayerFov;  // (an int the menu writes on the main thread; read whole)
    const float f = pct >= 100 && pct <= 200 ? float(pct) / 100.f : 1.33f;
    static float last = 0.f;  // (game thread)
    if (f != last) [[unlikely]] {
        if (last > 0.f) logf("vr2p", "player 2's field of view now x%.2f (the setting vr_two_player_fov=%d; from this camera update)", double(f), pct);
        last = f;
    }
    return f;
}
struct Vr2pFovWrite {
    u32 camera = 0, off = 0, saved = 0;  // the input written for this update and its value before
};
static Vr2pFovWrite s_vr2pFov;
// Stage 3: the camera the running camera update shaped for player 2 (0: none). hle_ViewportAspect
// sets it at each camera update (cleared first), hle_CullingVolume - later in the same update -
// leaves that camera's volume to the game: player 2's culling is the window's frustum, not where
// player 1's head looks (stage 2 turned it with player 1's head).
static u32 s_vr2pShapedCam = 0;
static void vr2pFovRestore() {
    if (!s_vr2pFov.camera) return;
    wr32(s_vr2pFov.camera + s_vr2pFov.off, s_vr2pFov.saved);
    s_vr2pFov = {};
}
// Before a save state (savestate.cpp rootSave): a state never holds the field of view written for
// player 2's camera; the next camera update after a load writes it again as usual.
namespace pauseassist { static void beforeStateSave(); }  // (player 2's pause menu: below)
void vr2pBeforeSave() {
    vr2pFovRestore();
    pauseassist::beforeStateSave();  // (and no state holds player 2's pause-menu bits as player 1's)
}
// The field of view for player 2's camera: the half's vertical angle times f. aSplit / aNew: the
// projection aspects (+0x90) the half gave and the window gives. Returns the input field written
// (0x64 / 0x68), 0 when none.
static u32 vr2pFovApply(u32 camera, float f, float aSplit, float aNew, float& before, float& after) {
    const bool vertical = rd32(camera + 0x60) != 0;
    if (vertical) {
        // the vertical angle is the input: scaled as it is (the aspect does not change it)
        if (f == 1.f) return 0;
        const u32 bits = rd32(camera + 0x68);
        before = bflt(bits);
        if (!(before > 1.f && before < 170.f)) return 0;
        // (capped as the horizontal case: half-angle 1.45 rad, the angle's unit from the last update)
        const float tanYPrev = bflt(rd32(camera + 0x70));
        const double k = tanYPrev > 0.05f && tanYPrev < 20.f ? std::atan(double(tanYPrev)) / double(before) : 0.0;
        after = before * f;
        if (k > 0.0 && double(after) * k > 1.45) after = float(1.45 / k);
        if (!(after > before * 0.5f)) return 0;
        s_vr2pFov = {camera, 0x68, bits};
        u32 nb;
        memcpy(&nb, &after, 4);
        wr32(camera + 0x68, nb);
        return 0x68;
    }
    // the horizontal angle is the input: the one that gives the half's vertical angle times f at
    // the window's aspect. The angle's unit K (tan(input x K)) from the camera's last update: it
    // wrote the vertical tangent +0x70 and the vertical angle +0x68 from one value (+0x68 =
    // atan(+0x70) / K), whatever input it was given - so neither the game's constant nor what was
    // written here before is needed (a loaded state's camera included).
    const u32 bits = rd32(camera + 0x64);
    before = bflt(bits);
    const float tanYPrev = bflt(rd32(camera + 0x70)), vPrev = bflt(rd32(camera + 0x68));
    if (!(before > 1.f && before < 170.f && vPrev > 1.f && vPrev < 170.f && tanYPrev > 0.05f && tanYPrev < 20.f)) return 0;
    const double k = std::atan(double(tanYPrev)) / double(vPrev);  // radians per unit of the angle
    const double tanX = std::tan(std::min(1.45, double(before) * k)), tanY = tanX / double(aSplit);
    const double tanY2 = std::tan(std::min(1.45, double(f) * std::atan(tanY)));
    const double in2 = std::atan(tanY2 * double(aNew)) / k;
    if (!(in2 > 1.0 && in2 < 179.0)) return 0;
    after = float(in2);
    s_vr2pFov = {camera, 0x64, bits};
    u32 nb;
    memcpy(&nb, &after, 4);
    wr32(camera + 0x64, nb);
    return 0x64;
}
// hle_ViewportAspect, the camera update: player 2's camera in the window test. True when this is
// it (its aspect is set here; nothing else in hle_ViewportAspect applies to it).
static bool vr2pWindowShape(Ctx& c, u32 camera, u32 viewport) {
    if (!gfx::vr2pWindowPlay() || !peekable(viewport + 0x28) || !peekable(camera + 0x8C) || !peekable(camera + 0x6C)) return false;
    if (!vmMapped(kAddr.viewportCount) || rd8(kAddr.viewportCount) != 2) return false;
    const u32 top = rd16(viewport + 0x26), h = rd16(viewport + 0x2A);
    u32 rows = top + h;
    // >>> coop2m stage 1, R2_COOP_2M=p1: the frame's top half (player 1's), sent by the bridge as rows
    // 0 .. player 2's bottom (vr2pVpFrameBegin: s_vr2pP2Top + s_vr2pP2H) - read here from view 2's own
    // viewport (the view records' +8), else the split's 2h + 2 (224 + 2 + 224 = 450)
    const char* rowsFrom = "";
    // (coop2m stage 2, =1: the top half is player 1's, shaped as =p1's; the bottom half player 2's)
    const bool p1Top = (coop2mP1() || coop2mBoth()) && h >= 200 && h <= 240 && top <= 16;
    if (coop2mP1() || p1Top) {
        if (h < 200 || h > 240 || top > 16) return false;
        rows = 2 * h + 2;
        rowsFrom = ", the frame 2h + 2 rows";
        const u32 vp2 = vmMapped(kAddr.viewports) ? rd32(kAddr.viewports + 16 + 8) : 0u;
        if (peekable(vp2 + 0x28)) {
            const u32 top2 = rd16(vp2 + 0x26), h2 = rd16(vp2 + 0x2A);
            if (h2 >= 200 && h2 <= 240 && top2 >= h2 && top2 <= h2 + 16) rows = top2 + h2, rowsFrom = ", the frame to view 2's bottom";
        }
    } else
    // <<< coop2m stage 1
    if (h < 200 || h > 240 || top < h || top > h + 16) return false;  // the frame's bottom half (player 2's)
    const double out = c.f[1];
    if (!(out > 0.5 && out < 8.0)) return false;
    // the whole frame's aspect: the half's rows are the frame's top + h (gx_bridge.cpp maps the half
    // onto rows 0 .. top + h); then widened to the window as hle_ViewportAspect widens a one-player
    // camera (its picture 4:3)
    double aspect = out * double(h) / double(rows);
    // (stage 2: the window's shape - the band's - not the display aspect, which is the eyes' picture's)
    // (coop2m stage 2, =1: player 1 the main window's picture, player 2 the band; neither before the band has a size)
    const double display = (vr2pAtlas() || (coop2mBoth() && !p1Top)) ? double(gfx::vr2pBandAspect()) : displayAspectNow();
    if ((vr2pAtlas() || coop2mBoth()) && !(gfx::vr2pBandAspect() > 0.5f)) return false;  // (no band yet: the game's own camera)
    if (display > 4.0 / 3.0 * 1.005) aspect *= display / (4.0 / 3.0);
    aspect = rsingle(aspect);
    float factor = bflt(rd32(camera + 0x8C));
    if (!(factor > 0.1f && factor < 10.f)) factor = 1.f;
    float before = 0.f, after = 0.f;
    const u32 field = vr2pFovApply(camera, vr2pFovFactor(), float(out) * factor, float(aspect) * factor, before, after);
    c.f[1] = c.ps1[1] = aspect;
    gfx::noteWidenedAspect(float(rsingle(aspect * factor)), true);  // (Aurora keeps it as it is)
    // once per level and camera
    static s32 level = -2;
    static u32 logged[4] = {};
    static int lines = 0;
    const s32 no = vmMapped(kAddr.sceneRowValue) ? s32(rd32(kAddr.sceneRowValue)) : -1;
    if (no != level) {
        level = no;
        for (u32& l : logged) l = 0;
    }
    bool seen = false;
    for (u32 l : logged) seen |= l == camera;
    if (!seen && lines < 100) {
        logged[lines % 4] = camera;
        lines++;
        char fov[96] = "field of view as the game set it";
        if (field)
            snprintf(fov, sizeof fov, "field of view input +0x%02X %.3f -> %.3f", field, double(before), double(after));
        else if (rd32(camera + 0x60) == 0)
            snprintf(fov, sizeof fov, "horizontal field of view input not changed yet (its first update)");
        // (coop2m stage 1: its own tag and the player's number; the same values)
        const int me = p1Top ? 1 : 2;  // (coop2m stage 2: by the half, =1 shapes both)
        logf(coop2m() ? "coop2m" : "vr2p", "%s: player %d's camera %08X (viewport rows %u-%u, %s%s): aspect %.4f -> %.4f (display %.3f), %s "
             "(%s %.2f; last update's tangents %.4f x %.4f)",
             coop2m() ? "two monitors" : "window", me, camera, top, top + h,
             rd32(kAddr.viewports + 16 * u32(me - 1) + 4) == camera ? (me == 1 ? "view 1's" : "view 2's") : "its pre-pass", rowsFrom, out,
             aspect, display, fov, coop2m() ? "R2_COOP_2M_FOV" : "R2_VR_2P_FOV", double(vr2pFovFactor()),
             double(bflt(rd32(camera + 0x6C))), double(bflt(rd32(camera + 0x70))));
    }
    return true;
}

static bool failLogOn();  // (R2_FAIL_LOG, tests: what led to a level's end; near hleInit)
static void failLogTick();
void hle_ViewportAspect(Ctx& c) {
    const u32 lr = c.lr;
    const u32 camera = c.r[31];  // (the camera update keeps its camera there; preserved by the call)
    const u32 viewport = c.r[3];
    if (s_vr2pFov.camera) [[unlikely]] vr2pFovRestore();  // (R2_VR_2P=window: the last update's, if its culling did not run)
    orig_ViewportAspect(c);
    if (lr == kAddr.cameraUpdateRet) s_hzCamera = camera;
    if (lr == kAddr.cameraUpdateRet && failLogOn()) [[unlikely]] failLogTick();  // (reads only)
    if (lr == kAddr.cameraUpdateRet && vr2pMarks()) [[unlikely]] vr2pViewMark(camera);
    struct DiagOut { ~DiagOut() { if (fn) fn(); } std::function<void()> fn; } diagOut;
    static const bool diag = envFlag("R2_WIDE_DIAG");
    if (diag) {
        const double in = c.f[1];
        diagOut.fn = [&c, lr, camera, viewport, in] {
            static int n = 0;
            if (n > 20000) return;
            struct K { u32 lr, cam; float out; };
            static K seen[64]; static int ns = 0;
            const float out = float(c.f[1]);
            for (int i = 0; i < ns; i++) if (seen[i].lr == lr && seen[i].cam == camera && seen[i].out == out) return;
            if (ns < 64) seen[ns++] = {lr, camera, out}; else seen[n % 64] = {lr, camera, out};
            n++;
            logf("wdiag", "VA lr %08X cam %08X vp %08X in %.4f out %.4f vi %u", lr, camera, viewport, in, out, viXfbLines());
        };
    }
    s_r13 = c.r[13];
    // (VR culling only: without it 0.3.2's own span tables, hle_ViewMapRows, are all there is)
    if (terrainRoom()) terrainSpanCheck(c.r[13]);
    noteScene(c);
    // (R2_SKIP_STALL_TEST=1: a skip that gets nowhere, to test hleFrame's safety net: the scene is
    // not moved to its end, no A taps, and every skip counts as stalled)
    static const bool stallTest = envFlag("R2_SKIP_STALL_TEST");
    if (s_skip && !s_skipMovie && !stallTest) [[unlikely]] endSkippedCutscene(c);  // (every frame a camera is updated)
    skipNoFade();
    if (lr != kCameraUpdateRet && lr != kSceneCameraRet) return;
    // R2_VR_2P=window (VR two-player stage 1): player 2's camera gets the window's shape (above)
    if (lr == kCameraUpdateRet && vr2pShape()) [[unlikely]] {
        s_vr2pShapedCam = 0;
        if (vr2pWindowShape(c, camera, viewport)) {
            s_vr2pShapedCam = camera;
            // (stage 4: tell the bridge this frame's player 2 camera has the window's shape - it routes
            // a frame only then, so no frame draws a half-shaped camera into the band or a frame-shaped
            // one into a half: 0x7E5C5501 view 2's camera, 0x7E5C550F its pre-pass's)
            // (coop2m stage 1, =p1: player 1's view camera - the view records' first - is the one routed by;
            // stage 2, =1: player 2's, as the atlas - both are shaped by the same tests)
            const u32 rec = coop2mP1() ? 0u : 16u;
            const bool view2 = vmMapped(kAddr.viewports) && rd32(kAddr.viewports + rec + 4) == camera;
            gatherBp(view2 ? 0x7E5C5501u : 0x7E5C550Fu);
            return;
        }
    }
    // R2_WIDE_CULLING=1: the camera update only; 2: 0x7F5BC93C too (it builds small render-to-
    // texture views - the crash came right after a 96x96 one)
    static const int wideEnv = [] {
        const char* e = getenv("R2_WIDE_CULLING");
        return e && *e ? atoi(e) : -1;
    }();
    const int wideCulling = wideEnv >= 0 ? wideEnv : settings::get().wideCulling ? 1 : 0;
    // VR (R2_VR_CULL=<factor>): a head turned away from the game's camera sees what the game
    // culled to its own view, so both cameras' aspects widen by that factor (the culling widens
    // with the projection; Aurora's eye frustum, GX_AURORA_SET_HEAD_POSE / _STEREO with tangents,
    // replaces the projection, so the picture itself doesn't change).
    static const double vrCullEnv = [] {
        const char* e = getenv("R2_VR_CULL");
        return e && *e ? atof(e) : 0.0;
    }();
    // With a headset (vr/openxr.cpp): the factor follows the eyes - how far their frustums reach
    // sideways from straight ahead (vr::reach over both eyes, held a second after a turn) against
    // the game's own horizontal tangent, the aspect times the flight camera's vertical tangent
    // (0.364: 40 degrees, docs/VR_DESIGN.md), capped (R2_VR_CULL_MAX, default 4: the culled
    // gap at a 35-degree turn closed at 3 in the stereo tests). R2_VR_CULL still wins.
    // Culling where the head looks (hle_CullingVolume): the culling camera turns with the head, so
    // the volume needs only the eyes' own width around it (vr::cullView), not their reach from
    // straight ahead.
    double vrCull = vrCullEnv;
    vr::CullView headCull;
    // On the VR screen (the front end, menus, movies, the pause screen: gfx::vrOnScreen) the headset
    // shows the game's own picture, drawn with the game's own projection - which this aspect sets.
    // Widened for the eyes' reach there, the picture showed that much more sideways in the same
    // width: squeezed toward the middle, the more the further the head turned, and back a second
    // after it turned back (the reach is held a second) - the tester's fourth session, the hangar ("it
    // visually compresses the image inward when I look off to the side"; widened camera aspect up
    // to 6.9 at his F10 of 787 s against the game's 1.42). The culling there is the game's own, as
    // for the window. R2_VR_SCREEN_WIDEN=1: widened as before (A/B).
    const bool onScreen = !s_vrScreenWiden && vrCullEnv <= 0.0 && gfx::vrOnScreen();
    if (onScreen) {
        static int n = 0;
        if (n++ < 3) logf("vr", "on the VR screen: the camera keeps the game's own aspect %.4f (no widening for the headset)", c.f[1]);
    } else if (vrCull <= 0.0 && c.f[1] > 0.5 && c.f[1] < 8.0 && headCullNow(headCull) &&
               (lr != kCameraUpdateRet || cullTurnable(camera))) {
        // (a camera whose culling copy is held or rebuilt, cullTurnable, is not turned with the head:
        // its volume gets the eyes' reach from straight ahead below, not their width around the head)
        static const double cap = [] {
            const char* e = getenv("R2_VR_CULL_MAX");
            return e && *e && atof(e) >= 1.0 ? atof(e) : 4.0;
        }();
        // (the camera's own vertical tangent where it is known: the cockpits and on foot are taller
        // than the flight camera's 0.364 - Dubrillion's gunship 0.52 - and the factor from 0.364 made
        // their volume 1.4 times wider than the eyes need; hle_CullingVolume sets the width exactly)
        double tanY = 0.364;
        if (lr == kCameraUpdateRet) {
            float t;
            const u32 b = rd32(camera + 0x70);
            memcpy(&t, &b, 4);
            if (t > 0.1f && t < 3.f) tanY = t;
        }
        vrCull = std::clamp(double(headCull.tanX) / (c.f[1] * tanY), 1.0, cap);
    } else if (vrCull <= 0.0 && c.f[1] > 0.5 && c.f[1] < 8.0) {
        if (const vr::Reach r = vr::xr::cullReach(); r.tanX > 0.f) {
            static const double cap = [] {
                const char* e = getenv("R2_VR_CULL_MAX");
                return e && *e && atof(e) >= 1.0 ? atof(e) : 4.0;
            }();
            // (VR two-player, stage 3: player 1's camera in a half is 0.268 tall, not the flight
            // camera's 0.364 - its own tangent, as the head's branch above takes it; one-player VR
            // keeps the constant)
            double tanY = 0.364;
            if (vr2pAtlas() && gfx::vr2pWindowPlay() && lr == kCameraUpdateRet) {  // (routed co-op play only: a one-player mission keeps 0.364)
                const float t = bflt(rd32(camera + 0x70));
                if (t > 0.1f && t < 3.f) tanY = t;
            }
            vrCull = std::clamp(double(r.tanX) / (c.f[1] * tanY), 1.0, cap);
        }
    }
    if (vrCull > 1.0 && c.f[1] > 0.5 && c.f[1] < 8.0) {
        const double wide = rsingle(c.f[1] * vrCull);
        c.f[1] = c.ps1[1] = wide;
        double projection = wide;
        if (lr == kCameraUpdateRet) {
            const u32 bits = rd32(camera + 0x8C);
            float factor;
            memcpy(&factor, &bits, 4);
            if (factor > 0.1f && factor < 10.f) projection = rsingle(wide * factor);
        }
        gfx::noteWidenedAspect(float(projection), true);
        return;
    }
    const bool gameCulling = wideCulling <= 0 || (lr == kSceneCameraRet && wideCulling < 2);
    const double display = s_displayAspect.load(std::memory_order_relaxed);
    const double aspect = c.f[1];
    const u32 lines = pictureLines(aspect);
    // Aurora draws the frame for those lines too (its letterbox factor; gx_bridge.cpp
    // pictureLinesInOrder). With the VI off, a camera of the 4:3 aspect is a full picture's;
    // others that tell nothing (a render-to-texture view's) leave them as they were.
    if (lines) gfx::notePictureLines(lines);
    else if (std::abs(aspect / (4.0 / 3.0) - 1.0) < 0.01) gfx::notePictureLines(480);
    if (gameCulling || display < 4.0 / 3.0 + 0.01 || !(aspect > 0.5 && aspect < 8.0)) return;
    // The picture's shape as the game draws it: 4:3, or in a letterboxed frame (the 304-line
    // cinematics, the turn-around at a map's edge) 4:3 stretched by 480 / lines, which Aurora
    // stretches further to fill the display (letterbox fill). Its camera widens by what the
    // display adds on top; without it the sides were culled again during the turn-around.
    double picture = 4.0 / 3.0;
    if (lines && lines < 408) {
        static const bool noFill = getenv("R2_NO_LETTERBOX_FILL") && atoi(getenv("R2_NO_LETTERBOX_FILL"));
        if (noFill || lines < 200) return;
        picture = 4.0 / 3.0 * 480.0 / double(lines);
    }
    if (display < picture * 1.005) return;  // (the display is no wider than the picture)
    const double wide = rsingle(aspect * display / picture);
    c.f[1] = c.ps1[1] = wide;
    // the projection's aspect: the camera update multiplies by the camera's factor (+0x8C)
    double projection = wide;
    if (lr == kCameraUpdateRet) {
        const u32 bits = rd32(camera + 0x8C);
        float factor;
        memcpy(&factor, &bits, 4);
        if (factor > 0.1f && factor < 10.f) projection = rsingle(wide * factor);
    }
    gfx::noteWidenedAspect(float(projection), true);  // (mid-frame: Aurora gets it at the frame boundary)
}

// Letterboxed cinematics wider than the display (the 304-line ones: 2.1:1 on a 16:9 screen) are
// filled the other way: Aurora keeps their width and opens the picture up and down. The game
// still culled with its own, shorter volume, so the top and bottom of the opened picture had
// nothing in them: the ground's tiles ended in a black sawtooth there (Imperial Academy Heist's
// flyover, Defenders of Ralltiir's opening and the AT-AT lasso). For that camera the volume is
// built with its vertical tangent (+0x70) opened by as much, and put back after; the projection
// keeps the game's (Aurora opens it).
// (culling where the head looks: logged the first time, then at most every 10 s while it changes)
static void headCullLog(u32 camera, const vr::CullView& v, float tanX0) {
    static u64 last = 0;
    static int n = 0;
    static bool lastCinematic = false;  // (logged at once when an in-engine cutscene starts or ends)
    const bool cinematic = cinematicShown();
    if (n > 0 && tbNow() - last < 10 * kTbClock && cinematic == lastCinematic) return;
    lastCinematic = cinematic;
    last = tbNow();
    n++;
    float yaw, pitch;
    vr::lookAngles(v.turn, yaw, pitch);
    char own[48] = "the camera's own width";
    if (tanX0 > 0.f) snprintf(own, sizeof own, "the camera's own %.2f, set to it", tanX0);
    logf("vr", "culling where the head looks%s: camera %08X turned %.0f degrees %s, %.0f %s; volume %.2f x %.2f (tangents; %s); "
         "%.1f degrees ahead of the head, margin %.1f",
         cinematic ? " (in-engine cutscene)" : "", camera, std::abs(yaw) * 57.29578, yaw >= 0.f ? "right" : "left", std::abs(pitch) * 57.29578,
         pitch >= 0.f ? "up" : "down", v.tanX, v.tanY, own, v.lead * 57.29578, v.margin * 57.29578);
}

void hle_CullingVolume(Ctx& c) {
    const u32 camera = c.r[3];
    if (s_vr2pFov.camera == camera) [[unlikely]] vr2pFovRestore();  // (R2_VR_2P=window: the input as the game set it)
    if (static const bool diag = envFlag("R2_WIDE_DIAG"); diag) {
        static int n = 0;
        struct K { u32 lr, cam, a, tx, ty; };
        static K seen[64]; static int ns = 0;
        const K k{c.lr, camera, rd32(camera + 0x90), rd32(camera + 0x6C), rd32(camera + 0x70)};
        bool found = false;
        for (int i = 0; i < ns; i++) if (!memcmp(&seen[i], &k, sizeof k)) found = true;
        if (!found && n < 20000) {
            if (ns < 64) seen[ns++] = k; else seen[n % 64] = k;
            n++;
            float a, tx, ty; memcpy(&a, &k.a, 4); memcpy(&tx, &k.tx, 4); memcpy(&ty, &k.ty, 4);
            logf("wdiag", "CV lr %08X cam %08X aspect %.4f tanX %.4f tanY %.4f (x/y %.4f) vi %u", c.lr, camera, a, tx, ty, tx / ty, viXfbLines());
        }
    }
    double open = 1.0;
    float aspect;
    const u32 bits = rd32(camera + 0x90);
    memcpy(&aspect, &bits, 4);
    const u32 lines = pictureLines(aspect);
    const double display = s_displayAspect.load(std::memory_order_relaxed);
    static const bool noFill = getenv("R2_NO_LETTERBOX_FILL") && atoi(getenv("R2_NO_LETTERBOX_FILL"));
    if (settings::get().wideCulling && !noFill && lines >= 200 && lines < 408 && display > 4.0 / 3.0 + 0.01) {
        const double picture = 4.0 / 3.0 * 480.0 / double(lines);
        // (the scene's camera: its aspect is the picture's; not the small render-to-texture ones)
        if (display < picture && aspect > picture * 0.9 && aspect < picture * 1.1) open = picture / display * 1.02;
        else if (static int m = 0; display < picture && m++ < 3)
            logf("wide", "cinematic culling left as it is for a camera of aspect %.3f (picture %.3f)", aspect, picture);
    }
    // VR (vr/openxr.cpp): the culling volume opened up and down as far as the eyes reach above and
    // below straight ahead (a head looking up or down), for the scene's cameras only (their aspect
    // is the picture's or wider: not the square render-to-texture views); capped like the sides.
    // With culling where the head looks (vr::xr::cullView) the volume opens only to the eyes' own
    // height around the head's direction, and the culling camera turns (below).
    vr::CullView headCull;
    // (VR two-player, stage 3: player 2's camera - shaped for the window in this camera update,
    // hle_ViewportAspect - gets no head, no hold, no reach: the game's volume for the window's
    // frustum, as in stage 1. Head culling, its hold and the reach are view 0's alone.)
    const bool p2Cam = s_vr2pShapedCam == camera && camera != 0 && vr2pAtlas();
    // (culling where the head looks: only a camera whose copy the camera update just made, turned
    // below; cullTurnable, and the copy fresh)
    if (p2Cam) [[unlikely]] {
        static int n = 0;
        if (n < 4 && ++n)
            logf("vr2p", "atlas: player 2's camera %08X culls for the window's frustum (tangents %.3f x %.3f; no head, hold or reach)",
                 camera, double(bflt(rd32(camera + 0x6C))), double(bflt(rd32(camera + 0x70))));
    }
    bool turnWithHead = !p2Cam && aspect > 1.2f && cullTurnable(camera) && headCullNow(headCull);
    bool fresh = true;  // (the copy as the camera update just made it: not held, not turned yet)
    for (u32 i = 0; i < 12 && turnWithHead && fresh; i++) fresh = rd32(camera + 388 + 4 * i) == rd32(camera + 436 + 4 * i);
    if (turnWithHead && !fresh) {
        // Not turned: the volume used to be set to the eyes' own width all the same, around the
        // game's camera rather than the head - a head turned away from it saw the culled side
        // (and the volume narrower than the symmetric widening it replaced). Now the eyes' reach
        // from straight ahead, as for any camera that does not turn (below).
        turnWithHead = false;
        static int n = 0;
        if (n++ < 3) logf("vr", "culling where the head looks: camera %08X's culling copy is not the camera update's (held or changed): not turned, the eyes' reach instead", camera);
    }
    const bool vrScene = !p2Cam && aspect > 1.2f && (s_vrScreenWiden || !gfx::vrOnScreen());
    float writeX = 0.f;  // (not turned, in VR play: the volume's tangent sideways, written for the call; 0: the camera's own)
    if (turnWithHead) {
        float tanY0;
        const u32 b0 = rd32(camera + 0x70);
        memcpy(&tanY0, &b0, 4);
        if (tanY0 > 0.05f && tanY0 < 5.f) open = std::max(open, std::min(16.0, double(headCull.tanY) / tanY0));
    } else if (const vr::Reach r = vr::xr::cullReach(); r.tanY > 0.f && vrScene) {  // (not on the VR screen: hle_ViewportAspect)
        float tanX0, tanY0;
        const u32 bx = rd32(camera + 0x6C), b0 = rd32(camera + 0x70);
        memcpy(&tanX0, &bx, 4);
        memcpy(&tanY0, &b0, 4);
        if (tanY0 > 0.05f && tanY0 < 5.f) open = std::max(open, std::min(4.0, double(r.tanY) / tanY0));
        // sideways the camera's own tangent is the aspect hle_ViewportAspect gave it: the reach for a
        // camera that does not turn (cullTurnable), but the head's width for one whose copy was not
        // fresh after all. In VR play the pair written is held within the terrain's rows as it is
        // (a cockpit's own tangents widened by the reach reach 2.8 x 2.1, past the game's room of 1.73).
        // Out of play (an in-engine cutscene not on the VR screen) only the opening is held: the
        // camera's own tangent sideways stays as the game made it.
        if (tanX0 > 0.05f && tanX0 < 20.f && tanY0 > 0.05f && tanY0 < 5.f) {
            if (gfx::vrInPlay()) {
                float vx = std::max(tanX0, std::min(r.tanX, 4.f * tanX0)), vy = float(tanY0 * open);
                vrCullHold(vx, vy);
                writeX = vx, open = double(vy) / tanY0;  // (the held pair: below 1 where the room is smaller than the camera's own)
            } else if (const float most = vrCullRoom(); most > 0.f) {
                const float vyMost = std::sqrt(std::max(0.f, most * most - tanX0 * tanX0));
                open = std::max(1.0, std::min(open, double(vyMost) / tanY0));
            }
        }
    }
    // Culling where the head looks: the camera update keeps a copy of the camera for the culling
    // (+0x1B4: the camera's turn and place, 3x4, copied from +0x184 when the culling is not held,
    // +0x3F4) - the culling volume's corners and planes (+0x2C8 on: what TerrainSpans and the
    // object culling test against) come from it. Turned by the head for the volume alone and put
    // back after, so the game draws, aims and hears with its own camera; only what it culls
    // follows the head.
    // Test switches (VR): R2_VR_CULL_FAR (vrCullFar); R2_VR_CULL_KEEP_TAN=1: the camera's tangents
    // (+0x6C / +0x70) stay as the volume was built for the rest of the frame (the camera update
    // works them out again the next): whether a second culling stage reads them - black below the
    // game's own picture's bottom (about 21 degrees down in an AT-ST: 35800 of the Dec 7 session,
    // the floor gone from under the walker) - rather than the volume. It changes what the game
    // reads them for (0x7F3AB0B4's pixels per tangent, the level of detail), so tests only.
    static const bool keepTan = [] {
        const bool on = envFlag("R2_VR_CULL_KEEP_TAN");
        if (on) logf("vr", "R2_VR_CULL_KEEP_TAN=1: the camera's tangents left as the culling volume was built (tests)");
        return on;
    }();
    const bool vrCull = turnWithHead || writeX > 0.f;
    const float farK = vrCull ? vrCullFarNow() : 1.f;
    const bool diag = vrCullDiagOn() && !p2Cam;  // (F10's note is the headset camera's: not overwritten by player 2's)
    const bool keep = keepTan && vrCull;
    const u32 savedFar = rd32(camera + 0x98);
    if (farK > 1.f) {
        float f;
        memcpy(&f, &savedFar, 4);
        if (f > 0.f && f < 1e6f) {
            f *= farK;
            u32 fb;
            memcpy(&fb, &f, 4);
            wr32(camera + 0x98, fb);
        }
    }
    const auto note = [&](float volX, float volY, bool turned) {
        if (!diag) return;
        VrCullDiag& d = s_cullDiag;
        d.calls++;
        d.camera = camera, d.held = rd32(camera + 0x3F4), d.alt = rd32(camera + 0x3F8);
        d.head = turnWithHead || !fresh, d.checked = turnWithHead || !fresh, d.turned = turned, d.fresh = fresh, d.reach = writeX > 0.f;
        d.farK = farK;
        float t;
        u32 b = rd32(camera + 0x98);
        memcpy(&t, &b, 4), d.farDist = t;
        d.volX = volX, d.volY = volY;
        d.yaw = d.pitch = d.lead = d.margin = 0.f;
        if (turnWithHead) vr::lookAngles(headCull.turn, d.yaw, d.pitch), d.lead = headCull.lead, d.margin = headCull.margin;
        vrCullRoom(&d.rowsFactor);
        d.rows = d.room = 0;
        if (s_r13) {
            const u32 views = rd32(s_r13 - kAddr.sdaTerrainViews);
            if (views >= 0x80000000u && views < 0x81800000u) d.rows = s32(rd32(views + 0xC8)) + 1, d.room = s32(rd32(views + 0xCC));
        }
    };
    const auto own = [&](u32 off) {
        float t;
        const u32 b = rd32(camera + off);
        memcpy(&t, &b, 4);
        return t;
    };
    if (diag && aspect > 1.2f) s_cullDiag.tanX0 = own(0x6C), s_cullDiag.tanY0 = own(0x70);
    u32 savedCull[12];
    bool turned = false;
    if (turnWithHead) {
        {
            float m[12];
            for (u32 i = 0; i < 12; i++) {
                savedCull[i] = rd32(camera + 436 + 4 * i);
                memcpy(&m[i], &savedCull[i], 4);
            }
            const auto r = vr::rotation(headCull.turn);  // the turn in the camera's space (x right, y up, z back)
            for (int row = 0; row < 3; row++)
                for (int col = 0; col < 3; col++) {
                    const float v = m[row * 4 + 0] * r[0 * 3 + col] + m[row * 4 + 1] * r[1 * 3 + col] + m[row * 4 + 2] * r[2 * 3 + col];
                    u32 b;
                    memcpy(&b, &v, 4);
                    wr32(camera + 436 + 4 * u32(row * 4 + col), b);
                }
            turned = true;
            // (test: R2_VR_CULL_ALL=<units>: the volume's apex moved that far back from the camera along
            // the turned view, its far distance by as much and its sides opened to 56 degrees: a
            // reference that culls next to nothing within that distance whichever way the head
            // looks, to compare the culling where the head looks against)
            static const float cullAll = [] {
                const char* e = getenv("R2_VR_CULL_ALL");
                return e && *e ? float(atof(e)) : 0.f;
            }();
            // (only where the rows have room for it: 1.5 x 1.5 and a farther far, no hold)
            const float room = cullAll > 0.f ? vrCullRoom() : 0.f;  // (0: no terrain)
            const bool roomy = room == 0.f || room >= std::hypot(1.5f, 1.5f);
            static int refusedLogs = 0;
            if (cullAll > 0.f && !roomy && refusedLogs++ < 2)
                logf("vr", "R2_VR_CULL_ALL ignored: the terrain's rows have room for tangent %.2f only", room);
            if (cullAll > 0.f && roomy) {
                wr32(camera + 0x98, savedFar);
                u32 savedPos[3], savedX = rd32(camera + 0x6C), savedY = rd32(camera + 0x70);
                float back[3];
                for (u32 i = 0; i < 3; i++) {
                    savedPos[i] = rd32(camera + 0xC + 4 * i);
                    float p, z;
                    memcpy(&p, &savedPos[i], 4);
                    const u32 zb = rd32(camera + 436 + 4 * (i * 4 + 2));
                    memcpy(&z, &zb, 4);
                    back[i] = p + cullAll * z;
                }
                const auto put = [&](u32 a, float v) {
                    u32 b;
                    memcpy(&b, &v, 4);
                    wr32(camera + a, b);
                };
                for (u32 i = 0; i < 3; i++) put(0xC + 4 * i, back[i]);
                float far0;
                memcpy(&far0, &savedFar, 4);
                put(0x98, far0 + cullAll);
                put(0x6C, 1.5f), put(0x70, 1.5f);
                orig_CullingVolume(c);
                for (u32 i = 0; i < 3; i++) wr32(camera + 0xC + 4 * i, savedPos[i]);
                wr32(camera + 0x98, savedFar), wr32(camera + 0x6C, savedX), wr32(camera + 0x70, savedY);
                for (u32 i = 0; i < 12; i++) wr32(camera + 436 + 4 * i, savedCull[i]);
                static int n = 0;
                if (n++ < 2) logf("vr", "R2_VR_CULL_ALL: culling volume's apex %g units back, far %g", cullAll, far0 + cullAll);
                note(1.5f, 1.5f, true);
                return;
            }
        }
        // the volume as wide as the eyes need around the head's direction (the aspect, hle_ViewportAspect,
        // widened it from the flight camera's tangent; the camera's own tangent decides)
        float tanX0;
        const u32 bx = rd32(camera + 0x6C);
        memcpy(&tanX0, &bx, 4);
        // (exactly as wide: wider than the camera's own (widened from its aspect) for the eyes, or
        // narrower where that widening overshot)
        if (tanX0 > 0.05f && tanX0 < 20.f) {
            const u32 savedX = bx;
            const u32 savedY = rd32(camera + 0x70);
            float tanY;
            memcpy(&tanY, &savedY, 4);
            // (the pair written, held within the rows: the letterbox's opening may add to the eyes')
            float w = headCull.tanX, wy = open > 1.0 ? float(tanY * open) : tanY;
            vrCullHold(w, wy);
            u32 wb;
            memcpy(&wb, &w, 4);
            wr32(camera + 0x6C, wb);
            memcpy(&wb, &wy, 4);
            wr32(camera + 0x70, wb);
            orig_CullingVolume(c);
            note(w, wy, true);
            if (!keep) {
                wr32(camera + 0x6C, savedX);
                wr32(camera + 0x70, savedY);
            }
            if (farK > 1.f) wr32(camera + 0x98, savedFar);
            for (u32 i = 0; i < 12; i++) wr32(camera + 436 + 4 * i, savedCull[i]);
            headCullLog(camera, headCull, tanX0);
            return;
        }
    }
    // (VR off, or a camera VR leaves alone: nothing written but the game's own letterbox opening)
    const u32 savedX = rd32(camera + 0x6C);
    if (writeX > 0.f) {
        u32 b;
        memcpy(&b, &writeX, 4);
        wr32(camera + 0x6C, b);
    }
    if (open == 1.0) {
        orig_CullingVolume(c);
        if (aspect > 1.2f) note(own(0x6C), own(0x70), turned);
        if (writeX > 0.f && !keep) wr32(camera + 0x6C, savedX);
        if (farK > 1.f) wr32(camera + 0x98, savedFar);
        if (turned)
            for (u32 i = 0; i < 12; i++) wr32(camera + 436 + 4 * i, savedCull[i]);
        if (turnWithHead) headCullLog(camera, headCull, 0.f);
        return;
    }
    const u32 saved = rd32(camera + 0x70);
    float tanY;
    memcpy(&tanY, &saved, 4);
    const float wider = float(tanY * open);
    u32 w;
    memcpy(&w, &wider, 4);
    wr32(camera + 0x70, w);
    orig_CullingVolume(c);
    if (aspect > 1.2f) note(own(0x6C), wider, turned);
    if (!keep) {
        wr32(camera + 0x70, saved);
        if (writeX > 0.f) wr32(camera + 0x6C, savedX);
    }
    if (farK > 1.f) wr32(camera + 0x98, savedFar);
    if (turned)
        for (u32 i = 0; i < 12; i++) wr32(camera + 436 + 4 * i, savedCull[i]);
    if (turnWithHead) headCullLog(camera, headCull, 0.f);
    static int n = 0;
    if (n++ < 3) logf("wide", "culling scaled %.3fx vertically (cinematic: %u lines, picture %.3f, display %.3f; or VR)", open, lines, 4.0 / 3.0 * 480.0 / lines, display);
}

// F10's dump (gx_bridge.cpp: formatted on the bridge's thread from the copy vrSampleOnMain took):
// what the culling did with the scene's camera in the last camera update, and the terrain's rows.
std::string vrCullNote(const VrCullDiag& d) {
    if (!d.calls) return {};
    char buf[512];
    snprintf(buf, sizeof buf,
             "VR culling: camera %08X (held %u, rebuilt %u, copy %s) %s; own tangents %.3f x %.3f, volume %.3f x %.3f, far %.0f%s; "
             "head turn %.1f right %.1f up (lead %.1f, margin %.1f degrees); terrain rows %d of %d (room x%.2f of the game's)%s",
             d.camera, d.held, d.alt, !d.checked ? "not checked" : d.fresh ? "fresh" : "NOT fresh",
             d.turned ? "turned with the head" : d.reach ? "not turned: the eyes' reach" : d.head ? "not turned" : "the game's",
             d.tanX0, d.tanY0, d.volX, d.volY, d.farDist, d.farK > 1.f ? " (R2_VR_CULL_FAR)" : "", d.yaw * 57.29578f,
             d.pitch * 57.29578f, d.lead * 57.29578f, d.margin * 57.29578f, d.rows, d.room, d.rowsFactor,
             d.rows > d.room && d.room > 0 ? " OVER" : "");
    return buf;
}

// GXSetTexCoordGen2 (the SDK's, 0x7F6374AC) for a texture coordinate past GX_TEXCOORD7: the GameCube
// has 8. With the wider camera (R2_WIDE_CULLING) the game's material setup gave some draws a 9th
// (more projected shadows / light maps on them: the texgen allocator 0x7F3B55FC has no limit). The
// SDK then indexed its 8-entry matrix-index jump table with 8 and jumped into whatever followed
// it: memory corruption and a crash a few seconds later (a loading screen reading a garbage
// pointer). The extra texgen is dropped (Aurora clamps the count to 8: patch 0037).
// The skip through a movie ends it the way it ends by itself: the movie manager (the object at
// r13-0x7AA0; +0x94 the playing stream, -1 when none, +0x89 set while stopping) marks a stream
// that played out with its "ended" byte (+1), and whoever plays the movie - the mission's sequence
// controller (0x7F5BBAA0) for Escape from Hoth's intro - waits on that, then stops the stream and
// goes on. Movies play by the clock, so running the game faster left one as long as ever (51 s on
// the Death Star). Calling the manager's Stop instead (0x7F3C3C08) closed the stream without
// setting the byte: the mission waited on a black screen for good. Done from here - the movie's
// own frame (hleFrame), so the game's code needs no new hook (a new hook regenerates all of it).
// Found by the code-search agents.
static void endSkippedMovie(u32 r13) {
    const u32 mgr = rd32(r13 - kAddr.sdaMovieManager);
    if (mgr < 0x7E000000u || mgr >= 0x81800000u || rd32(mgr + 0x94) == 0xFFFFFFFFu || rd8(mgr + 0x89) || rd8(mgr + 1)) return;
    logf("skip", "movie marked ended (stream %d)", int(rd32(mgr + 0x94)));
    wr8(mgr + 1, 1);
}

// A real-time cutscene (a scene object of class CSObjServices: the game object at r13-0x7F98, its
// scene manager +4, the playing scene there; times in 24 fps frames, +0x1040 now, +0x103C its end)
// ends by itself once its time reaches the end: the scene's update then runs every event up to
// the end once more, fades and hands back to play, the same path as a scene that played out. The
// skip moves the time there, so a long cutscene ends at once instead of running out (35 s for one
// of a playtest); the game's own skip (A / Start) only works for scenes the save has seen, and drops the
// events still to come. Scenes with their time frozen (+0x1154 bit 0x20000000) are left alone.
// whether a real-time cutscene is playing, its time moving (for full-frame ones: hleFrame)
static void noteScene(Ctx& c) {
    static u32 lastTime = 0;
    const u32 game = rd32(c.r[13] - kAddr.sdaGameObject);
    u32 scene = 0;
    if (game >= 0x7E000000u && game < 0x81800000u) scene = rd32(game + 4);
    s_sceneSeen = 0;
    if (scene >= 0x7E000000u && scene < 0x81800000u && rd32(scene + 0x1014) == kAddr.csSceneVtable) {
        s_sceneSeen = scene;
        s_sceneSeenFlags = rd32(scene + 0x1154);
        s_sceneSeenTime = rd32(scene + 0x1040);
    }
    if (scene < 0x7E000000u || scene >= 0x81800000u || rd32(scene + 0x1014) != kAddr.csSceneVtable ||
        (rd32(scene + 0x1154) & 0x20000000u)) {
        s_sceneFrames = 0;
        return;
    }
    const u32 t = rd32(scene + 0x1040);
    if (t != lastTime) {
        lastTime = t;
        if (s_sceneLast != s_hleFrames) s_sceneFrames++;
        s_sceneLast = s_hleFrames;
    }
}

static void endSkippedCutscene(Ctx& c) {
    const u32 game = rd32(c.r[13] - kAddr.sdaGameObject);
    if (game < 0x7E000000u || game >= 0x81800000u) return;
    const u32 scene = rd32(game + 4);
    if (scene < 0x7E000000u || scene >= 0x81800000u || rd32(scene + 0x1014) != kAddr.csSceneVtable) return;
    if (rd32(scene + 0x1154) & 0x20000000u) return;
    const u32 now = rd32(scene + 0x1040), end = rd32(scene + 0x103C);
    float fn, fe;
    memcpy(&fn, &now, 4);
    memcpy(&fe, &end, 4);
    if (!(fe > fn)) return;
    char name[32] = {};
    for (int i = 0; i < 31; i++) {
        const char ch = char(rd8(scene + 0x1070 + i));
        if (!ch) break;
        name[i] = ch >= 32 && ch < 127 ? ch : '?';
    }
    logf("skip", "cutscene %s (id %u) moved from frame %.0f to its end, %.0f", name, rd32(scene + 0x1068), fn, fe);
    wr32(scene + 0x1040, end);
    armNoFade(scene);
}

// No fade-out after a skipped cutscene (a playtester: "If that's skipped it should be instant"). A
// cutscene that leads on to another part of the game (the intro, L_01_Yavin.02c02) ends with the
// game's screen transition, a state at kFade: +0x2C a transition is pending (0x7F20FCDC asks for
// one, the level +0x3C at 1), +0x30 a playing scene holds it back (0x7F20F9E4), +0x34 the scene
// lets it go on anyway (0x7F20FA74: in its last 7.2 frames and at its end), +0x48 no fade. Each
// frame 0x7F20F738 lowers the level by 1.5 a second while one is pending and not held back,
// unless +0x48, and the picture's brightness is the lowest of +0x3C, +0x40 and +0x44 (to
// 0x7F3B027C). The main loop (0x7F2004E8: 0x7F20FD3C) moves on once the level is under -0.1, or
// at once with +0x48. The game's own skip (A / Start in a scene the save has seen, 0x7F37F2A0)
// sets the game object's byte +0x12, and the scene's finish (its vtable's 0x24, 0x7F38094C,
// called when its update returns 0) turns that into +0x48 (0x7F20FDF8): it cuts straight to
// what comes next. This skip moves the scene's time to its end instead - a scene that played
// out, whose update clears +0x12 (0x7F37F1C4) - so the fade-out played. So from the frame a skip
// moves a scene to its end, while that scene is still the game's (it is until the transition
// goes through: its finish runs each frame meanwhile), a pending transition gets +0x48, as the
// game's own skip gives it. Nothing else changes: a scene that wasn't skipped never arms this,
// and +0x48 lasts until the next request (0x7F20FCDC) or the reset (0x7F20F8F4) puts it back.
// R2_SKIP_FADE=1: the fade-out as before (A/B).
constexpr u32 kFade = kAddr.fadeState;
static u32 s_noFadeScene = 0;  // the scene a skip moved to its end (0: none)
static u64 s_noFadeSince = 0;  // when (guest time base)

static float fadeLevel() {
    float level;
    const u32 bits = rd32(kFade + 0x3C);
    memcpy(&level, &bits, 4);
    return level;
}

static void armNoFade(u32 scene) {
    static const bool keepFade = envFlag("R2_SKIP_FADE");
    if (keepFade) {
        logf("skip", "R2_SKIP_FADE: the game's fade-out is kept");
        return;
    }
    s_noFadeScene = scene;
    s_noFadeSince = tbNow();
    if (vmMapped(kFade) && vmMapped(kFade + 0x4F))
        logf("skip", "transition state at the skip: pending %u held %u scene-end %u level %.2f no-fade %u",
             rd32(kFade + 0x2C), rd32(kFade + 0x30), rd32(kFade + 0x34), fadeLevel(), rd32(kFade + 0x48));
    skipNoFade();
}

static void skipNoFade() {
    if (!s_noFadeScene) [[likely]] return;
    // still the scene the skip ended (the game object r13-0x7F98, its scene +4), still at its end
    const u32 game = s_r13 ? rd32(s_r13 - kAddr.sdaGameObject) : 0;
    const u32 scene = game >= 0x7E000000u && game < 0x81800000u ? rd32(game + 4) : 0;
    const bool same = scene == s_noFadeScene && rd32(scene + 0x1014) == kAddr.csSceneVtable &&
                      rd32(scene + 0x1040) == rd32(scene + 0x103C);
    if (!same || tbNow() - s_noFadeSince > 10 * kTbClock) {
        logf("skip", "skipped cutscene gone (%s): no-fade watch ended",
             !same ? "another scene or none" : "10 s");
        s_noFadeScene = 0;
        return;
    }
    if (!vmMapped(kFade) || !vmMapped(kFade + 0x4F)) return;
    if (!rd32(kFade + 0x2C) || rd32(kFade + 0x48)) return;  // (no transition yet, or already no fade)
    wr32(kFade + 0x48, 1);
    logf("skip", "transition after the skipped cutscene: no fade-out, as the game's own skip (level was %.2f)", fadeLevel());
}

void hle_GXSetTexCoordGen2(Ctx& c) {
    if (c.r[3] >= 8) {
        static int logged = 0;
        if (logged < 4) {
            logged++;
            logf("gx", "GXSetTexCoordGen2 for texcoord %u (the GameCube has 8): dropped (lr %08X)", c.r[3], c.lr);
        }
        return;
    }
    orig_GXSetTexCoordGen2(c);
}

// The sky's dither (issue #19: the "checkerboard" at 48:9; issue #28: a dot pattern at 1080p). The
// material setup 0x7F3C9C00 (at 0x7F3CA9D4, for materials with flag 0x8000 at +0x14: the sky dome)
// calls DitherStage (0x7F3B5674), which adds a TEV stage CPREV + (TEXC - 0.5) * K3.R (alpha
// APREV - TEXA * K3.R) over a 4x4 RGBA8 pattern (0x0005EC40) through a projected texgen from
// position, post matrix 0x4C (XF 0x530: the projection times 143.9). K3.R is the level's dither
// strength, byte +0x5C of the block at [r13-0x7B00] (copied from the level descriptor +0x8C by
// 0x7F313448). The post matrix ties the pattern to the picture, not to pixels: it spans ~1151
// texels across the screen at any width, so above 640x480 each texel covers several pixels and
// the noise becomes a visible dot grid (a coarse diagonal checker at 5120 wide, period ~18 px).
// With strength 0 the game itself leaves the stage out (DitherStage returns before setting
// anything up); unless the game_dither setting is on (off by default) the hook takes that path, so
// nothing is read or written here. R2_RS_DITHER_OLD=1: the game's dither whatever the setting.
// Only a release whose hooks.txt has DitherStage builds this (R2_HOOK_DitherStage: every release's
// config has it; Europe 0x7F3B5898, Japan 0x7F3B5980, the same code).
#ifdef R2_HOOK_DitherStage
static bool skyDitherOn() {
    static const bool old = envFlag("R2_RS_DITHER_OLD");
    return old || settings::get().gameDither;
}
static int s_skyDither = -1;  // what the log last said (hleInit's line at start)

void hle_DitherStage(Ctx& c) {
    bool on = skyDitherOn();
    // netplay: the host's setting, sent at the handshake and kept for the session as anyCraftFrame
    // does (with the stage on, the game writes it into guest memory, which both machines hash; a
    // change in the menu on one machine, or R2_RS_DITHER_OLD on one, would read as a desync; the menu
    // row is read-only in a session). R2_DETERMINISTIC=1 test runs latch the setting too.
    static int latched = -1;
    if (deterministic()) {
        if (latched < 0) latched = settings::get().gameDither ? 1 : 0;
        on = latched == 1;
    }
    if (int(on) != s_skyDither) {  // (changed in the launcher or the menu since that line)
        logf("gfx", "sky dither: %s", on ? "the game's (game_dither=1)" : "off (game_dither=0)");
        s_skyDither = on;
    }
    if (!on) return;  // = the game's own path for strength 0
    orig_DitherStage(c);
}
#endif
bool skyDitherHooked() {
#ifdef R2_HOOK_DitherStage
    return true;
#else
    return false;
#endif
}

// The aim reticles (the AT-ST's on Ralltiir and Dubrillion, item 13). TargetingHud (0x7F5B4298)
// places each of its pieces with the HUD's 2D transform (set by 0x7F59E200 at 0x8009EEAC: the
// NDC point, then the pixel scales) at a point it projected with the scene's camera, which
// hle_ViewportAspect widened - so the point is right for the wide screen - and draws them with
// HudElementDraw (0x7F59E2D4). As 4:3 2D Aurora pulled them toward the middle by 1 / k: the
// AT-ST's reticle sat between the middle and where its shots went (at 1.9:1, 0.144 NDC from
// the middle drawn at 0.10: gx_frame_125885 draw #8005). Its pieces are bracketed for the
// bridge with the point (gfx/gx_bridge.cpp, projected2D): they keep their 4:3 shape around it
// and it stays where the game put it. The rest of the HUD (drawn elsewhere) keeps its layout.
// R2_NO_PROJECTED_SPRITES=1 turns this off too (A/B).
constexpr u32 kTargetingHud = kAddr.targetingHud, kTargetingHudEnd = kAddr.targetingHudEnd;
constexpr u32 kHudTransform = kAddr.hudTransform;  // f32 x, y (NDC), x scale, y scale
constexpr u32 kTargetingMarksBegin = kAddr.targetingMarks, kTargetingMarksEnd = kAddr.targetingMarksEnd;  // (its loops over targets)

static void gatherBp(u32 v) {
    wr8(0xCC008000, 0x61);
    wr32(0xCC008000, v);
}

// a coordinate of the point as the bridge reads it: 24-bit fixed point, 20 fraction bits
static u32 hudFixed(u32 bits) {
    float f;
    memcpy(&f, &bits, 4);
    if (!std::isfinite(f)) f = 0.f;
    const long v = std::lround(double(std::clamp(f, -7.9f, 7.9f)) * double(1 << 20));
    return u32(v) & 0xFFFFFFu;
}

// Every other caller draws a piece of the HUD's 4:3 layout at its element's point (the radar's
// ring, the weapon box, the shield ring, the wingman D-pad's highlight; mission-select panels).
// Some pieces come with the transform in their position matrix (pixel units scaled 1/320 and
// moved to the point) instead of in NDC. Aurora took those for projected sprites (the on-foot
// lock-on reticle's rule, gfx/menu.cpp) and left their point where the 4:3 layout has it while
// the rest of the HUD was drawn toward the middle by 1 / k: at 1.9:1 the D-pad's highlight
// cross (a playtest's gx_frame_18665 draws #7672-7677, x -0.86..-0.62 in 4:3, translation -0.9375)
// was drawn at -0.89..-0.72, left of its arms and labels (NDC, drawn at -0.61..-0.33). They go
// to Aurora as HUD 2D (gfx/gx_bridge.cpp, hud2D), laid out as the rest of the HUD, with the
// side of the element's point (left or right of +-kHudSideX, else the middle) for HUD-edge
// anchoring: every piece of an element then moves by the same offset.
// R2_HUD_PIECES_AS_SPRITES=1: the old placement (A/B).
constexpr float kHudSideX = 0.3f;

// --- The command cross (the wingman D-pad) in two-player play -----------------------------------
// Each HUD player has a D-pad object (made by 0x7F5B9650 for every HUD player: the words at
// r13-0x66D0 + 4 * player; object +0 its player index, +0x20 its state, 5 closed). HudPanels'
// last panel (0x7F5B9848) loops the HUD players and draws each one's object with 0x7F5B6A1C
// (r31 the object: its arms, highlight and halo, placed at the layout 0x7F7F3C44 + 16 * (player
// + 1) when there are two HUD players), which draws the icons with 0x7F5B670C (r29 the object).
// Every piece goes through HudElementDraw. The object is the player's own: its update
// (0x7F5B705C) reads that player's record and pad. So each piece's owner is known exactly: the
// caller (lr) says it is the cross, the object in the caller's register says whose.
// The bridge (gfx/gx_bridge.cpp, the command cross) is told before the piece's bracket:
// 0x7E5C5600 | 8 (a co-op level: 25-37) | player (1 or 2). Only with two HUD players (whatever
// coop_partner_cross says, so a change applies at once; R2_CROSS_OFF=1: never).
static void cmdCrossMark(const Ctx& c) {
    const bool icons = c.lr >= kAddr.cmdCrossIcons && c.lr < kAddr.cmdCrossDraw;
    u32 obj = 0;
    if (icons) obj = u32(c.r[29]);
    else if (c.lr >= kAddr.cmdCrossDraw && c.lr < kAddr.cmdCrossDrawEnd) obj = u32(c.r[31]);
    else return;
    constexpr u32 kHud = kAddr.hudPanelState;
    if (!peekable(kHud + 0x10) || rd8(kHud + 0x11) != 2) return;  // (two HUD players)
    constexpr u32 kList = kAddr.sdaBase - kAddr.sdaCmdCross;
    const auto isDpad = [&](u32 o) {
        if (o < 0x7E000000u || o >= 0x81800000u || (o & 3) || !peekable(o)) return false;
        const u32 pl = rd32(o);
        return pl <= 1 && rd32(kList + 4 * pl) == o;
    };
    // (the icons' function reuses r29 for a layout pointer before its fourth icon's two draws
    // (0x7F5B698C): there the object is the caller's r31, which its prologue saved at r1 + 0x44 -
    // 0x7F5B6A1C is its only caller and keeps the object in r31)
    if (icons && !isDpad(obj) && peekable(u32(c.r[1]) + 0x44)) obj = rd32(u32(c.r[1]) + 0x44);
    if (obj < 0x7E000000u || obj >= 0x81800000u || (obj & 3) || !peekable(obj)) return;
    const u32 player = rd32(obj);
    if (!isDpad(obj)) {
        static int said = 0;
        if (said < 4 && ++said)
            logf("cross", "command cross: a piece from %08X whose object %08X is not a D-pad's (player word %08X) - not marked", c.lr, obj,
                 player);
        return;
    }
    const s32 level = s32(rd32(kAddr.sdaBase - kAddr.sdaLevelNumber));
    const bool coop = level >= 25 && level <= 37;  // (co-op levels: notes SHARED_p2_views.md, coop_core_p2)
    gatherBp(0x7E5C5600u | (coop ? 8u : 0u) | (player + 1));
}

void hle_HudElementDraw(Ctx& c) {
    if (c.lr < kTargetingHud || c.lr >= kTargetingHudEnd) {
        static const bool off = envFlag("R2_HUD_PIECES_AS_SPRITES");
        if (off) return orig_HudElementDraw(c);
        if (gfx::cmdCrossWanted()) cmdCrossMark(c);
        float x;
        const u32 xb = rd32(kHudTransform);
        memcpy(&x, &xb, 4);
        const u32 side = x < -kHudSideX ? 1 : x > kHudSideX ? 2 : 3;
        // R2_VR_2P_LOG (VR two-player stage 0): bit 3, the element's point in the frame's bottom
        // half (player 2's HUD in a split screen); clear, the top half (gfx/gx_bridge.cpp, viewOwner).
        // A point within 0.02 of the middle, or not a number, belongs to neither half: the bracket is
        // preceded by 0x7E5C5261 and the bridge counts the piece as unknown.
        u32 half = 0;
        if (vr2pMarks()) [[unlikely]] {
            const float y = bflt(rd32(kHudTransform + 4));
            if (!(std::abs(y) > 0.02f)) gatherBp(0x7E5C5261);  // (NaN too)
            else if (y < 0.f) half = 8;
            // R2_VR_2P=window (stage 1): the element's point y itself, 8 bits over -1..1, for the
            // bridge's HUD move (vr2pHudMove: every piece of the element moves by the same amount)
            if (vr2pShape() && std::abs(y) <= 1.f)
                gatherBp(0x7E5C5400u | u32(std::clamp(std::lround((double(y) + 1.0) * 127.5), 0L, 255L)));
        }
        gatherBp(0x7E5C5241 | (side << 1) | half);
        orig_HudElementDraw(c);
        gatherBp(0x7E5C5240);
        return;
    }
    static const bool off = envFlag("R2_NO_PROJECTED_SPRITES");
    if (off) return orig_HudElementDraw(c);
    static bool logged = false;
    if (!logged) {
        logged = true;
        logf("wide", "aim reticle kept at its projected point (from %08X)", c.lr);
    }
    // VR, R2_VR_SIGHT_TOP=1: only the aim reticles are drawn in front of everything on the sight
    // plane, not the markings TargetingHud draws on targets. Those are the pieces drawn in its two
    // loops over targets (0x7F5B4AB4-0x7F5B4CD0: each target's position projected, four corner
    // pieces - the HUD element table's first four, 0x7F865138 + n * 0x6C - colored by its kind;
    // 0x7F5B4D44-0x7F5B51C4: the same four and one more, for other objects). The single pieces after
    // the loops and the one before them (elements 6, 7, 9, 10, 11, at the aim point) are the
    // reticles. The bracket's second bit says "a marking" (gfx/gx_bridge.cpp, projected2D).
    static const bool sightTop = envFlag("R2_VR_SIGHT_TOP");
    const bool marking = sightTop && c.lr >= kTargetingMarksBegin && c.lr < kTargetingMarksEnd;
    if (sightTop) {
        static u32 seen[16] = {};
        static int nSeen = 0;
        if (nSeen < 16 && std::find(seen, seen + nSeen, c.lr) == seen + nSeen) {
            seen[nSeen++] = c.lr;
            logf("vr", "R2_VR_SIGHT_TOP: TargetingHud piece from %08X: %s", c.lr,
                 marking ? "a marking on a target (keeps its depth)" : "an aim reticle (in front of everything)");
        }
    }
    gatherBp(marking ? 0x7E5C5233 : 0x7E5C5231);
    gatherBp(0x7E000000u | hudFixed(rd32(kHudTransform)));
    gatherBp(0x7E000000u | hudFixed(rd32(kHudTransform + 4)));
    orig_HudElementDraw(c);
    gatherBp(0x7E5C5230);
}

// The HUD's 4:3 panels (0x7F59DC2C: radar, weapon box, shield ring, wingman D-pad) draw their
// flashes - over the ring, the weapon box and the radar, the D-pad's highlight - as additive
// quads under the identity orthographic projection, laid out for 4:3 like the pieces under them.
// Other craft's engine glows are additive identity-orthographic quads too, but drawn with the
// scene at points the game projected with its widened camera, where Aurora's screen-position
// sprites (0013) keep their centres. 8720d6a sent every such quad as HUD 2D, which drew the
// wingmen's glows toward the middle at 1.9:1, off their nozzles (a playtest's Yavin gx_frame_3845:
// draws #6666-6681, one/one blending, x up to 1.30). The panels bracket their draws for the
// bridge (gfx/gx_bridge.cpp, hud2D): only additive quads inside go to Aurora as HUD 2D.
void hle_HudPanels(Ctx& c) {
    gatherBp(0x7E5C5251);
    orig_HudPanels(c);
    gatherBp(0x7E5C5250);
}
// --- Passcodes ---------------------------------------------------------------------------------
// Options > Passcodes (0x7F5DB1C8, the screen's update): the 8 characters, zero-padded to 1 KiB,
// go through SHA-1 1000 times (0x7F3F1180; each digest written back into the buffer after the
// code, wrapping) and the result is looked up in a table of 52 digests at 0x7F683DB4 (the same
// scheme as Rogue Leader's; every code below checked against it). A two-part code's first half
// only remembers its index (+0x32B0 of the screen's data); the second half, or a one-part code,
// calls SetCheat (0x7F319598: progress block r3 = 0x7F824EA8, cheat r4, on r5). That sets bit
// r4 & 7 of byte r4 >> 3 in the block's cheat bits (+0x2AE8, 39 of them; GetCheat 0x7F31957C)
// and, for a cheat the game keeps (0x7F319620: all but 5, 9, 10, 17 and 30), +0 = 1: the
// progress block is saved to the memory card. Loading a save (0x7F316454, the loop at
// 0x7F3164F0) sets the kept bits from the card and clears the rest, so with the codes infinite
// lives, black and white and Rudy's car last until the game is reset (Red Three's record puts
// them back: below). Some bits the game also sets itself (the arcade
// games and special features, earned by medals: 0x7F317140).
// The menu's rows set and clear the same bits and +0 as SetCheat does, from hleFrame (the
// guest's retrace) and only while both pages of the block are in the game's page table, so
// they end up in the game's save as if the codes had been entered.
namespace {
constexpr u32 kProgress = kAddr.progressBlock, kCheatBits = kProgress + 0x2AE8u;
struct Unlock {
    const char* name;
    const char* help;
    int cheat;  // SetCheat's number
};
// One list in alphabetical order of the names (the menu shows the rows as they are here), named
// after what each unlocks. Every code of the game's table is here but one: entries 8 and 9 (a
// two-part code) set cheat 4, which only swaps the level "Training" for "Training2"; it is left
// out until that level has been seen to load.
const Unlock kUnlocks[] = {
    {"Ace Mode", "Ace Mode in Options > Special Features: the game at its hardest (YNMSFY?P, then YOUDAMAN).", 8},
    {"All co-op missions (level select in co-op)", "Every co-op mission is open (SWGRCQPL, then UCHEATED).", 20},
    {"All missions (regular and bonus)", "Every regular and bonus mission is open (EEQQ?YPL, then CHE!ATER).", 19},
    {"All ships in versus", "Every craft in the versus modes (W!WSTPQB, then FREEPLAY).", 21},
    {"All single-player regular missions", "Every regular mission is open (HYWSC!WS, then NONGAMER).", 18},
    {"Art gallery", "The Art Gallery in Options > Special Features (!KOOLART).", 6},
    {"Asteroid Field (co-op)", "The co-op mission Asteroid Field (RWALPIGC, then NOWAYOUT).", 32},
    {"Beggar's Canyon race (T-16 Skyhopper)", "The Beggar's Canyon race in the T-16 Skyhopper (FRLL!CSF, then "
     "FARMBOY?).", 38},
    {"Black and white", "The whole game in black and white (NOCOLOR?). The game does not save it; Red Three puts it "
     "back at each start until it is switched off here.", 10},
    {"Co-op Endurance", "The co-op mission Endurance (WPX?FGC!, then EXCERSIZ).", 33},
    {"Credits", "The end credits in Options > Special Features (LOOKMOM!).", 0},
    {"Death Star Escape (co-op)", "The co-op mission Death Star Escape (YFCEDFRH, then DSAGAIN?).", 31},
    {"Developer commentary", "The developers' commentary in Options > Special Features (no passcode for it is known).",
     3},
    {"Documentary", "The documentary (the making of the game) in Options > Special Features (THEDUDES).", 1},
    {"Empire Strikes Back arcade", "The Empire Strikes Back arcade game (!H!F?HXS, then KOOLSTUF).", 12},
    {"Infinite lives", "Losing a ship costs no life (IIOUAOYE, then WIMPIAM!). The game does not save it; Red Three "
     "puts it back at each start until it is switched off here.", 17},
    {"Jedi starfighter", "The Jedi starfighter in the hangar (BBGMYWSX, then JEDIWHO?).", 23},
    {"Millennium Falcon", "The Millennium Falcon in the hangar (QZCRPTG!, then HANSRIDE).", 24},
    {"Music hall", "The Music Hall in Options > Special Features (HARKHARK).", 7},
    {"Naboo starfighter", "The Naboo starfighter in the hangar (RTWCVBSH, then BFNAGAIN).", 22},
    {"Return of the Jedi arcade", "The Return of the Jedi arcade game (!?ATH!RD, then GAME?YES).", 13},
    {"Rudy's car (\"Buick\")", "Rudy's car, a Buick Electra, in the hangar (AXCBPRHK, then WHATTHE?). The game does "
     "not save it; Red Three puts it back at each start until it is switched off here.", 30},
    {"Slave I", "Boba Fett's Slave I in the hangar (TGBCWLPN, then ZZBOUNTY).", 25},
    {"Star Wars arcade", "The original Star Wars arcade game (RTJPFC!G, then TIMEWARP).", 11},
    {"TIE Advanced (co-op)", "The TIE Advanced in the co-op hangar (VDX?WK!H, then ANOKSHIP).", 27},
    {"TIE Bomber", "The TIE Bomber in the hangar (JASDJWFA, then !DABOMB!).", 29},
    {"TIE Fighter (co-op)", "The TIE Fighter in the co-op hangar (MCKEMAKD, then ONESHOT!).", 26},
    {"TIE Hunter", "The TIE Hunter in the hangar (FRRVBMJK, then LOOKOUT!).", 28},
};
constexpr int kCount = int(sizeof kUnlocks / sizeof kUnlocks[0]);
constexpr int kBytes = 5;  // cheats 0..38
// 0x7F319620: the cheats SetCheat does not mark for saving
bool cheatKept(int n) { return n != 5 && n != 9 && n != 10 && n != 17 && n != 30; }
std::atomic<u64> s_bitsSeen{0};  // the cheat bits as hleFrame last read them
std::atomic<bool> s_bitsKnown{false};
std::atomic<u64> s_setBits{0}, s_clearBits{0};  // asked for by the menu, not applied yet
// The record in the settings (passcodes / passcodes_set): the launcher's rows show and change it
// before the game has loaded its save, and it goes into the game's bits when the save loads
// (0x7F316454, called through a table: hle_ProgressLoad) and at the first frame the block is there
// (a new card, no save). The game's bits come back into the record once they are its own: after
// a save has loaded, or when the record already decides every bit. Before that the bits are the
// block's empty start, and taking them would switch off everything the save holds (a row
// switched in the game's menu then goes into the record alone).
// Only the rows' bits: the ones the game earns itself (medals) stay its own.
u64 rowBits() {
    u64 m = 0;
    for (const Unlock& u : kUnlocks) m |= u64(1) << u.cheat;
    return m;
}
const u64 kRowBits = rowBits();
bool s_recordApplied = false;  // (the game's thread only)
bool s_saveLoaded = false;
std::atomic<bool> s_saveLoading{false}, s_applyRecord{false};
}  // namespace

namespace unlocks {
int count() { return kCount; }
const char* section(int) { return nullptr; }
const char* name(int i) { return i >= 0 && i < kCount ? kUnlocks[i].name : ""; }
const char* help(int i) { return i >= 0 && i < kCount ? kUnlocks[i].help : ""; }
int state(int i) {
    if (i < 0 || i >= kCount || !s_bitsKnown.load(std::memory_order_relaxed)) return -1;
    return (s_bitsSeen.load(std::memory_order_relaxed) >> kUnlocks[i].cheat) & 1;
}
int recorded(int i) {
    if (i < 0 || i >= kCount) return -1;
    const settings::Settings& s = settings::get();
    return int((s.passcodes & s.passcodesSet) >> kUnlocks[i].cheat) & 1;
}
void record(int i, bool on) {
    if (i < 0 || i >= kCount) return;
    settings::Settings& s = settings::get();
    const u64 m = u64(1) << kUnlocks[i].cheat;
    s.passcodesSet |= m;
    s.passcodes = on ? s.passcodes | m : s.passcodes & ~m;
}
void set(int i, bool on) {
    if (i < 0 || i >= kCount) return;
    const u64 m = u64(1) << kUnlocks[i].cheat;
    (on ? s_setBits : s_clearBits).fetch_or(m);
    (on ? s_clearBits : s_setBits).fetch_and(~m);
    // shown at once (the next frame confirms it)
    s_bitsSeen.store(on ? s_bitsSeen.load() | m : s_bitsSeen.load() & ~m);
    // the record takes this row at once: before the save has loaded the rest of the block is
    // not the save's yet, and taking it all would switch off what the save holds
    record(i, on);
    settings::save();
}
}  // namespace unlocks

// From hleFrame: the menu's changes go in, the bits come out.
static void unlocksFrame() {
    // R2_UNLOCKS=<seconds>:all or <seconds>:<row numbers> (comma-separated, from 0): switched on
    // that long after the start (tests of the menu's rows; the game loads its save from the card
    // at boot, over anything set before)
    static const char* env = getenv("R2_UNLOCKS");
    static const u64 envStart = tbNow();
    if (env && double(tbNow() - envStart) / double(kTbClock) >= atof(env)) {
        const char* list = strchr(env, ':') ? strchr(env, ':') + 1 : env;
        const std::string l = std::string(",") + list + ",";
        for (int i = 0; i < kCount; i++)
            if (!strcmp(list, "all") || l.find("," + std::to_string(i) + ",") != std::string::npos) unlocks::set(i, true);
        env = nullptr;
    }
    // (the block is bss in the game's virtual memory: a page not mapped now waits for a later frame
    // rather than taking the game's page fault from the retrace)
    if (!vmMapped(kProgress) || !vmMapped(kCheatBits)) return;
    if (s_saveLoading.load()) return;  // (a retrace in the middle of the save's load: its bits half set)
    u64 bits = 0;
    for (int b = 0; b < kBytes; b++) bits |= u64(rd8(kCheatBits + u32(b))) << (8 * b);
    u64 on = s_setBits.exchange(0), off = s_clearBits.exchange(0);
    settings::Settings& st = settings::get();
    // (before a save has loaded, the game empties the block at boot after the first frames: the
    // record goes in again, also for a new card that has no save to load)
    const bool emptied = !s_saveLoaded && !(bits & kRowBits) && (st.passcodes & st.passcodesSet & kRowBits);
    if (!s_recordApplied || s_applyRecord.exchange(false) || emptied) {
        s_recordApplied = true;
        const u64 want = st.passcodesSet & kRowBits;
        if (want) logf("unlock", "the recorded passcodes go in: %010llX of %010llX", (unsigned long long)(st.passcodes & want),
                       (unsigned long long)want);
        // (the menu's changes since stay on top)
        on |= st.passcodes & want & ~off;
        off |= ~st.passcodes & want & ~on;
    }
    const u64 nb = (bits | on) & ~off;
    if (nb != bits) {
        bool kept = false;
        for (int b = 0; b < kBytes; b++)
            if (u8(nb >> (8 * b)) != u8(bits >> (8 * b))) wr8(kCheatBits + u32(b), u8(nb >> (8 * b)));
        for (const Unlock& u : kUnlocks)
            if (((bits ^ nb) >> u.cheat) & 1) {
                if (cheatKept(u.cheat)) kept = true;
                logf("unlock", "%s %s%s", u.name, (nb >> u.cheat) & 1 ? "on" : "off",
                     cheatKept(u.cheat) ? " (kept in the game's save)" : " (not in the game's save: Red Three keeps it)");
            }
        if (kept) wr32(kProgress, 1);  // as SetCheat does: the game saves the block
        bits = nb;
    }
    static u64 lastLogged = ~u64(0);
    if (bits != lastLogged) {
        logf("unlock", "cheat bits %010llX", (unsigned long long)bits);
        lastLogged = bits;
    }
    s_bitsSeen.store(bits, std::memory_order_relaxed);
    s_bitsKnown.store(true, std::memory_order_relaxed);
    // the record follows the game's bits once they are the game's own
    if ((s_saveLoaded || (st.passcodesSet & kRowBits) == kRowBits) &&
        ((st.passcodes ^ bits) & kRowBits || (st.passcodesSet & kRowBits) != kRowBits)) {
        st.passcodes = bits & kRowBits;
        st.passcodesSet = kRowBits;
        logf("unlock", "the record follows the game: %010llX", (unsigned long long)st.passcodes);
        settings::save();
    }
}

// The progress block's load from the save (0x7F316454, from 0x7F3ECD34 at boot with r4 the
// block): it sets the kept cheat bits from the card and clears the rest, so the record goes in
// again after it.
static void hle_ProgressLoad(Ctx& c) {
    s_saveLoading = true;
    gfn::ProgressLoad(c);
    s_saveLoaded = true;
    s_applyRecord = true;
    s_saveLoading = false;
    logf("unlock", "the game loaded its save");
}

// The Jedi starfighter and co-op Raid on Bespin. BuildHangar (0x7F334490, at a mission's load)
// fills three craft lists (bytes, 50 ends each): shown 0x7F66CE44, flyable 0x7F66CE88 and offered
// 0x7F66CECC, and keeps the two players' craft from its mission table at r13 - 0x5C98 / - 0x5C94
// (50: one player). The mission's own craft go in all three (0x7F335330). A co-op hangar
// (0x7F3340F0) puts the passcode craft (CraftAvail 0x7F3181DC) only in shown and offered
// (0x7F335484) until the mission has been completed once (0x7F318C14), when its extra-craft table
// (0x7F746F6A) adds them as flyable too. In the hangar a craft object can share its bay with
// another (its +0x54 link): the object stays hidden while the linked craft is on the shown list
// (0x7F28E3C4). The Jedi starfighter (craft 28, cheat 23) shares the bay of the second A-wing,
// and Raid on Bespin (mission 0x20) has both players in A-wings, so with the passcode entered
// before that mission was completed player 2's A-wing was hidden behind a Jedi starfighter that
// could not be flown, and the mission could not be started. In a co-op hangar a Jedi starfighter
// on the shown list is now flyable at once, as the game makes it once the mission has been
// completed: player 2 flies it in place of the A-wing the first time. With the passcode off (the
// Cheats tab) the bay holds the A-wing again. The save and the single-player hangars are not
// touched.
// --- Tatooine Training's time of day -------------------------------------------------------------
// The front end (0x7F5EE8B0, 0x7F5EF444) calls 0x7F326940, which reads the console's clock
// (OSGetTime, OSTicksToCalendarTime) and keeps one of four numbers at r13 - sdaTimeOfDay: 0 for
// 6:00-9:59, 1 for 10:00-15:59, 2 for 16:00-19:59, 3 for 20:00-5:59. Tatooine Training's setup reads
// it when the level loads: its fog and sky colors (0x7F325E24) and its resources (0x7F326760); the
// mission's script (0x7F4F267C) and its end (0x7F316A38: a progress bit for each time of day flown)
// read it during and after the mission. The slot is zero (bss) until the game's check runs.
// The setting tatooine_time other than "clock" puts its choice in the slot, as if the clock had
// shown an hour in that range, for this level alone (the game's other clock checks still follow
// the clock: cpu.cpp timeBaseInit). It is written only while no level is loaded (the level's GPU
// ring, r13 - sdaGpuRing, is 0 between levels) or at once after the game's own check has written
// the slot (that runs only in the front end), never during a mission: the lighting, the script's
// check and the progress bit always agree with the level as it was loaded. A change made during a
// mission applies from the next level load.
// The log line ("time of day: ...") comes only once the slot holds a value the game's check or
// the setting put there: at boot the slot is set to kUnset, which the game's check overwrites
// (before the check runs nothing reads it: its readers are Tatooine Training's, reached through
// the front end). USA only (settings::kTatooineTimeVerified).
static bool s_todAfterLoad = false;  // a save state was loaded (hleAfterLoad): the slot is the state's
static void timeOfDayFrame() {
    if constexpr (!settings::kTatooineTimeVerified) return;
    constexpr u32 kSlot = kAddr.sdaBase - kAddr.sdaTimeOfDay;  // (main.dol small data: always mapped)
    constexpr u32 kUnset = 0xFFFFFFFFu;
    static const char* const kName[4] = {"morning", "day", "evening", "night"};
    static bool armed = false;
    static u32 lastSeen = kUnset;  // the slot as this function last left it
    static int applied = -1;       // the setting last put in the slot (-1: the clock)
    if (!armed) {
        // the first retrace: long before the front end (the logos); the game's bss is cleared
        armed = true;
        if (rd32(kSlot) == 0) wr32(kSlot, kUnset);
        lastSeen = rd32(kSlot);
        return;
    }
    u32 v = rd32(kSlot);
    // (only 0x7F326940 writes the slot besides this function; a save state's slot is the state's
    // own, not a new reading of the clock: taken as it is, and logged)
    const bool loaded = s_todAfterLoad;
    s_todAfterLoad = false;
    if (v > 3) {  // the game's check has not run yet
        lastSeen = v;
        return;
    }
    const bool gameWrote = v != lastSeen && !loaded;
    const bool noLevel = rd32(kRingObjPtr) == 0;
    // (-1: the clock. Netplay, the deterministic clock: always the clock, which is the same on both
    // machines there, cpu.cpp timeBaseInit; the setting is each player's own and would desync them)
    const int forced = deterministic() ? -1 : int(settings::get().tatooineTime) - 1;
    const u32 clock = guestClockSeconds() % 86400;
    const char* why = loaded ? "as the loaded save state holds it" : "from the game's clock check";
    if (noLevel || gameWrote) {
        if (forced >= 0 && v != u32(forced)) {
            wr32(kSlot, u32(forced));
            v = u32(forced);
        } else if (forced < 0 && applied >= 0 && !gameWrote) {
            // back to the clock: what the game's own check gives for the clock now
            const u32 h = clock / 3600;
            v = h >= 6 && h <= 9 ? 0 : h >= 10 && h <= 15 ? 1 : h >= 16 && h <= 19 ? 2 : 3;
            wr32(kSlot, v);
            why = "the setting back to clock: the game's ranges for the clock now";
        }
        applied = forced;
    }
    if (forced >= 0 && applied == forced && v == u32(forced)) why = "forced by the setting tatooine_time";
    if (v != lastSeen || loaded) {
        logf("hle", "time of day: Tatooine Training's lighting set %u (%s), %s; the game's clock %02u:%02u%s", v,
             kName[v], why, clock / 3600, clock / 60 % 60, noLevel ? "" : " (in a level)");
        lastSeen = v;
    }
}

// --- any_craft: every craft in every hangar that lets the player choose ---------------------------
// How the game decides (USA code, read for this setting): when a mission is picked, 0x7F323E00 (from
// 0x7F200940, the choice of the next level) calls BuildHangar (0x7F334490) with the mission number,
// which looks the mission up in its table
// (0x7F746F84, 12-byte entries: +0 mission, +2 hangar level or 74 for none, +4 / +5 the players'
// craft), empties the three lists, puts the mission's craft in all three and then lets the
// single-player builder (0x7F333D5C) or the co-op one (0x7F3340F0) add the hangar's other craft:
// only shown (0x7F335918: parked, not chosen), shown and offered (0x7F335484), or all three
// (0x7F335330). The passcode craft go in only when their cheat bit is set (CraftAvail 0x7F3181DC,
// 0x7F31957C), and a craft becomes flyable (the list the hangar's launch checks) only as the
// mission's own craft or, once the mission has been completed (0x7F318C14), through the extra-craft
// table 0x7F746F54. The game then loads the hangar level the table names: 11, 12, 13 or 14 (the
// level number now is the word at kAddr.sceneRowValue).
// In the hangar each bay is an object of the hangar level with a fixed craft (0x7F2924C8). Each
// frame (0x7F29478C, from a vtable) it is drawn while its craft is on the shown list (0x7F28E3C4)
// and can be chosen while its craft is flyable and the bay allows a choice at all (+0x60,
// 0x7F28E528). Nothing else reads the lists in a hangar: a craft number with no bay in this hangar
// shows nothing and cannot be chosen, and the hangar's models do not depend on the lists (its load,
// 0x7F4B63C8 / 0x7F319F84, never reads them). The craft chosen goes to r13 - 0x6BA8 (0x7F3224F8),
// the mission's level reads it for each player (0x7F32247C) and its load sizes each player's craft
// buffer from that craft and then loads its archive (0x7F4B63C8: the same path the passcode craft
// take), so any craft the game has a bay for is loaded properly when chosen.
// With the setting on, once the lists have settled and the hangar level is up, the craft below and
// every craft the game already put on any list go on all three lists: every bay of this hangar is
// drawn and can be launched. What is left out, and why:
// - missions with no hangar (on foot, speeder bike, walker, fixed-craft stages): no hangar level
//   loads, nothing is touched (the game still builds lists for them: their own craft only);
// - the hangars the game gives no choice: single-player mission 20 and co-op missions 28 and 34
//   (Strike at the Core: player 2's craft changes between its stages); their builders park the
//   craft as scenery (0x7F333D9C, 0x7F33414C);
// - craft numbers 50 and up: 50 ends a list, 51-53 are what the arcade passcodes (cheats 11-13)
//   put in hangar 13, not craft; they keep the game's own handling;
// - craft that no hangar builder ever places (the speeder bike, the walkers, the T-16 and the other
//   fixed mission craft): they have no bay anywhere.
// The front end's list of a mission's craft (0x7F5F39C4) calls BuildHangar and reads the lists at
// once, before any retrace, so it is not changed. The save is not touched: no cheat bit and no
// progress bit is written; the medals record the mission as the game does for any craft it allows.
// USA only (settings::kAnyCraftVerified). With the setting off nothing is written.
namespace {
// Every craft number the four hangar builders place (0x7F333D5C, 0x7F3340F0), in their order. The
// ones a passcode proves (CraftAvail's cheat bit): 6 Millennium Falcon (24), 10 TIE fighter (26),
// 12 TIE bomber (29), 13 TIE hunter (28), 14 TIE advanced (27), 18 Slave I (25), 20 Naboo
// starfighter (22), 21 Rudy's car (30), 28 Jedi starfighter (23); 0 is the X-wing (a co-op run's
// log). 1, 2, 4, 5 and 16 are the hangars' Rebel craft, not named from the code.
constexpr u8 kAnyCraft[] = {0, 1, 2, 4, 5, 6, 10, 12, 13, 14, 16, 18, 20, 21, 28};
constexpr u8 kListEnd = 50;
}  // namespace
// Returns true when it wrote the lists (the next retraces log and settle them again).
static bool anyCraftFrame(const u8* shown, u32 nShown, const u8* flyable, u32 nFlyable, const u8* offered, u32 nOffered,
                          u32 player2) {
    if constexpr (!settings::kAnyCraftVerified) return false;
    constexpr u32 kShown = kAddr.hangarShown, kFlyable = kAddr.hangarFlyable, kOffered = kAddr.hangarOffered;
    constexpr u32 kMission = kAddr.sdaBase - kAddr.sdaHangarMission;
    constexpr u32 kListBytes = 64;  // (each list has 68 bytes, the next one's start; the game stops at 63)
    // netplay: the value both machines agreed on at the handshake, kept for the session (a change in
    // the menu on one machine would build different lists on the two)
    static int latched = -1;
    bool on = settings::get().anyCraft;
    if (deterministic()) {
        if (latched < 0) latched = on ? 1 : 0;
        on = latched == 1;
    }
    if (!vmMapped(kAddr.sceneRowValue)) return false;
    const s32 level = s32(rd32(kAddr.sceneRowValue));
    if (level < 11 || level > 14) return false;  // (not in a hangar)
    const s32 mission = s32(rd32(kMission));
    const bool coop = player2 != kListEnd;
    const bool fixed = coop ? (mission == 28 || mission == 34) : mission == 20;
    auto has = [](const u8* v, u32 n, u8 c) { return std::find(v, v + n, c) != v + n; };
    // the craft wanted: kAnyCraft and everything already on a list (below 50)
    u8 want[kListBytes];
    u32 nWant = 0;
    auto addWant = [&](u8 c) {
        if (c < kListEnd && nWant < kListBytes && !has(want, nWant, c)) want[nWant++] = c;
    };
    for (u32 i = 0; i < nShown; i++) addWant(shown[i]);
    for (u32 i = 0; i < nOffered; i++) addWant(offered[i]);
    for (u32 i = 0; i < nFlyable; i++) addWant(flyable[i]);
    for (u8 c : kAnyCraft) addWant(c);
    std::string added, addedFlyable;
    u32 nAdded = 0, nAddedFlyable = 0;
    bool wrote = false;
    if (on && !fixed) {
        // appended after the game's own entries (its order and its first craft stay as they are)
        auto append = [&](u32 at, const u8* v, u32 n, std::string* note, u32* count) {
            u32 len = n;
            for (u32 i = 0; i < nWant; i++) {
                if (has(v, n, want[i])) continue;
                if (len + 1 >= kListBytes) break;  // (room for the end marker)
                wr8(at + len++, want[i]);
                if (note) {
                    *note += " " + std::to_string(want[i]);
                    ++*count;
                }
            }
            if (len != n) {
                wr8(at + len, kListEnd);
                wrote = true;
            }
        };
        append(kShown, shown, nShown, &added, &nAdded);
        append(kOffered, offered, nOffered, nullptr, nullptr);
        append(kFlyable, flyable, nFlyable, &addedFlyable, &nAddedFlyable);
    }
    // one line for each hangar (its settled lists), with the setting on or off: the craft numbers on
    // the shown list (a number whose bay this hangar lacks shows nothing) and what any_craft added
    std::string ids;
    for (u32 i = 0; i < nShown; i++) ids += " " + std::to_string(shown[i]);
    char head[160];
    snprintf(head, sizeof head, "hangar level %d, mission %d, %s: shown %u craft (flyable %u):", int(level), int(mission),
             coop ? "co-op" : "one player", nShown, nFlyable);
    std::string line = head + (ids.empty() ? std::string(" none") : ids);
    if (coop) line += settings::get().sameCraft ? "; same_craft on" : "; same_craft off";
    if (!on)
        line += "; any_craft off";
    else if (fixed)
        line += "; any_craft on, but this mission's hangar gives no choice: left as the game made it";
    else if (wrote)
        line += "; added by any_craft: shown +" + std::to_string(nAdded) + (added.empty() ? std::string() : " (" + added.substr(1) + ")") +
                ", flyable +" + std::to_string(nAddedFlyable) +
                (addedFlyable.empty() ? std::string() : " (" + addedFlyable.substr(1) + ")") + ": now shown " +
                std::to_string(nShown + nAdded) + ", flyable " + std::to_string(nFlyable + nAddedFlyable);
    else
        line += "; any_craft on: nothing left to add";
    static std::string lastLine;
    if (line != lastLine) {
        lastLine = line;
        logf("hangar", "%s", line.c_str());
    }
    return wrote;
}

// The hangar level the game runs now, or 0 (same_craft, the mission-start line).
// r13 - 0x7F94 is not cleared when a level ends: the game's main loop (0x7F200000) deletes the
// level and zeroes only r13 - 0x7F98 (0x7F200610), builds the next level (0x7F32291C) and only
// then stores the new pointers (0x7F20035C, 0x7F20039C). The word at kAddr.sceneRowValue changes
// only when the new level's initializer runs (0x7F31A1C4), which may be after that. Until then
// the number still says hangar while 0x7F94 holds the deleted hangar, whose memory the next
// level (a co-op level is 0x6F8-0x70C bytes, shorter than +0x750) may already be using, or the
// next level itself. So the hangar must also be the level the game runs now (r13 - 0x7F98, 0
// from the delete until the factory returns), and the level number the factory stores while it
// builds (r13 - 0x7CA4, 0x7F31AE88) must be the same hangar number.
static u32 hangarNow() {
    constexpr u32 kLevelPtr = kAddr.sdaBase - kAddr.sdaLevelObject;
    if (!vmMapped(kAddr.sceneRowValue)) return 0;
    const s32 level = s32(rd32(kAddr.sceneRowValue));
    if (level < 11 || level > 14) return 0;  // (not in a hangar)
    if (s32(rd32(kAddr.sdaBase - kAddr.sdaLevelNumber)) != level) return 0;
    const u32 obj = rd32(kLevelPtr);
    if (!obj || obj != rd32(kAddr.sdaBase - kAddr.sdaGameObject)) return 0;
    if (!(obj >= 0x7E000000u && obj < 0x81800000u) || !vmMapped(obj + 0x108) || !vmMapped(obj + 0x757)) return 0;
    return obj;
}

// --- same_craft: both players may choose the same craft in a co-op hangar -------------------------
// The hangar level is the level object (r13 - 0x7F94; its class's update 0x7F334660 runs
// 0x7F334838 for each player). For player p it keeps +0x748[p], the bay the cursor is on, and
// +0x750[p], the bay locked in with A (written only at 0x7F334ABC; a locked player's update returns
// at once, 0x7F3348A4; the mission starts once every player has locked, 0x7F334E70). A bay is a
// handle: bits 0-14 the object's index, bit 15 which table, bits 16-23 must be 0, bits 24-31 are
// not read when it is resolved (0x7F334A04, 0x7F335268, 0x7F33A4F4). The taken test is in
// 0x7F335234 (bay may be chosen): after the flyable test it returns 0 when another player's
// +0x750 equals the bay's handle exactly; 0x7F334838 uses that result for the greyed look
// (0x7F336D94, when the cursor moves) and to refuse A. Nothing else reads +0x750 (every use of the
// offset in the hangar's code, 0x7F334838 / 0x7F334E70 / 0x7F335234, was checked).
// With the setting on, a locked bay's handle gets bit 24: it still resolves to the same bay
// wherever it is read, but no longer equals the handle the other player's cursor holds, so the
// craft stays open to the other player. The craft each player flies is taken at the lock
// (0x7F334B1C: the bay's craft), so it does not change.
// Two of the same craft in one co-op mission is the game's own case: the mission table gives both
// players craft 4 (a co-op hangar's log: "flyable 4, ..., player 2 craft 4") or two A-wings (Raid
// on Bespin), and the mission's load (0x7F4B63C8) gives each player a craft buffer of its own and
// loads the craft's archive for each, so the second craft is a full instance of its own.
// Written from the retrace like Gecko codes (hw.cpp: once per field, between the game's frames),
// so a lock made in one frame is open to the other player in the next. USA only
// (settings::kAnyCraftVerified). With the setting off nothing is written.
static void sameCraftFrame() {
    if constexpr (!settings::kAnyCraftVerified) return;
    constexpr u32 kOpen = 0x01000000u;  // (bit 24: not read by the handle's resolution)
    static int latched = -1;            // (netplay: the handshake's value, as in anyCraftFrame)
    bool on = settings::get().sameCraft;
    if (deterministic()) {
        if (latched < 0) latched = on ? 1 : 0;
        on = latched == 1;
    }
    if (!on) return;
    const u32 obj = hangarNow();
    if (!obj) return;
    const u32 players = rd32(obj + 0x108);
    if (players != 2) return;  // (one player: no one to take a craft from; more: not a hangar's)
    for (u32 p = 0; p < players; p++) {
        const u32 at = obj + 0x750 + 4 * p;
        const u32 h = rd32(at);
        // a locked bay of the game's own shape: an index, bits 16-23 clear, not yet opened
        if (!(h & 0xFFFFu) || (h & 0xFFFFu) == 0xFFFFu || (h & 0x00FF0000u) || (h & 0xFF000000u)) continue;
        wr32(at, h | kOpen);
        logf("hangar", "same_craft: player %u locked bay %04X in; it stays open to the other player", p + 1, h & 0xFFFFu);
    }
}

// --- same_craft: two players leaving from one bay (the crash of Dec 9) -----------------------------
// When every player has locked a bay the hangar plays the fly-out. For each player with a bay
// (the bay objects at r13 - 0x6AD8[p], stored by 0x7F38FCA0 at the lock) it loads that bay's
// fly-out archive (0x7F390204 -> the level's virtual +0xB8, 0x7F322654 -> 0x7F3E715C -> 0x7F3E4730)
// and, when the fly-out is over, unloads it (0x7F38FB08 -> 0x7F39026C -> the level's virtual +0xC0,
// 0x7F322714 -> 0x7F3E4970). The archive's name is made from the level's name, its stage and the
// bay's fly-out number (bay +0x58), so two players in one bay name the same archive.
// The load walks the list of loaded archives (r13 - 0x6990, the name at entry +0x1C) and returns
// at once when the name is already there (0x7F3E47E8): one entry, no count. The unload walks the
// same list and takes the entry out, with no test for "not found" (0x7F3E4998 leaves the loop with
// r30 = 0 and 0x7F3E49C8 reads through it). So with both players in the same bay the archive is
// loaded once and unloaded twice, and the second unload reads address 0: the fatal error 12 s
// after the second lock (r30 = 0, r3 = the last name comparison, calls 0x7F3E49AC < 0x7F32274C <
// 0x7F3902B4 < 0x7F38FC2C). The game never meets this: its own hangar refuses a taken bay.
// The fix stands in for 0x7F322714 in the call table (it is only ever called through the level's
// vtable, so nothing is regenerated). It makes the name the way the game does (the game's own
// sprintf with the game's format), looks for it in the list, and runs the game's function only
// when the archive is still loaded. An unload of an archive that is not loaded is left out: there
// is nothing to take out, and the first unload already freed it. Every other case runs the game's
// function unchanged. R2_SAME_CRAFT_UNLOAD=0 leaves the game's function alone (to see the crash).
// Each player's fly-out objects are made per player from the one archive (0x7F38FCD0) and are
// deleted before the unloads (0x7F38FB58), so one unload balances the one load.
constexpr u32 kFlyoutUnloadFn = 0x7F322714u, kGuestSprintf = 0x800196D4u, kFlyoutNameFormat = 0x7F739B00u;
constexpr u32 kSdaArchiveList = 0x6990u, kSdaFlyoutBay = 0x6AD8u, kSdaLockedCraft = 0x7C80u, kSdaMissionCraft = 0x6BA8u;
static GuestFn s_flyoutUnloadOrig = nullptr;
static bool guestMapped(u32 a) { return isMem1(a) || vmMapped(a); }
static void hle_FlyoutUnload(Ctx& c) {
    constexpr u32 kFrame = 0x60u, kNameMax = 0x50u;  // (the game's own frame here is 0x58 with the name at +8)
    const u32 level = u32(c.r[3]), number = u32(c.r[4]), lr = c.lr, sp = u32(c.r[1]);
    char name[kNameMax + 1] = "";
    bool known = false, loaded = false;
    if (guestMapped(level + 0x6D8) && guestMapped(level + 0x6DF) && guestMapped(sp - kFrame) && guestMapped(sp - 1)) {
        // the name, by the game's sprintf in a frame of our own below the caller's (as 0x7F322720-0x7F322740)
        const u32 buf = sp - kFrame + 8;
        c.r[1] = sp - kFrame;
        wr32(u32(c.r[1]), sp);
        wr8(buf, 0);
        c.r[3] = buf, c.r[4] = kFlyoutNameFormat, c.r[5] = rd32(level + 0x6D8), c.r[6] = rd32(level + 0x6DC) + 1, c.r[7] = number;
        c.setcrbit(6, false);  // (no floating-point arguments)
        c.lr = 0x7F322744u;
        dispatch(c, kGuestSprintf);
        for (u32 i = 0; i < kNameMax; i++)
            if (!(name[i] = char(rd8(buf + i)))) break;
        c.r[1] = sp, c.r[3] = level, c.r[4] = number, c.lr = lr;
        // the list of loaded archives, as 0x7F3E4990-0x7F3E49B0 walks it
        known = name[0] != 0 && strlen(name) < kNameMax;
        u32 e = rd32(u32(c.r[13]) - kSdaArchiveList);
        for (int n = 0; known && e && !loaded; n++) {
            if (n >= 4096 || !guestMapped(e) || !guestMapped(e + 0x1C + kNameMax)) {
                known = false;  // (not the list this code expects: the game's function decides)
                break;
            }
            loaded = true;
            for (u32 i = 0; i <= kNameMax; i++) {
                const char g = char(rd8(e + 0x1C + i));
                if (g != name[i]) loaded = false;
                if (!loaded || !g) break;
            }
            e = rd32(e);
        }
    }
    if (known && !loaded) {
        static int said = 0;
        if (said++ < 8)
            logf("hangar", "fly-out archive '%s' (bay fly-out %u) is not loaded any more: this unload is left out (two players left from "
                 "the same bay: the game loads the archive once and would unload it twice, reading through a null pointer)", name, number);
        return;
    }
    s_flyoutUnloadOrig(c);
}
static void flyoutUnloadInit() {
    if constexpr (!settings::kAnyCraftVerified) return;
    const char* e = getenv("R2_SAME_CRAFT_UNLOAD");
    if (e && *e == '0') {
        logf("hangar", "R2_SAME_CRAFT_UNLOAD=0: the game's fly-out unload (%08X) is left alone (two players in one bay crash at the fly-out's end)", kFlyoutUnloadFn);
        return;
    }
    s_flyoutUnloadOrig = lookupFn(kFlyoutUnloadFn);
    if (s_flyoutUnloadOrig) replaceFn(kFlyoutUnloadFn, hle_FlyoutUnload);
    else logf("hangar", "the fly-out unload (%08X) was NOT FOUND: two players in one bay crash at the fly-out's end", kFlyoutUnloadFn);
}

// One line when every player of a hangar has locked a bay (the mission's start; reads only): each
// player's bay (hangar +0x750[p]; "open" = marked by same_craft), the craft taken at the lock
// (r13 - 0x7C80[p], 0x7F334B2C: what the mission is given), the bay object the fly-out uses
// (r13 - 0x6AD8[p]) with its fly-out number (+0x58), and the mission's own craft word
// (r13 - 0x6BA8[p], read by 0x7F32247C; 50 = none set). Written once the values have been the same
// for two retraces (the lock stores them one after another). USA only.
static void hangarStartLine() {
    if constexpr (!settings::kAnyCraftVerified) return;
    static std::string last;
    static bool said = false;
    const u32 obj = hangarNow();
    const u32 players = obj ? rd32(obj + 0x108) : 0;
    bool all = players == 1 || players == 2;
    for (u32 p = 0; all && p < players; p++) all = (rd32(obj + 0x750 + 4 * p) & 0xFFFFu) != 0;
    if (!all) {
        said = false, last.clear();
        return;
    }
    if (said) return;
    char text[160];
    snprintf(text, sizeof text, "mission start: hangar level %d, mission %d, %u player%s", s32(rd32(kAddr.sceneRowValue)),
             s32(rd32(kAddr.sdaBase - kAddr.sdaHangarMission)), players, players == 1 ? "" : "s");
    std::string line = text;
    u32 bays[2] = {0, 0};
    for (u32 p = 0; p < players; p++) {
        const u32 h = rd32(obj + 0x750 + 4 * p), bay = rd32(kAddr.sdaBase - kSdaFlyoutBay + 4 * p);
        const bool bayOk = bay >= 0x7E000000u && bay < 0x81800000u && !(bay & 3) && guestMapped(bay + 0x58) && guestMapped(bay + 0x5B);
        bays[p] = bayOk ? bay : 0;
        snprintf(text, sizeof text, "; player %u: bay %04X%s, craft %d given to the mission, bay object %08X (fly-out %d), mission's craft word %d",
                 p + 1, h & 0xFFFFu, (h & 0xFF000000u) ? " (open)" : "", s32(rd32(kAddr.sdaBase - kSdaLockedCraft + 4 * p)), bay,
                 bayOk ? s32(rd32(bay + 0x58)) : -1, s32(rd32(kAddr.sdaBase - kSdaMissionCraft + 4 * p)));
        line += text;
    }
    if (players == 2 && bays[0] && bays[0] == bays[1])
        line += s_flyoutUnloadOrig ? "; both players leave from the same bay (one fly-out archive: its second unload will be left out)"
                                   : "; both players leave from the same bay (the fly-out's second unload is NOT guarded)";
    if (line != last) {
        last = line;
        return;
    }
    said = true;
    logf("hangar", "%s", line.c_str());
}

static void hangarFrame() {
    sameCraftFrame();  // (every frame: a lock can come at any time, settled lists or not)
    hangarStartLine();
    constexpr u32 kShown = kAddr.hangarShown, kFlyable = kAddr.hangarFlyable, kOffered = kAddr.hangarOffered;
    constexpr u32 kPlayer2Craft = kAddr.sdaBase - kAddr.sdaPlayer2Craft;  // (r13 is 0x800A88A0)
    constexpr u8 kJedi = 28, kEnd = 50;
    constexpr u32 kMax = 64;  // (each list has 68 bytes, the next one's start)
    if (!vmMapped(kShown)) return;  // (the three lists share a page)
    struct List {
        u8 v[kMax];
        u32 n;
        bool has(u8 craft) const { return std::find(v, v + n, craft) != v + n; }
    };
    auto read = [](u32 at) {
        List l{};
        while (l.n < kMax && (l.v[l.n] = rd8(at + l.n)) != kEnd) l.n++;
        return l;
    };
    const List shown = read(kShown), flyable = read(kFlyable), offered = read(kOffered);
    const u32 player2 = rd32(kPlayer2Craft);
    // (each new set of lists in the log: a mission's hangar, for checking a report)
    std::string lists;
    for (const List* l : {&shown, &flyable, &offered}) {
        lists += l == &shown ? "shown" : l == &flyable ? ", flyable" : ", offered";
        for (u32 i = 0; i < l->n; i++) lists += " " + std::to_string(l->v[i]);
    }
    lists += ", player 2 craft " + std::to_string(player2);
    static std::string lastLists;
    const bool settled = lists == lastLists;  // (unchanged since the last retrace: BuildHangar is done)
    if (!settled) {
        lastLists = lists;
        logf("craft", "hangar craft: %s", lists.c_str());
        return;
    }
    if (anyCraftFrame(shown.v, shown.n, flyable.v, flyable.n, offered.v, offered.n, player2)) return;
    if (player2 == kEnd || !shown.has(kJedi) || flyable.has(kJedi) || flyable.n + 1 >= kMax) return;
    wr8(kFlyable + flyable.n, kJedi);
    wr8(kFlyable + flyable.n + 1, kEnd);
    logf("craft", "co-op hangar: the Jedi starfighter is flyable here now (in place of the A-wing that shares its bay)");
}

// The loader's compressed streams (0x7F3E7E6C reads one: zlib inflate over 32 KiB chunks read
// from the disc through the game's I/O thread). The chunk read that starts a stream (0x7F3E7D18,
// called from 0x7F3E832C, and from 0x7F3E7BC0 when a stream leaves its prefetched blocks) is
// issued without the stream's lock and counted only after the request is queued: read so far
// +0x28, issued +0x34, outstanding +0x38. If the read completes before that, the I/O thread's
// callback (0x7F3E80A0 -> 0x7F3E80E4) comes in between and preempts the loader: it then sees
// nothing outstanding and nothing read, queues the read again into the same chunk, and the
// stream is handed twice its length. On a GameCube the drive takes milliseconds, far longer than
// the loader's next few instructions; here a fast-loading read completes in about 0.1 ms of host
// time, and anything the host does in between (an interrupt, a frame) can be longer. A playtester's
// freeze of November 26 (14:58 log, item 40): a 0x3444-byte stream read twice (+0x28 0x6888,
// +0x34 2), inflate found no zlib header (the second read was landing on the chunk) and the
// loader, which never checks inflate's result, looped at priority 13 for good, above the game
// thread. Such a completion (nothing outstanding yet) now leaves the next read alone: the stop
// flag (+0x40) is held for the callback, and the loader queues the next chunk itself when it
// releases this one (0x7F3E7C40), as it does for every later chunk.
static u32 s_streamRaces = 0;
static void hle_StreamReadDone(Ctx& c) {
    const u32 status = c.r[3], id = c.r[4], lr = c.lr, sp = c.r[1];
    u32 stream = 0;
    if (status == 0) {  // the stream, as the callback looks it up (0x7F2064BC: the I/O request's record)
        c.r[1] = sp - 0x40;
        wr32(c.r[1], sp);
        c.r[3] = id;
        c.r[4] = c.r[1] + 8;
        c.lr = kAddr.streamReadDoneRet;
        gfn::StreamRecordLookup(c);
        if (c.r[3]) stream = rd32(c.r[1] + 8);
        c.r[1] = sp;
    }
    // The flag holds a value of our own and is cleared afterwards only if it still does: the
    // callback can wait on the stream's lock, and a stream closed meanwhile (0x7F3E854C sets the
    // flag to 1, waits until nothing is outstanding, then frees its buffers) must stay stopped.
    // Cleared unconditionally, its loader could go on reading into buffers being freed.
    constexpr u32 kOurStop = 0x52335354u;  // "R3ST"
    const bool early = stream && s32(rd32(stream + 0x38)) <= 0 && rd32(stream + 0x40) == 0;
    if (early) {
        wr32(stream + 0x40, kOurStop);
        if (s_streamRaces++ < 20) logf("game", "stream %08X: a read finished before the loader counted it (next read left to the loader)", stream);
    }
    c.r[3] = status;
    c.r[4] = id;
    c.lr = lr;
    gfn::StreamReadDone(c);
    if (early && rd32(stream + 0x40) == kOurStop) wr32(stream + 0x40, 0);
}

// HOTAS flight sim controls (experimental, hotas.h flightSimRoll; docs/HOTAS_FLIGHT_MODEL.md).
// The fighters' flight step each frame (the four fighter classes, vtables 0x7F770188, 0x7F772DF0,
// 0x7F7766F8, 0x7F777840; both functions below are only ever called through them, so they are
// replaced in the table and no code is regenerated):
// - 0x7F43F5EC (slot 0x810) turns the controller into the craft's turn rates, degrees a second, at
//   +0x3FC (pitch, about the craft's own right), +0x400 (yaw, about the world's up) and +0x404
//   (roll, about its own nose). The main stick's X gives both yaw and roll there: the roll steers
//   the bank toward the turn's (about 40 degrees at full), and nothing levels it afterwards.
// - 0x7F441AB4 (slot 0x630, later in the same frame) adds the knocks (+0x6A4) into +0x3F0 (the
//   step), lets 0x7F440FE4 (slot 0x618) limit it - a step that would bank the craft past the
//   craft's limits (its handling data, slot 0x178: +0x4C / +0x50, -38.4 / 38.4 degrees for the
//   B-wing; pitch +0x40 / +0x44) or that is tiny is zeroed - then rotates the orientation
//   (quaternion +0x2DC, set by 0x7F42E5E4) by step * dt: roll, then pitch, then yaw.
// With flight sim controls the main stick's X carries only the yaw axis (hotas.cpp); here the roll
// rate becomes the stick's roll axis (rolling without turning, yawing without banking) and the bank
// limit lets it through, so the craft rolls all the way round. Only the craft flown from the
// stick's port (its input object, +0x524, holds the port at +0); AI craft have none.
// degrees a second at full roll: the FLIGHT STICK page's "Roll speed" (hotas_roll_rate, default 180)
static float simRollRate() { return float(std::clamp(settings::get().hotasRollRate, 60, 400)); }
static bool simCraft(u32 craft, float& roll) {
    int port = 0;
    if (!hotas::flightSimRoll(port, roll)) return false;
    const u32 input = rd32(craft + 0x524);
    return input && rd32(input) == u32(port);
}
// R2_FS_LOG=<n> (tests): the rates' and limits' numbers for the stick's craft every n frames
static u32 simLogEvery() {
    static const u32 n = getenv("R2_FS_LOG") ? u32(atoi(getenv("R2_FS_LOG"))) : 0;
    return n;
}
static u32 s_simFrame = 0;
// Pitch and yaw at full strength together. Both reach the game as the pad's main stick (yaw its X,
// pitch its Y), and the SDK's PADClamp (0x8002DA3C, region 15 / 72 / 40) holds the stick inside an
// octagon: full pitch with full yaw comes out as about 0.56 of each, so pulling while yawing
// weakened both (playtest, November 29: "pitch interferes with yaw"). For the stick's craft, while the
// game turns the stick into rates, its input object holds each axis as the pad would give it with
// the other one centered (full at 87 / 127 of the travel, as PADClamp gives along an axis, but with
// no dead zone of its own: the stick's is the only one), shaped by the stick's response curve; afterwards
// the clamped values are put back for everything else. The game's own curves and rates still apply
// to each axis. R2_FS_AXES=pad (tests): the clamped stick, as before.
// the fighter flown from each port (it ran the fighters' rate step, below): its vtable as it was
static u32 s_fighter[4] = {}, s_fighterVt[4] = {};
static u32 s_fighterFrame[4] = {};  // (s_aimFrames when that port's fighter last ran its rate step: still flying)

// Player 2's own auto roll and auto level (settings p2_auto_roll / p2_auto_level; the maintainer,
// two-player co-op: one player's should not change the other's).
// The game's Settings page (title options and the pause menu: 0x7F5DC428 toggles, 0x7F5DC1B0 shows)
// keeps six switches in one halfword of the save's progress block, +0x2ADC (0x7F827984), and
// writes them with 0x7F318D5C. The flight code never reads that word. Instead 0x7F438FE4 (a vtable
// function: no direct caller) copies it into each craft: +0x6C4 = bit 0x4, +0x6C0 = bit 0x8,
// +0x6D4 = both, and +0x6C0 = 0 when the player's record (players + 9960 * craft +0x2B8, +0x26CC)
// is set. The fighters' functions that steer by themselves read only the craft's copy:
// 0x7F43D004 (+0x6C4) and 0x7F43CBC8 (+0x6C0, which acts when both sticks are at rest) clear their
// "acting" bit in +0x2BC (0x20000 / 0x10000; the limiter 0x7F440FE4 steps aside while one is set)
// whenever the craft's field is 0, and may set it (the assist engaged) only while the field is
// nonzero and the sticks are at rest; the rotation step 0x7F441AB4 reads +0x6D4.
// So the game already holds the two per craft; one page fills both craft. A field of 1 (the word's
// bit set) lets the assist act: the game's ON. A field of 0 keeps it out: OFF (proven on the PC,
// Dec 10: see kAssistBitIsOn below). +0x6C4 = AUTO ROLL (the page's row 3, bit 0x4), +0x6C0 = AUTO
// LEVEL (row 4, bit 0x8), from the game's GAME SETTINGS page and 0x7F5BA5EC (Dec 10). Observed Dec 10:
// +0x6C4 = 1 rolls a banked craft back wings-level once the stick is let go; what AUTO LEVEL (+0x6C0)
// does is not yet seen (nothing changed in a bank or after a one-second pull).
// Here, before the fighters' rate step (which runs every frame for each player's fighter; the
// steps that read the fields see the values that frame or the next), player 2's craft (+0x2B8 == 1,
// with an input object) gets the setting's values; with both settings at Same nothing is written
// (the game's own values, as before). Back to Same while flying, the craft is given the page's
// values once (the game's own copy, rebuilt as 0x7F438FE4 does). One-player play has no player 2 craft; netplay is left alone (each machine would apply
// its own settings); the save is not touched. Every release: offsets inside the craft and the
// block are the same (the same instructions; docs/REGIONS.md), the block by game_addr.h.
// R2_ASSIST_LOG=<n> (tests): each player's craft fields, the page's bits and whether each assist is
// acting, every n frames and whenever they change.
constexpr u32 kSettingsWordOff = 0x2ADCu;  // (in the progress block: the Settings page's switches)
constexpr u32 kPlayersSda = 0x790Cu;       // (r13 - this: the players' records; every release)
// (review, December 9: the records are 9,960 bytes in the USA and European releases but 9,964 in
// Japan's, a field added at +9952 (docs/REGIONS.md, "A structure that grew"). With 9960 the Japanese
// build read player 2's +0x26CC four bytes early, another field. +0x26CC itself is below +9952, so
// it is the same offset in every release.)
#if defined(R2_GAME_GWXJ13)
constexpr u32 kPlayerRecordSize = 9964u;
#else
constexpr u32 kPlayerRecordSize = 9960u;
#endif
// (player 2's craft while it had values of its own: 0 none; back to Same, it gets the page's copy once)
static u32 s_p2AssistCraft = 0;
// Which way round the word's bits go: a set bit (the craft's field 1) is the assist ON, everywhere:
// player 2's rows, player 1's rows, the pause menu's swap and the log. Proven on the PC (Dec 10) two
// ways: (a) in scripted banks the craft whose +0x6C4 is 1 rolls back level and only it ever shows the
// game's own "engaged" bit (+0x2BC 0x20000); with 0 it stays banked; (b) the game's own GAME SETTINGS
// page shows AUTO ROLL OFF and AUTO LEVEL OFF for the word 0033 (bits 0x4 and 0x8 clear). Up to
// vr2m-14 this was false (bit set = Off), so every On row gave the game's Off and the reverse.
constexpr bool kAssistBitIsOn = true;
// (the word's bit for a switch being on / off, and the reverse)
static u32 assistBit(bool on, u32 bit) { return on == kAssistBitIsOn ? bit : 0u; }
static bool assistBitOn(u32 word, u32 bit) { return ((word & bit) != 0) == kAssistBitIsOn; }

// Dec 9 21:09 report ("changing them in the start menu overrides the options selected for player 2"):
// the write below used to happen only over values it recognized (the page's copy or its own last
// write), so any other value the game put in the craft (its reset 0x7F43A30C writes 1 / 1, e.g. at a
// respawn) stopped it for good, and it had no way to see a copy made after it in the same frame.
// Now (1) player 2's craft gets player 2's values at every rate step while a row is not Same, and
// (2) in the USA build the game's copy itself (0x7F438FE4, only ever reached through the craft's
// table: no direct caller) is replaced by one that runs the game's and then puts each player's own
// values in, so no copy of the page, whenever the game makes it, reaches player 2's craft.
// R2_ASSIST_HOOK=0 leaves the game's copy alone (the per-frame write stays).
constexpr u32 kAssistCopyFn = 0x7F438FE4u;  // (USA)
static GuestFn s_assistCopyOrig = nullptr;
// player 1's switches changed on the F1 CONTROLS rows: each player's craft is given the page's copy at
// its next rate step (bit 0 player 1, bit 1 player 2 while its rows say Same), as the game would
static u32 s_assistApply = 0;
// R2_ASSIST_LOG: per player, the craft, the values wanted, the fields before and after this code's
// write at the last rate step, and the game's copies since the last line (count, caller)
struct AssistSeen {
    u32 craft = 0, want = 0, before = 0, after = 0, flags = 0, copies = 0, copyLr = 0, copyGave = 0, wrote = 0;
};
static AssistSeen s_assistSeen[2];

// Each player's own two switches in the game's pause menu (the maintainer, December 9: "each player
// can turn theirs on and off"). Two-player play, USA build. OFF by default since Dec 9 21:18 (the
// maintainer: "enabled for P1, then have the menu options grayed out": both players set theirs on the F1
// page, the game's two rows are locked, below); R2_PAUSE_ASSIST=1 turns it on (and the game's rows live).
// The game does not keep who paused: its Start test (0x7F5BEB28, from the pause update 0x7F5BAF20)
// ORs every pad's Start press, and the pause menu's input helpers (0x7F5BDE40 and its siblings)
// take every pad too. Its functions are all called directly, so none can be replaced at run time.
// But the menu reads and writes the switches only in the save's word (the pause menu's getter
// 0x7F5BA5EC and toggle 0x7F5BA76C read 0x7F827984 every time; the store 0x7F318D5C writes it and
// sets the block's +0 to 1). So here, once a frame: the pause screen is up while 0x7F866114 +4 is
// nonzero (only 0x7F5BAF20 sets it, as the screen opens; its close path and the level's reset
// 0x7F5BAE7C clear it). The same screen also shows the game's message boxes (0x7F5BB6C8 asks for it
// with +0x28 = 1); a Start pause asks with +0x28 = 0 (0x7F5BB8DC, called only after the Start test),
// so only that one counts here. Who asked is taken as the request (+8) appears: the pad whose Start
// went down last, within half a second. When the pause then opens in a co-op level and that pad
// flies player 2's fighter, the word's auto roll / auto level bits (0x4 / 0x8) are swapped for
// player 2's own (the settings p2_auto_roll / p2_auto_level; Same: player 1's) while it stays open.
// A change on the page there becomes player 2's setting (On / Off, saved in settings.ini; the F1
// CONTROLS rows show it), and a change of the F1 rows meanwhile goes into the word. When the pause
// closes (or the level goes), player 1's two bits go back into the word (the other four switches
// stay as the page left them: they are shared). A pause by player 1 changes nothing: the page is
// player 1's (and player 2's while player 2's rows say Same). Nothing in the game is replaced;
// one-player play, versus (when its co-op flag is not 1), the front end's Options page (no pause
// there), netplay and the other releases (0x7F866114 is the USA's) are left alone.
// The memory card (review, December 9): the pause menu itself saves the card. Leaving a sub-page
// (B, or its Back row: 0x7F5BBAA0 at 0x7F5BC54C) calls the save 0x7F318724 when the block's +0
// ("changed") is set, and the save copies the block, this word included, at once (0x7F3162A4). Every
// save the game makes in play is behind that mark (0x7F2CB368, the pause menu's two; the front end's
// 0x7F5FB6EC is not, but runs only in the front end, after the level is gone). So while player 2's
// bits are in the word the mark is held at 0 here, every frame, and remembered; when player 1's bits
// are back it is set again if the game had set it (a shared switch changed, or it was set before
// the pause), so that save holds player 1's values. A save state taken meanwhile holds player 1's
// bits too (beforeStateSave, below).
namespace pauseassist {
constexpr bool kVerified = game::detail::sameId(R2_GAME_ADDR_RELEASE, "GLRE64");
constexpr u32 kPauseState = 0x7F866114u;  // (+4: nonzero while the pause menu is open; USA)
constexpr u32 kBits = 0xCu;                // (the word's auto roll 0x4 and auto level 0x8)
constexpr u32 kCoopFlag = 0x7F827B60u;     // (1 in a co-op level: its base 0x7F322DB0 sets it; the campaign's 0)
static bool on() {
    static const bool v = [] {
        // (Dec 9 21:18: off by default, the maintainer's design is one place to set them, the F1 page,
        // with the game's own rows locked; R2_PAUSE_ASSIST=1 brings this back and leaves those rows live)
        const char* e = getenv("R2_PAUSE_ASSIST");
        return kVerified && e && *e == '1';
    }();
    return v;
}
static bool s_swapped = false;    // player 2's bits are in the word now
static u32 s_level = 0;           // the level object the swap was made in
static u32 s_p1Bits = 0;          // player 1's two bits, kept while player 2's are in the word
static u32 s_p2Bits = 0;          // player 2's two bits as last put in the word or seen there
static u32 s_wordAtOpen = 0;
// the block's "changed" mark: set at the open; held at 0 here since (while the word's two bits are
// not player 1's); a switch moved while it read 0 (a save may have caught player 2's bits)
static bool s_dirtyAtOpen = false, s_markHeld = false, s_saveSuspect = false;
static bool s_p1Changed = false;  // (player 1's F1 rows changed player 1's bits meanwhile: the mark set at the close)
static u32 s_seenWord = 0;  // (the word as last seen here while the swap lasts)
// the pause just asked for (+8 with +0x28 = 0): the pad whose Start went down last, 4 both at once,
// -1 none seen; and the frame it was asked
static int s_askPort = -1;
static u32 s_askFrame = 0;
static bool wasAsked = false;
static settings::P2Assist s_roll = settings::P2Assist::Same, s_lvl = settings::P2Assist::Same;
// after player 2's pause: for 2 s player 1's craft is given player 1's copy back if it holds the copy
// of player 2's bits (in case the game copied the word into the craft during the pause or the frame
// it closed; when 0x7F438FE4 runs is not known)
static u32 s_guardUntil = 0, s_guardBits = 0;
static u32 s_playerLevel[2] = {}, s_playerPort[2] = {~0u, ~0u};  // (each player's fighter: level, pad port)
static bool wasOpen = false;  // (the pause menu was open last frame)
// the two bits a player's settings give, Same taking the page's (kAssistBitIsOn: which way round)
static u32 bitsFor(settings::P2Assist roll, settings::P2Assist level, u32 page) {
    const auto one = [](settings::P2Assist a, u32 bit, u32 page) -> u32 {
        return a == settings::P2Assist::Same ? page & bit : assistBit(a == settings::P2Assist::On, bit);
    };
    return one(roll, 0x4u, page) | one(level, 0x8u, page);
}
}  // namespace pauseassist
// the craft's two fields (bit 0 +0x6C4, bit 1 +0x6C0) as 0x7F438FE4 copies them from the word's bits
static u32 assistCopy(u32 bits, bool held) {
    return (bits & 0x4u ? 1u : 0u) | (bits & 0x8u && !held ? 2u : 0u);
}

// the craft's own record's hold (players + record size * index, +0x26CC: 0x7F438FE4 then clears +0x6C0)
// (a cleared field is the assist off: while the record's +0x26CC is set the game keeps +0x6C0's assist off)
static bool assistHeld(u32 player) {
    const u32 players = rd32(kAddr.sdaBase - kPlayersSda);
    return players >= 0x7E000000u && players < 0x81800000u && rd32(players + kPlayerRecordSize * player + 0x26CC) != 0;
}
// the two bits a player's craft should be given now (the word's, or player 1's / player 2's own), and
// whether that differs from what the game's copy of the word gives (then this code must write)
static u32 assistWantedBits(u32 player, u32 word, bool& own) {
    const settings::Settings& st = settings::get();
    const u32 p1Bits = pauseassist::s_swapped ? pauseassist::s_p1Bits : word & pauseassist::kBits;
    if (player == 0) {
        own = pauseassist::s_swapped && p1Bits != (word & pauseassist::kBits);
        return p1Bits;
    }
    own = st.p2AutoRoll != settings::P2Assist::Same || st.p2AutoLevel != settings::P2Assist::Same;
    return pauseassist::bitsFor(st.p2AutoRoll, st.p2AutoLevel, p1Bits);
}
// writes a craft's two fields and +0x6D4 as 0x7F438FE4 would from these bits
static void assistWrite(u32 craft, u32 bits, bool held) {
    const u32 v = assistCopy(bits, held);
    wr32(craft + 0x6C4, v & 1u);
    wr32(craft + 0x6C0, v >> 1 & 1u);
    wr32(craft + 0x6D4, bits & 0x4u && bits & 0x8u ? 1u : 0u);  // (from the two before the hold, as the game's)
}
// (the fields now: bit 0 +0x6C4, bit 1 +0x6C0)
static u32 assistFields(u32 craft) { return (rd32(craft + 0x6C4) ? 1u : 0u) | (rd32(craft + 0x6C0) ? 2u : 0u); }

// The game's copy of the word into a craft (0x7F438FE4, USA), replaced at hleInit: the game's own
// code first, then each player's own values (player 2's rows not Same; player 1's while player 2's
// bits are in the word for player 2's pause menu). Anything else: the game's copy as it made it.
static void hle_AssistCopy(Ctx& c) {
    const u32 craft = u32(c.r[3]), lr = u32(c.lr);
    s_assistCopyOrig(c);
    const u32 player = rd32(craft + 0x2B8);
    if (player > 1u || !rd32(craft + 0x524)) return;  // (a player's craft: AI craft have no input object)
    AssistSeen& seen = s_assistSeen[player];
    seen.copies++, seen.copyLr = lr, seen.copyGave = assistFields(craft);
#if R2_ASSIST_NETPLAY
    if (netplay::active()) return;
#endif
    bool own = false;
    const u32 bits = assistWantedBits(player, rd16(kAddr.progressBlock + kSettingsWordOff), own);
    if (!own) return;
    assistWrite(craft, bits, assistHeld(player));
    seen.wrote++;
}

static void coopAssist(u32 craft) {
    const u32 player = rd32(craft + 0x2B8);
    if (player > 1u || !rd32(craft + 0x524)) return;  // (a player's craft: AI craft have no input object)
#if R2_ASSIST_NETPLAY
    if (netplay::active()) return;
#endif
    // (the pause menu's owner: which pad port flies each player's fighter in this level)
    pauseassist::s_playerLevel[player] = rd32(kAddr.sdaBase - kAddr.sdaGameObject);
    pauseassist::s_playerPort[player] = rd32(rd32(craft + 0x524));
    const u32 word = rd16(kAddr.progressBlock + kSettingsWordOff);
    // (the two fields as the game left them since this craft's last rate step, before anything below
    // writes them)
    const u32 found = assistFields(craft);
    const bool held = assistHeld(player);
    bool own = false;
    const u32 bits = assistWantedBits(player, word, own);
    const u32 want = assistCopy(bits, held);
    // the copy of player 2's bits the game made into player 1's craft while they were in the word for
    // player 2's pause menu, or in the 2 s after (when the game's copy is not replaced: other
    // releases have no pause swap, so this is the USA's R2_ASSIST_HOOK=0 case)
    const bool pauseCopy = pauseassist::s_swapped || s_aimFrames < pauseassist::s_guardUntil;
    if (player == 0 && pauseCopy) {
        const u32 p2PauseBits = pauseassist::s_swapped ? pauseassist::s_p2Bits : pauseassist::s_guardBits;
        if (found != want && found == assistCopy(p2PauseBits, held)) {
            assistWrite(craft, bits, held);
            logf("assist", "player 1's craft %08X held player 2's pause-menu copy (+0x6C4 %u +0x6C0 %u): player 1's own put back "
                           "(+0x6C4 %u +0x6C0 %u)", craft, found & 1u, found >> 1, want & 1u, want >> 1);
        }
    }
    // player 2's own values: written at every rate step, whatever the craft holds (the game's copy of
    // the page, its reset's 1 / 1, the constructor's 0 / 0, a save state's). Back to Same: the page's
    // copy once, as 0x7F438FE4 makes it.
    if (player == 1 && (own || s_p2AssistCraft == craft)) {
        assistWrite(craft, bits, held);
        s_p2AssistCraft = own ? craft : 0;
    }
    // player 1's switches changed on the F1 rows: the page's copy at once (player 1, and player 2 while
    // its rows say Same), as the game's own copy would make it
    const u32 applyBit = 1u << player;
    if (s_assistApply & applyBit) {
        s_assistApply &= ~applyBit;
        if (!own || player == 0) assistWrite(craft, bits, held);
    }
    AssistSeen& seen = s_assistSeen[player];
    seen.craft = craft, seen.want = want, seen.before = found, seen.after = assistFields(craft), seen.flags = rd32(craft + 0x2BC);
}

// R2_ASSIST_LOG=1 (tests; any value): once a second, while the two players' wanted values differ or
// anything moved since the last line (a craft, a value wanted or held, a game copy), one line with both
// players: craft, values wanted, the fields found at the rate step (before this code's write) and after
// it, whether each assist acts, and the game's copies of the page into that craft since the last line
// (how many, the last one's caller, what it gave, how many this code then wrote over). From hleFrame.
static void assistLogFrame() {
    static const bool on = getenv("R2_ASSIST_LOG") != nullptr;
    if (!on) return;
    static u32 lastFrame = 0, lastKey[2] = {~0u, ~0u};
    if (s_aimFrames - lastFrame < 60u) return;
    const AssistSeen& a = s_assistSeen[0];
    const AssistSeen& b = s_assistSeen[1];
    const auto key = [](const AssistSeen& s) { return s.craft ^ (s.want << 1) ^ (s.before << 3) ^ (s.after << 5) ^ (s.flags >> 9 & 0xC0u); };
    const bool differ = a.craft && b.craft && a.want != b.want;
    const bool moved = key(a) != lastKey[0] || key(b) != lastKey[1] || a.copies || b.copies;
    // (with R2_FAIL_LOG on as well, the two players' settings differing is not news each second: only a
    // change is logged, so the failure log is not buried; Dec 9 logs)
    if (!moved && (!differ || failLogOn())) return;
    lastFrame = s_aimFrames, lastKey[0] = key(a), lastKey[1] = key(b);
    const settings::Settings& st = settings::get();
    const u32 word = vmMapped(kAddr.progressBlock + kSettingsWordOff) ? rd16(kAddr.progressBlock + kSettingsWordOff) : 0u;
    char part[2][320];
    for (int p = 0; p < 2; p++) {
        AssistSeen& s = s_assistSeen[p];
        const auto onOff = [](u32 field) { return assistBitOn(field ? 1u : 0u, 1u) ? "on" : "off"; };
        snprintf(part[p], sizeof part[p],
                 "player %d craft %08X wants roll %s level %s (+0x6C4 %u +0x6C0 %u), found +0x6C4 %u +0x6C0 %u, after %u %u, acting roll %u "
                 "level %u; game copies %u (last from %08X, gave %u %u; written over %u)",
                 p + 1, s.craft, onOff(s.want & 1u), onOff(s.want & 2u), s.want & 1u, s.want >> 1, s.before & 1u, s.before >> 1, s.after & 1u,
                 s.after >> 1, s.flags >> 17 & 1u, s.flags >> 16 & 1u, s.copies, s.copyLr, s.copyGave & 1u, s.copyGave >> 1, s.wrote);
        s.copies = s.wrote = 0;
    }
    logf("assist", "%s | %s | the word %04X (0x4 %u 0x8 %u)%s; player 2 rows roll %s level %s%s", part[0], part[1], word, word >> 2 & 1u,
         word >> 3 & 1u, pauseassist::s_swapped ? " (player 2's pause menu: player 2's bits)" : "", settings::p2AssistName(st.p2AutoRoll),
         settings::p2AssistName(st.p2AutoLevel), differ ? "; the two differ" : "");
}

// Player 2's pause menu (above, before coopAssist): once a frame, from hleFrame
namespace pauseassist {
static void log2(const char* what, u32 word) {
    const settings::Settings& st = settings::get();
    logf("assist", "pause menu: %s; the word %04X (auto roll bit 0x4 %u, auto level bit 0x8 %u); player 2 setting roll %s level %s",
         what, word, word >> 2 & 1, word >> 3 & 1, settings::p2AssistName(st.p2AutoRoll), settings::p2AssistName(st.p2AutoLevel));
}
// while player 2's bits are in the word: a change on the game's page becomes player 2's setting; a
// change of the F1 rows goes into the word. And the save's "changed" mark is held at 0 (above).
static void follow(u32 at) {
    settings::Settings& st = settings::get();
    u32 word = rd16(at), cur = word & kBits;
    const bool dirty = rd32(kAddr.progressBlock) != 0;
    // (the store sets the mark with the word; a switch that moved while it reads 0 means a save cleared
    // it in the same frame, the toggle and leaving the page at once: the card may hold player 2's bits
    // until the next save, which the mark set at the close brings about)
    if (word != s_seenWord && !dirty && !s_saveSuspect) {
        s_saveSuspect = true;
        log2("a switch moved with the save's mark clear (the menu may have saved meanwhile): the card is saved again "
             "with player 1's after the close", word);
    }
    if (cur != s_p2Bits) {
        if ((cur ^ s_p2Bits) & 0x4u) st.p2AutoRoll = assistBitOn(cur, 0x4u) ? settings::P2Assist::On : settings::P2Assist::Off;
        if ((cur ^ s_p2Bits) & 0x8u) st.p2AutoLevel = assistBitOn(cur, 0x8u) ? settings::P2Assist::On : settings::P2Assist::Off;
        s_p2Bits = cur, s_roll = st.p2AutoRoll, s_lvl = st.p2AutoLevel;
        settings::save();
        log2("player 2 changed a switch on the game's page (player 2's own now)", word);
    } else if (st.p2AutoRoll != s_roll || st.p2AutoLevel != s_lvl) {
        s_p2Bits = bitsFor(st.p2AutoRoll, st.p2AutoLevel, s_p1Bits);
        s_roll = st.p2AutoRoll, s_lvl = st.p2AutoLevel;
        if ((word & kBits) != s_p2Bits) wr16(at, (word & ~kBits) | s_p2Bits);
        word = rd16(at);
        log2("player 2's F1 rows changed while player 2's pause menu is open", word);
    }
    // the mark (the toggle 0x7F318D5C sets it): held at 0 while the word's two bits are not player 1's,
    // so the pause menu's own save, on leaving its page, does not write them to the card as player 1's
    if (dirty && (word & kBits) != s_p1Bits && rd32(kAddr.progressBlock) != 0) {
        wr32(kAddr.progressBlock, 0);
        s_markHeld = true;
    }
    s_seenWord = word;
}
// the mark as player 1's bits back leave it: set when this code held it and the game wanted it set
// (set at the open, or a shared switch differs from the open), or a save may have caught player 2's
static bool markWanted(u32 back) {
    return (s_markHeld && (s_dirtyAtOpen || back != s_wordAtOpen)) || s_saveSuspect || s_p1Changed;
}
// player 1's two bits back in the word, and the save's mark as the game would have it
static void restore(u32 at, const char* why) {
    const u32 word = rd16(at), back = (word & ~kBits) | s_p1Bits;
    if (back != word) wr16(at, back);
    // (else left as it is: only player 2's own moved, nothing new for the card)
    if (markWanted(back)) wr32(kAddr.progressBlock, 1);
    s_guardUntil = s_aimFrames + 120, s_guardBits = s_p2Bits;
    s_swapped = false;
    log2(why, back);
}
static void frame() {
    if (!on()) return;
    // the frame each pad's Start went down last (the pause asked for next is that pad's)
    static u32 startDown[4] = {};
    static bool startHeld[4] = {};
    for (int i = 0; i < 4; i++) {
        const bool h = (padState(i).buttons & 0x1000) != 0;  // (PAD_BUTTON_START)
        if (h && !startHeld[i]) startDown[i] = s_aimFrames;
        startHeld[i] = h;
    }
    const u32 levelAt = kAddr.sdaBase - kAddr.sdaGameObject;
    const u32 level = vmMapped(levelAt) ? rd32(levelAt) : 0;
    const bool mapped = vmMapped(kPauseState + 0x28);
    // (+0x28: 1 for a message box on the pause screen, 0 for a Start pause)
    const bool message = mapped && rd32(kPauseState + 0x28) != 0;
    const bool open = mapped && rd32(kPauseState + 4) != 0;
    const bool asked = mapped && rd32(kPauseState + 8) != 0 && !message;
    const u32 at = kAddr.progressBlock + kSettingsWordOff;
    const bool opened = open && !wasOpen && !message;
    // who asked: the pad whose Start went down last, in the last half second (both in the same frame:
    // not known (4), player 1's page; none: -1)
    const auto lastStart = [&]() {
        int port = -1;
        u32 best = 0;
        for (int i = 0; i < 4; i++) {
            const u32 d = startDown[i];
            if (!d || s_aimFrames - d > 30) continue;
            if (port < 0 || d > best) port = i, best = d;
            else if (d == best) port = 4;
        }
        return port;
    };
    if (asked && !wasAsked) s_askPort = lastStart(), s_askFrame = s_aimFrames;
    wasOpen = open, wasAsked = asked;
    if (s_swapped) {
        follow(at);
        if (open && !message && level == s_level) return;
        // closed (or the level ended or restarted from the menu): player 1's two bits back
        restore(at, open ? "the level changed: player 1's bits back in the word" : "closed: player 1's bits back in the word");
        return;
    }
    if (!opened) return;
    // (the request seen in the last 10 s; else, if it came and went between two frames here, the
    // Start presses now)
    const bool askSeen = s_askPort != -1 && s_aimFrames - s_askFrame <= 600;
    const int port = askSeen ? s_askPort : lastStart();
    s_askPort = -1;
#if R2_ASSIST_NETPLAY
    if (netplay::active()) return;
#endif
    if (level < 0x7E000000u || level >= 0x81800000u || !vmMapped(level + 0x108) || rd32(level + 0x108) != 2) return;
    if (!vmMapped(kCoopFlag) || rd32(kCoopFlag) != 1u) return;  // (co-op only: versus and the rest keep the game's page)
    int player = -1;
    for (int p = 0; p < 2; p++)
        if (port >= 0 && port < 4 && s_playerLevel[p] == level && s_playerPort[p] == u32(port)) player = p;
    static u32 lines = 0;
    if (player != 1) {
        if (lines < 40 && ++lines)
            logf("assist", "pause menu opened by %s: the game's page is player 1's (and player 2's rows that say Same)",
                 player == 0 ? "player 1" : port == 4 ? "both pads at once" : "a pad that flies no fighter here (or no Start seen)");
        return;
    }
    const settings::Settings& st = settings::get();
    const u32 word = rd16(at);
    s_level = level, s_p1Bits = word & kBits, s_wordAtOpen = word;
    s_dirtyAtOpen = rd32(kAddr.progressBlock) != 0, s_markHeld = false, s_saveSuspect = false, s_p1Changed = false;
    s_roll = st.p2AutoRoll, s_lvl = st.p2AutoLevel;
    s_p2Bits = bitsFor(s_roll, s_lvl, s_p1Bits);
    // (player 2's rows Same: the same bits, nothing written; a set mark would make the menu's save
    // write player 2's bits otherwise: held from now, set back at the close)
    if (s_p2Bits != s_p1Bits) {
        wr16(at, (word & ~kBits) | s_p2Bits);
        if (s_dirtyAtOpen) wr32(kAddr.progressBlock, 0), s_markHeld = true;
    }
    s_seenWord = rd16(at);
    s_swapped = true;
    char what[128];
    snprintf(what, sizeof what, "opened by player 2 (pad port %d): player 2's bits in the word while it is open", port + 1);
    log2(what, rd16(at));
}
// A save state (savestate.cpp rootSave, through vr2pBeforeSave): the state holds player 1's bits
// and the save's mark as the close would leave them, so neither a loaded state nor the card it
// may save later carries player 2's as player 1's. Put back for this run by afterStateSave
// (hleSaveState, after the memory is written).
static u32 s_stateWord = 0, s_stateMark = 0;
static bool s_stateSwapped = false;
static void beforeStateSave() {
    s_stateSwapped = s_swapped;
    if (!s_swapped) return;
    const u32 at = kAddr.progressBlock + kSettingsWordOff;
    s_stateWord = rd16(at), s_stateMark = rd32(kAddr.progressBlock);
    const u32 back = (s_stateWord & ~kBits) | s_p1Bits;
    if (back != s_stateWord) wr16(at, back);
    if (markWanted(back)) wr32(kAddr.progressBlock, 1);
}
static void afterStateSave() {
    if (!s_stateSwapped) return;
    s_stateSwapped = false;
    wr16(kAddr.progressBlock + kSettingsWordOff, s_stateWord);
    wr32(kAddr.progressBlock, s_stateMark);
}
// a loaded save state: it holds player 1's bits (above); a pause open in it stays the game's own
// page (player 1's), and a request in it is not this run's
static void afterLoad() { s_swapped = false, s_guardUntil = 0, wasOpen = true, wasAsked = true, s_askPort = -1; }
}  // namespace pauseassist
// Player 1's auto roll / auto level on the F1 CONTROLS page (shown with player 1's controls; the USA
// build only, like the pause menu's swap; hidden in the launcher and in other releases). These ARE
// the game's own two switches (the word's bits 0x4 / 0x8, which the game's Settings page in the
// pause menu and the title's Options show): the rows read them, and a change is made as the game's
// store 0x7F318D5C makes it (the bit, and the block's +0 "changed" mark, so the game's next save
// writes it to the card; the card itself is never written here). Player 1's craft (and player 2's
// while its rows say Same) is then given the page's copy at its next rate step. While player 2's
// pause menu has player 2's bits in the word, player 1's kept bits change instead (and the word's
// too while player 2's rows say Same); the close puts them in and sets the mark.
// The menu runs on another thread: it reads a value this code publishes each frame and leaves a
// request that the game's thread applies at its next frame (the game stands still while F1 is open:
// the change reaches the craft when it closes).
static std::atomic<int> s_p1AssistShown{-1};  // (bit 0 auto roll on, bit 1 auto level on; -1 not available)
static std::atomic<int> s_p1AssistReq{0};     // (bit 4 a roll request, bit 0 its value; bit 5 level, bit 1)
int p1AssistSwitch(int which) {
    const int v = s_p1AssistShown.load();
    return v < 0 ? -1 : v >> (which ? 1 : 0) & 1;
}
void setP1AssistSwitch(int which, bool on) {
    const int bit = which ? 2 : 1;
    int req = s_p1AssistReq.load();
    while (!s_p1AssistReq.compare_exchange_weak(req, (req & ~bit) | bit << 4 | (on ? bit : 0))) {}
    const int shown = s_p1AssistShown.load();
    if (shown >= 0) s_p1AssistShown.store((shown & ~bit) | (on ? bit : 0));  // (the row shows it at once)
}
// The game's own auto roll / auto level rows locked (the maintainer, Dec 9 21:18: "It just needs to be
// enabled for P1, then have the menu options grayed out"): both players set theirs on the F1 CONTROLS
// page, and a change made in the game's own menus is put back at once, so neither menu can override
// anyone. The rows still show player 1's values (the word is player 1's). USA build; in one-player play
// too (one place to set them); R2_GAME_ASSIST_ROWS=1, or R2_PAUSE_ASSIST=1, leaves them live as before.
// No greyed look: the pause menu's rows (table at [0x7F866274], 20-byte items) have no disabled state
// in the code read so far. Its cursor skips an item whose +0 word is 0 (0x7F5BA8C0 at 0x7F5BAB50), but
// what +0 holds (a label?) is data not in the cloud, so it is not touched; R2_ASSIST_LOG prints the
// two items when the menu opens, to decide that later.
// - Pause menu (0x7F5BBAA0 -> toggle 0x7F5BA76C -> store 0x7F318D5C, all called directly, so not
//   replaceable): while the pause screen is up (0x7F866114 +4), bits 0x4 / 0x8 moving away from player
//   1's are put back the same frame (the menu reads the word each time it draws: the row snaps back).
//   The store also set the block's "changed" mark: put back to 0 if that change was all it marked; if
//   the mark already reads 0 the menu's own save may have taken the moved bit in that frame, so the
//   mark is set and the next save writes player 1's values again. The word only ever holds player 1's.
// - Front end's Options page (toggle 0x7F5DC428, reached only through a table): replaced; after the
//   game's toggle the two bits are put back and the page redrawn (0x7F5DC1B0), the mark as above.
// Outside the pause screen the word's two bits are player 1's (the save's load, the F1 rows).
constexpr u32 kOptionsToggleFn = 0x7F5DC428u, kOptionsShowFn = 0x7F5DC1B0u;  // (USA)
static GuestFn s_optionsToggleOrig = nullptr, s_optionsShow = nullptr;
static bool assistRowsLocked() {
    static const bool v = [] {
        const char* e = getenv("R2_GAME_ASSIST_ROWS");
        return pauseassist::kVerified && !(e && *e == '1') && !pauseassist::on();
    }();
#if R2_ASSIST_NETPLAY
    if (netplay::active()) return false;  // (netplay: the game's rows stay live, the F1 rows only show them)
#endif
    return v;
}
static u32 s_ownBits = 0, s_lockPrevWord = 0, s_lockPrevMark = 0;
static bool s_ownSeen = false;
static u32 s_lockLines = 0;
// the two bits moved by the game's menu: player 1's back, the save's mark as described above
static void assistPutBack(u32 at, u32 word, u32 mark, u32 prevWord, u32 prevMark, const char* where) {
    const u32 back = (word & ~pauseassist::kBits) | s_ownBits;
    wr16(at, back);
    const char* markNote = "";
    if (!mark) wr32(kAddr.progressBlock, 1), markNote = "; the save's mark was clear (a save may have taken it): set, so the next save writes player 1's";
    else if (!prevMark && back == prevWord) wr32(kAddr.progressBlock, 0), markNote = "; the save's mark back to clear";
    if (s_lockLines < 40 && ++s_lockLines)
        logf("assist", "the game's %s changed auto roll / auto level (the word %04X -> %04X): put back to player 1's (%04X; set them on "
                       "the F1 CONTROLS page)%s", where, prevWord, word, back, markNote);
}
static void hle_OptionsToggle(Ctx& c) {
    const u32 obj = u32(c.r[3]), at = kAddr.progressBlock + kSettingsWordOff;
    const u32 before = rd16(at), mark = rd32(kAddr.progressBlock);
    s_optionsToggleOrig(c);
    if (!assistRowsLocked()) return;
    const u32 after = rd16(at);
    if (!((after ^ before) & pauseassist::kBits)) return;
    s_ownBits = before & pauseassist::kBits, s_ownSeen = true;
    assistPutBack(at, after, rd32(kAddr.progressBlock), before, mark, "Options page");
    if (s_optionsShow) c.r[3] = obj, s_optionsShow(c);  // (the page shows player 1's again)
}
// the pause menu's rows, once a frame (from p1AssistFrame, before the F1 rows' request)
static void assistLockFrame(u32 at) {
    if (!assistRowsLocked()) return;
    const u32 word = rd16(at), mark = rd32(kAddr.progressBlock);
    // (review, Dec 9: +4 is cleared only by the pause's close path and the level reset; a quit or
    // restart from the pause menu may leave it set into the front end, where a save file's load changes
    // the two bits legitimately. So the pause counts only while the level that was up when it opened
    // is still up; else the word is player 1's and followed, as outside the pause)
    const u32 levelAt = kAddr.sdaBase - kAddr.sdaGameObject;
    const u32 level = vmMapped(levelAt) ? rd32(levelAt) : 0;
    const bool up = vmMapped(pauseassist::kPauseState + 4) && rd32(pauseassist::kPauseState + 4) != 0;
    static bool wasOpen = false;
    static u32 openLevel = 0;
    if (up && !wasOpen) openLevel = level;
    const bool open = up && level != 0 && level == openLevel;
    if (up && !wasOpen && getenv("R2_ASSIST_LOG")) {
        // (the two rows' items, to judge later whether +0 = 0 could grey them: see above)
        const u32 table = vmMapped(0x7F866274u) ? rd32(0x7F866274u) : 0;
        for (u32 i = 0; table >= 0x7E000000u && table < 0x81800000u && i < 40; i++) {
            const u32 item = table + 20u * i, id = rd32(item + 8);
            if (id == 38u) break;
            if (id == 12u || id == 14u)
                logf("assist", "pause menu row id %u (item %u at %08X): %08X %08X %08X %08X %08X", id, i, item, rd32(item), rd32(item + 4),
                     rd32(item + 8), rd32(item + 12), rd32(item + 16));
        }
    }
    wasOpen = up;
    if (open && s_ownSeen && (word & pauseassist::kBits) != s_ownBits)
        assistPutBack(at, word, mark, s_lockPrevWord, s_lockPrevMark, "pause menu");
    else if (!open)
        s_ownBits = word & pauseassist::kBits, s_ownSeen = true;  // (outside the pause screen: player 1's)
    s_lockPrevWord = rd16(at), s_lockPrevMark = rd32(kAddr.progressBlock);
}
static void p1AssistFrame() {
    if (!pauseassist::kVerified) return;
    const u32 at = kAddr.progressBlock + kSettingsWordOff;
    if (!vmMapped(at) || !vmMapped(kAddr.progressBlock)) return;
    assistLockFrame(at);
    if (const int req = s_p1AssistReq.exchange(0)) {
#if R2_ASSIST_NETPLAY
        if (netplay::active()) return;  // (the rows are locked in netplay: a local change would split the two games)
#endif
        u32 p1 = pauseassist::s_swapped ? pauseassist::s_p1Bits : rd16(at) & pauseassist::kBits;
        for (int i = 0; i < 2; i++)
            if (req & 0x10 << i) {
                const u32 bit = i ? 0x8u : 0x4u;
                p1 = (p1 & ~bit) | assistBit((req >> i & 1) != 0, bit);
            }
        const u32 word = rd16(at);
        if (pauseassist::s_swapped) {
            // (player 2's pause menu is open: player 1's kept bits; the word follows only for player 2's
            // rows that say Same; the close puts player 1's in and sets the mark)
            if (p1 != pauseassist::s_p1Bits) pauseassist::s_p1Bits = p1, pauseassist::s_p1Changed = true;
            const u32 p2 = pauseassist::bitsFor(pauseassist::s_roll, pauseassist::s_lvl, p1);
            if (p2 != pauseassist::s_p2Bits) {
                pauseassist::s_p2Bits = p2;
                wr16(at, (word & ~pauseassist::kBits) | p2);
                pauseassist::s_seenWord = rd16(at);
            }
        } else if ((word & pauseassist::kBits) != p1) {
            wr16(at, (word & ~pauseassist::kBits) | p1);  // (the game's store 0x7F318D5C: the bit, then +0 = 1)
            wr32(kAddr.progressBlock, 1);
        }
        // (player 1's own from now, the locked rows included; the lock's last look at the word is this one)
        if (!pauseassist::s_swapped) s_ownBits = p1, s_ownSeen = true, s_lockPrevWord = rd16(at), s_lockPrevMark = rd32(kAddr.progressBlock);
        s_assistApply = 3u;
        logf("assist", "player 1's switches set on the F1 page: auto roll %s, auto level %s (the word %04X -> %04X%s)",
             assistBitOn(p1, 0x4u) ? "on" : "off", assistBitOn(p1, 0x8u) ? "on" : "off", word, rd16(at),
             pauseassist::s_swapped ? ", player 2's pause menu open: player 1's kept bits" : "; the save marked changed");
    }
    if (s_p1AssistReq.load()) return;  // (a newer request: the row keeps showing it)
    const u32 p1 = pauseassist::s_swapped ? pauseassist::s_p1Bits : rd16(at) & pauseassist::kBits;
    s_p1AssistShown.store((assistBitOn(p1, 0x4u) ? 1 : 0) | (assistBitOn(p1, 0x8u) ? 2 : 0));
}
static void pauseAssistFrame() {
    p1AssistFrame();
    pauseassist::frame();
    assistLogFrame();
}

static void leverAttach(u32 craft, u32 input);  // (the speed lever and this craft's class: below)
static u32 craftGet(Ctx& c, u32 craft, u32 slot);  // (a pointer getter of the craft's class, the game's way: below)
static void coopSpeedLog(Ctx& c, u32 craft, u32 input);  // (R2_COOP_SPEED_LOG: below)
static void failLogFighter(Ctx& c, u32 craft, u32 input);  // (R2_FAIL_LOG: below)
static void hle_FighterRates(Ctx& c) {
    const u32 craft = u32(c.r[3]);
    int port = 0;
    float roll = 0.f, pitch = 0.f, yaw = 0.f;
    const u32 input = rd32(craft + 0x524);
    if (input && rd32(input) < 4u) s_fighter[rd32(input)] = craft, s_fighterVt[rd32(input)] = rd32(craft + 0x68C), s_fighterFrame[rd32(input)] = s_aimFrames;
    if (input && rd32(input) < 4u) leverAttach(craft, input);
    static const bool padAxes = getenv("R2_FS_AXES") && !strcmp(getenv("R2_FS_AXES"), "pad");
    const bool sim = hotas::flightSimAxes(port, roll, pitch, yaw) && input && rd32(input) == u32(port);
    // the input object's arrays (stick X at [0], Y at [1]): as read (+8), smoothed (+0x50), inverted
    // (+0x68) and final (+0x80); each scaled by what the axis alone gives over what the pad gave
    constexpr u32 kArrays[] = {0x08, 0x50, 0x68, 0x80};
    u32 saved[4][2] = {};
    bool scaled = false;
    if (sim && !padAxes && port >= 0 && port < 4) {
        const u32 rec = kAddr.padRecords + 36u * u32(port);
        const float gotX = bflt(rd32(rec)), gotY = bflt(rd32(rec + 4));  // (Y: up negative)
        // (review, December 8: the response curve before the pad clamp's map put its 15 / 127 floor over the
        // curve's small values: 12-49 % of the travel did nothing. The stick's own dead zone is the
        // only one: the axis maps to the pad's range with no floor, full where the pad clamp's map's is full
        // (87 / 127 of the travel, as before), then the response curve shapes it)
        const auto simAxis = [](float v) {
            return hotas::simResponse(std::copysign(std::min(std::fabs(v) * 127.f / 87.f, 1.f), v));
        };
        const float wantX = simAxis(yaw), wantY = -simAxis(pitch);
        const float kX = std::fabs(gotX) > 1e-6f ? wantX / gotX : 1.f, kY = std::fabs(gotY) > 1e-6f ? wantY / gotY : 1.f;
        if (kX != 1.f || kY != 1.f) {
            scaled = true;
            for (int a = 0; a < 4; a++)
                for (int i = 0; i < 2; i++) {
                    const u32 at = input + kArrays[a] + 4u * u32(i);
                    saved[a][i] = rd32(at);
                    wr32(at, fbits(bflt(saved[a][i]) * (i ? kY : kX)));
                }
        }
    }
    // R2_BOOST_RELEASE=1 (off by default; playtest, December 9, two-player co-op: "player 2's controls
    // bleed into player 1", which the speed log showed to be player 1's own craft flying on at the
    // speed of its last boost with both triggers at rest). That is the game's own rule, the same for
    // every player and with one player: the speed step (0x7F43E534, called from this rate step) only
    // ever raises the commanded speed for a boost (to cruise + boost x (boost speed - cruise), when
    // that is above the current one), and with neither trigger held it brings a speed ABOVE cruise
    // back down (at the handling record's +0x24 a second) only when the record's flag +0x30 is set.
    // The record's constructor (0x7F41A110) clears the flag and none of the classes' own setups sets
    // it, so a tap of the boost is kept until the brake is used. With the switch on, the flag reads 1
    // while this craft's own step runs (a player's craft only: its input object names a controller
    // port), and is put back right after: the game's own, otherwise unused, code then eases the
    // speed back to cruise once both triggers are let go. Other craft of the class share the
    // record and never see the 1. A held brake or boost acts as before.
    static const bool boostRelease = envFlag("R2_BOOST_RELEASE");
    u32 releaseFlagAt = 0;
    if (boostRelease && input && rd32(input) < 4u) [[unlikely]] {
        const u32 handling = craftGet(c, craft, 0x178);
        if (handling >= 0x7E000000u && handling < 0x81800000u && rd32(handling + 0x30) == 0) {
            releaseFlagAt = handling + 0x30;
            wr32(releaseFlagAt, 1);
        }
        // One line per port each time its craft changes: a single shared value would flip between the
        // two players' craft every frame in co-op and print the line about 120 times a second.
        static u32 said[4] = {};
        if (craft != said[rd32(input)]) {
            said[rd32(input)] = craft;
            logf("boost", "R2_BOOST_RELEASE: craft %08X (port %u), handling record %08X: its flag +0x30 %s; back to cruise at "
                 "%.2f a second", craft, rd32(input) + 1, handling,
                 releaseFlagAt ? "was 0, reads 1 while this craft's step runs" : "is not 0 (or no record): left alone",
                 handling >= 0x7E000000u && handling < 0x81800000u ? double(bflt(rd32(handling + 0x24))) : 0.0);
        }
    }
    coopAssist(craft);  // (player 2's own auto roll / auto level)
    gfn::FighterRates(c);
    if (releaseFlagAt) wr32(releaseFlagAt, 0);
    if (scaled)
        for (int a = 0; a < 4; a++)
            for (int i = 0; i < 2; i++) wr32(input + kArrays[a] + 4u * u32(i), saved[a][i]);
    static const bool coopSpeed = envFlag("R2_COOP_SPEED_LOG");
    if (coopSpeed && input) [[unlikely]] coopSpeedLog(c, craft, input);  // (log only: each player's controls and speed)
    if (input && failLogOn()) [[unlikely]] failLogFighter(c, craft, input);  // (R2_FAIL_LOG: reads the craft's health and speed)
    if (!sim) return;
    if (const u32 n = simLogEvery(); n && s_simFrame % n == 0)
        logf("hotas", "fs rates: axes p %+.2f y %+.2f r %+.2f pad %+.3f %+.3f in %+.3f %+.3f -> rates p %+.2f y %+.2f",
             pitch, yaw, roll, bflt(rd32(kAddr.padRecords + 36u * u32(port))), bflt(rd32(kAddr.padRecords + 36u * u32(port) + 4)),
             bflt(rd32(input + 0x80)), bflt(rd32(input + 0x84)), bflt(rd32(craft + 0x3FC)), bflt(rd32(craft + 0x400)));
    static u32 logged = 0;
    if (craft != logged) {
        logged = craft;
        logf("hotas", "flight sim controls fly craft %08X: its roll comes from the roll axis", craft);
    }
    wr32(craft + 0x404, fbits(roll * simRollRate()));
    // Pitch and yaw speed (the FLIGHT STICK page, percent of the game's own rates)
    const auto& st = settings::get();
    const float kp = float(std::clamp(st.hotasPitchRate, 50, 200)) / 100.f, ky = float(std::clamp(st.hotasYawRate, 50, 200)) / 100.f;
    wr32(craft + 0x3FC, fbits(bflt(rd32(craft + 0x3FC)) * kp));
    wr32(craft + 0x400, fbits(bflt(rd32(craft + 0x400)) * ky));
}
// The pitch limit. The game's limiter (0x7F440FE4) zeroes the whole pitch step (+0x3F0) once the
// craft's Euler pitch (slot 0x2C8 +0) is at the handling data's limit (slot 0x178: +0x40 / +0x44) and
// the step's sign points further out. The game never banks past 38 degrees, so there a pitch step
// is mostly a world pitch. With flight sim controls a pull at a steep bank is mostly a turn, yet a
// nose a little past the limit still stops it dead (playtest, November 29: "the controls hit a wall").
// Here the pitch step is always kept, and the limit acts on the nose's true elevation instead
// (hle_FighterRotate, after the rotation): only the part of the frame's rotation that would lift
// (or drop) the nose past the limit is taken out; the rest of the turn goes on.
// R2_FS_PITCH (tests): "game" the game's limiter as before, "free" no pitch limit at all.
enum class SimPitch { Soft, Free, Game };
static SimPitch simPitchMode() {
    static const SimPitch m = [] {
        const char* e = getenv("R2_FS_PITCH");
        return !e ? SimPitch::Soft : !strcmp(e, "free") ? SimPitch::Free : !strcmp(e, "game") ? SimPitch::Game : SimPitch::Soft;
    }();
    return m;
}
// a virtual call on a fighter, the game's way (vtable at +0x68C; at the slot a this-adjust, at
// slot + 4 the function); the result (r3). Only for getters the limiter itself calls.
static u32 craftGet(Ctx& c, u32 craft, u32 slot) {
    const u32 vt = rd32(craft + 0x68C), r3 = c.r[3], lr = c.lr;
    const double f1 = c.f[1], p1 = c.ps1[1];
    c.r[3] = craft + u32(s32(s16(rd16(vt + slot))));
    c.lr = kAddr.fighterLimitsRet;
    dispatch(c, rd32(vt + slot + 4));
    const u32 out = c.r[3];
    c.r[3] = r3, c.lr = lr, c.f[1] = f1, c.ps1[1] = p1;
    return out;
}
struct SimLimits {
    float pitchMin = 0, pitchMax = 0, eulerPitch = 0;
    bool valid = false;
};
static SimLimits s_simLimits;  // (this frame's, for hle_FighterRotate)
static bool s_qLayoutKnown = false;  // (hle_FighterRotate: the quaternion layout found)
// Yaw as a rudder. The game turns the yaw step about the world's up (0x7F441AB4, after roll and pitch
// about the craft's own axes). Banked 90 degrees, the world's up is the craft's pitch axis: yaw and
// pitch then turn the craft about the same axis, and pulling while yawing the other way cancels
// (playtest, November 29: "I tried yawing while pitching the nose up and it refused to move"; measured
// headless at 90 degrees of bank: pitch 48 deg/s, yaw 71.7 deg/s, both 23.9). With flight sim
// controls the yaw step turns the craft about its own up instead (its nose left / right whatever
// the attitude), with the same rate and sense as the game's when level: the three axes are each
// the craft's own and act together at full rate. R2_FS_YAW=world (tests): the game's yaw.
static bool simRudder() {
    static const bool world = getenv("R2_FS_YAW") && !strcmp(getenv("R2_FS_YAW"), "world");
    return !world && s_qLayoutKnown;
}
static float s_simYaw = 0;  // this frame's yaw step (degrees a second), for hle_FighterRotate
static double s_simDt = 0;
static void hle_FighterLimits(Ctx& c) {
    const u32 craft = u32(c.r[3]);
    float roll = 0.f;
    if (!simCraft(craft, roll)) {
        gfn::FighterLimits(c);  // (everything but the stick's craft with flight sim controls: the game's)
        return;
    }
    const SimPitch mode = simPitchMode();
    const double dt = c.f[1];
    const u32 handling = craftGet(c, craft, 0x178), euler = craftGet(c, craft, 0x2C8);
    // R2_FS_TEST_PITCH_LIMIT=<degrees> (tests): the craft's pitch limits as +-that for this call (the
    // fighters in space have +-360, no limit; atmospheric missions have real ones)
    static const char* testLimit = getenv("R2_FS_TEST_PITCH_LIMIT");
    const u32 realMin = rd32(handling + 0x40), realMax = rd32(handling + 0x44);
    if (testLimit) wr32(handling + 0x40, fbits(-float(atof(testLimit)))), wr32(handling + 0x44, fbits(float(atof(testLimit))));
    SimLimits& L = s_simLimits;
    L.pitchMin = bflt(rd32(handling + 0x40));
    L.pitchMax = bflt(rd32(handling + 0x44));
    L.eulerPitch = bflt(rd32(euler));
    L.valid = true;
    const u32 pitch = rd32(craft + 0x3F0), yaw = rd32(craft + 0x3F4), rollStep = rd32(craft + 0x3F8);
    gfn::FighterLimits(c);
    if (testLimit) wr32(handling + 0x40, realMin), wr32(handling + 0x44, realMax);
    const u32 pitchAfter = rd32(craft + 0x3F0);
    wr32(craft + 0x3F8, rollStep);  // the roll step, kept past the bank limit
    if (mode != SimPitch::Game && pitchAfter == 0 && fabsf(bflt(pitch)) >= bflt(rd32(kAddr.fighterPitchFloor)))
        wr32(craft + 0x3F0, pitch);  // the pitch step, kept past the game's pitch limit
    // the yaw step: turned about the craft's own up by hle_FighterRotate, not the world's by the game
    s_simYaw = 0;
    if (simRudder()) {
        s_simYaw = bflt(rd32(craft + 0x3F4)), s_simDt = dt;
        wr32(craft + 0x3F4, 0);
    }
    if (const u32 n = simLogEvery(); n && s_simFrame++ % n == 0)
        logf("hotas", "fs limits: step p %+.2f y %+.2f r %+.2f -> p %+.2f (game's %+.2f) | euler p %+.2f h %+.2f b %+.2f | "
             "pitch limits %+.2f %+.2f bank %+.2f %+.2f | flags %08X | fwd %+.4f %+.4f %+.4f right.y %+.4f up.y %+.4f",
             bflt(pitch), bflt(yaw), bflt(rollStep), bflt(rd32(craft + 0x3F0)), bflt(pitchAfter), L.eulerPitch,
             bflt(rd32(euler + 4)), bflt(rd32(euler + 8)), L.pitchMin, L.pitchMax, bflt(rd32(handling + 0x4C)),
             bflt(rd32(handling + 0x50)), rd32(craft + 0x2BC), bflt(rd32(craft + 0x328)), bflt(rd32(craft + 0x32C)),
             bflt(rd32(craft + 0x330)), bflt(rd32(craft + 0x314)), bflt(rd32(craft + 0x320)));
}

// Orientation maths for the soft pitch limit. The game's quaternions (+0x2CC set, +0x2DC working)
// are read in whichever of four layouts (x y z w or w x y z, the rotation or its inverse) rebuilds
// the craft's matrix (rows right, up, forward at +0x310): found on the first frame that allows it.
namespace fsq {
constexpr double kPiD = 3.14159265358979323846;
struct V3 {
    double x, y, z;
};
static V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static V3 scale(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
static V3 norm(V3 a) {
    const double l = std::sqrt(dot(a, a));
    return l > 1e-9 ? scale(a, 1.0 / l) : a;
}
struct M3 {  // m[j]: the world direction of the craft's axis j (right, up, forward)
    V3 m[3];
};
static void readQ(u32 at, int layout, double q[4]) {  // as x y z w of the rotation
    const double a = bflt(rd32(at)), b = bflt(rd32(at + 4)), c = bflt(rd32(at + 8)), d = bflt(rd32(at + 12));
    if (layout & 1) q[0] = b, q[1] = c, q[2] = d, q[3] = a;
    else q[0] = a, q[1] = b, q[2] = c, q[3] = d;
    if (layout & 2) q[0] = -q[0], q[1] = -q[1], q[2] = -q[2];
}
static void writeQ(u32 at, int layout, const double q[4], const double old[4]) {
    double r[4] = {q[0], q[1], q[2], q[3]};
    if (r[0] * old[0] + r[1] * old[1] + r[2] * old[2] + r[3] * old[3] < 0)  // (the same hemisphere as before)
        r[0] = -r[0], r[1] = -r[1], r[2] = -r[2], r[3] = -r[3];
    if (layout & 2) r[0] = -r[0], r[1] = -r[1], r[2] = -r[2];
    const double o[4] = {(layout & 1) ? r[3] : r[0], (layout & 1) ? r[0] : r[1], (layout & 1) ? r[1] : r[2],
                         (layout & 1) ? r[2] : r[3]};
    for (int i = 0; i < 4; i++) wr32(at + 4 * i, fbits(float(o[i])));
}
static M3 fromQ(const double q[4]) {
    double x = q[0], y = q[1], z = q[2], w = q[3];
    const double l = std::sqrt(x * x + y * y + z * z + w * w);
    if (l > 1e-9) x /= l, y /= l, z /= l, w /= l;
    M3 r;  // (the columns of the rotation matrix)
    r.m[0] = {1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)};
    r.m[1] = {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)};
    r.m[2] = {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)};
    return r;
}
static void toQ(const M3& a, double q[4]) {  // fromQ's inverse
    const double R00 = a.m[0].x, R11 = a.m[1].y, R22 = a.m[2].z;  // R[i][j]: component i of a.m[j]
    const double R10 = a.m[0].y, R01 = a.m[1].x, R20 = a.m[0].z, R02 = a.m[2].x, R21 = a.m[1].z, R12 = a.m[2].y;
    const double t = R00 + R11 + R22;
    if (t > 0) {
        const double s = std::sqrt(t + 1.0) * 2;
        q[3] = 0.25 * s, q[0] = (R21 - R12) / s, q[1] = (R02 - R20) / s, q[2] = (R10 - R01) / s;
    } else if (R00 > R11 && R00 > R22) {
        const double s = std::sqrt(1.0 + R00 - R11 - R22) * 2;
        q[3] = (R21 - R12) / s, q[0] = 0.25 * s, q[1] = (R01 + R10) / s, q[2] = (R02 + R20) / s;
    } else if (R11 > R22) {
        const double s = std::sqrt(1.0 + R11 - R00 - R22) * 2;
        q[3] = (R02 - R20) / s, q[0] = (R01 + R10) / s, q[1] = 0.25 * s, q[2] = (R12 + R21) / s;
    } else {
        const double s = std::sqrt(1.0 + R22 - R00 - R11) * 2;
        q[3] = (R10 - R01) / s, q[0] = (R02 + R20) / s, q[1] = (R12 + R21) / s, q[2] = 0.25 * s;
    }
}
static V3 rotate(V3 v, V3 axis, double ang) {  // about a unit axis (Rodrigues)
    const double c = std::cos(ang), s = std::sin(ang), d = dot(axis, v) * (1 - c);
    const V3 x = cross(axis, v);
    return {v.x * c + x.x * s + axis.x * d, v.y * c + x.y * s + axis.y * d, v.z * c + x.z * s + axis.z * d};
}
static V3 readV(u32 at) { return {bflt(rd32(at)), bflt(rd32(at + 4)), bflt(rd32(at + 8))}; }
static double elevation(V3 fwd, V3 up) { return std::asin(std::clamp(dot(norm(fwd), up), -1.0, 1.0)); }
}  // namespace fsq

// The rotation step (0x7F441AB4, slot 0x630: limits the step, then rotates the working quaternion
// +0x2DC by it). For the stick's craft with flight sim controls: if this frame's rotation took the
// nose's elevation past the game's pitch limit, and further out than it was, the craft is turned back
// to the limit about the world's horizontal axis across the nose. Heading and bank keep what the rest
// of the step did to them, so a banked pull at the limit goes on turning.
static int s_qLayout = -1;
static int s_pitchSign = 0;  // the game's Euler pitch: +1 the nose's elevation, -1 minus it
static u32 s_simCorrections = 0;
static void hle_FighterRotate(Ctx& c) {
    using namespace fsq;
    const u32 craft = u32(c.r[3]);
    float roll = 0.f;
    if (!simCraft(craft, roll)) {
        gfn::FighterRotate(c);
        return;
    }
    s_simLimits.valid = false;
    if (s_qLayout < 0) {  // the quaternion's layout: the one that rebuilds the matrix from +0x2CC
        const M3 rows{{readV(craft + 0x310), readV(craft + 0x31C), readV(craft + 0x328)}};
        double best = 1e9;
        int bestLayout = -1;
        for (int layout = 0; layout < 4; layout++) {
            double q[4];
            readQ(craft + 0x2CC, layout, q);
            const M3 m = fromQ(q);
            double e = 0;
            for (int j = 0; j < 3; j++) e += dot(sub(m.m[j], rows.m[j]), sub(m.m[j], rows.m[j]));
            if (e < best) best = e, bestLayout = layout;
        }
        if (best < 1e-4) {
            s_qLayout = bestLayout;
            s_qLayoutKnown = true;
            logf("hotas", "flight sim pitch limit: the craft's quaternion has layout %d (off by %.2g)", s_qLayout, best);
        }
    }
    const V3 up = norm(readV(kAddr.worldUp));  // the world's up (the yaw axis)
    double q0[4] = {};
    if (s_qLayout >= 0) readQ(craft + 0x2DC, s_qLayout, q0);
    const double elev0 = s_qLayout >= 0 ? elevation(fromQ(q0).m[2], up) : 0;
    const double dt = c.f[1];
    s_simYaw = 0;
    gfn::FighterRotate(c);  // (sets s_simLimits and s_simYaw, through hle_FighterLimits)
    const SimLimits L = s_simLimits;
    if (s_qLayout < 0 || !L.valid) return;
    if (s_simYaw != 0) {  // the yaw, about the craft's own up (right-handed, as the game's about the world's)
        double qy[4];
        readQ(craft + 0x2DC, s_qLayout, qy);
        const M3 m = fromQ(qy);
        const double ang = double(s_simYaw) * s_simDt * kPiD / 180.0;
        M3 r;
        for (int j = 0; j < 3; j++) r.m[j] = rotate(m.m[j], norm(m.m[1]), ang);
        double q[4];
        toQ(r, q);
        writeQ(craft + 0x2DC, s_qLayout, q, qy);
        wr32(craft + 0x3F4, fbits(float(s_simYaw * s_simDt)));  // (the step as the game leaves it: this frame's degrees)
    }
    if (const u32 n = simLogEvery(); n && s_simFrame % n == 1) {  // this frame's rotation: axis (world, and the craft's own), rate
        double q1[4];
        readQ(craft + 0x2DC, s_qLayout, q1);
        const double d[4] = {q1[3] * -q0[0] + q1[0] * q0[3] + q1[1] * -q0[2] - q1[2] * -q0[1],
                             q1[3] * -q0[1] - q1[0] * -q0[2] + q1[1] * q0[3] + q1[2] * -q0[0],
                             q1[3] * -q0[2] + q1[0] * -q0[1] - q1[1] * -q0[0] + q1[2] * q0[3],
                             q1[3] * q0[3] - q1[0] * -q0[0] - q1[1] * -q0[1] - q1[2] * -q0[2]};  // q1 * conj(q0): world frame
        const double sn = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        const V3 ax = sn > 1e-9 ? V3{d[0] / sn, d[1] / sn, d[2] / sn} : V3{0, 0, 0};
        const double ang = 2 * std::atan2(sn, std::fabs(d[3])) * (d[3] < 0 ? -1 : 1);
        const M3 m0 = fromQ(q0);
        logf("hotas", "fs rotation: %.2f deg/s about world %+.3f %+.3f %+.3f = craft right %+.3f up %+.3f fwd %+.3f (dt %.4f, up %+.2f %+.2f %+.2f, 6D0 %X)",
             dt > 0 ? ang * 180 / kPiD / dt : 0.0, ax.x, ax.y, ax.z, dot(ax, m0.m[0]), dot(ax, m0.m[1]), dot(ax, m0.m[2]), dt, up.x,
             up.y, up.z, rd32(craft + 0x6D0));
    }
    if (simPitchMode() != SimPitch::Soft) return;
    // the sign of the game's Euler pitch against the elevation, learned once the nose is clearly up or
    // down (until then no limit applies: the game's limits are far from level)
    const double elev0Deg = elev0 * 180.0 / kPiD;
    if (!s_pitchSign && std::fabs(L.eulerPitch) > 10 && std::fabs(elev0Deg) > 10 &&
        std::fabs(std::fabs(L.eulerPitch) - std::fabs(elev0Deg)) < 3) {
        s_pitchSign = L.eulerPitch * elev0Deg > 0 ? 1 : -1;
        logf("hotas", "flight sim pitch limit: the game's pitch is %sthe nose's elevation (%.1f, %.1f)",
             s_pitchSign > 0 ? "" : "minus ", L.eulerPitch, elev0Deg);
    }
    if (!s_pitchSign) return;
    const double a = s_pitchSign * L.pitchMin * kPiD / 180.0, b = s_pitchSign * L.pitchMax * kPiD / 180.0;
    const double lo = std::min(a, b), hi = std::max(a, b);  // (as elevations)
    double q1[4];
    readQ(craft + 0x2DC, s_qLayout, q1);
    const M3 m = fromQ(q1);
    const double elev1 = elevation(m.m[2], up);
    double target;
    if (elev1 > hi && elev1 > elev0) target = std::max(hi, elev0);
    else if (elev1 < lo && elev1 < elev0) target = std::min(lo, elev0);
    else return;
    const V3 axis = norm(cross(m.m[2], up));  // horizontal, across the nose
    if (dot(axis, axis) < 0.5) return;
    double ang = elev1 - target;
    for (int tries = 0; tries < 2; tries++, ang = -ang) {  // (whichever sense brings the nose back)
        M3 r;
        for (int j = 0; j < 3; j++) r.m[j] = rotate(m.m[j], axis, ang);
        const double e = elevation(r.m[2], up);
        if (std::fabs(e - target) > std::fabs(elev1 - target) * 0.5 + 1e-6) continue;
        double q[4];
        toQ(r, q);
        writeQ(craft + 0x2DC, s_qLayout, q, q1);
        if (simLogEvery() && s_simCorrections++ % simLogEvery() == 0)
            logf("hotas", "fs pitch limit: elevation %.2f -> %.2f, back to %.2f (limits %.1f..%.1f)", elev0Deg,
                 elev1 * 180.0 / kPiD, e * 180.0 / kPiD, lo * 180.0 / kPiD, hi * 180.0 / kPiD);
        return;
    }
}

// HOTAS speed lever (hotas_throttle_mode=speed; hotas.h speedLever, docs/HOTAS_FLIGHT_MODEL.md "The
// speed lever"). The fighters' speed step, 0x7F43E534 (craft, dt), each frame: the commanded speed
// (slot 0x3B8 get, 0x3C0 set) moves by the triggers, read from the input object (+0x524) as the
// digital "brake" (action 8, mask +0xD8) plus the raw analog axis that control 3 names (+0x144: the
// L trigger) and "boost" (action 9, mask +0xDC; control 2, +0x140: R):
// - brake alone (x): toward lerp(cruise, lowest, x) - cruise slot 0x3F8, lowest slot 0x3E8 - at
//   the handling data's (slot 0x178) +0x28 a second;
// - boost (x): straight to lerp(cruise, boost, x) - boost slot 0x3F0 - (+0x790 / +0x794 the boost's
//   flags; the per-player object at 0x7F845158[+0x2B8] +0x48 gets -brake / +boost / 0: the
//   engine's sound and look);
// - neither: back to cruise at +0x24 a second; clamped to the boost speed at the end.
// It is called directly (bl) by six small per-class speed steps, each called only through its
// class's vtable: those are replaced here. For the stick's fighter only (the craft that ran the
// fighters' rate step for the stick's port), the brake axis holds 1 - lever while the game's step
// runs (put back afterwards), so the lever's place sets the speed the game steers to, from the
// lowest (back) to cruise (the top of the lever's range); the boost zone is the R trigger on the
// port itself (hotas.cpp), the game's own boost. Nothing reaches the pad's L: on foot nothing changes.
// R2_SPEED_LOG=<n> (tests): the speed step's numbers for the stick's fighter every n frames.
// The speed step's vtable slot, and the craft and frame for which the lever last reached a speed step
// (leverAttach, below the six replaced steps).
// The slot is 0x620 (December 10, proven on the PC): the run-time check below printed "the speed
// step's slot is 0x620, not 0x800: craft ...'s class (vtable 7F771FE0) holds its speed step 7F4478EC
// there" for the X-wing. The earlier guesses were both wrong:
// - 0x808 (first version): the X-wing's slot 0x808 held 0x7F447CE0, the class's wing step, while its
//   speed step (0x7F4478EC, one of the six) ran from somewhere else. Slot 0x808 is each class's own
//   step for its speed factor (the wings, the surge of a full boost, the snowspeeder's flaps).
// - 0x800 (vr2m-12 to vr2m-14): the fighters' rate step (0x7F43F5EC, slot 0x810) calls two slots with
//   the frame's time, 0x800 and then 0x620, both as (craft, frame time). 0x620 was thought to hold
//   another base function (0x7F44148C) because of the order of the base class's code; that was never
//   read from a vtable, and the vtable says otherwise. (Another class in the same log, vtable
//   7F7ADF50, holds 0x7F489028 in 0x800: not a speed step.)
// The six per-class steps all take (craft in r3, frame time in f1) and call the fighters' speed step
// 0x7F43E534 with that time, the same call the rate step makes through 0x620. Still checked at run
// time: when the stick flies a craft whose class has one of the six, its vtable says which slot that
// step sits in (leverAttach); a different answer moves the slot and undoes what was replaced.
constexpr u32 kSpeedSlotDefault = 0x620;
static u32 s_speedSlot = kSpeedSlotDefault;
static bool s_speedSlotProven = false;
static u32 s_leverRanCraft = 0, s_leverRanFrame = 0;
static float craftGetF(Ctx& c, u32 craft, u32 slot) {  // a float getter (f1), the game's way
    const u32 vt = rd32(craft + 0x68C), r3 = c.r[3], lr = c.lr;
    const double f1 = c.f[1], p1 = c.ps1[1];
    c.r[3] = craft + u32(s32(s16(rd16(vt + slot))));
    c.lr = kAddr.fighterLimitsRet;
    dispatch(c, rd32(vt + slot + 4));
    const float out = float(c.f[1]);
    c.r[3] = r3, c.lr = lr, c.f[1] = f1, c.ps1[1] = p1;
    return out;
}
static void fighterSpeed(Ctx& c, GuestFn orig, u32 fn) {
    const u32 craft = u32(c.r[3]);
    int port = 0;
    float lever = 1.f;
    bool boost = false;
    // Is r3 the stick's craft? Asked before any guest memory is read through r3: leverAttach (below)
    // may put this code in front of a function that other kinds of objects share (whatever their
    // class's speed slot holds, s_speedSlot), and for those r3 + 0x524 is not an input pointer, so reading
    // through it could touch any address (an I/O register, a page of the paged code). The stick's
    // craft is known without reading memory (s_fighter, set by the rate step).
    if (!hotas::speedLever(port, lever, boost) || port < 0 || port > 3 || !craft || craft != s_fighter[port]) {
        orig(c);
        return;
    }
    const u32 input = rd32(craft + 0x524);
    if (!input || rd32(input) != u32(port) || rd32(craft + 0x68C) != s_fighterVt[port]) {
        orig(c);
        return;
    }
    const u32 idx = rd32(input + 0x144);  // (control 3: the brake's analog axis, 0xFFFF none)
    const u32 at = input + 8 + 4 * idx;
    const bool inject = idx < 6;
    const u32 saved = inject ? rd32(at) : 0;
    const float want = boost ? 0.f : std::clamp(1.f - lever, 0.f, 1.f);
    if (inject) wr32(at, fbits(std::max(bflt(saved), want)));  // (a controller's L on the port: the more brake)
    s_leverRanCraft = craft, s_leverRanFrame = s_aimFrames;  // (leverAttach's watch: the lever reached this craft)
    static u32 logged = 0;
    if (craft != logged) {
        logged = craft;
        const u32 vt = rd32(craft + 0x68C);
        logf("hotas", "speed lever flies craft %08X (vtable %08X, speed step %08X, brake axis %u; speed get %08X set %08X, "
             "lowest %08X, boost %08X, cruise %08X; the class's speed slot 0x%X (%s) holds %08X)", craft, vt, fn, idx,
             rd32(vt + 0x3B8 + 4), rd32(vt + 0x3C0 + 4), rd32(vt + 0x3E8 + 4), rd32(vt + 0x3F0 + 4), rd32(vt + 0x3F8 + 4),
             s_speedSlot, s_speedSlotProven ? "proven" : "assumed", rd32(vt + s_speedSlot + 4));
    }
    const double dt = c.f[1];
    orig(c);
    if (inject) wr32(at, saved);
    static const u32 every = getenv("R2_SPEED_LOG") ? u32(atoi(getenv("R2_SPEED_LOG"))) : 0;
    static u32 frame = 0;
    if (every && frame++ % every == 0) {
        const u32 handling = craftGet(c, craft, 0x178), motion = craftGet(c, craft, 0x228);
        const u32 player = rd32(craft + 0x2B8), pobj = player < 4 ? rd32(kAddr.playerObjects + 4 * player) : 0;
        logf("hotas", "speed: lever %.3f boost %d brake in %.3f | speed %.2f actual %.2f | lowest %.2f cruise %.2f boost %.2f | "
             "rates +24 %.2f +28 %.2f +30 %u | flags 790 %u 794 %u | engine %.2f | axes L %u R %u raw %.3f %.3f | dt %.4f",
             lever, boost, want, craftGetF(c, craft, 0x3B8), motion ? bflt(rd32(motion + 0x3C)) : 0.f, craftGetF(c, craft, 0x3E8),
             craftGetF(c, craft, 0x3F8), craftGetF(c, craft, 0x3F0), bflt(rd32(handling + 0x24)), bflt(rd32(handling + 0x28)),
             rd32(handling + 0x30), rd32(craft + 0x790), rd32(craft + 0x794), pobj ? bflt(rd32(pobj + 0x48)) : 0.f, idx,
             rd32(input + 0x140), bflt(rd32(input + 8 + 4 * std::min<u32>(idx, 5))),
             bflt(rd32(input + 8 + 4 * std::min<u32>(rd32(input + 0x140), 5))), dt);
    }
}
template <u32 Fn, void (*Orig)(Ctx&)>
static void hle_FighterSpeed(Ctx& c) {
    fighterSpeed(c, Orig, Fn);
}
// Fighter classes without a speed step of their own (playtest, December 9: "throttle isn't working
// despite being keyed in", in co-op's Hoth snowspeeder and Maw Y-wing; the X-wing missions before
// them were fine). Only six fighter classes have a small speed step that calls the fighters' one
// directly, and only those six were replaced above. About twenty more classes derive from the
// same fighter class (their constructors call its constructor, 0x7F43A0A4) and have no such step:
// their vtable's speed slot holds the fighters' speed step itself (or a step of the class's own),
// which the game reaches only through the vtable, so no replaced function ran for those craft and
// the lever did nothing in them while the roll axis (the rate step, shared by all) worked.
// The slot is 0x620 (s_speedSlot, above: why, and why not 0x808 or 0x800 as first written).
// So for the stick's craft, each frame its rate step runs: when its class's speed slot holds a
// function that is not one of the six, that function is replaced in the function table too (once
// for each such function, at most eight) by the same code as the six: the brake axis holds
// 1 - lever while the game's own step runs, for the stick's craft only; every other craft of the
// class (player 2's, the AI's) runs the game's step untouched. No address is needed: the slot is
// the same in every release. The direct calls from the six steps do not go through the table, so
// nothing is done twice.
// R2_LEVER_SLOT=0 turns this off (the six steps only, as before). R2_LEVER_SLOT=<hex> names the
// slot (808: the first version's, 800: vr2m-12 to vr2m-14's, for an A/B run). A slot named this way is kept even when a vtable
// says otherwise (no run-time correction), so the A side of an A/B run really is the old behavior
// for the whole session; the disagreement is logged once.
// R2_HOTAS_LOG=1: a line for each craft the stick flies that says how the lever reaches it, or why
// not. Without it: one line if the lever was attached and its speed step never ran in two seconds
// of flying (then the slot is not what sets that craft's speed: the line lists the functions the
// update and the rate step call with the frame's time, for the next look).
constexpr int kLeverSteps = 8;
static u32 s_leverStepAddr[kLeverSteps] = {};
static GuestFn s_leverStepOrig[kLeverSteps] = {};
template <int I>
static void hle_FighterSpeedSlot(Ctx& c) {
    fighterSpeed(c, s_leverStepOrig[I], s_leverStepAddr[I]);
}
static const GuestFn kLeverStepHooks[kLeverSteps] = {
    hle_FighterSpeedSlot<0>, hle_FighterSpeedSlot<1>, hle_FighterSpeedSlot<2>, hle_FighterSpeedSlot<3>,
    hle_FighterSpeedSlot<4>, hle_FighterSpeedSlot<5>, hle_FighterSpeedSlot<6>, hle_FighterSpeedSlot<7>};
// Which slot of this vtable holds one of the six per-class speed steps (0: none of them is in it).
// The fighters' vtables end below 0xA60 (the update's last call is slot 0xA58); an entry is eight
// bytes, the function in its second word.
static u32 leverSixSlot(u32 vt) {
    for (u32 slot = 0x600; slot < 0xA60; slot += 8) {
        const u32 fn = rd32(vt + slot + 4);
        if (fn == kAddr.fighterSpeed1Fn || fn == kAddr.fighterSpeed2Fn || fn == kAddr.fighterSpeed3Fn ||
            fn == kAddr.fighterSpeed4Fn || fn == kAddr.fighterSpeed5Fn || fn == kAddr.fighterSpeed6Fn) return slot;
    }
    return 0;
}
static void leverAttach(u32 craft, u32 input) {
    int port = 0;
    float lever = 1.f;
    bool boost = false;
    // (R2_LEVER_SLOT: 0 off, another hex number the slot to start from)
    static const u32 slotEnv = [] { const char* e = getenv("R2_LEVER_SLOT"); return e && *e ? u32(strtoul(e, nullptr, 16)) : 1u; }();
    static const bool slotOff = slotEnv == 0;
    // (a slot named by R2_LEVER_SLOT is used as given: never moved by a vtable's answer, below)
    static const bool slotFromEnv = [] {
        if (slotEnv >= 0x600 && slotEnv < 0xA60 && !(slotEnv & 7)) {
            s_speedSlot = slotEnv;
            logf("hotas", "speed lever: slot 0x%X from R2_LEVER_SLOT, kept as given (no run-time correction)", slotEnv);
            return true;
        }
        return false;
    }();
    static const bool logOn = envFlag("R2_HOTAS_LOG");
    const bool leverOn = hotas::speedLever(port, lever, boost) && port >= 0 && port <= 3;
    if (!leverOn && !logOn) return;  // (a controller's game, or another throttle mode: nothing here)
    const u32 inPort = rd32(input);
    if (leverOn && inPort != u32(port)) return;  // (another player's craft: never the lever's)
    const u32 vt = rd32(craft + 0x68C);
    const bool vtOk = vt >= 0x7E000000u && vt < 0x81800000u;
    // The slot, proven or corrected by this class's own vtable, once for each vtable: a class with one
    // of the six holds it in the speed slot. If that is not the slot in use, every function replaced
    // through the wrong slot gets its own code back (it was some other step of its class).
    static u32 sixVtOf[4] = {}, sixSlotOf[4] = {};  // (for each port: the two players' classes can differ)
    if (vtOk && vt != sixVtOf[inPort & 3]) sixVtOf[inPort & 3] = vt, sixSlotOf[inPort & 3] = leverSixSlot(vt);
    const u32 sixSlot = vtOk ? sixSlotOf[inPort & 3] : 0;
    if (vtOk && sixSlot && slotFromEnv && sixSlot != s_speedSlot) {
        static bool told = false;  // (once: the A/B run keeps the slot it was given)
        if (!told) {
            told = true;
            logf("hotas", "speed lever: craft %08X's class (vtable %08X) holds its speed step %08X at slot 0x%X, not 0x%X; "
                 "R2_LEVER_SLOT named 0x%X, so it is kept (not corrected)", craft, vt, rd32(vt + sixSlot + 4), sixSlot,
                 s_speedSlot, s_speedSlot);
        }
    }
    if (vtOk && sixSlot && !slotOff && !slotFromEnv && (!s_speedSlotProven || sixSlot != s_speedSlot)) {
        if (sixSlot != s_speedSlot) {
            int undone = 0;
            for (int i = 0; i < kLeverSteps; i++)
                if (s_leverStepAddr[i]) replaceFn(s_leverStepAddr[i], s_leverStepOrig[i]), s_leverStepAddr[i] = 0, s_leverStepOrig[i] = nullptr, undone++;
            logf("hotas", "speed lever: the speed step's slot is 0x%X, not 0x%X: craft %08X's class (vtable %08X) holds its speed step "
                 "%08X there; %d function%s replaced through the wrong slot put back", sixSlot, s_speedSlot, craft, vt,
                 rd32(vt + sixSlot + 4), undone, undone == 1 ? "" : "s");
            s_speedSlot = sixSlot;
        } else
            logf("hotas", "speed lever: slot 0x%X is the speed step's: craft %08X's class (vtable %08X) holds its speed step %08X there",
                 s_speedSlot, craft, vt, rd32(vt + sixSlot + 4));
        s_speedSlotProven = true;
    }
    const u32 fn = vtOk ? rd32(vt + s_speedSlot + 4) : 0;
    // how the lever reaches this craft: 0 not (why), 1 one of the six, 2 its slot's function replaced
    // before, 3 replaced now
    int how = 0;
    const char* why = "";
    int slot = -1;
    if (!leverOn) why = "the speed lever is off (the stick off or not in use, another throttle mode, or online)";
    else if (!vtOk) why = "the craft's vtable is not a game address";
    else if (sixSlot) how = 1;  // (wherever it sits: replaced at the start, and it calls the fighters' step itself)
    else {
        for (int i = 0; i < kLeverSteps && slot < 0; i++)
            if (s_leverStepAddr[i] == fn) slot = i;
        if (slot >= 0) how = 2;
        else if (slotOff) why = "its class has none of the six speed steps and R2_LEVER_SLOT=0 keeps to those";
        else if (GuestFn orig = lookupFn(fn); !orig) why = "its class's speed slot holds no recompiled function";
        else {
            for (int i = 0; i < kLeverSteps && slot < 0; i++)
                if (!s_leverStepAddr[i]) slot = i;
            if (slot < 0) why = "eight other classes' speed steps are replaced already (no room)";
            else {
                s_leverStepAddr[slot] = fn, s_leverStepOrig[slot] = orig;
                replaceFn(fn, kLeverStepHooks[slot]);
                how = 3;
                logf("hotas", "speed lever: craft %08X's class (vtable %08X) has none of the six speed steps: its speed "
                     "slot 0x%X (%s) holds %08X, replaced now (%d of %d)", craft, vt, s_speedSlot,
                     s_speedSlotProven ? "proven" : "assumed", fn, slot + 1, kLeverSteps);
            }
        }
    }
    // (a line for each craft of each port, and again when what is said of it changes)
    struct Said {
        u32 craft = 0, vt = 0, steps = 0;
        int how = -1;
        const char* why = nullptr;
        bool warned = false;
    };
    static Said saidOf[4];
    Said& said = saidOf[inPort & 3];
    const bool fresh = craft != said.craft || vt != said.vt;
    if (fresh || how != said.how || why != said.why) {
        if (fresh) said.steps = 0, said.warned = false;
        said.craft = craft, said.vt = vt, said.how = how, said.why = why;
        if (logOn) {
            if (how == 0)
                logf("hotas", "speed lever does not fly craft %08X (port %u, vtable %08X, speed slot 0x%X holds %08X): %s",
                     craft, inPort + 1, vt, s_speedSlot, fn, why);
            else
                logf("hotas", "speed lever attached to craft %08X (port %u, vtable %08X): its speed slot 0x%X holds %08X, %s",
                     craft, inPort + 1, vt, s_speedSlot, fn,
                     how == 1 ? "one of the six per-class speed steps (replaced at the start)"
                              : how == 2 ? "the class's own or the fighters' speed step (replaced earlier in this session)"
                                         : "the class's own or the fighters' speed step (replaced now)");
        }
    }
    // attached, yet no replaced speed step ran for this craft in its first 120 rate steps (two
    // seconds of flying): said once for the craft
    if (how != 0 && !said.warned && ++said.steps >= 120) {
        said.warned = true;
        if (s_leverRanCraft != craft || s_aimFrames - s_leverRanFrame > 10)
            logf("hotas", "speed lever: craft %08X (vtable %08X) flew two seconds and its speed step %08X (slot 0x%X) never "
                 "ran for it: the lever does not reach this craft. The rate step's functions: 0x620 %08X, 0x800 %08X; the "
                 "update's: 0x808 %08X, 0x810 %08X, 0x818 "
                 "%08X, 0x828 %08X, 0x728 %08X, 0x758 %08X, 0x9B8 %08X, 0xA18 %08X, 0xA38 %08X, 0xA40 %08X, 0xA50 %08X",
                 craft, vt, fn, s_speedSlot, rd32(vt + 0x620 + 4), rd32(vt + 0x800 + 4), rd32(vt + 0x808 + 4), rd32(vt + 0x810 + 4),
                 rd32(vt + 0x818 + 4), rd32(vt + 0x828 + 4),
                 rd32(vt + 0x728 + 4), rd32(vt + 0x758 + 4), rd32(vt + 0x9B8 + 4), rd32(vt + 0xA18 + 4), rd32(vt + 0xA38 + 4),
                 rd32(vt + 0xA40 + 4), rd32(vt + 0xA50 + 4));
    }
}

// R2_COOP_SPEED_LOG=1 (tests; playtest, December 9, two-player co-op with the flight stick's speed
// lever: "player 2 speed changes slightly affect player one, those should be independent").
// Read in the code, nothing links the two craft: the speed lever acts on the stick's craft alone
// (fighterSpeed's gate), each port's triggers stay on their port (input.cpp, hotas.cpp, hw.cpp),
// and the game's speed step (0x7F43E534), the X-wing's own (0x7F4478EC) and the step that moves the
// craft's true speed toward the commanded one (0x7F442E68) read only their own craft, its own
// input object and the engine record of its own player. So this log measures it: one line a
// second (60 frames) for each of the two players' fighters, from the fighters' rate step, with the
// lowest and highest value in that second of
// - the port's triggers as the controller port gives them to the game (0-255);
// - the brake and boost the game's speed step will see in the craft's input object (the analog
//   axes that controls 3 and 2 name, and for how many frames the digital brake / boost was held),
//   before the speed lever's value goes in;
// - the speed lever and its boost zone (the stick's craft only);
// - the commanded speed (+0x414), the craft's true speed (its motion record +0x3C), and the speed
//   its own controls ask for ("target": cruise to lowest by the brake, cruise to boost by the boost);
// - lowest / cruise / boost speed and the speed factor (+0x418), the engine record (+0x48);
// - the field of view of the player's camera as the game set it (a boost that widened the other
//   player's picture would look like a speed change).
// The cross-influence line: when a player's own controls were steady for three seconds and the
// other player's triggers moved, how far that player's commanded speed, true speed and field of view
// moved in the second ("none" when they stayed within a hair). One run with player 2 boosting and
// braking while player 1 holds still settles whether anything is linked, and which stage it is in.
struct CoopSpeedRange {
    float lo = 1e30f, hi = -1e30f;
    void add(float v) { lo = std::min(lo, v), hi = std::max(hi, v); }
    float span() const { return hi >= lo ? hi - lo : 0.f; }
};
struct CoopSpeedPlayer {
    u32 craft = 0, player = 0, frames = 0, brakeHeld = 0, boostHeld = 0, leverBoost = 0, crafts = 0;
    bool stick = false;
    CoopSpeedRange padL, padR, axL, axR, lever, speed, actual, target, lowest, cruise, boost, factor, engine, fovX, fovY;
    // (control bleed, below) the craft's input object: the four stick axes as the pad gave them (+0x08)
    // and as the craft's functions read them (+0x80), its held buttons word (+4); the game's pad
    // record of this port (x, y); the turn rates the rate step made (pitch +0x3FC, yaw +0x400, roll
    // +0x404: auto roll / auto level and the game's assists act on these, so they are shown, not judged)
    CoopSpeedRange obj8[4], obj80[4], recX, recY, rateP, rateY, rateR;
    u32 objOr = 0, objAnd = ~0u, flyFrames = 0, input = 0;
};
static CoopSpeedPlayer s_coopSpeed[2];
static u32 s_coopSpeedStart = 0, s_coopSpeedSteady[2] = {};
static bool s_coopSpeedMovedBefore[2] = {};
// The craft's own speed factor (+0x418, what "factor" prints) scales its lowest, cruise and boost
// speeds, and only the craft's own code writes it (the setter 0x7F4315E0, slot 0x3B0, always called
// on `this`): the timed surge of a full boost (each fighter class's own step, e.g. 0x7F449250: up
// to x1.5 over the craft's own timer, about 4.5 s from the press, whatever the trigger does
// after), the X-wing's wings (0x7F447CE0, from its own wing object +0x6B4) and the snowspeeder's
// slow flight (0x7F474C68, x0.25, from its own input object). A surge outlasts the three "steady"
// seconds, so the Dec 9 run's YES lines were each a player's own surge that happened to run while
// the other player used a trigger (37 of 37 surges began at the craft's own full boost, 14 of
// them with the other player's triggers still). So a second in which the craft's own factor is
// not 1, or was not within the last five seconds (the commanded speed is still on its way
// back), is reported as the craft's own and does not count as cross-influence.
static u32 s_coopSpeedOwnFactorAgo[2] = {99, 99};

// Control bleed (R2_COOP_SPEED_LOG; playtest, December 9: "player 2 controls sometimes bleed into
// player 1"). The speed lines above measure triggers and speed only. Here, each second, for ports 1
// and 2, every stage the sticks, the C-stick, the triggers and the buttons go through (lowest..highest,
// the buttons as OR / AND over the second):
// (a) the port's own controller read from SDL directly ("device"; which controller that is, and every
//     change of it, is logged by input.cpp as "coopin: port N's device"), the keyboard on the port that
//     has its bindings, Aurora's port (PADRead), the flight stick's part (only where it changed the port:
//     its axes replace the pad's where off center) and gyro / touch / scripts likewise;
// (b) what the SI poll answers the game (after shaping, menu idling, mutes), and the game's own pad
//     record for the port (kAddr.padRecords, f32 x, y);
// (c) the craft's input object (+0x08 as the pad gave it, +0x80 as the craft reads it, the held word +4).
// Then the verdict: a player whose own controller, keyboard, flight stick part and gyro / script were
// all still (inside the noise band) for the last two seconds, while the other player's moved (this
// second or the one before), and whose port (a: Aurora's, b, c) still changed beyond the noise, is
// "control bleed on player N: YES" with the stage, channel and range. Judged only while both players
// fly a fighter (its rate step ran for three quarters of the frames, no cutscene, movie, skip or menu,
// no hotkey mute, no port idled after the menu) and the craft did not change; speeds are not judged
// here (the boost surge lesson), and the turn rates are not either (auto roll / auto level act on them).
constexpr int kCiStickNoise = 6, kCiTrigNoise = 8;   // a resting stick's / trigger's wander (of 127 / 255)
constexpr int kCiStickMove = 16, kCiTrigMove = 24;   // the other player "moved"
constexpr float kCiObjNoise = 0.05f;                 // the game's own values (-1..1)
static u32 s_ciSteady[2] = {};             // seconds in a row the player's own controls were still, flying
static bool s_ciMovedBefore[2] = {};       // the player's own controls moved in the previous second
static const char* const kCiAxis[6] = {"stick X", "stick Y", "C-stick X", "C-stick Y", "trigger L", "trigger R"};
static bool ciStill(const input::CoopStage& s) {
    for (int i = 0; i < 6; i++)
        if (s.span(i) > (i < 4 ? kCiStickNoise : kCiTrigNoise)) return false;
    return !s.buttonsMoved();
}
static bool ciMoved(const input::CoopStage& s) {
    for (int i = 0; i < 6; i++)
        if (s.span(i) > (i < 4 ? kCiStickMove : kCiTrigMove)) return true;
    return s.buttonsMoved();
}
// a stage that changes the port only now and then (the flight stick, gyro, scripts): still when it never
// did, or did at every reading and stayed still; moved when it came or went, or moved
static bool ciPartStill(const input::CoopStage& s, u32 all) { return !s.n || (s.n >= all && ciStill(s)); }
static bool ciPartMoved(const input::CoopStage& s, u32 all) { return s.n && (s.n < all || ciMoved(s)); }
static std::string ciRange(const input::CoopStage& s) {
    if (!s.n) return "-";
    char b[200];
    snprintf(b, sizeof b, "stick %d..%d,%d..%d c %d..%d,%d..%d trig %d..%d,%d..%d buttons %X/%X (%u)", s.lo[0], s.hi[0], s.lo[1],
             s.hi[1], s.lo[2], s.hi[2], s.lo[3], s.hi[3], s.lo[4], s.hi[4], s.lo[5], s.hi[5], s.orButtons, s.andButtons, s.n);
    return b;
}
// what in a stage changed beyond the noise, as text ("Aurora's port stick X -3..87; ")
static void ciChanges(std::string& out, const char* stage, const input::CoopStage& s, bool moveBand = false, int noiseTimes = 1) {
    char b[96];
    for (int i = 0; i < 6; i++)
        if (s.span(i) > (i < 4 ? (moveBand ? kCiStickMove : kCiStickNoise * noiseTimes) : (moveBand ? kCiTrigMove : kCiTrigNoise * noiseTimes)))
            snprintf(b, sizeof b, "%s %s %d..%d; ", stage, kCiAxis[i], s.lo[i], s.hi[i]), out += b;
    if (s.buttonsMoved()) snprintf(b, sizeof b, "%s buttons %X (held throughout %X); ", stage, s.orButtons, s.andButtons), out += b;
}
static void ciChangesF(std::string& out, const char* what, const CoopSpeedRange& r) {
    if (r.span() <= kCiObjNoise) return;
    char b[96];
    snprintf(b, sizeof b, "%s %.2f..%.2f; ", what, double(r.lo), double(r.hi));
    out += b;
}
// (review, December 9) Volume: the two port lines are some 1.2 KB a second, about 3 MB over a
// 40-minute session on their own. So they are written only in a second with a YES, and every 10th
// judged second as a sample; a "none" / "not judged" verdict line only when its kind changes from
// the player's last one (with the count of seconds it covers), and at most 1000 YES lines.
static void coopInputLine(u32 span) {
    input::CoopInputPeriod in;
    input::coopInputTake(in);
    bool still[2] = {}, moved[2] = {}, flying = in.menuPolls == 0 && in.mutedPolls == 0 && !in.idlePolls[0] && !in.idlePolls[1] &&
                                               in.polls && in.devPolls * 2 >= in.polls;
    // the flight stick's part belongs to the player whose port it plays as; on the other port it is a bleed
    const int sp = in.stickPort;
    for (int p = 0; p < 2; p++) {
        const CoopSpeedPlayer& s = s_coopSpeed[p];
        flying = flying && s.flyFrames * 4 >= span * 3 && s.crafts == 1;
        still[p] = ciStill(in.dev[p]) && ciStill(in.keys[p]) && (sp != p || ciPartStill(in.stick[p], in.devPolls)) &&
                   ciPartStill(in.extra[p], in.polls);
        moved[p] = ciMoved(in.dev[p]) || ciMoved(in.keys[p]) || ciPartMoved(in.extra[p], in.polls);
        for (int q = 0; q < 2; q++)
            if (sp == p) moved[p] = moved[p] || ciPartMoved(in.stick[q], in.devPolls);
    }
    static u32 s_ciSeconds = 0, s_ciYesLines = 0, s_ciKindSeconds[2] = {};
    static int s_ciKind[2] = {-1, -1};
    s_ciSeconds++;
    std::string verdict[2];
    bool yes[2] = {};
    for (int p = 0; p < 2; p++) {
        const int o = 1 - p;
        const CoopSpeedPlayer& s = s_coopSpeed[p];
        s_ciSteady[p] = flying && still[p] ? s_ciSteady[p] + 1 : 0;
        const bool otherMoved = moved[o] || s_ciMovedBefore[o];
        if (!s.frames || !s_coopSpeed[o].frames) continue;
        std::string why, other;
        char b[300];
        // two craft reading one port's input object: they alternate on this port (so "craft changed"
        // would hide it) and this port gets about twice the rate steps
        if (s.crafts > 1 && s.frames * 5 > span * 6 + 10) {
            snprintf(b, sizeof b, "control bleed on player %d: YES (stage c: %u craft took turns on port %d's input object, %u rate steps in %u "
                     "frames: two craft read this port's input)", p + 1, s.crafts, p + 1, s.frames, span);
            verdict[p] = b, yes[p] = true;
            continue;
        }
        if (!flying) {
            snprintf(b, sizeof b, "control bleed on player %d: not judged (not both flying all second: menu %u, mute %u, idle %u/%u polls, "
                     "flying %u/%u frames, craft changed %u)", p + 1, in.menuPolls, in.mutedPolls, in.idlePolls[0], in.idlePolls[1],
                     s.flyFrames, span, s.crafts > 1 ? 1u : 0u);
            verdict[p] = b;
            continue;
        }
        if (s_ciSteady[p] < 2 || !otherMoved) {
            snprintf(b, sizeof b, "control bleed on player %d: none (not judged: %s)", p + 1,
                     s_ciSteady[p] < 2 ? "its own controls moved within 2 s" : "the other player's controls were still too");
            verdict[p] = b;
            continue;
        }
        // the other player's movement, for the line
        ciChanges(other, "device", in.dev[o], true), ciChanges(other, "keyboard", in.keys[o], true);
        if (sp == o) ciChanges(other, "flight stick", in.stick[o], true);
        ciChanges(other, "gyro/touch/script", in.extra[o], true);
        if (other.empty()) other = "the second before";
        // this player's stages
        if (in.samePolls) why += "stage a: ports 1 and 2 read the SAME controller for " + std::to_string(in.samePolls) + " polls; ";
        if (sp != p && in.stick[p].n) {
            snprintf(b, sizeof b, "stage a: the flight stick (port %d's) changed this port on %u polls: %s; ", sp + 1, in.stick[p].n,
                     ciRange(in.stick[p]).c_str());
            why += b;
        }
        if (s.frames * 5 > span * 6 + 10) why += "stage c: more rate steps than frames on this port (" + std::to_string(s.frames) + "/" +
                                                 std::to_string(span) + "): two craft read this port's input object; ";
        // our own stages (Aurora's port, SI) at twice the device's noise band: Aurora's dead zone rescale and
        // the stick shaping can stretch a resting stick's wander a little past it
        ciChanges(why, "stage a Aurora's port", in.aurora[p], false, 2);
        ciChanges(why, "stage b SI", in.si[p], false, 2);
        ciChangesF(why, "stage b pad record x", s.recX), ciChangesF(why, "stage b pad record y", s.recY);
        static const char* const kObj8[4] = {"stage c +0x08 stick X", "stage c +0x08 stick Y", "stage c +0x08 C-stick X", "stage c +0x08 C-stick Y"};
        static const char* const kObj80[4] = {"stage c +0x80 stick X", "stage c +0x80 stick Y", "stage c +0x80 C-stick X", "stage c +0x80 C-stick Y"};
        for (int a = 0; a < 4; a++) ciChangesF(why, kObj8[a], s.obj8[a]), ciChangesF(why, kObj80[a], s.obj80[a]);
        if (s.objOr != s.objAnd) {
            snprintf(b, sizeof b, "stage c held buttons %X (throughout %X); ", s.objOr, s.objAnd);
            why += b;
        }
        if (why.size() > 2) why.resize(why.size() - 2);
        if (other.size() > 2 && other != "the second before") other.resize(other.size() - 2);
        yes[p] = !why.empty();
        verdict[p] = "control bleed on player " + std::to_string(p + 1) + ": " + (yes[p] ? "YES (" + why + ")" : std::string("none")) +
                     " - its own controls still for " + std::to_string(s_ciSteady[p]) + " s while player " + std::to_string(o + 1) +
                     " moved (" + other + ")";
    }
    const bool sample = yes[0] || yes[1] || (flying && s_ciSeconds % 10 == 0);
    for (int p = 0; p < 2 && sample; p++) {
        const CoopSpeedPlayer& s = s_coopSpeed[p];
        if (!s.frames && !in.si[p].n) continue;
        logf("coopin", "port %d (player %d's craft %08X, input object %08X): device%s %s | keyboard %s | Aurora's port %s | flight stick "
             "part%s %s | gyro/touch/script part %s | SI to the game %s | the game's pad record x %.2f..%.2f y %.2f..%.2f | craft input "
             "+0x08 %.2f..%.2f,%.2f..%.2f c %.2f..%.2f,%.2f..%.2f +0x80 %.2f..%.2f,%.2f..%.2f c %.2f..%.2f,%.2f..%.2f held %X/%X | rates "
             "p %+.2f..%+.2f y %+.2f..%+.2f r %+.2f..%+.2f | flying %u/%u frames, polls %u (controllers read %u)",
             p + 1, p + 1, s.craft, s.input, in.devFromAurora[p] ? " (not an SDL gamepad: Aurora's port)" : "", ciRange(in.dev[p]).c_str(),
             ciRange(in.keys[p]).c_str(), ciRange(in.aurora[p]).c_str(), sp == p ? " (its own stick)" : sp >= 0 ? " (the stick is another port's)" : "",
             ciRange(in.stick[p]).c_str(), ciRange(in.extra[p]).c_str(),
             ciRange(in.si[p]).c_str(), double(s.recX.lo), double(s.recX.hi), double(s.recY.lo), double(s.recY.hi),
             double(s.obj8[0].lo), double(s.obj8[0].hi), double(s.obj8[1].lo), double(s.obj8[1].hi), double(s.obj8[2].lo),
             double(s.obj8[2].hi), double(s.obj8[3].lo), double(s.obj8[3].hi), double(s.obj80[0].lo), double(s.obj80[0].hi),
             double(s.obj80[1].lo), double(s.obj80[1].hi), double(s.obj80[2].lo), double(s.obj80[2].hi), double(s.obj80[3].lo),
             double(s.obj80[3].hi), s.objOr, s.objAnd, double(s.rateP.lo), double(s.rateP.hi), double(s.rateY.lo), double(s.rateY.hi),
             double(s.rateR.lo), double(s.rateR.hi), s.flyFrames, span, in.polls, in.devPolls);
    }
    for (int p = 0; p < 2; p++) {
        if (verdict[p].empty()) continue;
        // kind: 0 YES, 1 none (judged), 2 none (not judged), 3 not judged (gate)
        const std::string& v = verdict[p];
        const int kind = yes[p] ? 0 : v.find(": none - ") != std::string::npos ? 1 : v.find(": none (") != std::string::npos ? 2 : 3;
        if (kind == 0) {
            if (s_ciYesLines < 1000) logf("coopin", "%s", v.c_str());
            else if (s_ciYesLines == 1000) logf("coopin", "control bleed: more than 1000 YES lines; no more of them");
            s_ciYesLines++;
        } else if (kind != s_ciKind[p]) {
            logf("coopin", "%s (the previous kind of verdict held %u s)", v.c_str(), s_ciKindSeconds[p]);
        }
        if (kind != s_ciKind[p]) s_ciKindSeconds[p] = 0;
        s_ciKind[p] = kind, s_ciKindSeconds[p]++;
    }
    for (int p = 0; p < 2; p++) s_ciMovedBefore[p] = moved[p];
}

static void coopSpeedLine(u32 span) {
    bool moved[2] = {}, steady[2] = {};
    for (int p = 0; p < 2; p++) {
        const CoopSpeedPlayer& s = s_coopSpeed[p];
        if (!s.frames) continue;
        const bool partBrake = s.brakeHeld && s.brakeHeld != s.frames, partBoost = s.boostHeld && s.boostHeld != s.frames;
        const bool partZone = s.leverBoost && s.leverBoost != s.frames;
        // (its triggers moved: a few units of a resting trigger's noise do not count)
        moved[p] = s.padL.span() > 8.f || s.padR.span() > 8.f || s.axL.span() > 0.03f || s.axR.span() > 0.03f || partBrake || partBoost;
        steady[p] = s.crafts == 1 && s.padL.span() <= 2.f && s.padR.span() <= 2.f && s.axL.span() < 0.02f && s.axR.span() < 0.02f &&
                    !partBrake && !partBoost && !partZone && (!s.stick || s.lever.span() < 0.02f);  // (a real lever's reading wanders a little)
        // (steady is judged by the player's own controls only, not by its target speed: the target is
        // built from the craft's speed limits too, so a link that moved those limits would otherwise mark
        // the player "not steady" and hide the very change this looks for)
        char lever[80] = "";
        if (s.stick)
            snprintf(lever, sizeof lever, " | lever %.3f..%.3f, boost zone %u/%u", double(s.lever.lo), double(s.lever.hi), s.leverBoost, s.frames);
        logf("coopspd", "player %d (port %d, craft %08X, its player number %u%s): port triggers L %.0f..%.0f R %.0f..%.0f | the game's "
             "brake %.3f..%.3f boost %.3f..%.3f, held brake %u/%u boost %u/%u%s | speed %.2f..%.2f true %.2f..%.2f target "
             "%.2f..%.2f | lowest %.2f cruise %.2f..%.2f boost %.2f, factor %.3f..%.3f | engine %+.2f..%+.2f | field of view "
             "%.2f..%.2f x %.2f..%.2f | %u frames%s",
             p + 1, p + 1, s.craft, s.player, s.stick ? ", the flight stick's" : "", double(s.padL.lo), double(s.padL.hi),
             double(s.padR.lo), double(s.padR.hi), double(s.axL.lo), double(s.axL.hi), double(s.axR.lo), double(s.axR.hi),
             s.brakeHeld, s.frames, s.boostHeld, s.frames, lever, double(s.speed.lo), double(s.speed.hi), double(s.actual.lo),
             double(s.actual.hi), double(s.target.lo), double(s.target.hi), double(s.lowest.lo), double(s.cruise.lo),
             double(s.cruise.hi), double(s.boost.hi), double(s.factor.lo), double(s.factor.hi), double(s.engine.lo),
             double(s.engine.hi), double(s.fovX.lo), double(s.fovX.hi), double(s.fovY.lo), double(s.fovY.hi), s.frames,
             s.crafts > 1 ? ", the craft changed" : "");
    }
    for (int p = 0; p < 2; p++) {
        const CoopSpeedPlayer& s = s_coopSpeed[p];
        const int o = 1 - p;
        s_coopSpeedSteady[p] = s.frames && steady[p] ? s_coopSpeedSteady[p] + 1 : 0;
        const bool ownFactorNow = s.frames && (std::fabs(s.factor.lo - 1.f) > 0.002f || std::fabs(s.factor.hi - 1.f) > 0.002f);
        s_coopSpeedOwnFactorAgo[p] = ownFactorNow ? 0u : std::min(s_coopSpeedOwnFactorAgo[p] + 1u, 99u);
        const bool ownFactor = s_coopSpeedOwnFactorAgo[p] <= 5u;
        const bool otherMoved = moved[o] || s_coopSpeedMovedBefore[o];
        if (s_coopSpeedSteady[p] < 3 || !otherMoved || !s_coopSpeed[o].frames) continue;
        const float cruise = std::max(s.cruise.hi, 1.f);
        // (a hair: past what its own target moved, a five-hundredth of the cruise speed for the commanded
        // speed and a hundredth for the true speed, which turning and the ground also move; a twentieth
        // of a degree of field of view)
        // The speed limits count too: a change there moves the target and the commanded speed together, so
        // "past its own target" alone would not see it (a five-hundredth of the cruise speed, or of the factor).
        const bool limits = s.lowest.span() > 0.002f * cruise || s.cruise.span() > 0.002f * cruise || s.boost.span() > 0.002f * cruise ||
                            s.factor.span() > 0.002f * std::max(std::fabs(s.factor.hi), 1.f);
        const bool cmd = s.speed.span() > s.target.span() + 0.002f * cruise, tru = s.actual.span() > s.target.span() + 0.01f * cruise;
        const bool fov = s.fovX.span() > 0.05f || s.fovY.span() > 0.05f;
        const bool linked = !ownFactor && (cmd || tru || fov || limits);
        char why[160] = "";
        if (linked)
            snprintf(why, sizeof why, " (%s%s%s%s)", cmd ? "commanded " : "", tru ? "true " : "", fov ? "view " : "", limits ? "limits" : "");
        else if (ownFactor && (cmd || tru || fov || limits))
            snprintf(why, sizeof why, " (its own speed factor %.3f..%.3f, last off 1 %u s ago: the craft's own boost surge, wings or slow flight)",
                     double(s.factor.lo), double(s.factor.hi), s_coopSpeedOwnFactorAgo[p]);
        logf("coopspd", "cross-influence on player %d: %s%s - its own controls steady for %u s while player %d's triggers moved: "
             "commanded speed moved %.3f (%.2f%% of cruise), true speed %.3f (%.2f%%), commanded minus its own target %+.3f..%+.3f, "
             "field of view %.3f x %.3f degrees, engine record %.3f",
             p + 1, linked ? "YES" : "none", why, s_coopSpeedSteady[p], o + 1, double(s.speed.span()),
             double(100.f * s.speed.span() / cruise), double(s.actual.span()), double(100.f * s.actual.span() / cruise),
             double(s.speed.lo - s.target.hi), double(s.speed.hi - s.target.lo), double(s.fovX.span()), double(s.fovY.span()),
             double(s.engine.span()));
    }
    coopInputLine(span);  // (control bleed: sticks and buttons at each stage)
    for (int p = 0; p < 2; p++) s_coopSpeedMovedBefore[p] = moved[p], s_coopSpeed[p] = {};
}
static void coopSpeedLog(Ctx& c, u32 craft, u32 input) {
    if (s_aimFrames - s_coopSpeedStart >= 60u) {
        coopSpeedLine(s_aimFrames - s_coopSpeedStart);
        s_coopSpeedStart = s_aimFrames;
    }
    const u32 port = rd32(input);
    if (port > 1u) return;
    const u32 vt = rd32(craft + 0x68C);
    if (vt < 0x7E000000u || vt >= 0x81800000u) return;
    CoopSpeedPlayer& s = s_coopSpeed[port];
    if (craft != s.craft) s.crafts++;
    s.craft = craft, s.player = rd32(craft + 0x2B8), s.frames++;
    // (control bleed) which player flies which craft from which port: once per craft (a mission start,
    // a respawn, a craft change), so the per-second lines can be read by player
    static u32 s_ciCraft[2] = {}, s_ciCraftLines = 0;
    if (craft != s_ciCraft[port] && s_ciCraftLines < 100) {
        s_ciCraft[port] = craft, s_ciCraftLines++;
        logf("coopin", "port %u drives craft %08X (class table %08X), the game's player number %u, input object %08X (its port %u); "
             "the other port's craft %08X", port + 1, craft, vt, s.player, input, rd32(input), s_ciCraft[1 - port]);
        // (the speed kept after a boost: the record the speed step reads its rates and its release flag from)
        const u32 handling = craftGet(c, craft, 0x178);
        if (handling >= 0x7E000000u && handling < 0x81800000u)
            logf("coopspd", "craft %08X (port %u): handling record %08X, back-to-cruise rate +0x24 %.2f, brake rate +0x28 %.2f, "
                 "release flag +0x30 %u (0: a speed above cruise is kept after a boost until the brake is used)%s",
                 craft, port + 1, handling, double(bflt(rd32(handling + 0x24))), double(bflt(rd32(handling + 0x28))),
                 rd32(handling + 0x30), envFlag("R2_BOOST_RELEASE") ? "; R2_BOOST_RELEASE makes it read 1 during this craft's step" : "");
    }
    s.input = input;
    s.flyFrames += !(cinematicShown() || movieShown() || s_skip || moviePlaying() || gfx::menuOpen());
    for (int a = 0; a < 4; a++) s.obj8[a].add(bflt(rd32(input + 0x08 + 4u * a))), s.obj80[a].add(bflt(rd32(input + 0x80 + 4u * a)));
    const u32 objHeld = rd32(input + 4);
    s.objOr |= objHeld, s.objAnd &= objHeld;
    s.recX.add(bflt(rd32(kAddr.padRecords + 36u * port))), s.recY.add(bflt(rd32(kAddr.padRecords + 36u * port + 4)));
    s.rateP.add(bflt(rd32(craft + 0x3FC))), s.rateY.add(bflt(rd32(craft + 0x400))), s.rateR.add(bflt(rd32(craft + 0x404)));
    const PadState& pad = padState(int(port));
    s.padL.add(float(pad.triggerL)), s.padR.add(float(pad.triggerR));
    // the brake and the boost as the game's speed step reads them (0x7F43E534): the analog axis the
    // control names (+0x144 brake, +0x140 boost; 0xFFFF none) and the digital action (8 brake, 9
    // boost: off while +0x220[action] is set; the held buttons +4, or +0x1FC when +0x434 / +0x438
    // says so, under the action's mask +0xD8 / +0xDC)
    const auto axis = [&](u32 control) {
        const u32 idx = rd32(input + control);
        return idx < 6 ? bflt(rd32(input + 8 + 4 * idx)) : 0.f;
    };
    const auto held = [&](u32 action) {
        if (rd32(input + 0x220 + 4 * action)) return false;
        const u32 buttons = rd32(input + (rd32(input + 0x434 + 4 * (action - 8)) ? 0x1FC : 4));
        return (buttons & rd32(input + 0xD8 + 4 * (action - 8))) != 0;
    };
    const float axL = axis(0x144), axR = axis(0x140);
    const bool brakeHeld = held(8), boostHeld = held(9);
    s.axL.add(axL), s.axR.add(axR), s.brakeHeld += brakeHeld, s.boostHeld += boostHeld;
    // the speed lever, for the stick's craft (as fighterSpeed puts it in: the more brake of the two)
    int leverPort = 0;
    float lever = 1.f;
    bool zone = false;
    s.stick = hotas::speedLever(leverPort, lever, zone) && leverPort == int(port) && craft == s_fighter[port];
    float brake = std::clamp(axL + (brakeHeld ? 1.f : 0.f), 0.f, 1.f);
    const float boost = std::clamp(axR + (boostHeld ? 1.f : 0.f), 0.f, 1.f);
    if (s.stick) {
        s.lever.add(lever), s.leverBoost += zone;
        brake = std::max(brake, zone ? 0.f : std::clamp(1.f - lever, 0.f, 1.f));
    }
    const float lowest = craftGetF(c, craft, 0x3E8), cruise = craftGetF(c, craft, 0x3F8), top = craftGetF(c, craft, 0x3F0);
    s.lowest.add(lowest), s.cruise.add(cruise), s.boost.add(top);
    s.target.add(boost > 0.f ? cruise + (top - cruise) * boost : cruise + (lowest - cruise) * brake);
    s.speed.add(craftGetF(c, craft, 0x3B8));
    s.factor.add(craftGetF(c, craft, 0x3A8));
    const u32 motion = craftGet(c, craft, 0x228);
    if (motion >= 0x7E000000u && motion < 0x81800000u) s.actual.add(bflt(rd32(motion + 0x3C)));
    const u32 pobj = s.player < 4 ? rd32(kAddr.playerObjects + 4 * s.player) : 0;
    if (pobj >= 0x7E000000u && pobj < 0x81800000u) s.engine.add(bflt(rd32(pobj + 0x48)));
    // the player's camera (view record n: +4 the camera; its field of view inputs +0x64 / +0x68)
    constexpr u32 kViewports = kAddr.viewports, kViewportCount = kAddr.viewportCount;
    if (vmMapped(kViewports) && vmMapped(kViewportCount) && rd8(kViewportCount) > port) {
        const u32 cam = rd32(kViewports + 16 * port + 4);
        if (cam >= 0x7E000000u && cam < 0x81800000u) s.fovX.add(bflt(rd32(cam + 0x64))), s.fovY.add(bflt(rd32(cam + 0x68)));
    }
}

// A scene's pause events. A real-time cutscene can stop its own clock (+0x1154 bit 0x20000000,
// SetScenePaused 0x7F380848) until something it started is over: a page of text (the event made by
// 0x7F3835E0, updated by 0x7F383450: an object of class 9, 0x23C bytes, whose update 0x7F2732E4
// sets +0x158 once its last page is done) or an object of 0x1BC bytes (0x7F3852D0 / 0x7F3854B0:
// +0x164 set when it is over). Each event looks its object up by handle (+0x10) every frame, and
// once the object is over it deletes it and lets the scene's clock run. A skip can't move such a
// scene to its end (endSkippedCutscene leaves frozen scenes alone), so while skipping the object
// is marked over, as it marks itself at its end: the event then ends it and the scene runs on to
// be skipped. Issue #8: Revenge on Yavin's opening sat at frame 0 for 16 s of a skip on a Steam
// Deck. Not reproduced here (the mission select's carousel would not reach Yavin headless), so
// the safety net in hleFrame is what guarantees the game comes back.
// R2_SKIP_DIAG=1 logs each event's state as it changes.
static u32 pausedObject(Ctx& c, u32 handle) {  // the game's handle lookup (0x7F2FC4E0)
    const u32 r3 = c.r[3], lr = c.lr;
    c.r[3] = handle;
    c.lr = 0;
    gfn::HandleLookup(c);
    const u32 obj = c.r[3];
    c.r[3] = r3;
    c.lr = lr;
    return obj >= 0x7E000000u && obj < 0x81800000u ? obj : 0;
}

static void pauseEventDiag(const char* what, u32 ev, u32 obj, u32 state, u32 ret) {
    static const bool diag = envFlag("R2_SKIP_DIAG");
    if (!diag) return;
    static u32 last[2][4];
    u32* l = last[what[0] == 'o'];
    if (l[0] == ev && l[1] == obj && l[2] == state && l[3] == ret) return;
    l[0] = ev, l[1] = obj, l[2] = state, l[3] = ret;
    logf("skip", "pause event %08X (%s): object %08X, state %08X, %s", ev, what, obj, state, ret ? "waiting" : "done");
}

template <u32 kDoneOffset, void (*Orig)(Ctx&)>
static void pauseEventUpdate(Ctx& c, const char* what) {
    const u32 ev = c.r[3];
    const u32 handle = rd32(ev + 0x10);
    u32 obj = handle != 0xFFFFFFFFu ? pausedObject(c, handle) : 0;
    if (obj && s_skip && !s_skipMovie && rd32(obj + kDoneOffset) == 0) {
        logf("skip", "the scene waits on its %s (%08X): marked over for the skip", what, obj);
        wr32(obj + kDoneOffset, 1);
    }
    const u32 state = obj ? rd32(obj + kDoneOffset) : 0;
    Orig(c);
    pauseEventDiag(what, ev, obj, state, c.r[3]);
}
static void hle_TextPauseUpdate(Ctx& c) { pauseEventUpdate<0x158, gfn::TextPauseUpdate>(c, "text"); }
static void hle_ObjectPauseUpdate(Ctx& c) { pauseEventUpdate<0x164, gfn::ObjectPauseUpdate>(c, "object"); }

// The front end's graphics FIFO switch (0x7F3B7324, FIFO size r3, from 0x7F313584 about 13 s
// into the boot): the game hands the boot FIFO's memory (GXGetFifoBase(GXGetCPUFifo()), 0x10200
// bytes) to its virtual memory as a fourth pool of frames (0x80007754, which writes the pool's
// frame records into the last 0x1760 bytes of that memory) and only then moves the CPU and GP
// to a new FIFO (0x7F3B7528). In between, 0x7F3B7528 waits for the GPU (0x80009E08: a draw done
// and a flush through the old FIFO), and those commands land wherever the old FIFO's write
// pointer is. When that is on the records (about half of a playtest's boots at his window size, where the
// write pointer sat 12 bytes into a burst; never in 11 boots with other offsets), a record's
// frame became 0: the pager later mapped the loader's output page 0x7E549000 to physical page 0,
// the inflate wrote 172.0 over OSCurrentContext (0x800000D4), and the next interrupt saved
// the registers to 0x432C0000 ("guest write of unmapped address 432C0000", v0.3). The memory now
// goes to the VM after the switch, when nothing writes there any more.
void hle_GfxFifoSetup(Ctx& c) {
    // the original's frame (stwu -0x10, r30 r31 at +8, LR at +0x14), for backtraces
    const u32 lr = c.lr, sp = c.r[1];
    c.r[1] = sp - 0x10;
    wr32(c.r[1], sp);
    wr32(c.r[1] + 8, c.r[30]);
    wr32(c.r[1] + 0xC, c.r[31]);
    wr32(sp + 4, lr);
    u32 size = c.r[3];
    c.lr = kAddr.fifoSetupRetGetCpuFifo;
    gfn::GXGetCPUFifo(c);  // GXGetCPUFifo
    wr32(c.r[13] - kAddr.sdaCpuFifo, c.r[3]);
    c.lr = kAddr.fifoSetupRetGetFifoBase;
    gfn::GXGetFifoBase(c);  // GXGetFifoBase
    const u32 oldBase = c.r[3];
    constexpr u32 kFifoState = kAddr.fifoState;  // the new FIFO object
    c.r[3] = kFifoState, c.r[4] = 0x80;
    c.lr = kAddr.fifoSetupRetClear1;
    gfn::ClearBytes(c);
    c.r[3] = kAddr.fifoState2, c.r[4] = 0x80;
    c.lr = kAddr.fifoSetupRetClear2;
    gfn::ClearBytes(c);
    size = (size + 0x1F) & ~0x1Fu;
    c.r[3] = size + 0x40, c.r[4] = 0xE;
    c.lr = kAddr.fifoSetupRetAlloc;
    gfn::HeapAlloc(c);  // the new FIFO's memory
    const u32 mem = c.r[3];
    wr32(c.r[13] - kAddr.sdaFifoMem, mem);
    c.r[3] = kFifoState, c.r[4] = mem, c.r[5] = size;
    c.lr = kAddr.fifoSetupRetInitBase;
    gfn::GXInitFifoBase(c);  // GXInitFifoBase
    c.r[3] = kFifoState, c.r[4] = size - 0x4000, c.r[5] = size - 0x10000;
    c.lr = kAddr.fifoSetupRetWatermarks;
    gfn::GXFifoWatermarks(c);  // watermarks
    c.r[3] = kFifoState;
    c.lr = kAddr.fifoSetupRetSwitch;
    gfn::FifoSwitch(c);  // waits for the GPU, then the CPU and GP use the new FIFO
    // (moved here from before the FIFO setup)
    static int logged = 0;
    if (logged++ < 4) logf("game", "boot FIFO %08X+10200 goes to the VM after the switch to %08X", oldBase, mem);
    c.r[3] = oldBase, c.r[4] = 0x10200;
    c.lr = kAddr.fifoSetupRetToVm;
    gfn::MemToVm(c);
    wr32(c.r[13] - kAddr.sdaFifoSize, size);
    wr32(c.r[13] - kAddr.sdaFifoReady, 1);
    c.r[30] = rd32(c.r[1] + 8);
    c.r[31] = rd32(c.r[1] + 0xC);
    c.r[1] = sp;
    c.lr = lr;
}

// R2_PERF_HLE=0 turns it off (on by default since Dec 2: A/B -0.6 to -2.8% game thread, pictures as
// same-build runs; all the speed is wanted): the SDK's PSMTXConcat and PSMTXMultVec and the
// game's Mtx43ToMtxScaled, three of the hottest translated functions, as native SSE code with
// the same bits out (hle_perf.h; proof: tools/hle_test). They are leaves called directly from
// the translated code, hence the hooks.
static bool s_perfHle = false;
void hle_PSMTXConcat(Ctx& c) {
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle && perfMtxConcat(c)) return;
#endif
    orig_PSMTXConcat(c);
}
void hle_PSMTXMultVec(Ctx& c) {
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle && perfMtxMultVec(c)) return;
#endif
    orig_PSMTXMultVec(c);
}
void hle_Mtx43ToMtxScaled(Ctx& c) {
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle && perfMtx43Scaled(c)) return;
#endif
    orig_Mtx43ToMtxScaled(c);
}

// R2_GAME_HZ=<N> (test switch, off by default; issue #17): the game told its video runs at N Hz.
// SetVideoRate (0x7F2071AC, isPal r3; from the mode setup at boot, 0x7F3A80A4 and 0x7F3EF144)
// stores the rate R (59.94 or 50, from the pool at 0x7F6879BC/C0) at 0x800A0928 (r13-0x7F78) and the
// period P = [0x7F6879C4] / R at 0x800A092C (r13-0x7F74). Every reader of the two (154 sites:
// GetFrameDelta's clamp [P, 10P] and its miss-rate cap R/2, the max(P, dt) steps, the C/R and
// x*R*dt pairs; /tmp/pc_results/hz_audit) then follows N, so R and P move together, never one
// alone. N is read once and never changes in a session: objects keep C/R from when they were
// made. Without the switch the original body runs alone. The host's retrace follows N too
// (settings::playFps).
void hle_SetVideoRate(Ctx& c) {
    orig_SetVideoRate(c);
    settings::gameHzSettle();  // (R2_GAME_HZ=hmd | hmd/2: settled at the renderer's start already; else nothing)
    const int n = settings::gameHz();
    if (!n) return;
    constexpr u32 kRate = kAddr.sdaBase - kAddr.sdaRefreshHz, kPeriod = kAddr.sdaBase - kAddr.sdaRefreshPeriod;
    constexpr u32 kPeriodK = kAddr.videoPeriodConst;
    // (hmd / hmd/2: the headset's exact rate, 90 or 37.5 Hz; a number: as before)
    const double exact = settings::gameRate();
    const float r = n == 60 && exact == 60.0 ? float(60000.0 / 1001.0) : float(exact);
    const float p = bflt(rd32(kPeriodK)) / r;  // (the original's constant, as its own division)
    wr32(kRate, __builtin_bit_cast(u32, r));
    wr32(kPeriod, __builtin_bit_cast(u32, p));
    c.f[13] = c.ps1[13] = double(r);  // (the registers the original leaves them in)
    c.f[0] = c.ps1[0] = double(p);
    static int logged = 0;
    if (logged++ < 4) logf("game", "R2_GAME_HZ=%d: video rate %.3f Hz, period %.6f s (the game's own was for %s)", n, double(r), double(p),
                           c.r[3] ? "PAL" : "NTSC");
}

// The game clock's frame count at N Hz (issue #17). The mission frame's clock (*(u32*)0x800A0DA0,
// r13-0x7B00: +0 frame count, +4 game time, +8 dt) counts one a frame in 0x7F3B3A74, so at N Hz
// it counts N a second. Most readers of +0 stamp "done this frame" (0x7F224388, 0x7F2244DC,
// 0x7F224FB4, 0x7F3C7D18, 0x7F3C7EA4) or test "drawn last frame" (0x7F3C4E74: a GX overlay quad
// is drawn only when its stamp is frame - 1): those need a count that moves every frame, so the
// count itself is never slowed (slowed, 0x7F3C4E74 would drop its quad on every frame that did
// not count: 1 of 3 at 90, a 30 Hz flicker). Instead the readers whose meaning is time see, while
// they run, the count a 60 Hz game would be at: floor(frame * 60 / N), 2 of every 3 frames at 90.
// Two kinds of time readers:
// - values (R2_FRAMECOUNT_60=1, the default when R2_GAME_HZ is above 60): 0x7F3C6140 picks an
//   index from frame & 0x50 (a flicker toggling every 16 frames), 0x7F39EB24 does its work when
//   frame >> 6 changes (once every 64 frames). The 60 Hz count gives both their 60 Hz period.
// - events (R2_FRAMECOUNT_60=2 adds them, for comparison runs): 0x7F3B09BC ((frame + the object's
//   byte) % d == 0, d from its distance), 0x7F3E0EA0 (frame % (n + 1) == 0) and 0x7F3D7BCC
//   ((frame & 15) == slot, (frame + slot) % d == 0) do something on the frames that match. A held
//   count matches on two frames in a row, so at 90 a d = 2 object with an even offset fires 60
//   times a second and one with an odd offset 30 (60 Hz: all 30, the real count: all 45, evenly).
//   No count gives them 60 Hz events, so by default they see the real count and fire N/d a second.
// Nothing these five call (directly) reads or writes +0, and only 0x7F3B3A74 writes it.
static int frameCountMode() {
    static const int mode = [] {
        const int n = settings::gameHz();
        if (!n) return 0;
        const char* v = getenv("R2_FRAMECOUNT_60");
        const int m = v && *v ? std::clamp(atoi(v), 0, 2) : n > 60 ? 1 : 0;
        logf("game", "R2_FRAMECOUNT_60=%d: %s", m,
             m == 0 ? "the game clock's frame count as it is" : m == 1 ? "60 Hz frame count for the flicker and the 64-frame check"
                                                                       : "60 Hz frame count for the flicker, the 64-frame check and the every-Nth-frame updates");
        return m;
    }();
    return mode;
}
static u32 frameCount60(u32 frame) {
    const int n = settings::gameHz();
    const double exact = settings::gameRate();  // (R2_GAME_HZ=hmd/2 on a 75 Hz headset: 37.5, not 38)
    return exact != double(n) ? u32(double(frame) * 60.0 / exact) : u32(u64(frame) * 60u / u64(n));
}
template <void (*Orig)(Ctx&)>
static void withFrameCount60(Ctx& c, int minMode) {
    constexpr u32 kClockPtr = kAddr.sdaBase - kAddr.sdaGameClock;
    const u32 clk = frameCountMode() >= minMode ? rd32(kClockPtr) : 0;
    if (!clk) return Orig(c);
    const u32 frame = rd32(clk), shown = frameCount60(frame);
    wr32(clk, shown);
    Orig(c);
    if (rd32(clk) == shown) wr32(clk, frame);
}
void hle_FramePattern(Ctx& c) { withFrameCount60<orig_FramePattern>(c, 1); }
void hle_FrameEvery64(Ctx& c) { withFrameCount60<orig_FrameEvery64>(c, 1); }
void hle_FrameStagger(Ctx& c) { withFrameCount60<orig_FrameStagger>(c, 2); }
void hle_FrameEvery(Ctx& c) { withFrameCount60<orig_FrameEvery>(c, 2); }
void hle_FrameSlot(Ctx& c) { withFrameCount60<orig_FrameSlot>(c, 2); }

// --- Two-monitor co-op: the one-player game's distances (coop2m) ---
// With two views the game saves work for a picture split in two: it draws less far and changes to
// simpler models sooner. Each player has a display of their own here (runtime.h, coop2mPlayerAlone:
// 3, both players), drawn in full by the bridge, so each half is given what one-player play has:
//  - PixelsPerTangent: pixels per unit of tangent from the viewport, 224 rows of a picture drawn
//    with 450. Objects by their size on the screen - left out, or a flat picture instead of the
//    model (0x7F3B09BC) - went at half the height they are drawn at.
//  - DistanceFadeInit: the distance at which objects fade out, * 0.4 with two players.
//  - ViewCount, for two of its callers only: the particles' far distance (2000 instead of 5000)
//    and the terrain's distance scale (the level's own factor instead of 1).
// Split screen on one display, VR and the tests (=p1 / =p2) keep the game's. R2_COOP_2M_DETAIL=0:
// the game's in this mode too.
static bool coop2mFullDetail() {
    static const bool on = [] {
        const char* e = getenv("R2_COOP_2M_DETAIL");
        return gfx::coop2mPlayerAlone() == 3 && !(e && *e == '0');
    }();
    return on;
}
static void scaleFloat(u32 addr, float k) {
    const u32 bits = rd32(addr);
    float f;
    memcpy(&f, &bits, 4);
    f *= k;
    u32 out;
    memcpy(&out, &f, 4);
    wr32(addr, out);
}
void hle_PixelsPerTangent(Ctx& c) {
    const u32 camera = c.r[3], viewport = c.r[4];
    orig_PixelsPerTangent(c);
    if (!coop2mFullDetail()) return;
    const u32 rows = rd32(viewport + 0x28) & 0xFFFF;  // (+0x28 the width, +0x2A the height)
    if (rows >= 200 && rows <= 240) scaleFloat(camera + 0x3F0, 2.f);
}
void hle_DistanceFadeInit(Ctx& c) {
    orig_DistanceFadeInit(c);
    if (!coop2mFullDetail()) return;
    auto readable = [](u32 a) { return a - 0x80000000u < kMem1Size - 4u || (isVm(a) && vmMapped(a)); };
    const u32 level = rd32(kAddr.sdaBase - kAddr.sdaGameObject), data = rd32(kAddr.sdaBase - kAddr.sdaDistanceFade);
    if (!readable(level + 0x108) || rd32(level + 0x108) != 2 || !readable(data + 0x44)) return;
    if (const u32 fade = rd32(data + 0x44); readable(fade + 0x794)) scaleFloat(fade + 0x794, 1.f / 0.4f);
}
void hle_ViewCount(Ctx& c) {
    const u32 ret = c.lr;
    orig_ViewCount(c);
    if ((ret == kAddr.particleViewsRet || ret == kAddr.terrainViewsRet) && coop2mFullDetail()) c.r[3] = 1;
}

// The targeting computer's frame: with two views the game makes it 1.4 wide but 1.1 high (one view:
// 0.99 x 0.99), to fit half a picture; on a whole display it was flat, with room above it. Given the
// one-view shape, 1.4 x 1.4, and raised so its lower edge stays where it was (the cockpit's radar is
// under it). The opening, the tinted picture and the reticle's scissor are worked out from the frame.
// Both are written only over the game's own values.
void hle_TargetingSetup(Ctx& c) {
    orig_TargetingSetup(c);
    if (!coop2mFullDetail()) return;
    const u32 scaleY = kAddr.targetingScale + 0x10, placeUp = kAddr.targetingPlace + 0x10;  // (layout 1)
    if (rd32(scaleY) == 0x3F8CCCCDu) wr32(scaleY, 0x3FB33333u);    // 1.1 -> 1.4
    if (rd32(placeUp) == 0xBB5844D0u) wr32(placeUp, 0x3C83E426u);  // -0.0033 -> 0.0161
}

// --- Aiming options (CONTROLS page, "AIMING") ---
// The player's controls reach a game object through its input object: 0x7F843BCC + 0x530 * player,
// +0 the pad port; the five axes (stick X / Y, C-stick X / Y, triggers) as the pad gives them at
// +8 [n], smoothed at +0x50, with the per-axis inversion at +0x68 and as the objects read them at
// +0x80 (getters 0x7F2DE0A4 = +0x68, 0x7F2DE0D0 = +0x80, the raw +8 when neither flag is set);
// +0x138 is the index of "control 0" (vertical: stick Y, up +1 in +0x80) and +0x13C of "control 1"
// (horizontal: stick X, right +1), 0xFFFF for none. An object finds its input with its vtable (at
// +0x68C; 8-byte entries: this-adjust, function) slot 0x168: null for AI. The options change what
// the game's function reads from these arrays while it runs and put the values back afterwards,
// so nothing else in the frame sees them. The functions are vtable functions (no direct call in
// the generated code), so replaceFn reaches every call.
constexpr u32 kAxisArrays[] = {0x08, 0x50, 0x68, 0x80};
static u32 objectInput(Ctx& c, u32 obj) {  // the object's vtable slot 0x168; 0 for none (AI)
    const u32 vt = rd32(obj + 0x68C);
    if (vt < 0x7E000000u || vt >= 0x81800000u) return 0;
    const u32 fn = rd32(vt + 0x16C);
    if (!fn) return 0;
    u32 r[8];
    double f[8], p[8];
    for (int i = 0; i < 8; i++) r[i] = c.r[3 + i], f[i] = c.f[1 + i], p[i] = c.ps1[1 + i];  // (the arguments)
    const u32 lr = c.lr;
    c.r[3] = obj + u32(s32(s16(rd16(vt + 0x168))));
    c.lr = 0;
    dispatch(c, fn);
    const u32 input = c.r[3];
    for (int i = 0; i < 8; i++) c.r[3 + i] = r[i], c.f[1 + i] = f[i], c.ps1[1 + i] = p[i];
    c.lr = lr;
    return input >= 0x7E000000u && input < 0x81800000u && rd32(input) < 4u ? input : 0;
}
static u32 axisIndex(u32 input, bool vertical) {  // control 0 / 1's axis (0..4), or 5 for none
    const u32 n = rd32(input + (vertical ? 0x138u : 0x13Cu));
    return n < 5u ? n : 5u;
}
// R2_AIM_LOG=<n>: the options' numbers every n calls / frames (tests).
static u32 aimLogEvery() {
    static const u32 n = getenv("R2_AIM_LOG") ? u32(atoi(getenv("R2_AIM_LOG"))) : 0;
    return n;
}

// AT-ST vertical aim (setting atst_aim_vertical, percent; the maintainer: a little too sensitive vertically).
// The player's AT-ST (Guns of Dubrillion; resource Atst_ply) aims with 0x7F474C68, a vtable
// function that 0x7F475838 calls every frame (r3 the walker, f1 the frame's time): it reads
// control 1 and control 0 (+0x13C / +0x138 above), shapes the pair (0x7F3F1690) and moves the aim
// by stick * time: the aim point +0xB44 (x, y; clamped to +-1) in one view, the gun's pitch +0xAB8
// (stick y * time * the constant at 0x7F7A08C4; clamped to the walker's limits) in the other
// (0x7F4755EC). 0x7F47A7EC is its twin for a walker whose fields sit 0x2C lower (aim +0xB18,
// pitch +0xA8C). The stick's y is used for nothing else there. The setting scales control 0 while
// the function runs: the aim moves up and down at that percent of the game's speed, in the cockpit
// and the chase view; left and right, walking and turning are untouched. 100: the game's own
// function, unchanged. AI walkers (no input object) are untouched.
// The seat each port's player is in (s_aimFrames when its aim function last ran for the player's
// object), for the flight stick (playModeFrame below): only looked at with the flight stick on, so
// a controller's game takes the same path as before.
static u32 s_turretFrame[4] = {}, s_walkerFrame[4] = {};
static void noteSeat(Ctx& c, u32 obj, u32* frames) {
    if (!settings::get().hotas) return;
    if (const u32 input = objectInput(c, obj)) frames[rd32(input) & 3] = s_aimFrames;
}

template <u32 Addr, GuestFn Orig, u32 Pitch>
static void hle_AtstAim(Ctx& c) {
    constexpr u32 kAimY = Pitch + 0x90u;  // (the aim point's y: +0xB48 / +0xB1C)
    noteSeat(c, c.r[3], s_walkerFrame);
    const int pct = settings::get().atstAimVertical;
    const u32 every = aimLogEvery();
    if (pct == 100 && !every) {
        Orig(c);
        return;
    }
    static u32 calls = 0;
    const bool log = every && calls++ % every == 0;
    const u32 walker = c.r[3];
    const u32 input = objectInput(c, walker);
    const u32 n = input ? axisIndex(input, true) : 5u;
    if (n > 4) {
        if (log) logf("aim", "AT-ST %08X (%08X): no player input (input %08X, control 0 axis %u)", walker, Addr, input, n);
        Orig(c);
        return;
    }
    const float k = float(std::clamp(pct, 25, 150)) / 100.f;
    u32 saved[4];
    for (int a = 0; a < 4; a++) {
        const u32 at = input + kAxisArrays[a] + 4u * n;
        saved[a] = rd32(at);
        if (pct != 100) wr32(at, fbits(bflt(saved[a]) * k));
    }
    const float y0 = bflt(rd32(walker + kAimY)), p0 = bflt(rd32(walker + Pitch));
    Orig(c);
    if (log)
        logf("aim", "AT-ST %08X (%08X): stick y %+.3f x %.2f; aim y %+.4f -> %+.4f, pitch %+.4f -> %+.4f", walker, Addr,
             bflt(saved[3]), k, y0, bflt(rd32(walker + kAimY)), p0, bflt(rd32(walker + Pitch)));
    if (pct != 100)
        for (int a = 0; a < 4; a++) wr32(input + kAxisArrays[a] + 4u * n, saved[a]);
}

// Turret aim that stays put (setting turret_aim_hold; the maintainer: gun turrets and the AT-AT spring back
// to the center). The gun seats - the stationary turrets and the AT-AT - aim with one of five
// vtable functions of the same shape: 0x7F4539E4, 0x7F455A5C, 0x7F45B2A8, 0x7F45D638 and
// 0x7F46FDF8 (r3 the gun, f1 the frame's time). Each reads control 1 and control 0 (and the
// C-stick, raw +8 [+0x14C / +0x148]), shapes them (0x7F3F12F4, 0x7F3F1690 in 0x7F45D638, then
// 0x7F3F145C with the gun's curves) and makes the aim's target the stick's position times the
// gun's reach (in 0x7F45B2A8: yaw -x * +0xAE4, pitch y * +0xAE8; the others have the same fields
// elsewhere); the aim (+0x9CC / +0x9D0 there) then swings to that target (0x7F4456A0). So the
// target is wherever the stick is, and back at the center when the stick is let go. The AT-ST's
// aim instead moves by stick * time and stays (hle_AtstAim above).
// With the setting on, these functions read a held stick instead: a position per pad port that
// the stick moves at kHeldStickRate (full deflection: center to edge in a second; clamped to +-1)
// and that stays where it is left, so the aim stays too; the game's shaping, reach and swing are
// unchanged. The held position starts at the center whenever the player is on a different gun (or
// after 10 frames without one, or a state load). Off: the game's own functions. AI gunners (no
// input object) are untouched.
constexpr float kHeldStickRate = 1.0f;  // held position per second at full deflection
struct HeldStick {
    u32 gun = 0, frame = 0;
    float pos[4][2] = {};  // per axis array (as each holds the stick: raw, smoothed, inverted, final), x and y
};
static HeldStick s_held[4];  // per pad port
// The flight stick's turret aim that keeps the gun where the stick leaves it (hotas_turret_aim=follow,
// the default, or stay; a playtest, December 9: "the turret needs to stop moving when the stick stops
// moving", and let go, the gun must stay where it was left, not go back to the center). Follow: the gun
// follows the stick while it is held and the spring's return is not followed; stay: the gun moves as far
// as the stick is pushed away from its center. stick_hold.h says how, and why not the held aim's stick x
// time above (it kept moving while the hand rested off center).
// Like the held aim, each of the input object's four arrays gets its own aim (the smoothed and the
// inverted one follow the stick in their own way), the game's function reads those while it runs
// and the stick's values are put back afterwards; the game's shaping, reach and swing are unchanged,
// and the stick's deadzone, Response and Sensitivity have already shaped what the arrays hold
// (hotas.cpp). In follow, the final array (+0x80, as the objects read it) decides for all four when the
// stick is held, springing back or at its center, so they freeze and let go together.
// The aim is kept as long as the seat is the same (stickhold::Seat): the same gun, level and mode, and no
// fighter flown or AT-ST driven since. A pause (or any frames without the gun's aim function) keeps it
// (the review, December 9: a pause over 10 frames sent the gun back to center). It starts again at the
// center on another gun, another level, after flying / an AT-ST, when the gun is aimed without the player
// (left, or the player died: its aim function ran with no input object), a state load (hleAfterLoad), a
// controller taking over the port, or another mode. Only for a port the flight stick drives
// (hotas::drivesMainStick): with a controller, or the flight stick off, the turrets are as before.
struct StickAim {
    stickhold::Seat seat;
    stickhold::Axis axis[4][2];  // stay: per axis array (raw, smoothed, inverted, final), x and y
    stickhold::Gate gate[2];     // follow: x and y, from the final array
    stickhold::Aim aim[4][2];    // follow: per axis array, x and y
};
static StickAim s_stickAim[4];  // per pad port
static u32 otherSeatFrame(int port);  // (the last frame the port's player flew a fighter or drove an AT-ST; below)
template <u32 Addr>
static void stickTurretAim(Ctx& c, GuestFn orig, u32 gun, u32 input, float dt, int mode) {
    const int port = int(rd32(input) & 3);
    StickAim& h = s_stickAim[port];
    constexpr u32 kLevel = kAddr.sceneRowValue;  // (the game's level number now: 0x7F66C9F0)
    const stickhold::Seat seat{gun, vmMapped(kLevel) ? rd32(kLevel) : 0u, otherSeatFrame(port), mode};
    if (!(h.seat == seat)) {
        h = StickAim{};
        h.seat = seat;
        // (opt-in, as 0.3.2 keeps new diagnostics: R2_HOTAS_LOG=1 or R2_AIM_LOG=<n>)
        static const bool logOn = envFlag("R2_HOTAS_LOG");
        if (logOn || aimLogEvery())
            logf("aim", "turret %08X (%08X): the flight stick aims it, hotas_turret_aim=%s (the FLIGHT STICK page's Turret aim): %s, "
                        "player port %d", gun, Addr, settings::hotasTurretAimKey(mode),
                 mode == settings::kHotasTurretStay ? "each push moves the gun and it stays"
                                                    : "the gun follows the stick and keeps its aim when the stick springs back",
                 port);
    }
    const u32 n[2] = {axisIndex(input, false), axisIndex(input, true)};
    u32 saved[4][2] = {};
    stickhold::FollowStep st[2];
    for (int i = 0; i < 2; i++)
        if (n[i] <= 4 && mode != settings::kHotasTurretStay) st[i] = h.gate[i].step(bflt(rd32(input + 0x80 + 4u * n[i])), dt);
    for (int a = 0; a < 4; a++)
        for (int i = 0; i < 2; i++) {
            if (n[i] > 4) continue;
            const u32 at = input + kAxisArrays[a] + 4u * n[i];
            saved[a][i] = rd32(at);
            const float v = bflt(saved[a][i]);
            wr32(at, fbits(mode == settings::kHotasTurretStay ? h.axis[a][i].step(v) : h.aim[a][i].apply(st[i], v)));
        }
    orig(c);
    if (const u32 every = aimLogEvery(); every && s_aimFrames % every == 0)
        logf("aim", "turret %08X (%08X): flight stick %+.3f %+.3f, aim %+.3f %+.3f (%s%s)", gun, Addr,
             n[0] < 5 ? bflt(saved[3][0]) : 0.f, n[1] < 5 ? bflt(saved[3][1]) : 0.f,
             mode == settings::kHotasTurretStay ? h.axis[3][0].aim : h.aim[3][0].aim,
             mode == settings::kHotasTurretStay ? h.axis[3][1].aim : h.aim[3][1].aim, settings::hotasTurretAimKey(mode),
             mode == settings::kHotasTurretStay ? "" : st[0].frozen || st[1].frozen ? ", spring: frozen" : st[0].rest && st[1].rest ? ", let go" : "");
    for (int a = 0; a < 4; a++)
        for (int i = 0; i < 2; i++)
            if (n[i] <= 4) wr32(input + kAxisArrays[a] + 4u * n[i], saved[a][i]);
}
template <u32 Addr, GuestFn Orig>
static void hle_TurretAim(Ctx& c) {
    noteSeat(c, c.r[3], s_turretFrame);
    // (the flight stick's turret, below, needs the input object even with turret_aim_hold off; with
    // the flight stick off this is the same early return as before)
    if (!settings::get().turretAimHold && !settings::get().hotas) {
        Orig(c);
        return;
    }
    const u32 gun = c.r[3];
    const float dt = std::clamp(float(c.f[1]), 0.f, 0.1f);
    const u32 input = objectInput(c, gun);
    if (!input) {
        // (the gun aimed without a player: one the flight stick aimed was left, or its player died)
        for (StickAim& a : s_stickAim)
            if (a.seat.gun == gun) a = StickAim{};
        Orig(c);
        return;
    }
    HeldStick& h = s_held[rd32(input) & 3];
    // The flight stick with hotas_turret_aim=follow (the default) or stay: the gun keeps its aim when
    // the stick is let go (stickTurretAim above). With =center, the position stick below (the game's own).
    if (const int mode = settings::get().hotasTurretAim; mode != settings::kHotasTurretCenter && hotas::drivesMainStick(int(rd32(input) & 3))) {
        h = HeldStick{};
        stickTurretAim<Addr>(c, Orig, gun, input, dt, mode);
        return;
    }
    s_stickAim[rd32(input) & 3] = StickAim{};  // (a controller on the port, or =center: the stick's aim starts again)
    // A flight stick aiming (playtest, December 8: "it keeps moving after I stop moving my control"):
    // the held aim moves by the stick's deflection times time, so a flight stick held a little off
    // center (where the hand stops) kept the aim moving. A flight stick springs back to its center
    // and is a position stick: the gun gets its position as it is, the game's own aim (target =
    // stick x reach, as with the option off). The controller on the port keeps the held aim, from
    // the center again (h reset) once it moves.
    if (hotas::drivesMainStick(int(rd32(input) & 3))) {
        static u32 loggedGun = 0;
        if (gun != loggedGun) {
            loggedGun = gun;
            logf("aim", "turret %08X (%08X): the flight stick aims it as a position stick (turret_aim_hold is for the controller)",
                 gun, Addr);
        }
        h = HeldStick{};
        // R2_AIM_LOG=<n>: the stick as the gun reads it and, for 0x7F455A5C (the playtest's guns), the
        // two fields it reads after setting its target (+0xA6C / +0xA70, most likely its current aim;
        // not traced further): whether the aim goes on moving once the stick is still (the game's own
        // swing, the same with a controller).
        const u32 every = aimLogEvery();
        const bool log = every && s_aimFrames % every == 0;
        const u32 nx = axisIndex(input, false), ny = axisIndex(input, true);
        const float a0 = bflt(rd32(gun + 0xA6C)), b0 = bflt(rd32(gun + 0xA70));
        Orig(c);
        if (log)
            logf("aim", "turret %08X (%08X): flight stick %+.3f %+.3f%s aim %+.4f %+.4f -> %+.4f %+.4f", gun, Addr,
                 nx < 5 ? bflt(rd32(input + 0x80 + 4 * nx)) : 0.f, ny < 5 ? bflt(rd32(input + 0x80 + 4 * ny)) : 0.f,
                 Addr == kAddr.turretAim2Fn ? "" : " (not 0x7F455A5C: the aim fields may be others)", a0, b0,
                 bflt(rd32(gun + 0xA6C)), bflt(rd32(gun + 0xA70)));
        return;
    }
    if (!settings::get().turretAimHold) {  // (the flight stick on, a controller aiming: the game's own)
        Orig(c);
        return;
    }
    if (h.gun != gun || s_aimFrames - h.frame > 10) {
        h = HeldStick{};
        h.gun = gun;
        logf("aim", "turret aim held on gun %08X (%08X, vtable %08X), player port %u", gun, Addr, rd32(gun + 0x68C),
             rd32(input));
    }
    h.frame = s_aimFrames;
    const u32 n[2] = {axisIndex(input, false), axisIndex(input, true)};
    u32 saved[4][2] = {};
    for (int a = 0; a < 4; a++)
        for (int i = 0; i < 2; i++) {
            if (n[i] > 4) continue;
            const u32 at = input + kAxisArrays[a] + 4u * n[i];
            saved[a][i] = rd32(at);
            float& p = h.pos[a][i];
            p = std::clamp(p + bflt(saved[a][i]) * kHeldStickRate * dt, -1.f, 1.f);
            wr32(at, fbits(p));
        }
    Orig(c);
    if (const u32 every = aimLogEvery(); every && s_aimFrames % every == 0)
        logf("aim", "turret %08X (%08X, vtable %08X): stick %+.3f %+.3f held %+.3f %+.3f", gun, Addr,
             rd32(gun + 0x68C), n[0] < 5 ? bflt(saved[3][0]) : 0.f, n[1] < 5 ? bflt(saved[3][1]) : 0.f, h.pos[3][0],
             h.pos[3][1]);
    for (int a = 0; a < 4; a++)
        for (int i = 0; i < 2; i++)
            if (n[i] <= 4) wr32(input + kAxisArrays[a] + 4u * n[i], saved[a][i]);
}

// The flight stick's throttle lever (hotas.h setPlayMode; playtest, December 8: the lever held
// forward fired a gun turret). Each frame, what each port's player is doing: flying a fighter (its
// rate step ran within the last 10 frames: the same test as the speed lever's and the flight sim
// controls' craft), in a gun turret or an AT-ST (their aim functions ran for the player), a cutscene
// or movie, or anything else (on foot, another vehicle, the front end). The lever is muted only in a
// turret, an AT-ST or a cutscene (hotas.cpp); elsewhere it acts as before, so a craft this does not
// recognize as a fighter keeps its boost and brake. (noteSeat asks every gun for its input object,
// AI guns too: a small getter, and a cache could miss the frame a player takes a gun.)
static void playModeFrame() {
    if (!settings::get().hotas) return;
    const bool cutscene = cinematicShown() || movieShown() || s_skip;
    for (int p = 0; p < 4; p++) {
        const auto recent = [&](u32 frame) { return frame && s_aimFrames - frame < 10; };
        // the seat whose function ran last wins (review: a fighter stays "recent" for 10 frames after
        // the player leaves it, and Flying first let the lever fire a turret's gun on the way in)
        hotas::PlayMode m = hotas::PlayMode::Other;
        u32 last = 0;
        const auto seat = [&](u32 frame, bool ok, hotas::PlayMode mode) {
            if (ok && recent(frame) && (m == hotas::PlayMode::Other || frame > last)) m = mode, last = frame;
        };
        seat(s_fighterFrame[p], s_fighter[p] != 0, hotas::PlayMode::Flying);
        seat(s_turretFrame[p], true, hotas::PlayMode::Turret);
        seat(s_walkerFrame[p], true, hotas::PlayMode::Walker);
        if (cutscene) m = hotas::PlayMode::Cinematic;
        hotas::setPlayMode(p, m);
    }
}

// A DualSense's adaptive triggers (ds5_triggers.cpp): each frame, whether the players on ports 1
// and 2 fly a fighter in play - its rate step (hle_FighterRates, every frame for each player's
// fighter) ran in the last 10 frames, and no cutscene, movie or skip shows. On foot, turrets and
// walkers read as not flying. The pause screen is taken to stop the fighters' steps (the world
// stands still there) and so to read as not flying too: not yet seen in a log (R2_DS5_LOG=1 shows
// it: a "not flying" line when the pause screen opens). Nothing in the game is read or written
// beyond what the rate step already notes.
static void ds5Frame() {
    const bool cutscene = cinematicShown() || movieShown() || s_skip;
    for (int p = 0; p < 2; p++) ds5::setFlying(p, !cutscene && s_fighter[p] && s_aimFrames - s_fighterFrame[p] < 10);
}

// --- The game's cameras, logged (R2_VR_CAM_LOG; docs/VR_DESIGN.md, "The camera log") ------------
// For redoing the game's fixed on-foot camera angles for VR, a later pass needs each camera the game
// cuts to: where it stands, where it looks, its field of view, and where the player is then. Only read
// here, at each retrace (hleFrame) after the frame's camera update; nothing in the game changes.
// Where the cameras are (from the generated code): the frame's camera update 0x7F3A8DEC goes through
// the viewports - their count is the byte at 0x7F837F7D (0x7F3B045C), their 16-byte records start at
// 0x7F837F1C (0x7F3B0468): +4 the camera, +8 the viewport - and runs CameraUpdate (0x7F3AA460) on
// each. The camera (CameraUpdate's r3) holds its position at +0x00, where it looks (forward) at +0x18,
// its left at +0x30 and its up at +0x48: the camera-to-world matrix at +0x184 is built from them
// (columns -left, up, -forward, position) and inverted into the view at +0x1E4. +0x60 says which field
// of view is given (0: the horizontal one at +0x64, else the vertical one at +0x68, in the game's
// units); the tangents +0x6C / +0x70 come from it and the aspect +0x90 (widened for wide screens and
// the headset by hle_ViewportAspect); +0x94 / +0x98 the near and far planes.
// The player: the players' records at rd32(r13 - 0x790C) + 9960 x player (r13 = 0x800A88A0). +4 is
// the craft the player controls (the HUD's 0x7F59DCA0 reads it and skips the player when it is 0),
// with its player index at +0x2B8 and its position at +0x334 in the fighters' layout
// (docs/HOTAS_FLIGHT_MODEL.md, SetOrientation); on foot it gave nothing (a Hoth run: no player on any
// of 51 lines). +0xC is the player's body in the world (on foot at least; not yet seen in a run): the enemies' aim and
// chase code reads it for every player (0x7F4CC878, 0x7F4D4F14, 0x7F4D9220: its position +0x84 against
// their own), and so does the ground route finder (0x7F4E6A60: the route node nearest +0x84, through
// 0x7F4E9AF0); its rotation is the 3x3 at +0x60, its class at +0xC0 (0x7F4E5274 casts by it, 0x7F4E52A8).
// The line gives that body's position (and the craft at +4, if any, with its vtable +0x68C).
// The level: the game's level number, 0x7F66C9F0 (the first of 8, the levels played most recent
// first: 0x7F3229C4 returns it, the level start 0x7F31A1C4 moves the others down and puts the next
// level - r13 - 0x7CA4, set by the mission select - there; the same numbers key the hangar's mission
// table, BuildHangar 0x7F334490: 0x20 is Raid on Bespin). With it, the name the level's real-time
// cutscenes carry ("B_06_Executor" of "B_06_Executor.01c00"), once one has played in this level; the
// cutscene still around from the previous level (the front end's "frontend.05c00") is not taken.
// The game's camera "mode" (which controller placed the camera) was not found; each line has the
// camera's address and a cut number, and the context the frame is in.
// R2_VR_CAM_LOG=1: cameras in a mission (the HUD's panels on) while not flying a fighter and not in a
// cinematic - on foot, and the walkers, turrets and speeders; =2: every camera (flight, cinematics,
// menus). A line at each cut (a jump or turn far beyond the camera's own recent movement, a new
// camera, a change of the field of view), at each change of context, and - while the camera follows
// the player - at most once a second when it moved 10 units or turned 45 degrees since its last
// line; at most 8 lines a second in all.
static void camLogFrame() {
    static const int mode = [] {
        const char* e = getenv("R2_VR_CAM_LOG");
        const int m = e && *e ? atoi(e) : 0;
        if (m > 0) logf("vrcam", "R2_VR_CAM_LOG=%d: logging the game's cameras (%s)", m, m >= 2 ? "all" : "in a mission, not flying, not in a cinematic");
        return m;
    }();
    if (mode <= 0) return;
    constexpr u32 kViewports = kAddr.viewports, kViewportCount = kAddr.viewportCount;
    if (!vmMapped(kViewports) || !vmMapped(kViewportCount)) return;
    struct V3 {
        float x = 0.f, y = 0.f, z = 0.f;
    };
    const auto v3 = [](u32 a) { return V3{bflt(rd32(a)), bflt(rd32(a + 4)), bflt(rd32(a + 8))}; };
    const auto sane = [](const V3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::fabs(v.x) < 1e6f && std::fabs(v.y) < 1e6f && std::fabs(v.z) < 1e6f; };
    const auto len = [](const V3& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); };
    const auto heapOk = [](u32 a, u32 span) { return a >= 0x7E000000u && a < 0x81800000u && (isMem1(a) || (vmMapped(a) && vmMapped(a + span))); };
    // the level: the game's level number, and the name its real-time cutscenes carry (above)
    constexpr u32 kLevelNow = kAddr.sceneRowValue;  // (the same word: the level number now)
    static s32 levelNo = -1;
    static char levelName[32] = "", sceneName[32] = "", staleScene[32] = "";
    char name[32] = {};
    if (s_sceneSeen && heapOk(s_sceneSeen + 0x1070, 32)) {
        for (int i = 0; i < 31; i++) {
            const char ch = char(rd8(s_sceneSeen + 0x1070 + i));
            if (!ch) break;
            name[i] = ch >= 32 && ch < 127 ? ch : '?';
        }
    }
    if (vmMapped(kLevelNow)) {
        const s32 no = s32(rd32(kLevelNow));
        if (no != levelNo) {
            logf("vrcam", "level: now %d (before it %d)", int(no), int(levelNo));
            levelNo = no, levelName[0] = 0;
            memcpy(staleScene, name, sizeof staleScene);  // (a cutscene of the level before, still around)
        }
    }
    if (name[0] && strcmp(name, sceneName) != 0) {
        memcpy(sceneName, name, sizeof sceneName);
        if (strcmp(name, staleScene) != 0) {
            staleScene[0] = 0;
            const char* dot = strchr(name, '.');
            const size_t k = std::min<size_t>(dot ? size_t(dot - name) : strlen(name), sizeof levelName - 1);
            memcpy(levelName, name, k), levelName[k] = 0;
            logf("vrcam", "level: %d, cutscene %s seen", int(levelNo), name);
        }
    }
    char level[64];
    snprintf(level, sizeof level, "%d (%s)", int(levelNo), levelName[0] ? levelName : "no cutscene of it seen yet");
    const u32 n = std::min<u32>(rd8(kViewportCount), 2u);  // (the players' views)
    struct Seen {
        u32 cam = 0, cuts = 0, flag = 0;
        V3 pos, fwd;
        float fov = 0.f, step = 0.f, turn = 0.f;  // (step, turn: the camera's recent movement a frame, smoothed)
        int context = -1;
        bool have = false;
        V3 loggedPos, loggedFwd;
        u64 loggedTb = 0;
    };
    static Seen seen[2];
    static u64 secondTb = 0;
    static int linesThisSecond = 0, dropped = 0;
    const u64 now = tbNow();
    if (now - secondTb >= kTbClock) {
        if (dropped) logf("vrcam", "(%d camera lines left out in the last second)", dropped);
        secondTb = now, linesThisSecond = 0, dropped = 0;
    }
    for (u32 i = 0; i < n; i++) {
        const u32 cam = rd32(kViewports + 16 * i + 4);
        if (!heapOk(cam, 0x98)) continue;
        const V3 pos = v3(cam), fwd = v3(cam + 0x18), up = v3(cam + 0x48);
        if (!sane(pos) || !sane(fwd) || !(len(fwd) > 0.5f)) continue;
        const float tanX = bflt(rd32(cam + 0x6C)), tanY = bflt(rd32(cam + 0x70));
        const float fovY = 2.f * std::atan(tanY) * 57.29578f, fovX = 2.f * std::atan(tanX) * 57.29578f;
        const u32 flag = rd32(cam + 0x60);
        // the frame's context: 0 play on foot (or in a walker, turret, speeder), 1 flying a fighter,
        // 2 an in-engine cinematic, 3 a movie, 4 out of a mission (front end, menus)
        const bool flying = s_aimFrames - s_fighterFrame[i] < 10;
        const int context = !hudPanelsOn() ? 4 : movieShown() ? 3 : cinematicShown() ? 2 : flying ? 1 : 0;
        static const char* kContext[] = {"on foot (or a walker, turret, speeder)", "flying a fighter", "in-engine cinematic", "movie", "not in a mission"};
        Seen& s = seen[i];
        const float fl = len(fwd);
        const V3 f{fwd.x / fl, fwd.y / fl, fwd.z / fl};
        float step = 0.f, turn = 0.f;
        if (s.have) {
            step = len(V3{pos.x - s.pos.x, pos.y - s.pos.y, pos.z - s.pos.z});
            const float dot = std::clamp(f.x * s.fwd.x + f.y * s.fwd.y + f.z * s.fwd.z, -1.f, 1.f);
            turn = std::acos(dot) * 57.29578f;
            if (cam == s.cam && step == 0.f && turn == 0.f && std::fabs(fovY - s.fov) < 1e-4f && context == s.context) continue;  // (not updated since)
        }
        const char* why = nullptr;
        char whyBuf[96];
        if (!s.have || cam != s.cam) why = "new camera";
        else if (step > std::max(2.f, 6.f * s.step) || turn > std::max(25.f, 6.f * s.turn)) {
            snprintf(whyBuf, sizeof whyBuf, "cut (jumped %.1f units, turned %.0f degrees; lately %.2f, %.1f a frame)", step, turn, s.step, s.turn);
            why = whyBuf;
        } else if (std::fabs(fovY - s.fov) > 3.f) {
            snprintf(whyBuf, sizeof whyBuf, "field of view %.1f -> %.1f degrees", s.fov, fovY);
            why = whyBuf;
        } else if (context != s.context || flag != s.flag) {
            snprintf(whyBuf, sizeof whyBuf, "now %s", kContext[context]);
            why = whyBuf;
        }
        const bool cut = why && s.have && cam == s.cam && strncmp(why, "cut", 3) == 0;
        if (s.have && !cut && cam == s.cam) {  // (the camera's own movement, smoothed: what a cut stands out from)
            s.step = s.step * 0.8f + step * 0.2f;
            s.turn = s.turn * 0.8f + turn * 0.2f;
        } else if (!s.have || cam != s.cam) {
            s.step = s.turn = 0.f;
        }
        if (!why && s.have) {
            const float moved = len(V3{pos.x - s.loggedPos.x, pos.y - s.loggedPos.y, pos.z - s.loggedPos.z});
            const float dot = std::clamp(f.x * s.loggedFwd.x + f.y * s.loggedFwd.y + f.z * s.loggedFwd.z, -1.f, 1.f);
            if ((moved > 10.f || std::acos(dot) * 57.29578f > 45.f) && now - s.loggedTb >= kTbClock) {
                snprintf(whyBuf, sizeof whyBuf, "moved %.1f units, turned %.0f degrees since its last line", moved, std::acos(dot) * 57.29578f);
                why = whyBuf;
            }
        }
        if (why && cut) s.cuts++;
        s.have = true, s.cam = cam, s.pos = pos, s.fwd = f, s.fov = fovY, s.context = context, s.flag = flag;
        if (!why) continue;
        const bool wanted = mode >= 2 || context == 0;
        if (!wanted) continue;
        if (linesThisSecond >= 8) {
            dropped++;
            continue;
        }
        linesThisSecond++;
        s.loggedPos = pos, s.loggedFwd = f, s.loggedTb = now;
        // the player: the body (record +0xC, its position +0x84), where it is from the camera, and
        // the craft (record +4), if any
        char player[256] = "player: no record";
        constexpr u32 kPlayers = kAddr.sdaBase - kAddr.sdaPlayers;
        // (the record's size per release: 9,964 bytes in Japan's, so player 2's record there is not at 9960)
        const u32 record = rd32(kPlayers) + kPlayerRecordSize * i;
        if (heapOk(record, 0x10)) {
            const u32 body = rd32(record + 0xC), craft = rd32(record + 4);
            int k = 0;
            if (heapOk(body, 0xC4) && sane(v3(body + 0x84))) {
                const V3 p = v3(body + 0x84);
                const V3 d{p.x - pos.x, p.y - pos.y, p.z - pos.z};
                const float dist = len(d), ahead = d.x * f.x + d.y * f.y + d.z * f.z;
                const float off = dist > 1e-3f ? std::acos(std::clamp(ahead / dist, -1.f, 1.f)) * 57.29578f : 0.f;
                k = snprintf(player, sizeof player, "player %08X (class %08X) at %.2f %.2f %.2f: %.2f units away, %.2f ahead, %.0f degrees off the view's axis",
                             body, rd32(body + 0xC0), p.x, p.y, p.z, dist, ahead, off);
            } else {
                k = snprintf(player, sizeof player, "player: no body (record +0xC %08X)", body);
            }
            k = std::clamp(k, 0, int(sizeof player) - 1);
            if (heapOk(craft, 0x690))
                snprintf(player + k, sizeof player - size_t(k), "; craft %08X (vtable %08X) at +0x334 %.2f %.2f %.2f", craft, rd32(craft + 0x68C),
                         bflt(rd32(craft + 0x334)), bflt(rd32(craft + 0x338)), bflt(rd32(craft + 0x33C)));
            else
                snprintf(player + k, sizeof player - size_t(k), "; no craft");
        }
        const float heading = std::atan2(f.x, f.z) * 57.29578f, pitch = std::asin(std::clamp(f.y, -1.f, 1.f)) * 57.29578f;
        logf("vrcam", "%s | level %s | t %.2f s (retrace %u) | view %u camera %08X cut %u | %s | pos %.2f %.2f %.2f | forward %.3f %.3f %.3f "
             "(heading %.1f, pitch %.1f) up %.3f %.3f %.3f | fov %.1f v x %.1f h degrees (tangents %.3f %.3f, aspect %.3f; the game's: %s %.2f, "
             "+0x64 %.2f +0x68 %.2f) near %.3f far %.0f | %s",
             why, level, double(now) / double(kTbClock), s_aimFrames, i, cam, s.cuts, kContext[context], pos.x, pos.y, pos.z, f.x, f.y, f.z,
             heading, pitch, up.x, up.y, up.z, fovY, fovX, tanY, tanX, bflt(rd32(cam + 0x90)), flag ? "vertical" : "horizontal",
             bflt(rd32(cam + (flag ? 0x68 : 0x64))), bflt(rd32(cam + 0x64)), bflt(rd32(cam + 0x68)), bflt(rd32(cam + 0x94)),
             bflt(rd32(cam + 0x98)), player);
    }
}

// --- VR: a world scale of its own for the chase view (R2_VR_CHASE_SCALE; docs/VR_DESIGN.md, "The chase
// view's world scale") -----------------------------------------------------------------------------------
// In the chase (third-person) view the head looks around from the chase point; at the cockpit's scale
// (1 game unit a metre) leaning moves the eye at the craft's scale and the craft is life size a few
// metres ahead. A larger scale there - the eyes further apart in game units - makes the craft a model
// on a table. The game keeps no flag for the view that was found, so it is told from where the player's
// fighter is: the fighter flown from a port (it ran the fighters' rate step within the last 10
// retraces: hle_FighterRates) and player 1's camera (the first viewport's, as camLogFrame reads it:
// 0x7F837F1C +4; +0x00 its position, +0x18 its forward). The fighter's origin (+0x334, its matrix:
// docs/HOTAS_FLIGHT_MODEL.md) is at or behind the eye in the cockpit view - the cockpit sits ahead of
// the craft's middle - and well ahead of the camera in the chase view. vr::ChaseDetect (head_pose.h)
// takes it as the chase view when it is more than R2_VR_CHASE_AHEAD units ahead (3) for 5 retraces in
// a row, and back to the cockpit after 5 retraces at or under it; never in a cinematic, never on foot.
// R2_VR_CHASE_SCALE=<factor>: the world scale times that in the chase view; unset (or 0): off, the one
// scale everywhere as before.
static float s_chaseScale = 1.f;
float vrChaseScale() { return s_chaseScale; }
static void chaseFrame() {
    static const float factor = [] {
        const char* e = getenv("R2_VR_CHASE_SCALE");
        const float f = e && *e ? float(atof(e)) : 0.f;
        if (f > 0.f) logf("vr", "R2_VR_CHASE_SCALE=%g: the world scale times %g in the chase view", f, std::clamp(f, 0.1f, 100.f));
        return f > 0.f ? std::clamp(f, 0.1f, 100.f) : 0.f;
    }();
    if (factor <= 0.f) return;
    static const float minAhead = [] {
        const char* e = getenv("R2_VR_CHASE_AHEAD");
        return e && *e ? float(atof(e)) : 3.f;
    }();
    static vr::ChaseDetect detect;
    constexpr u32 kViewports = kAddr.viewports, kViewportCount = kAddr.viewportCount;
    const auto heapOk = [](u32 a, u32 span) { return a >= 0x7E000000u && a < 0x81800000u && (isMem1(a) || (vmMapped(a) && vmMapped(a + span))); };
    int port = -1;
    for (int p = 0; p < 4; p++)
        if (s_fighter[p] && s_aimFrames - s_fighterFrame[p] < 10 && (port < 0 || s_fighterFrame[p] > s_fighterFrame[port])) port = p;
    float ahead = 0.f;
    bool flying = false;
    if (port >= 0 && !cinematicShown() && vmMapped(kViewports) && vmMapped(kViewportCount) && rd8(kViewportCount) > 0) {
        const u32 cam = rd32(kViewports + 4), craft = s_fighter[port];
        if (heapOk(cam, 0x24) && heapOk(craft + 0x334, 12) && rd32(craft + 0x68C) == s_fighterVt[port]) {
            float c[3], f[3], p[3];
            for (u32 i = 0; i < 3; i++)
                c[i] = bflt(rd32(cam + 4 * i)), f[i] = bflt(rd32(cam + 0x18 + 4 * i)), p[i] = bflt(rd32(craft + 0x334 + 4 * i));
            ahead = vr::aheadOf(c, f, p);
            flying = std::isfinite(ahead);
        }
    }
    const bool was = detect.chase;
    const bool chase = detect.step(flying, ahead, minAhead);
    s_chaseScale = vr::chaseScale(chase, factor);
    if (chase != was) {
        static int logs = 0;
        if (logs < 40 && ++logs)
            logf("vr", "chase view %s (the fighter's origin %.1f units ahead of the camera): world scale x%g%s", chase ? "on" : "off",
                 ahead, s_chaseScale, logs == 40 ? " (last report)" : "");
    }
}

// --- VR: the game's camera cuts (R2_VR_CUTSCENE_CAM; docs/VR_DESIGN.md, "A calmer in-engine cutscene
// camera") ---------------------------------------------------------------------------------------------
// Player 1's camera: the first viewport's (the frame's camera update 0x7F3A8DEC runs CameraUpdate on
// each viewport's: count at 0x7F837F7D, 16-byte records from 0x7F837F1C, +4 the camera); +0x00 its
// position, +0x18 its forward. A cut: another camera, or a jump or turn far beyond the camera's own
// recent movement (vr::CutDetector, head_pose.h). Read when the renderer starts a frame (vrFrame,
// stereoTestFrame: after the frame's camera update, before its draws), so a frame drawn from a new
// shot is the first one recentred. Only with R2_VR_CUTSCENE_CAM set; otherwise always 0.
u32 cameraCuts() {
    if (vr::xr::cutsceneCamMode() <= 0) return 0;
    static vr::CutDetector detect;
    static u32 lastCam = 0, extra = 0;
    constexpr u32 kViewports = kAddr.viewports, kViewportCount = kAddr.viewportCount;
    if (!vmMapped(kViewports) || !vmMapped(kViewportCount) || rd8(kViewportCount) == 0) return detect.cuts + extra;
    const u32 cam = rd32(kViewports + 4);
    if (!(cam >= 0x7E000000u && cam < 0x81800000u && (isMem1(cam) || (vmMapped(cam) && vmMapped(cam + 0x24)))))
        return detect.cuts + extra;
    float p[3], f[3];
    for (u32 i = 0; i < 3; i++) p[i] = bflt(rd32(cam + 4 * i)), f[i] = bflt(rd32(cam + 0x18 + 4 * i));
    if (!(std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) && std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2])))
        return detect.cuts + extra;
    bool cut = false;
    if (cam != lastCam && lastCam != 0) {
        extra++, cut = true;
        detect = vr::CutDetector{};
        detect.sample(p, f);
    } else {
        cut = detect.sample(p, f);
    }
    lastCam = cam;
    if (cut && cinematicShown()) {
        static int logs = 0;
        if (logs < 60 && ++logs)
            logf("vr", "camera cut %u in a cinematic (camera %08X at %.1f %.1f %.1f)%s", detect.cuts + extra, cam, p[0], p[1], p[2],
                 logs == 60 ? " (last report)" : "");
    }
    return detect.cuts + extra;
}

// --- R2_FAIL_LOG=1 (tests; USA build) -----------------------------------------------------------
// Playtest of December 9 (two-player co-op Razor Rendezvous, level 29, two monitors, flight stick on
// port 1): seventeen attempts in 35 minutes all ended in MISSION FAILED - three of them 19 to 26
// seconds after the start with no cutscene, most of the others at about 97 or about 128 seconds with
// the cutscene coop_05_Razor.01c02 - and the report names the message "The Razor was destroyed".
// What decides a mission's failure is the level's script, which is data on the disc and cannot be
// read here, so this log records what led to the end of a level, for one run to settle it:
// - the call that ends a level (0x7F32275C, a virtual function of the level, replaced in the
//   function table: r4 = 0 writes 1 to the level's +0x6F4, "not won"), named by the code that made
//   it (the script's command, a player out of lives, a menu, a versus match), with the guest call
//   chain, the script command's bytes when the script made it, and then a summary: both players and
//   every tracked object that died, lost health or was hit, with its health and the damage it took
//   per attacker class over the whole attempt;
// - the level's objects, four times a second from the camera update: the object definitions of the
//   level's list (0x7F827F4C: +0x6C count, +0x70 pointers; a definition's +0 type, +4 id, +0x38 its
//   instance, whose +8 is the object's handle) and each one's world object: health +0xD0 and its
//   full value +0xD4 (0x7F2FC850 changes them), shield +0xD8, flags +0x138 (0x4000 / 0x8000 the
//   team, 0x7F2FC974), group +0xCC, position +0x84. A line when one dies or is removed;
// - every hit: a class's damage handlers take (object, damage record) and are reached through the
//   world object's vtable (+0xC0) slots 0xA0 and 0xC8 (0x7F2FC484, 0x7F434480). The functions in
//   those two slots are replaced in the function table as classes show up (at most kHooks; each
//   runs the game's own function untouched after noting the record: +0 its source's handle, +4 the
//   attacker's handle, +0xC kind, +0x10 type, +0x14 amount), and the health is read again after the
//   game's function returns, so the health each hit took is known. A line at once when a PLAYER hits
//   an object of the players' own group or the other player (friendly fire), the rest in the summary;
// - each player: craft, state (+0x2C0), health (the craft's slot 0x428, its fraction of full 0x440),
//   speed, position, lives; a line at a death (with the hit that did it) or a respawn, and a line for
//   each knock against the level or an object (kinds 5 and 6, at most one a second a player).
// The players' side is told by the group (+0xCC) of the players' craft: in co-op both are in one group
// (1), and the objects a mission protects are in it too; in versus they are in two groups, and
// nothing is friendly. (The team bits +0x138 mark player 1's craft only: the first version's mistake.)
// Everything here only reads the game's memory (peeked: nothing is paged in), apart from the
// replaced table entries, which call the functions they replaced. Without R2_FAIL_LOG nothing is
// replaced and nothing runs.
//
// Hit kinds 5 and 6 (gen/, USA): the fighters' collision response 0x7F4416B0 (craft r3, collision
// result r5) builds a damage record whose attacker (+0, +4) is the handle of what the craft touched
// (result +0x48) and whose kind is 5 when the touched surface's class (result +0x40, a byte) is 1, 3, 4
// or 5 and 6 otherwise (0x7F441960..0x7F441990); the record's +0x1C keeps the result's address. What
// a craft touches in the level's fixed geometry is answered with the handle the collision code keeps
// at 0x7F8155BC (set by 0x7F218B1C), which is the handle of the one object of class 7F72EF30 that each
// level makes in its setup (0x7F31A834 -> 0x7F2EF418: 0x168 bytes, kept at r13-0x7D40). So "kind 5 by
// class 7F72EF30" is a craft scraping the level's own geometry (ground, buildings), not a weapon.
namespace faillog {
constexpr bool kVerified = game::detail::sameId(R2_GAME_ADDR_RELEASE, "GLRE64");
constexpr u32 kLevelEndFn = 0x7F32275Cu, kDefs = 0x7F827F4Cu, kHandleGen = 0x7F8155B4u, kObjPool = 0x7F815224u;
constexpr u32 kLives = 0x7F827CF4u, kWorldClass = 0x7F72EF30u;
constexpr u32 kScripts = 0x7F846010u, kScriptCount = 0x6748u;  // (the rule tables the script runner 0x7F4F7CF8 walks; count at r13-0x6748)
constexpr int kMaxDefs = 1536, kMaxDyn = 256, kHist = 40, kHooks = 48, kPlayers = 2, kBy = 8;
constexpr int kTotal = kMaxDefs + kMaxDyn + kPlayers, kP0 = kMaxDefs + kMaxDyn;
constexpr u32 kEvery = 15;  // retraces between two looks at the objects (four a second)
struct Hit {
    u32 frame = 0, attacker = 0, attVt = 0, handle = 0, kind = 0, type = 0, fn = 0, src = 0, srcVt = 0;
    s32 amount = 0, before = 0, after = 0;
    int player = -1, surface = -1;
    bool afterKnown = false;
};
// damage taken from one attacker class (key: its class; 0xFFFF0001 / 2 a player; 0 an attacker gone by
// the time of the hit; 0xFFFFFFFF no attacker; 1 the classes past the first kBy - 1)
struct By {
    u32 key = 0, hits = 0;
    long long amount = 0, lost = 0;
};
struct Obj {
    u32 obj = 0, vt = 0, flags = 0, cc = 0, endFrame = 0, hits = 0, hitsBy[kPlayers] = {};
    u32 type = 0, id = 0, histN = 0, handle = 0, byN = 0, tenth = 0;
    s32 hp = 0, hpMax = 0, hpStart = 0, shield = 0;
    long long dmg = 0, dmgBy[kPlayers] = {}, lost = 0;
    float pos[3] = {};
    bool live = false, seen = false, ended = false;
    Hit last;
    By by[kBy];
    s32 hist[kHist] = {};
};
static std::vector<Obj> s_objs;
static u32 s_defs = 0, s_level = ~0u, s_levelFrame = 0, s_lastScan = 0, s_lines = 0, s_ffLines = 0, s_endCalls = 0, s_endFrame = 0;
static int s_dyn = 0;
static bool s_summed = true, s_endSeen = false;
static u32 s_lastCall = 0, s_gapSums = 0;  // (the last camera update seen; summaries made at a pause in them)
static u32 s_plCraft[kPlayers] = {}, s_plState[kPlayers] = {}, s_plType[kPlayers] = {};
static float s_plHealth[kPlayers] = {}, s_plFull[kPlayers] = {}, s_plSpeed[kPlayers] = {};
static u32 s_plRead[kPlayers] = {};  // (the frame the three numbers above were read at)
static u32 s_plPort[kPlayers] = {~0u, ~0u};  // (the controller port the craft's input object names, from the rate step)
// per level: deaths (by the killing hit's kind: 5, 6, other), knocks of kind 5 / 6 on each craft
// (count, health lost, lowest height of a kind-5 knock, the surface class bytes 0..7 seen), lines
static u32 s_deaths[kPlayers][3] = {}, s_knocks[kPlayers][2] = {}, s_surf[kPlayers][9] = {}, s_pauses = 0;
static long long s_knockLost[kPlayers][2] = {};
static float s_knockLow[kPlayers] = {};
static u32 s_knockLines = 0, s_knockFold[kPlayers] = {}, s_knockLast[kPlayers] = {}, s_deathLines = 0;
static u32 s_playFrame = 0;  // (the first look with a player flying, state 0: the start of play)
static int s_group = -1;     // (the players' group in co-op; -1 none, as in versus)
static bool s_versus = false;
// the last level end (for the next level's first line: a next stage, a new attempt, or a first entry)
static u32 s_prevLevel = ~0u, s_prevWon = 0;
static const char* s_prevPath = nullptr;
static u32 s_hookAddr[kHooks] = {}, s_hookSlot[kHooks] = {};
static GuestFn s_hookOrig[kHooks] = {};
static int s_nHooks = 0;
static GuestFn s_levelEndOrig = nullptr;

static bool on() {
    static const bool v = kVerified && envFlag("R2_FAIL_LOG");
    return v;
}
static bool ptrOk(u32 p) { return p >= 0x7E000000u && p < 0x81800000u && !(p & 3); }
static bool pk(u32 a, u32& v) {
    if (!ptrOk(a) || !peekable(a)) return false;
    v = rd32(a);
    return true;
}
static int teamOf(u32 flags) { return flags & 0x4000u ? (flags & 0x8000u ? -1 : 1) : 0; }
static double secs(u32 frames) { return double(frames) / 60.0; }
static double into() { return secs(s_aimFrames - s_levelFrame); }
static double ofPlay() { return s_playFrame ? secs(s_aimFrames - s_playFrame) : 0.0; }
static bool isPlayerIdx(int i) { return i >= kP0; }
static bool friendly(const Obj& o) { return s_group >= 0 && o.seen && o.cc == u32(s_group); }
static const char* kindName(u32 kind) {
    // (5: a fighter's contact with a surface of class 1, 3, 4 or 5 - by class 7F72EF30 the level's own
    // geometry - and a few hazards; 6: a fighter's contact with anything else, and blasts)
    return kind == 5 ? "contact" : kind == 6 ? "contact or blast" : "";
}
static const char* stateName(u32 s) {
    switch (s) {
    case 0: return "flying";
    case 1: return "going down";
    case 2: return "dead";
    case 3: return "paused, a cutscene or the level's end";
    case 4: return "just respawned";
    case 6:
    case 7: return "changing craft";
    default: return "?";
    }
}
// a handle's object, as the game looks it up (0x7F2127DC), or 0
static u32 objOf(u32 h) {
    const u32 idx = h & 0xFFFFu;
    u32 genTab = 0, ents = 0, objs = 0, gens = 0, v = 0, obj = 0;
    if (h == 0xFFFFu || idx == 0xFFFFu) return 0;
    if (!pk(kHandleGen, genTab) || !ptrOk(genTab) || !peekable(genTab + 2 * idx)) return 0;
    if (rd16(genTab + 2 * idx) != (h >> 16)) return 0;
    if (!pk(kObjPool + 0x38C, ents) || !pk(ents + 8 * idx + 4, v)) return 0;
    const u32 slot = v & 0x3FFFu;
    if (!pk(kObjPool + 0x380, objs) || !pk(objs + 4 * slot, obj) || !ptrOk(obj)) return 0;
    if (!pk(kObjPool + 0x388, gens) || !peekable(gens + 2 * slot)) return 0;
    return rd16(gens + 2 * slot) == (v >> 14) ? obj : 0;
}
static bool readObj(Obj& o, u32 obj) {
    if (!ptrOk(obj) || !peekable(obj + 0x84) || !peekable(obj + 0x8C) || !peekable(obj + 0xC0) || !peekable(obj + 0xD8) ||
        !peekable(obj + 0x138))
        return false;
    o.obj = obj, o.vt = rd32(obj + 0xC0), o.cc = rd32(obj + 0xCC), o.flags = rd32(obj + 0x138);
    o.hp = s32(rd32(obj + 0xD0)), o.hpMax = std::max(o.hpMax, s32(rd32(obj + 0xD4))), o.shield = s32(s16(rd16(obj + 0xD8)));
    for (int i = 0; i < 3; i++) o.pos[i] = bflt(rd32(obj + 0x84 + 4 * u32(i)));
    return true;
}
static int noteHit(u32 self, u32 rec, int hook, bool& dup);
static void afterHit(int t, bool dup);
template <int I>
static void hle_Damage(Ctx& c) {
    bool dup = false;
    const int t = noteHit(u32(c.r[3]), u32(c.r[4]), I, dup);
    s_hookOrig[I](c);
    if (t >= 0) afterHit(t, dup);  // (the health the hit took: read again once the game's function is done)
}
template <std::size_t... I>
static constexpr std::array<GuestFn, sizeof...(I)> hookTable(std::index_sequence<I...>) {
    return {{hle_Damage<int(I)>...}};
}
static const std::array<GuestFn, kHooks> kHookFns = hookTable(std::make_index_sequence<kHooks>{});
// the damage handlers of a class seen for the first time: the functions in its two slots
static void wrap(u32 vt) {
    static u32 seen[256];
    static int nSeen = 0;
    for (int i = 0; i < nSeen; i++)
        if (seen[i] == vt) return;
    if (!ptrOk(vt) || !peekable(vt + 0xA4) || !peekable(vt + 0xCC) || nSeen >= 256) return;
    seen[nSeen++] = vt;
    for (const u32 slot : {0xA0u, 0xC8u}) {
        const u32 fn = rd32(vt + slot + 4);
        bool have = false;
        for (int i = 0; i < s_nHooks; i++) have = have || s_hookAddr[i] == fn;
        if (have || fn == kLevelEndFn) continue;
        if (s_nHooks >= kHooks) {
            logf("fail", "no room to watch the damage function %08X (slot 0x%X of class %08X): hits on that class are not seen", fn, slot, vt);
            continue;
        }
        const GuestFn orig = ptrOk(fn) ? lookupFn(fn) : nullptr;
        if (!orig) continue;
        s_hookAddr[s_nHooks] = fn, s_hookSlot[s_nHooks] = slot, s_hookOrig[s_nHooks] = orig;
        replaceFn(fn, kHookFns[size_t(s_nHooks)]);
        logf("fail", "watching damage function %08X (slot 0x%X of class %08X; %d of %d)", fn, slot, vt, s_nHooks + 1, kHooks);
        s_nHooks++;
    }
}
// the tracked object a damage function was called for: its address, or a little past it (a this-adjust).
// The players' craft first: the level's list can hold the same object under two definitions as well.
static Obj* find(u32 self) {
    for (int p = 0; p < kPlayers; p++) {
        Obj& o = s_objs[size_t(kP0 + p)];
        if (o.live && self - o.obj < 0x100u) return &o;
    }
    Obj* best = nullptr;
    for (Obj& o : s_objs) {
        if (!o.live || self - o.obj >= 0x100u) continue;
        if (self == o.obj) return &o;
        if (!best || o.obj > best->obj) best = &o;
    }
    return best;
}
static int playerOfObj(u32 obj) {
    for (int p = 0; p < kPlayers; p++)
        if (obj && s_objs[size_t(kP0 + p)].live && s_objs[size_t(kP0 + p)].obj == obj) return p;
    return -1;
}
static const char* nameOf(const Obj& o, char* buf, size_t n) {
    const int i = int(&o - s_objs.data());
    if (isPlayerIdx(i)) snprintf(buf, n, "PLAYER %d's craft object %08X", i - kP0 + 1, o.obj);
    else if (i >= kMaxDefs) snprintf(buf, n, "unlisted object %08X", o.obj);
    else snprintf(buf, n, "object %d (id %u, type 0x%X) %08X", i, o.id, o.type, o.obj);
    return buf;
}
static void whoHit(const Hit& h, char* who, size_t n) {
    if (h.player >= 0) snprintf(who, n, "PLAYER %d", h.player + 1);
    else if (h.attacker)
        snprintf(who, n, "object %08X class %08X%s", h.attacker, h.attVt, h.attVt == kWorldClass ? " (the level's geometry)" : "");
    else if (h.handle == 0xFFFFFFFFu) snprintf(who, n, "no attacker (handle FFFFFFFF)");
    else if (h.src) snprintf(who, n, "an attacker gone by the hit (handle %08X), from object %08X class %08X", h.handle, h.src, h.srcVt);
    else snprintf(who, n, "an attacker gone by the hit (handle %08X)", h.handle);
}
static void byName(u32 key, char* b, size_t n) {
    if ((key & 0xFFFF0000u) == 0xFFFF0000u && key != 0xFFFFFFFFu) snprintf(b, n, "PLAYER %u", key & 0xFFu);
    else if (key == 0xFFFFFFFFu) snprintf(b, n, "no attacker");
    else if (key == 0) snprintf(b, n, "attackers gone by the hit");
    else if (key == 1) snprintf(b, n, "other classes");
    else snprintf(b, n, "class %08X%s", key, key == kWorldClass ? " (the level's geometry)" : "");
}
// "class 7F711108 302 hits / 3020 (health lost 2990), PLAYER 1 5 / 50 (50)": the whole attempt
static std::string byText(const Obj& o) {
    std::string s;
    char b[160], name[80];
    for (u32 i = 0; i < o.byN; i++) {
        const By& y = o.by[i];
        byName(y.key, name, sizeof name);
        snprintf(b, sizeof b, "%s%s %u hits / %lld (health lost %lld)", i ? ", " : "", name, y.hits, y.amount, y.lost);
        s += b;
    }
    return s.empty() ? "none" : s;
}
static By& byFor(Obj& o, u32 key) {
    for (u32 i = 0; i < o.byN; i++)
        if (o.by[i].key == key) return o.by[i];
    if (o.byN < u32(kBy - 1)) {
        o.by[o.byN].key = key;
        return o.by[o.byN++];
    }
    for (u32 i = 0; i < o.byN; i++)
        if (o.by[i].key == 1u) return o.by[i];
    o.by[o.byN].key = 1u;
    return o.by[o.byN++];
}
static std::string describe(const Obj& o) {
    char name[96], buf[900];
    const int team = teamOf(o.flags);
    int n = snprintf(buf, sizeof buf, "%s class %08X team %+d group %X%s at %.0f %.0f %.0f: health %d of %d (first seen %d), shield %d; "
                     "hits %u totalling %lld, health lost to them %lld (player 1: %u / %lld, player 2: %u / %lld)",
                     nameOf(o, name, sizeof name), o.vt, team, o.cc, friendly(o) ? " (the players' group)" : "", double(o.pos[0]),
                     double(o.pos[1]), double(o.pos[2]), o.hp, o.hpMax, o.hpStart, o.shield, o.hits, o.dmg, o.lost, o.hitsBy[0], o.dmgBy[0],
                     o.hitsBy[1], o.dmgBy[1]);
    if (o.hits && n > 0 && size_t(n) < sizeof buf) {
        char who[160], hp[48] = "";
        whoHit(o.last, who, sizeof who);
        if (o.last.afterKnown) snprintf(hp, sizeof hp, ", health %d -> %d", o.last.before, o.last.after);
        snprintf(buf + n, sizeof buf - size_t(n), "; last hit %.2f s before now by %s: amount %d%s, kind %u%s%s, type %u (function %08X)",
                 secs(s_aimFrames - o.last.frame), who, o.last.amount, hp, o.last.kind, *kindName(o.last.kind) ? ", " : "",
                 kindName(o.last.kind), o.last.type, o.last.fn);
    }
    return buf;
}
static std::string history(const Obj& o) {
    std::string s;
    char b[16];
    const u32 n = std::min<u32>(o.histN, kHist);
    for (u32 i = 0; i < n; i++) {
        snprintf(b, sizeof b, "%s%d", i ? " " : "", o.hist[(o.histN - n + i) % kHist]);
        s += b;
    }
    return s;
}
// ffLine's fold state (reset with each level, so a count from the last level is not tacked onto the
// next level's first line)
static u32 s_ffKey = 0, s_ffFrame = 0, s_ffFolded = 0;
static int noteHit(u32 self, u32 rec, int hook, bool& dup) {
    static u32 lastRec = 0, lastSelf = 0, lastFrame = 0;
    static s32 lastAmount = 0;
    static int lastT = -1;
    if (s_objs.empty() || !ptrOk(rec) || !peekable(rec) || !peekable(rec + 0x14) || !ptrOk(self & ~3u)) return -1;  // (+0 .. +0x14: +0 read too)
    const s32 amount = s32(rd32(rec + 0x14));
    const u32 handle = rd32(rec + 4), kind = rd32(rec + 0xC), type = rd32(rec + 0x10), srcH = rd32(rec);
    if (kind > 64u || type > 256u) return -1;  // (not a damage record: the function was called for something else)
    // (one hit can pass both of a class's functions: counted once; the health is read again after each)
    if (rec == lastRec && self - lastSelf < 0x400u && s_aimFrames == lastFrame && amount == lastAmount) {
        dup = true;
        return lastT;
    }
    lastRec = rec, lastSelf = self, lastFrame = s_aimFrames, lastAmount = amount, lastT = -1;
    const u32 att = objOf(handle);
    const u32 src = srcH != handle ? objOf(srcH) : 0;  // (the record's +0: the same handle, or a shot's owner)
    int player = playerOfObj(att);
    if (player < 0 && !att) player = playerOfObj(src);
    Obj* t = find(self);
    if (!t && s_dyn < kMaxDyn) {
        // an object the level's list does not have (made in play): tracked from its first hit when it is
        // in the players' group or a player hit it
        Obj o;
        if (readObj(o, self) && ptrOk(o.vt) && ((s_group >= 0 && o.cc == u32(s_group)) || player >= 0)) {
            o.live = o.seen = true, o.hpStart = o.hp;
            s_objs[size_t(kMaxDefs + s_dyn)] = o;
            t = &s_objs[size_t(kMaxDefs + s_dyn++)];
        }
    }
    if (!t) return -1;
    t->hits++, t->dmg += amount;
    if (player >= 0) t->hitsBy[player]++, t->dmgBy[player] += amount;
    u32 attVt = 0, srcVt = 0;
    if (att) pk(att + 0xC0, attVt);
    if (src) pk(src + 0xC0, srcVt);
    // (kinds 5 and 6, the fighters' collision response 0x7F4416B0: +0x1C the collision result, whose +0x48
    // is the handle touched and +0x40 the touched surface's class; checked by the handle)
    int surface = -1;
    u32 res = 0, resH = 0;
    if ((kind == 5 || kind == 6) && pk(rec + 0x1C, res) && ptrOk(res) && pk(res + 0x48, resH) && resH == handle && peekable(res + 0x40))
        surface = int(rd8(res + 0x40));
    const s32 before = peekable(t->obj + 0xD0) ? s32(rd32(t->obj + 0xD0)) : t->hp;
    t->last = Hit{s_aimFrames, att, attVt, handle, kind, type, s_hookAddr[hook], src, srcVt, amount, before, before, player, surface, false};
    By& y = byFor(*t, player >= 0 ? 0xFFFF0001u + u32(player) : att ? attVt : handle == 0xFFFFFFFFu ? 0xFFFFFFFFu : 0u);
    y.hits++, y.amount += amount;
    lastT = int(t - s_objs.data());
    return lastT;
}
static void ffLine(int ti) {
    // friendly fire: a player's hit on an object of the players' group or on the other player's craft;
    // nothing for a hit of no effect (amount 0, no health lost) or on a dead object; repeats of one
    // player, target and kind within a second folded into a count
    u32& lastKey = s_ffKey;
    u32& lastFrame = s_ffFrame;
    u32& folded = s_ffFolded;
    const Obj& t = s_objs[size_t(ti)];
    const Hit& h = t.last;
    if ((!h.amount && h.before == h.after) || h.before <= 0) return;
    const u32 key = t.obj ^ (u32(h.player) << 28) ^ (h.kind << 20);
    if (key == lastKey && s_aimFrames - lastFrame < 60u) {
        folded++;
        return;
    }
    if (s_ffLines >= 60) return;
    s_ffLines++;
    char name[96], more[64] = "";
    if (folded) snprintf(more, sizeof more, " (%u more hits like the previous line in the second after it)", folded);
    lastKey = key, lastFrame = s_aimFrames, folded = 0;
    logf("fail", "FRIENDLY FIRE %.2f s into the level (%.1f s of play): PLAYER %d hit %s (class %08X, the players' group %X): amount %d, kind %u%s%s, "
         "type %u; health %d -> %d of %d, shield %d; all its hits so far: %s%s", into(), ofPlay(), h.player + 1, nameOf(t, name, sizeof name), t.vt,
         t.cc, h.amount, h.kind, *kindName(h.kind) ? ", " : "", kindName(h.kind), h.type, h.before, h.after, t.hpMax, t.shield, byText(t).c_str(), more);
}
static void knock(int p, const Obj& t) {
    // a knock (kind 5 / 6) on a player's craft: counted, and a line at most once a second per player
    const Hit& h = t.last;
    const int k = h.kind == 5 ? 0 : 1;
    s_knocks[p][k]++, s_knockLost[p][k] += std::max(0, h.before - h.after);
    if (k == 0) {
        s_knockLow[p] = s_knocks[p][0] == 1 ? t.pos[1] : std::min(s_knockLow[p], t.pos[1]);
        s_surf[p][h.surface >= 0 && h.surface < 8 ? h.surface : 8]++;
    }
    if (s_aimFrames - s_knockLast[p] < 60u && s_knockLast[p]) {
        s_knockFold[p]++;
        return;
    }
    if (s_knockLines >= 80) return;
    s_knockLines++, s_knockLast[p] = s_aimFrames;
    const Obj& q = s_objs[size_t(kP0 + (p ^ 1))];
    char who[160], other[160] = "", more[64] = "";
    whoHit(h, who, sizeof who);
    if (q.live) snprintf(other, sizeof other, "; player %d (state %u) at %.0f %.0f %.0f", (p ^ 1) + 1, s_plState[p ^ 1], double(q.pos[0]), double(q.pos[1]), double(q.pos[2]));
    if (s_knockFold[p]) snprintf(more, sizeof more, " (%u more knocks on it since its last line)", s_knockFold[p]);
    s_knockFold[p] = 0;
    // (the speed: not read yet in this level when s_plRead is 0; review of vr2m-14, F2)
    char speed[64] = "speed not read yet";
    if (s_plRead[p]) snprintf(speed, sizeof speed, "speed %.1f (read %.2f s before)", double(s_plSpeed[p]), secs(s_aimFrames - s_plRead[p]));
    logf("fail", "KNOCK %.2f s into the level (%.1f s of play): player %d's craft, kind %u (%s) by %s, surface class %d; amount %d, health %d -> %d "
         "of %d; at %.0f %.0f %.0f (at the hit), %s, port %d%s%s", into(), ofPlay(), p + 1, h.kind, kindName(h.kind), who,
         h.surface, h.amount, h.before, h.after, t.hpMax, double(t.pos[0]), double(t.pos[1]), double(t.pos[2]), speed,
         int(s_plPort[p]), other, more);
}
static void afterHit(int ti, bool dup) {
    if (ti < 0 || size_t(ti) >= s_objs.size()) return;
    Obj& t = s_objs[size_t(ti)];
    Hit& h = t.last;
    if (!t.obj || !peekable(t.obj + 0xD0) || !peekable(t.obj + 0xC0) || rd32(t.obj + 0xC0) != t.vt) return;
    const s32 now = s32(rd32(t.obj + 0xD0));
    const s32 from = h.afterKnown ? h.after : h.before;  // (the second function of one hit: only what it took more)
    const long long lost = std::max(0, from - now);
    h.after = now, h.afterKnown = true, t.hp = now, t.lost += lost;
    byFor(t, h.player >= 0 ? 0xFFFF0001u + u32(h.player) : h.attacker ? h.attVt : h.handle == 0xFFFFFFFFu ? 0xFFFFFFFFu : 0u).lost += lost;
    if (dup) return;
    const int victim = isPlayerIdx(ti) ? ti - kP0 : -1;
    if (h.player >= 0 && h.player != victim && (victim >= 0 ? s_group >= 0 : friendly(t))) ffLine(ti);
    // (the craft's place at the hit itself, not at the last look up to 0.25 s before: the knock's height
    // is what the test compares. Read only, guarded as readObj does)
    if (victim >= 0 && (h.kind == 5 || h.kind == 6)) {
        if (peekable(t.obj + 0x84) && peekable(t.obj + 0x8C))
            for (int i = 0; i < 3; i++) t.pos[i] = bflt(rd32(t.obj + 0x84 + 4 * u32(i)));
        knock(victim, t);
    }
    // a protected object (the players' group, 1000 health or more): a line at each further tenth lost
    if (victim < 0 && friendly(t) && t.hpMax >= 1000) {
        const u32 tenth = u32(std::clamp((long long)(t.hpMax - std::max(now, 0)) * 10 / t.hpMax, 0LL, 10LL));
        if (tenth > t.tenth && s_lines < 600) {
            t.tenth = tenth, s_lines++;
            char name[96];
            logf("fail", "FRIENDLY %s (class %08X) down to %d of %d (%u0 %% lost) %.2f s into the level (%.1f s of play); damage so far by: %s",
                 nameOf(t, name, sizeof name), t.vt, now, t.hpMax, tenth, into(), ofPlay(), byText(t).c_str());
        }
    }
}
static void livesText(char* b, size_t n) {
    u32 lives[3] = {};
    for (int i = 0; i < 3; i++) pk(kLives + 4 * u32(i), lives[i]);
    if (lives[2]) snprintf(b, n, "lives %u %u (one pool for both players, shared %u)", lives[0], lives[1], lives[2]);
    else snprintf(b, n, "lives %u %u (each player's own)", lives[0], lives[1]);
}
static void assistText(int p, char* b, size_t n) {
    u32 roll = 0, level = 0;
    const u32 craft = s_plCraft[p];
    if (ptrOk(craft) && pk(craft + 0x6C4, roll) && pk(craft + 0x6C0, level))  // (a field of 1 = on: kAssistBitIsOn)
        snprintf(b, n, "auto level %s, auto roll %s, port %d", assistBitOn(level ? 1u : 0u, 1u) ? "on" : "off",
                 assistBitOn(roll ? 1u : 0u, 1u) ? "on" : "off", int(s_plPort[p]));
    else snprintf(b, n, "port %d", int(s_plPort[p]));
}
static void playerLine(int p, const char* what) {
    const Obj& o = s_objs[size_t(kP0 + p)];
    char lives[96], read[48] = "", as[96];
    livesText(lives, sizeof lives);
    assistText(p, as, sizeof as);
    if (s_aimFrames - s_plRead[p] > 60u) snprintf(read, sizeof read, " (read %.1f s before now: stale)", secs(s_aimFrames - s_plRead[p]));
    logf("fail", "player %d %s: craft %08X (type %u) state %u (%s); craft health %.0f (%.0f %% of full), speed %.1f%s; %s; %s; %s", p + 1, what,
         s_plCraft[p], s_plType[p], s_plState[p], stateName(s_plState[p]), double(s_plHealth[p]), double(s_plFull[p]) * 100.0, double(s_plSpeed[p]),
         read, as, lives, o.seen ? describe(o).c_str() : "its object was never seen");
}
// a player's craft going down: the hit that did it, where, and the other player
static void deathLine(int p) {
    const Obj& o = s_objs[size_t(kP0 + p)];
    const Hit& h = o.last;
    // (counted by the last hit's kind only when that hit is under 3 s old: the record carries over
    // respawns, and a crash the damage functions do not see would count under the last life's hit)
    const bool recent = o.hits && s_aimFrames - h.frame < 180u;
    const int k = recent && h.kind == 5 ? 0 : recent && h.kind == 6 ? 1 : 2;
    s_deaths[p][k]++;
    if (s_deathLines >= 60) return;
    s_deathLines++;
    char who[160] = "no hit seen", hp[48] = "", lives[96], other[200], as[96];
    if (o.hits) whoHit(h, who, sizeof who);
    if (h.afterKnown) snprintf(hp, sizeof hp, ", health %d -> %d", h.before, h.after);
    livesText(lives, sizeof lives);
    assistText(p, as, sizeof as);
    const Obj& q = s_objs[size_t(kP0 + (p ^ 1))];
    if (s_plCraft[p ^ 1])
        snprintf(other, sizeof other, "player %d %s (state %u), craft health %d of %d, at %.0f %.0f %.0f", (p ^ 1) + 1,
                 s_plState[p ^ 1] == 1 || s_plState[p ^ 1] == 2 ? "down too" : "alive", s_plState[p ^ 1], q.hp, q.hpMax, double(q.pos[0]),
                 double(q.pos[1]), double(q.pos[2]));
    else snprintf(other, sizeof other, "no player %d", (p ^ 1) + 1);
    logf("fail", "DEATH of player %d (%u this level) %.2f s into the level (%.1f s of play): last hit %.2f s before by %s: amount %d%s, kind %u%s%s, "
         "type %u, surface class %d; at %.0f %.0f %.0f, speed %.1f, %s; knocks on this craft this level: %u of kind 5, %u of kind 6; %s; %s",
         p + 1, s_deaths[p][0] + s_deaths[p][1] + s_deaths[p][2], into(), ofPlay(), o.hits ? secs(s_aimFrames - h.frame) : 0.0, who, h.amount, hp,
         h.kind, *kindName(h.kind) ? ", " : "", kindName(h.kind), h.type, h.surface, double(o.pos[0]), double(o.pos[1]), double(o.pos[2]),
         double(s_plSpeed[p]), as, s_knocks[p][0], s_knocks[p][1], other, lives);
}
// what happened in the level so far: the players, then every object that ended, lost health or was hit
static void summary(const char* why) {
    if (s_objs.empty()) return;
    logf("fail", "SUMMARY of level %u (%s), %.2f s after its objects were first seen, %.1f s of play; %s:", s_level, why, into(), ofPlay(),
         s_versus ? "versus (the players in two groups: no friendly fire)" : s_group >= 0 ? "co-op (the players' group is the friendly side)" : "no players' group seen");
    for (int p = 0; p < kPlayers; p++)
        if (s_plCraft[p]) {
            playerLine(p, "at the end");
            const Obj& o = s_objs[size_t(kP0 + p)];
            char surf[160] = "";
            int at = 0;
            for (int i = 0; i < 9 && at < 120; i++)
                if (s_surf[p][i]) {
                    char one[24];
                    if (i == 8) snprintf(one, sizeof one, "unknown: %u", s_surf[p][i]);
                    else snprintf(one, sizeof one, "%d: %u", i, s_surf[p][i]);
                    at += snprintf(surf + at, sizeof surf - size_t(at), "%s%s", at ? ", " : "", one);
                }
            logf("fail", "  player %d: %u deaths (last hit under 3 s before of kind 5: %u, kind 6: %u, other or none: %u); knocks: kind 5 %u (health lost %lld, lowest at height %.0f; "
                 "surface classes %s), kind 6 %u (health lost %lld); damage taken this level by: %s", p + 1, s_deaths[p][0] + s_deaths[p][1] + s_deaths[p][2],
                 s_deaths[p][0], s_deaths[p][1], s_deaths[p][2], s_knocks[p][0], s_knockLost[p][0], double(s_knockLow[p]), at ? surf : "none",
                 s_knocks[p][1], s_knockLost[p][1], byText(o).c_str());
        }
    if (s_pauses) logf("fail", "  (%u player changes into or out of state 3, a pause, a cutscene or the level's end, not listed)", s_pauses);
    int shown = 0, more = 0;
    for (int pass = 0; pass < 2; pass++)  // (the players' group first)
        for (int i = 0; i < kMaxDefs + kMaxDyn; i++) {
            const Obj& o = s_objs[size_t(i)];
            const bool fr = friendly(o);
            if (!o.seen || fr != (pass == 0)) continue;
            if (!o.ended && !o.hits && o.hp >= o.hpStart) continue;
            if (shown >= (pass ? 120 : 80)) {
                more++;
                continue;
            }
            shown++;
            char end[64] = "still there";
            if (o.ended) snprintf(end, sizeof end, "%s %.2f s before now", o.hp <= 0 ? "DESTROYED" : "removed", secs(s_aimFrames - o.endFrame));
            logf("fail", "  %s%s; %s; damage by: %s; health, four a second, oldest first: %s", fr ? "FRIENDLY " : "", describe(o).c_str(), end,
                 o.hits ? byText(o).c_str() : "none", history(o).c_str());
        }
    if (more) logf("fail", "  (%d more objects not listed)", more);
    s_summed = true;
}
// why a listed object is gone: by its last hit when that took the rest of its health
static const char* endOf(const Obj& o) {
    if (o.hp <= 0) return o.last.afterKnown && o.last.after <= 0 ? "DESTROYED by its last hit" : "DESTROYED (removed with no health)";
    if (o.hits && s_aimFrames - o.last.frame < 30u && o.last.amount >= o.hp) return "DESTROYED (removed just after a hit as large as the health it had left)";
    return "removed while it still had health";
}
// the level's objects, from the camera update (game thread), four times a second
static void tick() {
    // A pause of half a second or more in the camera updates is a load, a menu or the failure screen.
    // After a level-end call it starts a new attempt: a restart of the same level can keep the same
    // level number and object list address, so those alone do not show it (Sam's runs restart level 29
    // again and again). Without a level-end call, a summary of the moment (three an attempt at most).
    const u32 gap = s_aimFrames - s_lastCall;
    s_lastCall = s_aimFrames;
    bool again = false;
    if (gap >= 30u && !s_objs.empty()) {
        if (s_endSeen) again = true;
        else if (!s_summed && s_gapSums < 3 && (s_plCraft[0] || s_plCraft[1])) {
            char why[96];
            snprintf(why, sizeof why, "the camera updates stopped for %.1f s: a pause, a menu, the failure screen or a load", secs(gap));
            s_gapSums++;
            summary(why);
        }
    }
    if (!again && s_aimFrames - s_lastScan < kEvery) return;
    s_lastScan = s_aimFrames;
    u32 level = ~0u, defs = 0, count = 0, arr = 0, mgr = 0, players = 0;
    pk(kAddr.sdaBase - kAddr.sdaLevelNumber, level);
    pk(kDefs, defs);
    if (again || defs != s_defs || level != s_level) {
        if (!s_summed && !s_endSeen && (s_plCraft[0] || s_plCraft[1]))
            summary("it ended with no level-end call seen: the pause menu's restart or quit, or another way out");
        s_gapSums = 0;
        s_endSeen = false;
        s_defs = defs, s_level = level, s_levelFrame = s_aimFrames, s_lines = s_ffLines = s_endCalls = 0, s_dyn = 0;
        s_objs.assign(size_t(kTotal), Obj{});
        for (int p = 0; p < kPlayers; p++) s_plCraft[p] = s_plState[p] = s_plType[p] = s_plRead[p] = 0, s_plHealth[p] = s_plFull[p] = s_plSpeed[p] = 0.f;
        memset(s_deaths, 0, sizeof s_deaths), memset(s_knocks, 0, sizeof s_knocks), memset(s_surf, 0, sizeof s_surf);
        memset(s_knockLost, 0, sizeof s_knockLost), memset(s_knockLow, 0, sizeof s_knockLow), memset(s_knockFold, 0, sizeof s_knockFold);
        memset(s_knockLast, 0, sizeof s_knockLast);
        s_knockLines = s_deathLines = s_pauses = s_playFrame = 0, s_group = -1, s_versus = false;
        s_ffKey = s_ffFrame = s_ffFolded = 0;
        s_summed = true;  // (nothing to tell until an object is seen)
        char what[160] = "";
        if (s_prevLevel == level && s_prevWon) snprintf(what, sizeof what, " (the next stage of this level: the last level end was won)");
        else if (s_prevLevel == level) snprintf(what, sizeof what, " (a new attempt of this level; the last level end: %s)", s_prevPath ? s_prevPath : "?");
        else if (again) snprintf(what, sizeof what, " (after a level-end call and a pause in the camera updates)");
        if (level != 7 && level != 11 && ptrOk(defs) && pk(defs + 0x6C, count))
            logf("fail", "level %u: object list %08X with %u definitions; watching starts%s", level, defs, count, what);
        // (kept through the front end (7) and the hangar (11): every failure passes through level 7 on
        // its way back, so clearing it there would hide "a new attempt of this level". Not after a won
        // level end: a win followed by the menus and the same level again is a new attempt, not its next
        // stage; a win into the next stage does not pass through level 7. Review of vr2m-14, F1)
        if ((level != 7 && level != 11) || s_prevWon) s_prevLevel = ~0u, s_prevPath = nullptr;
    }
    if (s_objs.empty() || !ptrOk(defs) || s_level == 7 || s_level == 11) return;  // (not the menus, not the hangar)
    // the players (their records: 0x26E8 bytes each from the manager, +0 the craft; the craft's +0x20 its world object)
    u32 groups[kPlayers] = {~0u, ~0u};
    if (pk(kAddr.sdaBase - kAddr.sdaPlayers, mgr) && ptrOk(mgr) && pk(mgr + 0x4DD0, players))
        for (int p = 0; p < kPlayers && u32(p) < players; p++) {
            u32 craft = 0, vt = 0, obj = 0, state = 0, type = 0;
            Obj& o = s_objs[size_t(kP0 + p)];
            if (!pk(mgr + 0x26E8u * u32(p), craft) || !pk(craft + 0x68C, vt) || !ptrOk(vt) || !pk(craft + 0x20, obj) ||
                !pk(craft + 0x2C0, state) || !pk(craft + 0x14, type)) {
                o.live = false;
                continue;
            }
            // (a new craft object after a respawn or a change of craft: the same record, so the player's
            // hits and damage by class add up over the whole level)
            const bool fresh = obj != o.obj;
            o.live = readObj(o, obj);
            if (o.live) {
                if (!o.seen || fresh) o.seen = true, o.hpStart = o.hp;
                o.hist[o.histN++ % kHist] = o.hp;
                wrap(o.vt);
                s_summed = false;
                groups[p] = o.cc;
            }
            if (state == 0 && !s_playFrame) s_playFrame = s_aimFrames;
            const u32 was = s_plState[p];
            const bool newCraft = craft != s_plCraft[p], changed = newCraft || state != was;
            s_plCraft[p] = craft, s_plState[p] = state, s_plType[p] = type;
            if (!changed) continue;
            if ((state == 1 || state == 2) && was != 1 && was != 2 && !newCraft) {
                deathLine(p);
                continue;
            }
            if (!newCraft && (state == 3 || was == 3 || (state == 2 && was == 1))) {
                s_pauses += state == 3 || was == 3;  // (pauses and cutscenes: counted, not listed)
                continue;
            }
            if (s_lines < 600) {
                s_lines++;
                char what[80];
                snprintf(what, sizeof what, "CHANGE %.2f s into the level (%.1f s of play)", into(), ofPlay());
                playerLine(p, what);
            }
        }
    // (co-op: both craft in one group, the friendly side; versus: two groups, nothing friendly)
    if (groups[0] != ~0u && groups[1] != ~0u) s_versus = groups[0] != groups[1];
    s_group = s_versus ? -1 : groups[0] != ~0u ? int(groups[0]) : groups[1] != ~0u ? int(groups[1]) : s_group;
    if (!pk(defs + 0x6C, count) || !pk(defs + 0x70, arr) || !ptrOk(arr)) return;
    const int n = int(std::min<u32>(count, u32(kMaxDefs)));
    int renewed = 0, seenN = 0;
    static std::unordered_set<u32> taken;  // (an object listed under two definitions is tracked once)
    taken.clear();
    for (int i = 0; i < n; i++) {
        u32 def = 0, inst = 0, handle = 0xFFFFFFFFu;
        Obj& o = s_objs[size_t(i)];
        if (!pk(arr + 4 * u32(i), def) || !peekable(def) || !peekable(def + 4) || !pk(def + 0x38, inst)) continue;
        if (ptrOk(inst)) pk(inst + 8, handle);
        const u32 obj = objOf(handle);
        if (obj && (playerOfObj(obj) >= 0 || !taken.insert(obj).second)) {
            // (a player's craft, or an object another definition already has: the player's or that one's record holds it)
            if (o.seen) o = Obj{};
            continue;
        }
        // (a definition with a new instance: another handle, or alive with health again after it ended: a
        // respawn, or the level built again; tracked afresh, and counted to tell a restart)
        if (o.seen) {
            seenN++;
            if (obj && (handle != o.handle || (o.ended && peekable(obj + 0xD0) && s32(rd32(obj + 0xD0)) > 0))) renewed++, o = Obj{};
        }
        if (o.ended) continue;
        o.type = rd16(def), o.id = rd16(def + 4), o.handle = handle;
        const bool was = o.live;
        // (an object whose memory cannot be peeked for a moment is still there: only a dead handle removes it)
        o.live = obj && (readObj(o, obj) || was);
        const char* end = nullptr;
        if (o.live) {
            if (!o.seen) o.seen = true, o.hpStart = o.hp;
            o.hist[o.histN++ % kHist] = o.hp;
            wrap(o.vt);
            s_summed = false;
            if (o.hpStart > 0 && o.hp <= 0) end = o.hits && s_aimFrames - o.last.frame < 30u ? "DESTROYED by its last hit" : "DESTROYED (health at or below 0)";
        } else if (was) {
            // (a definition whose instance is not mapped for a moment is not "removed": only when its handle is gone)
            if (ptrOk(inst) && !peekable(inst + 8)) o.live = true;
            else end = endOf(o);
        }
        if (!end) continue;
        o.ended = true, o.endFrame = s_aimFrames;
        const bool fr = friendly(o);
        if (s_lines < 600 && (fr || o.hits || o.hp <= 0)) {
            s_lines++;
            logf("fail", "%s%s %.2f s into the level (%.1f s of play): %s; damage by: %s; health, four a second, oldest first: %s", fr ? "FRIENDLY " : "",
                 end, into(), ofPlay(), describe(o).c_str(), o.hits ? byText(o).c_str() : "none", history(o).c_str());
        }
    }
    if (renewed >= 4 && renewed * 4 >= seenN) {
        // (a quarter or more of the level's objects are new at once: the level was built again, a restart
        // from the pause menu; the next look starts a new attempt)
        logf("fail", "level %u: %d of %d objects are new instances at once: a new attempt", s_level, renewed, seenN);
        if (!s_summed && !s_endSeen) summary("it ended with no level-end call seen: the pause menu's restart, or another way out");
        s_prevLevel = s_level, s_prevWon = 0, s_prevPath = "none seen (the level was built again: the pause menu's restart)";
        s_defs = 0;
        return;
    }
    for (int i = kMaxDefs; i < kMaxDefs + s_dyn; i++) {  // (the unlisted ones: by their address, while their class stays)
        Obj& o = s_objs[size_t(i)];
        if (o.ended || !o.live) continue;
        const u32 vt = o.vt;
        u32 now = 0;
        if (!pk(o.obj + 0xC0, now) || now != vt || !readObj(o, o.obj)) {
            o.vt = vt, o.live = false, o.ended = true, o.endFrame = s_aimFrames;
            continue;
        }
        o.hist[o.histN++ % kHist] = o.hp;
        if (o.hpStart > 0 && o.hp <= 0) {
            o.ended = true, o.endFrame = s_aimFrames;
            if (s_lines < 600) {
                s_lines++;
                logf("fail", "DESTROYED (health at or below 0) %.2f s into the level: %s; damage by: %s; health, four a second, oldest first: %s", into(),
                     describe(o).c_str(), byText(o).c_str(), history(o).c_str());
            }
        }
    }
}
// the player craft's own numbers, from the fighters' rate step (the craft's getters are the game's code)
static void fighter(Ctx& c, u32 craft, u32 input) {
    const u32 port = rd32(input);
    for (int p = 0; p < kPlayers; p++) {
        if (craft != s_plCraft[p] || port > 3u) continue;
        s_plPort[p] = port;
        if (s_aimFrames - s_plRead[p] < kEvery) continue;
        const u32 vt = rd32(craft + 0x68C);
        if (!ptrOk(vt)) continue;
        s_plRead[p] = s_aimFrames;
        s_plHealth[p] = craftGetF(c, craft, 0x428), s_plFull[p] = craftGetF(c, craft, 0x440), s_plSpeed[p] = craftGetF(c, craft, 0x3B8);
    }
}
// the code that called the level end, by its return address (the calls seen in the Dec 9 logs)
static const char* pathOf(u32 lr, u32 won) {
    switch (lr) {
    case 0x7F4F0EC8u: return "the level's script: its \"mission lost\" command (0x7F4F0DF8)";
    case 0x7F4F0EA4u: return "the level's script: its \"mission won\" command (0x7F4F0DF8)";
    case 0x7F4B2640u: return "a player's craft dead with no lives left (0x7F4B2594)";
    case 0x7F5BC4D0u: return "LEFT FROM A MENU (0x7F5BBAA0, from the main loop: the pause menu's quit or restart, or a versus match ended there)";
    case 0x7F2B251Cu: return "a versus match decided (0x7F2B251C)";
    case 0x7F334D38u: return "the hangar launching a mission";
    default: return won ? "another caller, won" : "another caller, not won";
    }
}
static std::string bytesAt(u32 a, u32 n) {
    std::string s;
    char b[8];
    for (u32 i = 0; i < n; i++) {
        if (!ptrOk((a + i) & ~3u) || !peekable(a + i)) break;
        snprintf(b, sizeof b, "%s%02X", i && !(i & 3) ? " " : "", rd8(a + i));
        s += b;
    }
    return s.empty() ? "(not readable)" : s;
}
// the level's end (0x7F32275C: level r3, won r4, r5)
static void hle_LevelEnd(Ctx& c) {
    const u32 level = u32(c.r[3]), won = u32(c.r[4]), r5 = u32(c.r[5]), lr = c.lr, sp = u32(c.r[1]);
    // (levels 7, the menus, and 11, the hangar: their "level end" is the start of a mission; not logged)
    if (s_level == 7 || s_level == 11) return s_levelEndOrig(c);
    u32 vt = 0, stage = 0;
    pk(level, vt), pk(level + 0x6DC, stage);
    s_endSeen = true;
    const char* path = pathOf(lr, won);
    s_prevLevel = s_level, s_prevWon = won, s_prevPath = path;
    if (s_endCalls++ < 12) {
        // the guest call chain: each frame's back chain (+0) and the return address its function saved (+4)
        char chain[400] = "";
        size_t at = 0;
        u32 frame = sp;
        for (int i = 0; i < 14 && at + 12 < sizeof chain; i++) {
            u32 next = 0, ret = 0;
            if (!pk(frame, next) || next <= frame || !pk(next + 4, ret)) break;
            at += size_t(snprintf(chain + at, sizeof chain - at, " <- %08X", ret));
            frame = next;
        }
        logf("fail", "LEVEL END %.2f s into level %u (%.1f s of play; class %08X, stage %u): %s; r4 %u (%s), r5 %u; called from %08X%s", into(), s_level,
             ofPlay(), vt, stage, path, won, won ? "won" : "not won", r5, lr, chain);
        if (lr == 0x7F4F0EC8u || lr == 0x7F4F0EA4u) {
            // The script's command (0x7F4F0DF8, r3 kept in r30): +2 the result (0 won, 2 won another way,
            // else lost), +3 copied to the level's end record +6 (0x7F323D08; most likely the message
            // shown). Its rule (the script runner 0x7F4F278C keeps it in r17: +0 on, +1 how many
            // conditions, +8 the conditions, each led by its opcode byte), and where the rule sits in
            // the script tables the runner walks (0x7F846010, 12 bytes each, +0 the start).
            const u32 cmd = u32(c.r[30]), rule = u32(c.r[17]), r13 = u32(c.r[13]);
            int script = -1;
            u32 base = 0, nScripts = 0;
            if (peekable(r13 - kScriptCount)) nScripts = rd8(r13 - kScriptCount);
            for (u32 i = 0; i < nScripts && i < 64; i++) {
                u32 b = 0;
                if (pk(kScripts + 12 * i, b) && b <= rule && rule - b < 0x40000u && (script < 0 || b > base)) script = int(i), base = b;
            }
            logf("fail", "  the script's command at %08X: result byte %s, message byte %s; its bytes %s; its rule at %08X (script %d of %u, +0x%X): %s",
                 cmd, bytesAt(cmd + 2, 1).c_str(), bytesAt(cmd + 3, 1).c_str(), bytesAt(cmd, 16).c_str(), rule, script, nScripts,
                 script >= 0 ? rule - base : 0u, bytesAt(rule, 48).c_str());
        }
        if (s_aimFrames - s_endFrame > 300u || s_endCalls == 1) {
            s_lastScan = s_aimFrames - kEvery, s_lastCall = s_aimFrames;  // (a look now, not a new attempt)
            tick();  // (the objects as they are at this moment; reads only)
            summary(lr == 0x7F5BC4D0u ? "the level-end call: left from a menu" : won ? "the level-end call, won" : "the level-end call, NOT WON");
        }
        s_endFrame = s_aimFrames;
    }
    s_levelEndOrig(c);
}
static void init() {
    if (!envFlag("R2_FAIL_LOG")) return;
    if (!kVerified) {
        logf("fail", "R2_FAIL_LOG: only in the USA build (the addresses it reads are that release's)");
        return;
    }
    s_levelEndOrig = lookupFn(kLevelEndFn);
    if (s_levelEndOrig) replaceFn(kLevelEndFn, hle_LevelEnd);
    logf("fail", "R2_FAIL_LOG=1 (v2): the end of a level and the code that called it (function %08X %s), its objects' health four times a second, "
         "every hit's attacker and the health it took, friendly fire by either player at once, each player's deaths and knocks, and a summary "
         "at the end of each level", kLevelEndFn, s_levelEndOrig ? "watched" : "NOT FOUND");
}
}  // namespace faillog
static bool failLogOn() { return faillog::on(); }
static void failLogTick() { faillog::tick(); }
static void failLogFighter(Ctx& c, u32 craft, u32 input) { faillog::fighter(c, craft, input); }

void hleInit() {
    { const char* e = getenv("R2_PERF_HLE"); s_perfHle = !(e && *e == '0'); }  // (on unless R2_PERF_HLE=0)
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle) logf("perf", "R2_PERF_HLE: native PSMTXConcat, PSMTXMultVec, Mtx43ToMtxScaled");
#else
    if (s_perfHle) logf("perf", "R2_PERF_HLE: not in this build (no FMA/SSSE3 target)");
#endif
#ifdef R2_HOOK_DitherStage
    s_skyDither = skyDitherOn();
    logf("gfx", "sky dither: %s", envFlag("R2_RS_DITHER_OLD") ? "the game's (R2_RS_DITHER_OLD=1)"
                                  : s_skyDither               ? "the game's (game_dither=1)"
                                                              : "off (game_dither=0, the default)");
#else
    logf("gfx", "sky dither: the game's (DitherStage is not in this build's hooks.txt; game_dither has no effect)");
#endif
    replaceFn(kAddr.streamReadDoneFn, hle_StreamReadDone);
    replaceFn(kAddr.progressLoadFn, hle_ProgressLoad);
    replaceFn(kAddr.textPauseUpdateFn, hle_TextPauseUpdate);    // (the scene's pause events: indirect calls)
    replaceFn(kAddr.objectPauseUpdateFn, hle_ObjectPauseUpdate);
    flyoutUnloadInit();  // (same_craft: two players in one bay; a vtable function of the level)
    // the flight stick's flight model (hotas.cpp): the fighters' rate, limit and turn steps, and the
    // per-class speed steps around 0x7F43E534 (fighterSpeed)
    replaceFn(kAddr.fighterRatesFn, hle_FighterRates);
    replaceFn(kAddr.fighterLimitsFn, hle_FighterLimits);
    replaceFn(kAddr.fighterRotateFn, hle_FighterRotate);
    // the game's copy of the Settings word into a craft (USA): each player's own auto roll / auto level
    // over it at once (coopAssist, above; R2_ASSIST_HOOK=0: the game's copy alone, the per-frame write stays)
    if (pauseassist::kVerified && !(getenv("R2_ASSIST_HOOK") && *getenv("R2_ASSIST_HOOK") == '0')) {
        s_assistCopyOrig = lookupFn(kAssistCopyFn);
        if (s_assistCopyOrig) replaceFn(kAssistCopyFn, hle_AssistCopy);
        // (the front end's Options page: its auto roll / auto level put back, the game's rows locked)
        if (assistRowsLocked()) {
            s_optionsToggleOrig = lookupFn(kOptionsToggleFn), s_optionsShow = lookupFn(kOptionsShowFn);
            if (s_optionsToggleOrig) replaceFn(kOptionsToggleFn, hle_OptionsToggle);
        }
        if (getenv("R2_ASSIST_LOG"))
            logf("assist", "the game's copy of the Settings word into a craft (%08X): %s", kAssistCopyFn,
                 s_assistCopyOrig ? "replaced (each player's own values put in after it)" : "NOT FOUND (the per-frame write only)");
    }
    replaceFn(kAddr.fighterSpeed1Fn, hle_FighterSpeed<kAddr.fighterSpeed1Fn, gfn::FighterSpeed1>);
    replaceFn(kAddr.fighterSpeed2Fn, hle_FighterSpeed<kAddr.fighterSpeed2Fn, gfn::FighterSpeed2>);
    replaceFn(kAddr.fighterSpeed3Fn, hle_FighterSpeed<kAddr.fighterSpeed3Fn, gfn::FighterSpeed3>);
    replaceFn(kAddr.fighterSpeed4Fn, hle_FighterSpeed<kAddr.fighterSpeed4Fn, gfn::FighterSpeed4>);
    replaceFn(kAddr.fighterSpeed5Fn, hle_FighterSpeed<kAddr.fighterSpeed5Fn, gfn::FighterSpeed5>);
    replaceFn(kAddr.fighterSpeed6Fn, hle_FighterSpeed<kAddr.fighterSpeed6Fn, gfn::FighterSpeed6>);
    // aiming options (vtable functions)
    replaceFn(kAddr.atstAimFn, hle_AtstAim<kAddr.atstAimFn, gfn::AtstAim, 0xAB8u>);
    replaceFn(kAddr.atstAim2Fn, hle_AtstAim<kAddr.atstAim2Fn, gfn::AtstAim2, 0xA8Cu>);
    replaceFn(kAddr.turretAim1Fn, hle_TurretAim<kAddr.turretAim1Fn, gfn::TurretAim1>);
    replaceFn(kAddr.turretAim2Fn, hle_TurretAim<kAddr.turretAim2Fn, gfn::TurretAim2>);
    replaceFn(kAddr.turretAim3Fn, hle_TurretAim<kAddr.turretAim3Fn, gfn::TurretAim3>);
    replaceFn(kAddr.turretAim4Fn, hle_TurretAim<kAddr.turretAim4Fn, gfn::TurretAim4>);
    replaceFn(kAddr.turretAim5Fn, hle_TurretAim<kAddr.turretAim5Fn, gfn::TurretAim5>);
    faillog::init();  // (R2_FAIL_LOG: nothing without it)
}

void hleSaveState(state::Writer& w) {
    w.section("HLE ");
    pauseassist::afterStateSave();  // (after the memory: player 2's pause-menu bits back for this run)
}
void hleLoadState(state::Reader& r) { r.section("HLE "); }
static u32 otherSeatFrame(int port) { return std::max(s_fighterFrame[port & 3], s_walkerFrame[port & 3]); }
void hleAfterLoad() {
    pauseassist::afterLoad();  // (player 2's pause menu: nothing put back into a loaded state)
    s_ownSeen = false;  // (the locked rows: the loaded state's word is player 1's, learned again outside the pause)
    s_todAfterLoad = true;  // (timeOfDayFrame: the slot came from the state)
    for (HeldStick& h : s_held) h = HeldStick{};  // (a held turret aim starts again at the center)
    for (StickAim& h : s_stickAim) h = StickAim{};  // (the flight stick's too)
    // (the seats the flight stick's lever goes by: the loaded state's seat shows itself next frame)
    for (int p = 0; p < 4; p++) s_fighterFrame[p] = s_turretFrame[p] = s_walkerFrame[p] = 0;
}

}  // namespace rt
