// Game-side hooks for Rebel Strike (GLRE64): the game's cameras widened for the display
// (hle_ViewportAspect), the hold-to-skip for cutscenes and the passcode unlocks (unlocks::,
// below). Rogue Leader's other cheats (invincibility, infinite bombs, ...) are not here yet.
#include "funcs.h"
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
float cinematicHoldProgress() { return s_skip ? 0.f : s_holdProgress; }

static void endSkippedMovie(u32 r13);  // (below)

static void unlocksFrame();  // (below)
static void hangarFrame();

// Widescreen: the HUD's corner pieces at the screen's edges (settings hud_edges, as Rogue
// Leader's flight HUD: hle_game_gswe64.cpp). The HUD's 4:3 panels - radar, weapon box, shield
// ring and its figure, the wingman D-pad, their flashes - are drawn by 0x7F59DC2C (called from
// 0x7F3A8FF0 with its state at 0x7F863F50) only while the byte at +0x10 is set and the one at
// +0x12 is clear; Aurora then moves each 2D piece clearly on one side, and each off-centre
// camera (the figure's, the radar's), to that edge (AuroraSetHudAnchoring). Not in letterboxed
// cinematics or while one is skipped.
static void hudEdgesFrame() {
    constexpr u32 kHudPanels = 0x7F863F50u;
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
static constexpr u32 kRingObjPtr = 0x800A88A0u - 0x7FE0u;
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
    logf("ring", "GPU ring %08X-%08X (%X bytes, pad %X), in use to %08X%s", s_ringLo, s_ringHi, s_ringHi - s_ringLo, s_ringPad,
         s_ringUseHi, s_ringUseHi < s_ringHi ? " (its last bytes lent out: 0x8000A7A4)" : "");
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
static constexpr u32 kStreamFlushLr = 0x7F3A95DCu;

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
    f_80022F20(c);  // OSDisableInterrupts
    const u32 msr = c.r[3];
    wr32(kRingHdr + 4, 0);  // (the header describes no ring until it is set below)
    c.r[3] = mode == kRingExt ? 0x1000u : mode == kRingPad ? size + kRingHeapPad : size;
    c.lr = lr;
    f_8000AAB0_orig(c);
    // (the object is the game's, in MEM1 or its virtual memory: read and written as its code does,
    // on the game thread)
    const u32 ring = rd32(c.r[13] - 0x7FE0u);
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
    f_80022F48(c);  // OSRestoreInterrupts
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
    f_80022F20(c);  // OSDisableInterrupts (the original's own turn them off and back to off)
    const u32 msr = c.r[3];
    const u32 ring = rd32(c.r[13] - 0x7FE0u);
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
        f_8000AB4C_orig(c);
    } else {
        c.r[3] = 0, c.lr = 0x8000AB78u;
        f_7F637E20(c);  // (the GX callback off)
        c.r[3] = 0, c.lr = 0x8000AB80u;
        f_80021D04(c);
        c.r[3] = ring, c.lr = 0x8000AB90u;
        f_800049B0(c);  // the object
        wr32(c.r[13] - 0x7FE0u, 0);
    }
    c.r[3] = msr;
    c.lr = lr;
    f_80022F48(c);  // OSRestoreInterrupts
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
static constexpr u32 kTileLoopRet = 0x7F35E2A0u;  // (the iterator's only call, in 0x7F35DEF0)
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
    if (off || c.lr != kTileLoopRet || !readable(map)) return f_7F35F294_orig(c);
    const s32 w = s32(rd32(map + 0x30)), h = s32(rd32(map + 0x34));
    if (w <= 0 || h <= 0 || w > 0x1000 || h > 0x1000) return f_7F35F294_orig(c);
    const u32 lr = c.lr, colAt = c.r[3], rowAt = c.r[4];
    u32 args[6];
    for (int i = 0; i < 6; i++) args[i] = c.r[3 + i];
    for (int n = 0;; n++) {
        for (int i = 0; i < 6; i++) c.r[3 + i] = args[i];
        c.lr = lr;
        f_7F35F294_orig(c);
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
static constexpr u32 kSpanSizeRet = 0x7F35CD9Cu;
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
    f_7F20C4CC_orig(c);
    c.lr = lr;
    static const bool all = envFlag("R2_SPAN_ALL");
    const bool sizing = lr == kSpanSizeRet;
    if (!sizing && !all) return;
    const u32 n = c.r[3], scale = spanScale();
    if (s32(n) <= 0 || n > 0x4000) {
        static int logged = 0;
        if (logged++ < 4) logf("wide", "map rows %d from 0x7F20C4CC (lr %08X): left as the game's", s32(n), lr);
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
constexpr u32 kAv = 0x8005FC64u;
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

void hleFrame() {
    {
        u32 lo, hi;
        ringBounds(lo, hi);  // (issue #9: the GPU ring's bounds, taken while its object is mapped)
    }
    ringLogFrame();
    heapcheck::frame();
    ringClampTestFrame();
    unlocksFrame();
    hangarFrame();
    hudEdgesFrame();
    static const bool off = envFlag("R2_NO_HOLD_SKIP");
    if (off) return;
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
        s_skip = false;
        s_skipMovie = false;
        g_injectButtons = 0;
        fullFrames = 0;
        skipping = 0;
        lastReport = 0;
        viSetRate(settings::get().fps);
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

constexpr u32 kCameraUpdateRet = 0x7F3AA480u;  // 0x7F3AA47C in the camera update (camera r31)
constexpr u32 kSceneCameraRet = 0x7F5BC940u;   // 0x7F5BC93C: its aspect goes straight to MTXPerspective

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
    f_7F3AF42C_orig(c);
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
    if (open == 1.0) return f_7F3AA824_orig(c);
    const u32 saved = rd32(camera + 0x70);
    float tanY;
    memcpy(&tanY, &saved, 4);
    const float wider = float(tanY * open);
    u32 w;
    memcpy(&w, &wider, 4);
    wr32(camera + 0x70, w);
    f_7F3AA824_orig(c);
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
    const u32 mgr = rd32(r13 - 0x7AA0);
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
    const u32 game = rd32(c.r[13] - 0x7F98);
    u32 scene = 0;
    if (game >= 0x7E000000u && game < 0x81800000u) scene = rd32(game + 4);
    s_sceneSeen = 0;
    if (scene >= 0x7E000000u && scene < 0x81800000u && rd32(scene + 0x1014) == 0x7F756630u) {
        s_sceneSeen = scene;
        s_sceneSeenFlags = rd32(scene + 0x1154);
        s_sceneSeenTime = rd32(scene + 0x1040);
    }
    if (scene < 0x7E000000u || scene >= 0x81800000u || rd32(scene + 0x1014) != 0x7F756630u ||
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
    const u32 game = rd32(c.r[13] - 0x7F98);
    if (game < 0x7E000000u || game >= 0x81800000u) return;
    const u32 scene = rd32(game + 4);
    if (scene < 0x7E000000u || scene >= 0x81800000u || rd32(scene + 0x1014) != 0x7F756630u) return;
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
    f_7F6374AC_orig(c);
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
constexpr u32 kTargetingHud = 0x7F5B4298u, kTargetingHudEnd = 0x7F5B59B0u;
constexpr u32 kHudTransform = 0x8009EEACu;  // f32 x, y (NDC), x scale, y scale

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
        if (off) return f_7F59E2D4_orig(c);
        float x;
        const u32 xb = rd32(kHudTransform);
        memcpy(&x, &xb, 4);
        const u32 side = x < -kHudSideX ? 1 : x > kHudSideX ? 2 : 3;
        gatherBp(0x7E5C5241 | (side << 1));
        f_7F59E2D4_orig(c);
        gatherBp(0x7E5C5240);
        return;
    }
    static const bool off = envFlag("R2_NO_PROJECTED_SPRITES");
    if (off) return f_7F59E2D4_orig(c);
    static bool logged = false;
    if (!logged) {
        logged = true;
        logf("wide", "aim reticle kept at its projected point (from %08X)", c.lr);
    }
    gatherBp(0x7E5C5231);
    gatherBp(0x7E000000u | hudFixed(rd32(kHudTransform)));
    gatherBp(0x7E000000u | hudFixed(rd32(kHudTransform + 4)));
    f_7F59E2D4_orig(c);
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
    f_7F59DC2C_orig(c);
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
constexpr u32 kProgress = 0x7F824EA8u, kCheatBits = kProgress + 0x2AE8u;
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
    f_7F316454(c);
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
static void hangarFrame() {
    constexpr u32 kShown = 0x7F66CE44u, kFlyable = 0x7F66CE88u, kOffered = 0x7F66CECCu;
    constexpr u32 kPlayer2Craft = 0x800A88A0u - 0x5C94u;  // (r13 is 0x800A88A0)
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
        c.lr = 0x7F3E80C0u;
        f_7F2064BC(c);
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
    f_7F3E80A0(c);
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
    f_7F2FC4E0(c);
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
static void hle_TextPauseUpdate(Ctx& c) { pauseEventUpdate<0x158, f_7F383450>(c, "text"); }
static void hle_ObjectPauseUpdate(Ctx& c) { pauseEventUpdate<0x164, f_7F3854B0>(c, "object"); }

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
    c.lr = 0x7F3B7340u;
    f_7F6360A0(c);  // GXGetCPUFifo
    wr32(c.r[13] - 0x7AE0, c.r[3]);
    c.lr = 0x7F3B734Cu;
    f_7F635D44(c);  // GXGetFifoBase
    const u32 oldBase = c.r[3];
    constexpr u32 kFifoState = 0x7F840000u - 0x7ED4u;  // the new FIFO object
    c.r[3] = kFifoState, c.r[4] = 0x80;
    c.lr = 0x7F3B7364u;
    f_8003D410(c);
    c.r[3] = 0x7F840000u - 0x7E54u, c.r[4] = 0x80;
    c.lr = 0x7F3B7374u;
    f_8003D410(c);
    size = (size + 0x1F) & ~0x1Fu;
    c.r[3] = size + 0x40, c.r[4] = 0xE;
    c.lr = 0x7F3B7388u;
    f_80004330(c);  // the new FIFO's memory
    const u32 mem = c.r[3];
    wr32(c.r[13] - 0x7ADC, mem);
    c.r[3] = kFifoState, c.r[4] = mem, c.r[5] = size;
    c.lr = 0x7F3B73A0u;
    f_7F6357F8(c);  // GXInitFifoBase
    c.r[3] = kFifoState, c.r[4] = size - 0x4000, c.r[5] = size - 0x10000;
    c.lr = 0x7F3B73B0u;
    f_7F6358D4(c);  // watermarks
    c.r[3] = kFifoState;
    c.lr = 0x7F3B73B8u;
    f_7F3B7528(c);  // waits for the GPU, then the CPU and GP use the new FIFO
    // (moved here from before the FIFO setup)
    static int logged = 0;
    if (logged++ < 4) logf("game", "boot FIFO %08X+10200 goes to the VM after the switch to %08X", oldBase, mem);
    c.r[3] = oldBase, c.r[4] = 0x10200;
    c.lr = 0x7F3B7358u;
    f_80007754(c);
    wr32(c.r[13] - 0x7AD8, size);
    wr32(c.r[13] - 0x7AD0, 1);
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
    f_8003EBA8_orig(c);
}
void hle_PSMTXMultVec(Ctx& c) {
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle && perfMtxMultVec(c)) return;
#endif
    f_8003E7A0_orig(c);
}
void hle_Mtx43ToMtxScaled(Ctx& c) {
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle && perfMtx43Scaled(c)) return;
#endif
    f_8004136C_orig(c);
}

void hleInit() {
    { const char* e = getenv("R2_PERF_HLE"); s_perfHle = !(e && *e == '0'); }  // (on unless R2_PERF_HLE=0)
#ifdef R2_PERF_HLE_NATIVE
    if (s_perfHle) logf("perf", "R2_PERF_HLE: native PSMTXConcat, PSMTXMultVec, Mtx43ToMtxScaled");
#else
    if (s_perfHle) logf("perf", "R2_PERF_HLE: not in this build (no FMA/SSSE3 target)");
#endif
    replaceFn(0x7F3E80A0u, hle_StreamReadDone);
    replaceFn(0x7F316454u, hle_ProgressLoad);
    replaceFn(0x7F383450u, hle_TextPauseUpdate);    // (the scene's pause events: indirect calls)
    replaceFn(0x7F3854B0u, hle_ObjectPauseUpdate);
}

void hleSaveState(state::Writer& w) { w.section("HLE "); }
void hleLoadState(state::Reader& r) { r.section("HLE "); }
void hleAfterLoad() {}

}  // namespace rt
