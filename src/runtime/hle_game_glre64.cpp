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
#include "hotas.h"
#include "stick_hold.h"
#include "runtime.h"
#include "savestate.h"
#include "settings.h"
#include "hle_perf.h"
#include "hw/gx_fifo.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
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
static u32 s_sceneSeen = 0, s_sceneSeenFlags = 0, s_sceneSeenTime = 0;  // the scene noteScene last saw (the skip's progress lines)
static float s_holdProgress = 0.f;
bool cinematicSkip() { return s_skip; }
static std::atomic<bool> s_moviePlaying{false};  // hleFrame: a movie is streaming (its frames bare)
bool moviePlaying() { return s_moviePlaying.load(std::memory_order_relaxed); }
// (the flight stick's throttle lever, playModeFrame: a letterboxed cinematic, a movie or a real-time
// cutscene is shown; set by hleFrame below, so it is the last frame's when playModeFrame reads it)
static bool s_cinematic = false;
static bool cutsceneShown() {
    const u32 lines = viXfbLines();
    return s_cinematic || (lines > 0 && lines < 400) || s_moviePlaying.load(std::memory_order_relaxed);
}
float cinematicHoldProgress() { return s_skip ? 0.f : s_holdProgress; }

static void endSkippedMovie(u32 r13);  // (below)
static void armNoFade(u32 scene);      // (below: no fade-out after a skipped cutscene)
static void skipNoFade();

static void unlocksFrame();  // (below)
static void hangarFrame();
static void timeOfDayFrame();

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
    gfx::setHudAnchoring(s.hudEdges && settings::aspectValue(s.aspect) != 4.f / 3.f && panels && !s_skip &&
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
    const u32 n = c.r[3], scale = spanScale();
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
// speed. A cutscene skip runs its own rate and comes back to playRate(). USA: always the settings'.
static bool s_hz50 = false;
static int playRate() { return game::kPal && s_hz50 ? 50 : settings::get().fps; }
static void palRateFrame() {
    if constexpr (game::kPal) {
        float hz = 0.f;
        const u32 bits = rd32(kAddr.sdaBase - kAddr.sdaRefreshHz);
        memcpy(&hz, &bits, 4);
        const bool hz50 = hz == 50.f;
        if (hz50 != s_hz50) {
            s_hz50 = hz50;
            logf("vi", "the game switched to %s: retraces at %d Hz%s", hz50 ? "50 Hz (PAL)" : "60 Hz (EURGB60)", playRate(),
                 s_skip ? " after the cutscene skip" : "");
            if (!s_skip) viSetRate(playRate());
        } else if (hz50 && !s_skip && viRate() != 50.0) {
            viSetRate(50);  // (the menu's apply sets the settings' rate)
        }
    }
}

static void playModeFrame();  // (the flight stick's throttle lever: below)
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
    unlocksFrame();
    hangarFrame();
    timeOfDayFrame();
    hudEdgesFrame();
    playModeFrame();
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

void hle_ViewportAspect(Ctx& c) {
    const u32 lr = c.lr;
    const u32 camera = c.r[31];  // (the camera update keeps its camera there; preserved by the call)
    const u32 viewport = c.r[3];
    orig_ViewportAspect(c);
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
    noteScene(c);
    // (R2_SKIP_STALL_TEST=1: a skip that gets nowhere, to test hleFrame's safety net: the scene is
    // not moved to its end, no A taps, and every skip counts as stalled)
    static const bool stallTest = envFlag("R2_SKIP_STALL_TEST");
    if (s_skip && !s_skipMovie && !stallTest) [[unlikely]] endSkippedCutscene(c);  // (every frame a camera is updated)
    skipNoFade();
    if (lr != kCameraUpdateRet && lr != kSceneCameraRet) return;
    // R2_WIDE_CULLING=1: the camera update only; 2: 0x7F5BC93C too (it builds small render-to-
    // texture views - the crash came right after a 96x96 one)
    static const int wideEnv = [] {
        const char* e = getenv("R2_WIDE_CULLING");
        return e && *e ? atoi(e) : -1;
    }();
    const int wideCulling = wideEnv >= 0 ? wideEnv : settings::get().wideCulling ? 1 : 0;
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
void hle_CullingVolume(Ctx& c) {
    const u32 camera = c.r[3];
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
    if (open == 1.0) return orig_CullingVolume(c);
    const u32 saved = rd32(camera + 0x70);
    float tanY;
    memcpy(&tanY, &saved, 4);
    const float wider = float(tanY * open);
    u32 w;
    memcpy(&w, &wider, 4);
    wr32(camera + 0x70, w);
    orig_CullingVolume(c);
    wr32(camera + 0x70, saved);
    static int n = 0;
    if (n++ < 3) logf("wide", "cinematic culling opened %.3fx vertically (%u lines, picture %.3f, display %.3f)", open, lines, 4.0 / 3.0 * 480.0 / lines, display);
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
    const bool on = skyDitherOn();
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

void hle_HudElementDraw(Ctx& c) {
    if (c.lr < kTargetingHud || c.lr >= kTargetingHudEnd) {
        static const bool off = envFlag("R2_HUD_PIECES_AS_SPRITES");
        if (off) return orig_HudElementDraw(c);
        float x;
        const u32 xb = rd32(kHudTransform);
        memcpy(&x, &xb, 4);
        const u32 side = x < -kHudSideX ? 1 : x > kHudSideX ? 2 : 3;
        gatherBp(0x7E5C5241 | (side << 1));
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
    gatherBp(0x7E5C5231);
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
    const int forced = int(settings::get().tatooineTime) - 1;  // -1: the clock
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

static void hangarFrame() {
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
    // the center again (h reset) once it moves. (drivesMainStick is false with the flight stick off.)
    if (hotas::drivesMainStick(int(rd32(input) & 3))) {
        // (the line is opt-in, as 0.3.2 keeps new diagnostics: R2_HOTAS_LOG=1 or R2_AIM_LOG=<n>)
        static const bool logOn = envFlag("R2_HOTAS_LOG");
        static u32 loggedGun = 0;
        if (gun != loggedGun) {
            loggedGun = gun;
            if (logOn || aimLogEvery())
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
// weakened both (a playtest, November 29: "pitch interferes with yaw"). For the stick's craft, while the
// game turns the stick into rates, its input object holds each axis as the pad would give it with
// the other one centered (full at 87 / 127 of the travel, as PADClamp gives along an axis, but with
// no dead zone of its own: the stick's is the only one), shaped by the stick's response curve; afterwards
// the clamped values are put back for everything else. The game's own curves and rates still apply
// to each axis. R2_FS_AXES=pad (tests): the clamped stick, as before.
// the fighter flown from each port (it ran the fighters' rate step, below): its vtable as it was
static u32 s_fighter[4] = {}, s_fighterVt[4] = {};
static u32 s_fighterFrame[4] = {};  // (s_aimFrames when that port's fighter last ran its rate step: still flying)
static void leverAttach(u32 craft, u32 input);  // (the speed lever and this craft's class: below)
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
    gfn::FighterRates(c);
    if (scaled)
        for (int a = 0; a < 4; a++)
            for (int i = 0; i < 2; i++) wr32(input + kArrays[a] + 4u * u32(i), saved[a][i]);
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
// nose a little past the limit still stops it dead (a playtest, November 29: "the controls hit a wall").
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
// (a playtest, November 29: "I tried yawing while pitching the nose up and it refused to move"; measured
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
// - 0x800 (vr2m-12 to vr2m-14, and this proposal before): the fighters' rate step (0x7F43F5EC,
//   slot 0x810) calls two slots with the frame's time, 0x800 and then 0x620, both as (craft, frame time). 0x620 was thought to hold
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
    // (only for the stick's own craft: with the lever off - R2_HOTAS_LOG alone - this logs, never moves
    // the slot or puts a function back)
    if (leverOn && vtOk && sixSlot && !slotOff && !slotFromEnv && (!s_speedSlotProven || sixSlot != s_speedSlot)) {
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
    const bool cutscene = cutsceneShown() || s_skip;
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
    // aiming options (vtable functions)
    replaceFn(kAddr.atstAimFn, hle_AtstAim<kAddr.atstAimFn, gfn::AtstAim, 0xAB8u>);
    replaceFn(kAddr.atstAim2Fn, hle_AtstAim<kAddr.atstAim2Fn, gfn::AtstAim2, 0xA8Cu>);
    replaceFn(kAddr.turretAim1Fn, hle_TurretAim<kAddr.turretAim1Fn, gfn::TurretAim1>);
    replaceFn(kAddr.turretAim2Fn, hle_TurretAim<kAddr.turretAim2Fn, gfn::TurretAim2>);
    replaceFn(kAddr.turretAim3Fn, hle_TurretAim<kAddr.turretAim3Fn, gfn::TurretAim3>);
    replaceFn(kAddr.turretAim4Fn, hle_TurretAim<kAddr.turretAim4Fn, gfn::TurretAim4>);
    replaceFn(kAddr.turretAim5Fn, hle_TurretAim<kAddr.turretAim5Fn, gfn::TurretAim5>);
    // the flight stick's flight model (each passes through to the game's own unless a flight stick
    // is in use: hotas.cpp)
    replaceFn(kAddr.fighterRatesFn, hle_FighterRates);
    replaceFn(kAddr.fighterLimitsFn, hle_FighterLimits);
    replaceFn(kAddr.fighterRotateFn, hle_FighterRotate);
    // the per-class speed steps around 0x7F43E534 (fighterSpeed)
    replaceFn(kAddr.fighterSpeed1Fn, hle_FighterSpeed<kAddr.fighterSpeed1Fn, gfn::FighterSpeed1>);
    replaceFn(kAddr.fighterSpeed2Fn, hle_FighterSpeed<kAddr.fighterSpeed2Fn, gfn::FighterSpeed2>);
    replaceFn(kAddr.fighterSpeed3Fn, hle_FighterSpeed<kAddr.fighterSpeed3Fn, gfn::FighterSpeed3>);
    replaceFn(kAddr.fighterSpeed4Fn, hle_FighterSpeed<kAddr.fighterSpeed4Fn, gfn::FighterSpeed4>);
    replaceFn(kAddr.fighterSpeed5Fn, hle_FighterSpeed<kAddr.fighterSpeed5Fn, gfn::FighterSpeed5>);
    replaceFn(kAddr.fighterSpeed6Fn, hle_FighterSpeed<kAddr.fighterSpeed6Fn, gfn::FighterSpeed6>);
}

void hleSaveState(state::Writer& w) { w.section("HLE "); }
void hleLoadState(state::Reader& r) { r.section("HLE "); }
static u32 otherSeatFrame(int port) { return std::max(s_fighterFrame[port & 3], s_walkerFrame[port & 3]); }
void hleAfterLoad() {
    s_todAfterLoad = true;  // (timeOfDayFrame: the slot came from the state)
    for (HeldStick& h : s_held) h = HeldStick{};  // (a held turret aim starts again at the center)
    for (StickAim& h : s_stickAim) h = StickAim{};  // (the flight stick's too)
    // (the seats the flight stick's lever goes by: the loaded state's seat shows itself next frame)
    for (int p = 0; p < 4; p++) s_fighterFrame[p] = s_turretFrame[p] = s_walkerFrame[p] = 0;
}

}  // namespace rt
