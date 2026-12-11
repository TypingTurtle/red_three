// GX FIFOs: write-gather pipe -> PI FIFO in memory -> command processor.
//
// As on the console, everything the CPU writes to the gather pipe (0xCC008000) lands in the
// CPU FIFO in main memory at the PI write pointer. The command processor reads its own FIFO
// (CP base/end/read/write pointers) when reading is enabled; while the two are linked (CP_CR
// GP link, the normal immediate mode) its write pointer follows the PI's. Display lists are
// recorded by pointing the PI FIFO at a buffer with the link off, and executed later through
// CALL_DL. The GPU is infinitely fast here: commands run as soon as they are complete.
#include "gx_fifo.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_thread.h>

#include "../runtime.h"
#include "../settings.h"

namespace rt {
namespace {

GxStats s_stats;
GxSink s_sink = nullptr;
bool gpMailing();                       // (GP thread section below)
enum : u8 { MAIL_FINISH = 1, MAIL_TOKEN = 2, MAIL_TOKEN_IRQ = 3, MAIL_CPIRQ = 4 };
void gpPost(u8 kind, u16 token = 0);
void (*s_syncHook)() = nullptr;  // the renderer catches up (the CPU looks at the GP's progress)
void (*s_parkHook)() = nullptr;  // level 2: the same, by the GP thread before it publishes
bool s_log = false;

// --- PI (CPU side) FIFO ---
u32 s_piBase = 0, s_piEnd = 0, s_piWp = 0;  // physical; wp bit 29 = wrap flag
// --- CP (GPU side) FIFO ---
u16 s_cpReg[0x40] = {};  // raw 16-bit registers 0x00..0x7E
u32 s_cpBase = 0, s_cpEnd = 0, s_cpWp = 0, s_cpRp = 0, s_cpHi = 0, s_cpLo = 0, s_cpBp = 0;
u16 s_cpCr = 0;
std::vector<u8> s_cmd;  // bytes of an incomplete command read from the CP FIFO

u32 s_vcdLo = 0, s_vcdHi = 0;
u32 s_vatA[8] = {}, s_vatB[8] = {}, s_vatC[8] = {};

u32 compSize(u32 fmt) {
    switch (fmt) {
    case 0: case 1: return 1;
    case 2: case 3: return 2;
    case 4: return 4;
    default: return 0;
    }
}
u32 colSize(u32 fmt) {
    switch (fmt) {
    case 0: case 3: return 2;
    case 1: case 4: return 3;
    case 2: case 5: return 4;
    default: return 0;
    }
}
u32 idxSize(u32 type) { return type == 2 ? 1 : type == 3 ? 2 : 0; }

u32 vertexSize(u32 fmt) {
    const u32 lo = s_vcdLo, hi = s_vcdHi, A = s_vatA[fmt], B = s_vatB[fmt], C = s_vatC[fmt];
    u32 size = 0;
    for (int i = 0; i < 9; i++)
        if (lo & (1u << i)) size += 1;  // PNMTXIDX, TEX0..7MTXIDX
    const u32 pos = (lo >> 9) & 3;
    if (pos == 1) size += compSize((A >> 1) & 7) * ((A & 1) ? 3 : 2);
    else size += idxSize(pos);
    const u32 nrm = (lo >> 11) & 3;
    const bool nbt = (A >> 9) & 1;
    if (nrm == 1) size += compSize((A >> 10) & 7) * (nbt ? 9 : 3);
    else if (nrm) size += idxSize(nrm) * ((nbt && (A >> 31)) ? 3 : 1);
    const u32 c0 = (lo >> 13) & 3, c1 = (lo >> 15) & 3;
    if (c0 == 1) size += colSize((A >> 14) & 7);
    else size += idxSize(c0);
    if (c1 == 1) size += colSize((A >> 18) & 7);
    else size += idxSize(c1);
    struct Tex {
        u32 cnt, fmt;
    } tex[8] = {
        {(A >> 21) & 1, (A >> 22) & 7}, {B & 1, (B >> 1) & 7},         {(B >> 9) & 1, (B >> 10) & 7},
        {(B >> 18) & 1, (B >> 19) & 7}, {(B >> 27) & 1, (B >> 28) & 7}, {(C >> 5) & 1, (C >> 6) & 7},
        {(C >> 14) & 1, (C >> 15) & 7}, {(C >> 23) & 1, (C >> 24) & 7},
    };
    for (int i = 0; i < 8; i++) {
        const u32 t = (hi >> (2 * i)) & 3;
        if (t == 1) size += compSize(tex[i].fmt) * (tex[i].cnt ? 2 : 1);
        else size += idxSize(t);
    }
    return size;
}

inline u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
inline u32 be16(const u8* p) { return (u32(p[0]) << 8) | p[1]; }

// Length of the command at p, or 0 if more bytes are needed.
size_t cmdLength(const u8* p, size_t avail) {
    const u8 op = p[0];
    if (op >= 0x80 && op < 0xC0) {
        if (avail < 3) return 0;
        const u32 vs = vertexSize(op & 7);
        if (!vs && be16(p + 1)) {
            static int warned = 0;
            if (warned++ < 8)
                logf("gx", "draw %02X with %u vertices of size 0: VCD %08X/%08X VAT %08X %08X %08X", op, be16(p + 1), s_vcdLo,
                     s_vcdHi, s_vatA[op & 7], s_vatB[op & 7], s_vatC[op & 7]);
        }
        return 3 + size_t(be16(p + 1)) * vs;
    }
    switch (op) {
    case 0x00: case 0x48: return 1;
    case 0x08: return 6;
    case 0x10:
        if (avail < 5) return 0;
        return 5 + 4 * size_t((be32(p + 1) >> 16) + 1);
    case 0x20: case 0x28: case 0x30: case 0x38: return 5;
    case 0x40: return 9;
    case 0x61: return 5;
    default: return 1;  // unknown: skip a byte and resynchronize
    }
}

void runDisplayList(u32 addr, u32 size, int depth);

struct Recent {  // last commands, for desync reports
    u32 len = 0;
    bool dl = false;
    u8 bytes[12] = {};
};
Recent s_recent[48];
u32 s_recentPos = 0;

int s_cmdLog = 0;     // R2_FIFO_LOG=2: every command (first 16 bytes) once the GP FIFO has moved
int s_gpFifoSets = 0;  // GP FIFO base writes (GXSetGPFifo)

// The display list being run (runDisplayList), for reports of bad commands
u32 s_dlAddr = 0, s_dlSize = 0;
const u8* s_dlBase = nullptr;

// An XF load setting the texgen count (0x103F) above 8, the hardware's limit: corrupt GX data
// (Aurora copied that many texgens into its 8-entry table and overwrote the alpha compare:
// "invalid alpha comp 16711935" with Rebel Strike's cameras widened, issue #1). The first few are
// logged with where they came from, so the memory that was overwritten can be watched.
void checkXfLoad(const u8* p, size_t len, int depth) {
    if (len < 9) return;
    const u32 hdr = be32(p + 1);
    const u32 addr = hdr & 0xFFFF, cnt = (hdr >> 16) + 1;
    if (addr > 0x103F || addr + cnt <= 0x103F || 5 + 4 * (0x103F - addr) + 4 > len) return;
    const u32 v = be32(p + 5 + 4 * (0x103F - addr));
    if (v <= 8) return;
    static int reports = 0;
    if (reports++ >= 4) return;
    std::string where = depth && s_dlBase ? "display list" : "FIFO";
    char b[96];
    if (depth && s_dlBase) {
        snprintf(b, sizeof b, " %08X size %X, at +%X", s_dlAddr, s_dlSize, u32(p - s_dlBase));
        where += b;
    }
    logf("gx", "bad XF texgen count %08X (more than 8) from the %s", v, where.c_str());
    if (depth && s_dlBase) {  // the bytes around it
        const u32 at = u32(p - s_dlBase), from = at >= 32 ? at - 32 : 0, to = std::min(s_dlSize, at + 32);
        std::string hex;
        for (u32 i = from; i < to; i++) {
            snprintf(b, sizeof b, "%02X%s", s_dlBase[i], i + 1 == at ? " |" : (i + 1) % 4 ? "" : " ");
            hex += b;
        }
        logf("gx", "  bytes %08X..%08X: %s", s_dlAddr + from, s_dlAddr + to, hex.c_str());
    }
    logf("gx", "  %s", guestBacktrace().c_str());
}

void execute(const u8* p, size_t len, int depth) {
    const u8 op = p[0];
    bool known = true;
    u8 post = 0;  // level 2, GP thread: a fence's interrupt goes out as mail after the bridge has it
    u16 postToken = 0;
    if (s_cmdLog >= 2 && s_gpFifoSets >= 2 && op != 0x00) {
        char hexb[64] = {};
        for (size_t k = 0; k < len && k < 16; k++) snprintf(hexb + 3 * k, 4, "%02X ", p[k]);
        logf("cmd", "%s%s(len %zu)", depth ? "DL " : "", hexb, len);
    }
    if (op >= 0x80 && op < 0xC0) {
        s_stats.draws++;
        s_stats.vertices += be16(p + 1);
    } else {
        switch (op) {
        case 0x00: case 0x48: break;
        case 0x08: {
            s_stats.cp++;
            const u8 reg = p[1];
            const u32 v = be32(p + 2);
            if (reg == 0x50) s_vcdLo = v;
            else if (reg == 0x60) s_vcdHi = v;
            else if ((reg & 0xF8) == 0x70) s_vatA[reg & 7] = v;
            else if ((reg & 0xF8) == 0x80) s_vatB[reg & 7] = v;
            else if ((reg & 0xF8) == 0x90) s_vatC[reg & 7] = v;
            break;
        }
        case 0x10:
            s_stats.xf++;
            checkXfLoad(p, len, depth);
            break;
        case 0x20: case 0x28: case 0x30: case 0x38: s_stats.xf++; break;
        case 0x40: {
            s_stats.dl++;
            const u32 a = be32(p + 1), n = be32(p + 5);
            if (s_cmdLog >= 2 && s_gpFifoSets >= 2) logf("gx", "call display list %08X size %X", a, n);
            if (depth == 0) runDisplayList(a, n, depth + 1);
            break;
        }
        case 0x61: {
            s_stats.bp++;
            const u32 v = be32(p + 1);
            const u8 reg = u8(v >> 24);
            if (s_log && (reg == 0x45 || reg == 0x47 || reg == 0x48 || reg == 0x52))
                logf("gx", "BP %02X = %06X%s", reg, v & 0xFFFFFF, depth ? " (display list)" : "");
            if (reg == 0x45 && (v & 2)) {
                if (gpMailing()) post = MAIL_FINISH;
                else peFinish();
            } else if (reg == 0x47 || reg == 0x48) {
                if (gpMailing()) post = reg == 0x47 ? MAIL_TOKEN_IRQ : MAIL_TOKEN, postToken = u16(v);
                else peToken(u16(v), reg == 0x47);
            }
            break;
        }
        default:
            known = false;
            if (s_stats.unknown++ < 16) {
                logf("gx", "unknown FIFO opcode %02X (%s); last commands, oldest first:", op, depth ? "display list" : "FIFO");
                for (u32 i = 0; i < 48; i++) {
                    const Recent& r = s_recent[(s_recentPos + i) % 48];
                    if (!r.len) continue;
                    char hexb[64] = {};
                    for (u32 k = 0; k < r.len && k < 12; k++) snprintf(hexb + 3 * k, 4, "%02X ", r.bytes[k]);
                    logf("gx", "  %s len %5u: %s", r.dl ? "DL  " : "FIFO", r.len, hexb);
                }
            }
            break;
        }
    }
    {
        Recent& r = s_recent[s_recentPos++ % 48];
        r.len = u32(len);
        r.dl = depth != 0;
        memcpy(r.bytes, p, len < 12 ? len : 12);
    }
    // The renderer gets every command, display list contents inline (not the CALL_DL).
    if (s_sink && op != 0x40 && known) s_sink(p, u32(len));
    if (post) [[unlikely]] gpPost(post, postToken);
}

// Commands in a display list run with the current CP state.
void runDisplayList(u32 addr, u32 size, int depth) {
    const u8* base = physPtr(addr, size);
    if (!base) {
        logf("gx", "display list outside memory: %08X size %X", addr, size);
        return;
    }
    s_dlAddr = addr;
    s_dlSize = size;
    s_dlBase = base;
    size_t pos = 0;
    while (pos < size) {
        const size_t len = cmdLength(base + pos, size - pos);
        if (!len || pos + len > size) break;
        execute(base + pos, len, depth);
        pos += len;
    }
    s_dlBase = nullptr;
}

// CP_CR bits
constexpr u16 CR_READ = 1 << 0, CR_BP = 1 << 1, CR_OVFINT = 1 << 2, CR_UNFINT = 1 << 3, CR_LINK = 1 << 4,
              CR_BPINT = 1 << 5;
bool s_bpHit = false;  // CP_SR breakpoint: the GP stopped at the breakpoint

// --- GP perf counters (docs/PERF_GPTHREAD_STAGES.md, stage 1) --------------------------------
// What a GP thread would take off the game thread: the time spent executing stretches, the
// waits for Aurora inside them, the frame's main-thread jobs, and what starts each stretch.
GpPerf s_gpPerf;
bool s_gpPerfOn = false;             // R2_GP_PERF=1: timers (two time stamps a stretch)
bool s_inStretch = false;            // (gpPerfSync: inside a stretch or for a CPU read)
int s_kickCause = 0;                 // 0 register write, 1 burst
u64 s_perfTick0 = 0, s_perfTb0 = 0;  // timer calibration (gpPerfTake)

// --- GP thread, stage 1: lockstep (R2_PERF_GPTHREAD=1; =2 adds stage 2's protocol) ---------
// The game thread hands each stretch to the GP thread and waits for it, serving the jobs it asks
// the main thread for meanwhile (gpOnMain: frame begin and end). Only one of the two runs at any
// time, so all state here and in the bridge stays plain; s_gpState's release/acquire pairs hand
// it over. Red Three's own; nothing here comes from the removed GX worker.
// GP_STOP (level 3): parked and held by the game thread's gpStop; no one else may start it.
enum : u32 { GP_IDLE = 0, GP_RUN = 1, GP_JOB = 2, GP_STOP = 3 };
std::atomic<u32> s_gpState{GP_IDLE};
void (*s_gpJob)() = nullptr;
int s_gpMode = 0;
bool s_gpStarted = false;
thread_local bool t_onGp = false;
// Level 2: ownership (game thread only)
int s_gpDepth = 0;          // gpStop nesting
bool s_inJob = false;       // the game thread is running a main job for the GP thread
bool s_runPending = false;  // a CP register write would have run the GP: the outermost gpResume does
ViSnap s_viSnap;            // what the bridge reads of the VI (gpViSnapshot)
// Level 3: s_viGen counts the game thread's changes to what s_viSnap holds (video mode, frame
// buffers, XFB scaling, the cinematic skip; not the retrace count), s_snapGen is its value when
// s_viSnap was taken. The snapshot is taken at each kick; a GP that goes on at the write pointer
// by itself (bursts came during its spin, or while it parked) executes bytes written after the
// kick, and if the VI changed meanwhile has the main thread take a new one (gpViCheck).
// R2_GP_VI_REFRESH=0 undoes it.
std::atomic<u32> s_viGen{0};
u32 s_snapGen = 0;
bool s_viRefresh = true;
void gpTakeViSnap() {  // (game thread: holding the GP, or in a main job)
    s_snapGen = s_viGen.load(std::memory_order_relaxed);
    viSnapshot(s_viSnap);
}
// Level 3: overlap. The GP thread runs from a kick to its park while the game thread goes on.
// It fetches at most a chunk at a time, executes it, and checks for a stop request in between.
// It parks at the breakpoint (a register write wakes it), at the write pointer (after a short
// spin; a linked burst wakes it), with reading off, or for a stop (the game thread holds it:
// GP_STOP). The write pointer is the one value both threads touch while it runs.
enum : u32 { PARK_NONE = 0, PARK_BP = 1, PARK_WP = 2, PARK_OFF = 3, PARK_STOP = 4 };
std::atomic<bool> s_stopReq{false};
// The game thread waits in gpSettle for the GP to park where it has nothing more to fetch: the
// spin at the write pointer ends at once.
std::atomic<bool> s_settleReq{false};
bool s_readSettle = true;  // R2_GP_READ_SETTLE=0: read pointer reads take the published value as it is
bool s_stopAtBp = true;    // R2_GP_STOP_AT_BP=0: a stop at the breakpoint does not note the hit
// FIFO pointer writes (GXSetGPFifo) find the GP where it would be below level 3: at the
// breakpoint or the write pointer, with nothing left to fetch (gpCpWriteSettle).
// R2_GP_PTR_SETTLE=0 undoes it.
bool s_ptrSettle = true;
// The CP_CR a read disable cut short: the GP was stopped (gpStop) with bytes still to fetch when
// the game turned reading off. Below level 3 it had fetched them before the write. GXEnableBreakPt
// does that every frame (read off, breakpoint, read on: the GP goes on from where it was), so the
// disable itself does not wait; a pointer write while it is set fetches them first. 0: none.
u16 s_cutCr = 0;
bool s_saveSettle = true;  // R2_GP_SAVE_SETTLE=0: a state save holds the GP where it is (gpSettleForSave)
// Level 3: a CP register write that only half sets a pointer pair (the low half: breakpoint 0x3C,
// write pointer 0x34, read pointer 0x38, base 0x20, end 0x24), or that leaves reading off, does not
// kick the GP at its gpResume; the write that completes it (0x3E, 0x36, a CP_CR with reading on)
// does. Below level 3 those writes never ran the GP (cpKick: 0x3E, 0x36 and CP_CR only), but at
// level 3 every outermost gpResume kicked a GP with work: the low half's resume started the GP
// (toward a half-written breakpoint) and the high half's gpHold stopped it again mid-chunk and
// waited. Only a later start of the same work. R2_GP_BP_NOSTOP=0 undoes it (s_bpNoStop).
bool s_bpNoStop = true;
bool s_noKick = false;     // set by such a write in the outermost bracket; its gpResume takes it
bool s_holdCpw = false;    // gpHold is a CP register write's (GpPerf::stopsHoldCpw)
// Level 3: a breakpoint write while the GP runs, without stopping it (gpCpWriteAhead). The new
// breakpoint (0x3E; the low half 0x3C waits for it, s_bpLoPending), or a CP_CR that only turns
// the breakpoint or its interrupt on or off with reading on, is stored while the GP thread runs
// when the GP cannot have fetched past it: it lies after everything the GP may still fetch
// without looking at the breakpoint again (s_gpClaim) and no later than the write pointer, and
// the GP is not parking at its old breakpoint (s_gpBpPark). Both threads store first and then
// load the other's value, sequentially consistent: either the game thread sees the GP's claim or
// park, or the GP sees the new breakpoint before it fetches past it or parks. Otherwise (behind
// or equal, a GP parking at the breakpoint, the breakpoint flag up, the GP not running) the write
// stops the GP as before. R2_GP_BP_AHEAD=0 undoes it (s_bpAhead).
bool s_bpAhead = true;
bool s_bpLoPending = false;           // 0x3C written, not yet in s_cpBp (game thread)
u32 s_gpClaim = 0;                    // GP thread: the end of what it may fetch before it looks again
std::atomic<bool> s_gpBpPark{false};  // GP thread: parking (or parked) at its breakpoint; a kick clears it
// Level 3: a CP write that changes nothing the GP thread reads, done while it runs without
// stopping it (gpCpWriteNoStop): CP_CLEAR (0x04), and a CP_CR that keeps reading and the
// breakpoint enable as they are (link, the watermark and breakpoint interrupt enables). The GP
// thread reads only CP_CR's read and breakpoint bits (cpFetchChunk, cpParkReason), the
// breakpoint, the pointers and its own command bytes; link (burst), the interrupt enables and
// the line (cpUpdateIrq) are the game thread's. GXBeginDisplayList and GXEndDisplayList
// (GXSetCPUFifo) write these about five times a frame in Battle of Hoth while the GP runs toward
// the breakpoint, and each write stopped it, waited for its park (the renderer catching up) and
// kicked it again. The kick it saves found the same work: reading, the breakpoint and the
// pointers are unchanged. A GP that is parked, or waiting for a main job, or a breakpoint low half
// still to apply: written held as before. R2_GP_RUN_NOSTOP=0 undoes it (s_runNoStop).
bool s_runNoStop = true;
std::atomic<u32> s_parkReason{PARK_WP};  // (before the first kick: a burst may start it)
u32 s_gpChunk = 4096;                     // R2_GP_CHUNK
int s_gpSpin = 3000;                      // R2_GP_SPIN: pause loops at the write pointer before parking (~100 us)
// (clang's __atomic builtins on the plain variable: std::atomic_ref is missing from older libc++)
inline u32 cpWpShared(int order = __ATOMIC_ACQUIRE) { return __atomic_load_n(&s_cpWp, order); }
// The breakpoint and CP_CR as the GP thread reads them (a breakpoint write may store them while it
// runs: gpCpWriteAhead)
inline u32 cpBpShared(int order = __ATOMIC_RELAXED) { return __atomic_load_n(&s_cpBp, order); }
inline u16 cpCrShared(int order = __ATOMIC_RELAXED) { return __atomic_load_n(&s_cpCr, order); }

// Level 2: what the game thread's CP reads see (gxCpRead), published by the owner of the CP read
// side after the renderer caught up: the GP thread when it parks, the game thread after its own
// changes (register writes, a run that only found the breakpoint, a state load). In lockstep
// they always equal the live values.
std::atomic<u32> s_visRp{0};
std::atomic<bool> s_visBpHit{false};
void gpPublish() {
    s_visRp.store(s_cpRp, std::memory_order_relaxed);
    s_visBpHit.store(s_bpHit, std::memory_order_release);
}

// Level 2 mail: GP thread -> game thread, single producer, single consumer, in order.
struct Mail {
    u8 kind;
    u16 token;
};
constexpr u32 kMail = 1024;
Mail s_mail[kMail];
std::atomic<u32> s_mailHead{0}, s_mailTail{0};  // head: the GP thread's, tail: the game thread's
bool gpMailing() { return s_gpMode >= 2 && t_onGp; }
void gpPost(u8 kind, u16 token) {
    const u32 h = s_mailHead.load(std::memory_order_relaxed);
    if (h - s_mailTail.load(std::memory_order_acquire) >= kMail) {  // full: the game thread serves it first
        static int n = 0;
        if (n++ < 4) logf("gx", "GP: mail queue full (%u), served from a main job", kMail);
        gpOnMain(gpServiceMail);
    }
    s_mail[h % kMail] = {kind, token};
    // (sequentially consistent: the safepoint's clear-then-check, threads.cpp, relies on the head
    // being stored before wakeGuest's raise; release alone would let a later check miss both)
    s_mailHead.store(h + 1, std::memory_order_seq_cst);
    // Level 3: the game thread runs meanwhile. It sees the mail at its next safepoint, which it
    // only reaches with g_irqPending raised; wakeGuest does that and ends an idle wait
    // (idleWait's waitGuest), so the wait ends when the GP has something for the game.
    if (s_gpMode >= 3) wakeGuest();
}

// One step of a spin wait, about as long on arm64 as on x86-64: the spin counts (gpAwait's 4000,
// R2_GP_SPIN's 3000 "~100 us") were chosen with x86's pause, which takes tens of cycles. arm64's
// yield is a no-op on most cores (a spin of a few microseconds: the GP thread would park, and need
// a futex wake, about ten times as often); isb takes about as long as a pause and touches nothing
// (what Rust's spin_loop hint and others use there). Not wfe: in user mode it can sleep until the
// kernel's event stream ticks (100 us or more), far too long for a handoff.
inline void gpRelax() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("isb");
#endif
}
// Until s_gpState is no longer `seen`: a short spin (a handoff usually comes back within
// microseconds), then a real wait.
u32 gpAwait(u32 seen) {
    for (int i = 0; i < 4000; i++) {
        const u32 s = s_gpState.load(std::memory_order_acquire);
        if (s != seen) return s;
        gpRelax();
    }
    for (;;) {
        const u32 s = s_gpState.load(std::memory_order_acquire);
        if (s != seen) return s;
        s_gpState.wait(seen, std::memory_order_acquire);
    }
}
// order: release hands the state over; gpOnMain's GP_JOB is sequentially consistent (the
// safepoint's clear-then-check, threads.cpp: the job must be visible before its wake).
void gpSet(u32 s, std::memory_order order = std::memory_order_release) {
    s_gpState.store(s, order);
    s_gpState.notify_all();
}
void cpRunLocal();
bool gpRunOverlap();
void gpViCheck();
int SDLCALL gpThreadMain(void*) {
    t_onGp = true;
    profilerGpThread();  // (R2_PROFILE_THREAD=gp|both: its handle for the sampler; nothing otherwise)
    for (;;) {
        u32 s = s_gpState.load(std::memory_order_acquire);
        while (s != GP_RUN) s = gpAwait(s);
        if (s_gpMode >= 3) {
            while (gpRunOverlap()) gpViCheck();  // (true: it started itself again at its park)
            continue;
        }
        cpRunLocal();
        if (s_gpMode >= 2) {  // park: the renderer catches up, then the progress is published
            if (s_parkHook) s_parkHook();
            gpPublish();
        }
        gpSet(GP_IDLE);
    }
    return 0;
}
// Started at the first stretch (the game thread). Its stack is as big as a guest fiber's, on
// which the bridge runs today (std::thread would give 1 MiB on Windows). Never joined: the
// process exits under it (main.cpp _exit), and what it waits on is trivially destructible.
bool gpStart() {
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, reinterpret_cast<void*>(&gpThreadMain));
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "GP");
    SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, Sint64(16) << 20);
    SDL_Thread* t = props ? SDL_CreateThreadWithProperties(props) : nullptr;
    if (props) SDL_DestroyProperties(props);
    if (!t) {
        logf("gx", "GP thread not started (%s): R2_PERF_GPTHREAD off", SDL_GetError());
        s_gpMode = 0;
        return false;
    }
    SDL_DetachThread(t);
    s_gpStarted = true;  // only once it runs: a failed start leaves s_gpMode 0 and the fifo local
    logf("gx", "GP thread started (R2_PERF_GPTHREAD=%d, %s)", s_gpMode, s_gpMode >= 3 ? "overlap" : "lockstep");
    return true;
}
void gpHandoff() {  // game thread
    if (s_gpMode == 0 || (!s_gpStarted && !gpStart())) {
        cpRunLocal();
        return;
    }
    const u64 t0 = gpTick();
    gpSet(GP_RUN);
    for (;;) {
        const u32 s = gpAwait(GP_RUN);  // GP_IDLE: done; GP_JOB: it asks for s_gpJob
        if (s == GP_IDLE) break;
        s_inJob = true;
        s_gpJob();
        s_inJob = false;
        gpSet(GP_RUN);
    }
    s_gpPerf.handoffTb += gpTick() - t0;
    if (s_gpMode >= 2) gpServiceMail();  // (lockstep: before the game thread goes on, as today's direct calls)
}

// Level 3: the read side is the GP thread's while it runs or is merely parked (it may start
// itself again); the game thread reads the live values only when it holds the GP (GP_STOP) or
// the thread does not exist yet, else the published ones. Below level 3: always live.
bool cpLiveOwned() {
    if (s_gpMode < 3 || t_onGp || !s_gpStarted) return true;
    return s_gpState.load(std::memory_order_acquire) == GP_STOP;
}
u32 cpReadPtr() { return cpLiveOwned() ? s_cpRp : s_visRp.load(std::memory_order_relaxed); }
bool cpBpHitNow() { return cpLiveOwned() ? s_bpHit : s_visBpHit.load(std::memory_order_acquire); }

// Bytes written but not yet read by the GP (it only lags behind a breakpoint).
u32 cpDistance() {
    const u32 size = s_cpEnd + 32 - s_cpBase;
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return 0;
    const u32 rp = cpReadPtr();
    return s_cpWp >= rp ? s_cpWp - rp : s_cpWp + size - rp;
}
// The watermark flags are live, as the hardware evaluates them: the SDK suspends the writing
// thread on overflow and resumes it on underflow.
bool cpOverflow() { return cpDistance() > s_cpHi; }
bool cpUnderflow() { return cpDistance() < s_cpLo; }

void cpUpdateIrq() {
    const bool on = (cpBpHitNow() && (s_cpCr & CR_BPINT)) || ((s_cpCr & CR_OVFINT) && cpOverflow()) ||
                    ((s_cpCr & CR_UNFINT) && cpUnderflow());
    piSetIrq(PI_CP, on);
}

// Feed the bytes between the CP read and write pointers to the command splitter. With the
// breakpoint enabled the GP stops when its read pointer reaches it (the game keeps one trailing
// its own write pointer and moves it from the breakpoint interrupt).
void cpRunLocal() {
    if (!(s_cpCr & CR_READ)) return;  // GP FIFO reading disabled
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return;
    int guard = 0;
    while (s_cpRp != s_cpWp && guard++ < 1000000) {
        if ((s_cpCr & CR_BP) && s_cpRp == s_cpBp) {
            if (!s_bpHit) {
                s_bpHit = true;
                if (gpMailing()) gpPost(MAIL_CPIRQ);
                else cpUpdateIrq();
            }
            break;
        }
        // contiguous run up to the write pointer or the end of the buffer
        u32 stop = s_cpWp > s_cpRp ? s_cpWp : s_cpEnd + 32;
        if ((s_cpCr & CR_BP) && s_cpBp > s_cpRp && s_cpBp < stop) stop = s_cpBp;
        const u32 n = stop - s_cpRp;
        const u8* src = physPtr(s_cpRp, n);
        if (!src) {
            logf("gx", "CP FIFO outside memory: rp %08X wp %08X", s_cpRp, s_cpWp);
            s_cpRp = s_cpWp;
            break;
        }
        s_cmd.insert(s_cmd.end(), src, src + n);
        (s_kickCause ? s_gpPerf.bytesBurst : s_gpPerf.bytesReg) += n;
        s_cpRp += n;
        if (s_cpRp >= s_cpEnd + 32) s_cpRp = s_cpBase;
    }
    size_t pos = 0;
    while (pos < s_cmd.size()) {
        const size_t len = cmdLength(&s_cmd[pos], s_cmd.size() - pos);
        if (!len || pos + len > s_cmd.size()) break;
        execute(&s_cmd[pos], len, 0);
        pos += len;
    }
    s_cmd.erase(s_cmd.begin(), s_cmd.begin() + ptrdiff_t(pos));
    if (gpMailing()) gpPost(MAIL_CPIRQ);
    else cpUpdateIrq();
}

// Will cpRunLocal fetch at least one byte? (If not it only does its bookkeeping - the breakpoint
// flag, the interrupt line - and never reaches execute(): that stays on the calling thread.)
bool cpHasWork() {
    if (!(s_cpCr & CR_READ) || !s_cpEnd || s_cpEnd <= s_cpBase) return false;
    if (s_cpRp == s_cpWp) return false;
    if ((s_cpCr & CR_BP) && s_cpRp == s_cpBp) return false;
    return true;
}
void cpRun(int cause = 0) {
    if (!cpHasWork()) {
        const size_t pending = s_cmd.size();
        cpRunLocal();
        // (cannot happen: a stretch leaves only an incomplete command behind. If it ever did,
        // the command ran here, on the game thread with the GP thread idle: still correct in
        // lockstep. Stage 2 must know.)
        if (s_gpMode && s_cmd.size() < pending) {
            static bool once = false;
            if (!once) once = true, logf("gx", "GP: leftover command run on the game thread");
        }
        if (s_gpMode >= 2 && !t_onGp) gpPublish();
        return;
    }
    s_kickCause = cause;
    (cause ? s_gpPerf.kicksBurst : s_gpPerf.kicksReg)++;
    const u64 t0 = gpTick();
    s_inStretch = true;
    if (s_gpMode >= 2 && !t_onGp) viSnapshot(s_viSnap);  // (state at the kick)
    if (s_gpMode >= 1 && !t_onGp) gpHandoff();  // (level 2: the GP thread published when it parked)
    else cpRunLocal();
    s_inStretch = false;
    s_gpPerf.execTb += gpTick() - t0;
}

u32 regPair(u32 lo, u32 hi) { return (u32(s_cpReg[hi / 2] & 0x3FF) << 16) | s_cpReg[lo / 2]; }

}  // namespace

GxStats& gxStats() { return s_stats; }
std::string gxFifoState() {
    char b[320];
    snprintf(b, sizeof b,
             "GP FIFO: base %08X end %08X read %08X write %08X (%u bytes unread), breakpoint %08X%s%s, CP_CR %04X "
             "(read %d, bp %d, bp irq %d, link %d), %zu bytes of a partial command\n",
             s_cpBase, s_cpEnd, s_cpRp, s_cpWp, cpDistance(), s_cpBp, (s_cpCr & CR_BP) ? " enabled" : " off",
             s_bpHit ? ", GP stopped there" : "", s_cpCr, s_cpCr & 1, (s_cpCr >> 1) & 1, (s_cpCr >> 5) & 1, (s_cpCr >> 4) & 1,
             s_cmd.size());
    return b;
}
void gxSetSink(GxSink sink) { s_sink = sink; }
void gxSetSyncHook(void (*hook)()) { s_syncHook = hook; }
void gxSetParkHook(void (*hook)()) { s_parkHook = hook; }
void gxInit() {
    s_log = envFlag("R2_GX_LOG");
    if (const char* v = getenv("R2_FIFO_LOG")) s_cmdLog = atoi(v);
    s_gpPerfOn = envFlag("R2_GP_PERF");
    if (s_gpPerfOn) logf("gx", "R2_GP_PERF=1: GP stretches timed (the bench CSV's gp_*_us columns)");
    // The mode: this system's default (gpThreadDefault), then the setting gp_thread (settings.ini,
    // and the launcher's "Graphics thread" row on Android, where there are no environment
    // variables to set), then R2_PERF_GPTHREAD. What decided it and what lowered it are logged below.
    std::string why = gpThreadDefault() ? "this system's default" : "this system's default: off";
    s_gpMode = gpThreadDefault();
    if (const int set = settings::get().gpThread; set >= 0) {
        s_gpMode = std::clamp(set, 0, 3);
        why = "the setting gp_thread=" + std::to_string(set);
    }
    if (const char* v = getenv("R2_PERF_GPTHREAD")) {
        s_gpMode = std::clamp(atoi(v), 0, 3);  // (1-2 lockstep, 3 overlap)
        why = std::string("R2_PERF_GPTHREAD=") + v;
    }
    const int asked = s_gpMode;
    if (s_gpMode >= 3 && std::thread::hardware_concurrency() < 4) {
        s_gpMode = 2;  // (the GP thread would compete with the game thread, Aurora's and the audio's)
        logf("gx", "graphics thread mode 3 needs 4 hardware threads (%u here): level 2", std::thread::hardware_concurrency());
        why += "; lowered from 3: fewer than 4 hardware threads";
    }
    if (const char* v = getenv("R2_GP_CHUNK")) s_gpChunk = std::clamp<u32>(u32(atoi(v)), 32, 1u << 20);
    if (const char* v = getenv("R2_GP_SPIN")) s_gpSpin = std::clamp(atoi(v), 0, 1000000);
    if (const char* v = getenv("R2_GP_READ_SETTLE")) s_readSettle = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_STOP_AT_BP")) s_stopAtBp = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_PTR_SETTLE")) s_ptrSettle = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_VI_REFRESH")) s_viRefresh = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_SAVE_SETTLE")) s_saveSettle = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_BP_NOSTOP")) s_bpNoStop = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_BP_AHEAD")) s_bpAhead = atoi(v) != 0;
    if (const char* v = getenv("R2_GP_RUN_NOSTOP")) s_runNoStop = atoi(v) != 0;
    if (s_gpMode >= 3 && !s_stopAtBp) logf("gx", "R2_GP_STOP_AT_BP=0: a GP stopped at its breakpoint does not note the hit");
    if (s_gpMode >= 3 && !s_readSettle) logf("gx", "R2_GP_READ_SETTLE=0: read pointer reads do not wait for the GP thread");
    if (s_gpMode >= 3 && !s_bpNoStop) logf("gx", "R2_GP_BP_NOSTOP=0: every CP register write's gpResume kicks the GP");
    if (s_gpMode >= 3 && !s_bpAhead) logf("gx", "R2_GP_BP_AHEAD=0: breakpoint writes stop a running GP");
    if (s_gpMode >= 3 && !s_runNoStop) logf("gx", "R2_GP_RUN_NOSTOP=0: link, interrupt enable and CP_CLEAR writes stop a running GP");
    if (s_gpMode >= 3 && !s_saveSettle) logf("gx", "R2_GP_SAVE_SETTLE=0: state saves hold the GP where it is");
    if (s_gpMode >= 3 && !s_viRefresh) logf("gx", "R2_GP_VI_REFRESH=0: a GP going on at the write pointer keeps its kick's VI snapshot");
    if (s_gpMode >= 3 && !s_ptrSettle) logf("gx", "R2_GP_PTR_SETTLE=0: FIFO pointer writes do not wait for the GP thread");
    if (s_gpMode && g_heapCheck) {
        s_gpMode = 0;  // (heapCheckAfterWrite only sees the game thread's writes into guest memory)
        logf("gx", "R2_PERF_GPTHREAD off: R2_HEAP_CHECK is set");
        why += "; off: R2_HEAP_CHECK is set";
    }
    // One line that says which mode runs and why (every system, every mode: the line to look for in
    // a tester's log; "asked" differs from the mode only when something lowered it)
    logf("gx", "graphics thread: mode %d (%s), asked %d by %s; %u hardware threads, %s", s_gpMode,
         s_gpMode >= 3 ? "on: the GP runs beside the game" : s_gpMode ? "lockstep: test only" : "off: the GP runs on the game thread",
         asked, why.c_str(), std::thread::hardware_concurrency(),
#if defined(__aarch64__)
         "arm64"
#elif defined(__x86_64__) || defined(_M_X64)
         "x86-64"
#else
         "other CPU"
#endif
    );
    if (s_gpMode < 3) s_bpAhead = false, s_runNoStop = false;  // (level 3 only)
    g_gpAssert = s_gpMode >= 2 && envFlag("R2_GP_ASSERT");
    if (g_gpAssert) logf("gx", "R2_GP_ASSERT=1: bridge entries check that they own the bridge");
    if (s_gpMode >= 3) logf("gx", "R2_PERF_GPTHREAD=3: the GP runs on its own thread, beside the game (chunk %u, spin %d)", s_gpChunk, s_gpSpin);
    else if (s_gpMode) logf("gx", "R2_PERF_GPTHREAD=%d: the GP runs on its own thread, in lockstep%s", s_gpMode,
                       s_gpMode >= 2 ? ", with the stage 2 protocol" : "");
}

int gpThreadMode() { return s_gpMode; }
// Windows: on since the Dec 6 playtest (the Deck waits for a tester's log). Android: off until an
// arm64 phone test passes (never run there; the Dec 9 review of what the two threads share found
// one place that leaned on x86's memory ordering, the safepoint's look at the mail, and fixed it).
// Testers turn it on with the setting gp_thread=3 or Android's launcher row.
int gpThreadDefault() {
#if defined(_WIN32)
    return 3;
#else
    return 0;
#endif
}
bool gpOnGpThread() { return t_onGp; }

bool g_gpAssert = false;
void gpAssertFail(const char* entry, bool mainOnly) {
    const bool own = mainOnly ? !t_onGp : t_onGp || !s_gpStarted || s_gpDepth > 0 || s_inJob;
    if (own) return;
    static std::atomic<u32> total{0};
    static const char* seen[64] = {};
    static u32 counts[64] = {};
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;  // (both threads may get here at stage 3)
    while (busy.test_and_set(std::memory_order_acquire)) gpRelax();
    u32 i = 0;
    while (i < 64 && seen[i] && seen[i] != entry && strcmp(seen[i], entry) != 0) i++;
    u32 n = 0;
    if (i < 64) {
        if (!seen[i]) seen[i] = entry;
        n = ++counts[i];
    }
    busy.clear(std::memory_order_release);
    if (n <= 3 || (n & (n - 1)) == 0)  // the first three, then at powers of two
        logf("gx", "GP assert: %s on the %s thread without %s (time %u)%s", entry, t_onGp ? "GP" : "game",
             mainOnly ? "being the main thread" : "owning the bridge", n,
             total.fetch_add(1) == 0 ? "; R2_GP_ASSERT lists each entry that ran outside gpStop/gpResume" : "");
}

const ViSnap* gpViSnapshot() { return s_gpMode >= 2 ? &s_viSnap : nullptr; }
bool gpMailPending() {
    // (head and state sequentially consistent: the safepoint's check after its clear must not see
    // an older value than the wake it may have erased; a plain load on x86)
    return s_mailHead.load(std::memory_order_seq_cst) != s_mailTail.load(std::memory_order_relaxed) ||
           (s_gpMode >= 3 && s_gpState.load(std::memory_order_seq_cst) == GP_JOB);
}
bool gpBusy() {
    if (s_gpMode < 3) return false;
    const u32 s = s_gpState.load(std::memory_order_relaxed);
    return s == GP_RUN || s == GP_JOB;
}
void gpServiceJob() {  // level 3, game thread: the job the GP thread waits for
    if (t_onGp || s_inJob || s_gpState.load(std::memory_order_acquire) != GP_JOB) return;
    const u64 t0 = gpTick();
    s_inJob = true;
    s_gpJob();
    s_inJob = false;
    s_gpPerf.jobMainTb += gpTick() - t0;  // (game thread; GpPerf::jobTb is the GP thread's wait for it)
    gpSet(GP_RUN);
}
void gpServiceMail() {
    if (s_gpMode >= 3) gpServiceJob();  // (a frame's begin or end: the GP thread waits for it)
    u32 t = s_mailTail.load(std::memory_order_relaxed);
    for (;;) {
        const u32 h = s_mailHead.load(std::memory_order_acquire);
        if (t == h) break;
        for (; t != h; t++) {
            const Mail m = s_mail[t % kMail];
            switch (m.kind) {
            case MAIL_FINISH: peFinish(); break;
            case MAIL_TOKEN: peToken(m.token, false); break;
            case MAIL_TOKEN_IRQ: peToken(m.token, true); break;
            case MAIL_CPIRQ: cpUpdateIrq(); break;
            }
        }
        s_mailTail.store(t, std::memory_order_release);
    }
}

namespace {
// --- level 3 ------------------------------------------------------------------------------
// GP thread: at most s_gpChunk bytes from the read pointer toward the breakpoint or `wp`.
u32 cpFetchChunk(u32 wp) {
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return 0;
    u32 got = 0;
    u16 cr = cpCrShared();
    u32 bp = cpBpShared();
    while (s_cpRp != wp && got < s_gpChunk) {
        if (!(cr & CR_READ)) break;
        if ((cr & CR_BP) && s_cpRp == bp) break;
        u32 stop = wp > s_cpRp ? wp : s_cpEnd + 32;
        if ((cr & CR_BP) && bp > s_cpRp && bp < stop) stop = bp;
        const u32 n = std::min(stop - s_cpRp, s_gpChunk - got);
        if (s_bpAhead) {  // claim the run, then see whether the breakpoint moved meanwhile (gpCpWriteAhead)
            const u32 claim = s_cpRp + n >= s_cpEnd + 32 ? s_cpBase : s_cpRp + n;
            __atomic_store_n(&s_gpClaim, claim, __ATOMIC_SEQ_CST);
            const u16 cr2 = cpCrShared(__ATOMIC_SEQ_CST);
            const u32 bp2 = cpBpShared(__ATOMIC_SEQ_CST);
            if (cr2 != cr || bp2 != bp) {
                cr = cr2, bp = bp2;
                continue;
            }
        }
        const u8* src = physPtr(s_cpRp, n);
        if (!src) {
            logf("gx", "CP FIFO outside memory: rp %08X wp %08X", s_cpRp, wp);
            s_cpRp = wp;
            break;
        }
        s_cmd.insert(s_cmd.end(), src, src + n);
        (s_kickCause ? s_gpPerf.bytesBurst : s_gpPerf.bytesReg) += n;
        s_cpRp += n;
        got += n;
        if (s_cpRp >= s_cpEnd + 32) s_cpRp = s_cpBase;
    }
    return got;
}
void cpExecuteFetched() {  // (cpRunLocal's tail)
    size_t pos = 0;
    while (pos < s_cmd.size()) {
        const size_t len = cmdLength(&s_cmd[pos], s_cmd.size() - pos);
        if (!len || pos + len > s_cmd.size()) break;
        execute(&s_cmd[pos], len, 0);
        pos += len;
    }
    s_cmd.erase(s_cmd.begin(), s_cmd.begin() + ptrdiff_t(pos));
}
// Why a GP that has nothing to fetch stopped (the owner of the read side calls it).
u32 cpParkReason() {
    const u16 cr = cpCrShared(__ATOMIC_SEQ_CST);
    if (!(cr & CR_READ) || !s_cpEnd || s_cpEnd <= s_cpBase) return PARK_OFF;
    if ((cr & CR_BP) && s_cpRp == cpBpShared(__ATOMIC_SEQ_CST)) return PARK_BP;
    return PARK_WP;
}

// GP thread, level 3: it goes on at the write pointer by itself, with bytes the game wrote after
// the kick that took s_viSnap. Below level 3 those ran at their burst, with the VI as it was
// then; if the VI changed since the snapshot (a video mode switch, a cinematic skip), the main
// thread takes a new one before they run (a job, served at its next safepoint). Rare: frames
// usually come as one kick behind the breakpoint. Call after the new write pointer was seen
// (acquire): a change made before the bursts is then seen too.
void gpViRefreshJob() {
    gpTakeViSnap();
    static int n = 0;
    if (n++ < 8) logf("gx", "GP: VI snapshot taken again at the write pointer (%u lines, retrace %u)", s_viSnap.lines, s_viSnap.retraces);
}
void gpViCheck() {
    if (s_viRefresh && s_viGen.load(std::memory_order_relaxed) != s_snapGen) [[unlikely]] gpOnMain(gpViRefreshJob);
}

// GP thread, state GP_RUN: run until there is nothing more or a stop is asked for, then park:
// the renderer catches up, the progress is published, the CP's line is mailed. True if it
// started itself again at once (bytes arrived while it parked at the write pointer).
bool gpRunOverlap() {
    const u64 t0 = gpTick();
    u32 reason = PARK_NONE;
    for (;;) {
        if (s_stopReq.load(std::memory_order_acquire)) {
            reason = PARK_STOP;
            // Asked to stop just as it reached the breakpoint (the chunk before ended there):
            // it parks at the breakpoint, as it would have a moment later. Left as a plain
            // stop, the hit was only noted if the holder's gpResume ran the CP's bookkeeping
            // (a write that kicks); after a peek or a CP_CLEAR write the GP stayed parked at
            // the breakpoint with the flag down and no interrupt (R2_GP_STOP_AT_BP=0: as before).
            if (s_stopAtBp && cpParkReason() == PARK_BP) {
                reason = PARK_BP;
                s_bpHit = true;  // (the line goes up with the CPIRQ mail below)
                if (s_bpAhead) s_gpBpPark.store(true, std::memory_order_relaxed);  // (held: no writer runs)
            }
            break;
        }
        const u32 got = cpFetchChunk(cpWpShared());
        cpExecuteFetched();
        if (got) continue;
        reason = cpParkReason();
        if (reason == PARK_BP) {
            if (s_bpAhead) {  // (a breakpoint write may be moving it: tell it, then look again)
                s_gpBpPark.store(true, std::memory_order_seq_cst);
                if (cpParkReason() != PARK_BP) {
                    s_gpBpPark.store(false, std::memory_order_relaxed);
                    continue;
                }
            }
            s_bpHit = true;  // (the line goes up with the CPIRQ mail below)
            break;
        }
        if (reason != PARK_WP) break;
        bool more = false;  // at the write pointer: the next bursts usually come within microseconds
        for (int i = 0; i < s_gpSpin && !more; i++) {
            if (s_settleReq.load(std::memory_order_relaxed)) break;  // (gpSettle waits for the park)
            gpRelax();
            more = cpWpShared(__ATOMIC_RELAXED) != s_cpRp || s_stopReq.load(std::memory_order_relaxed);
        }
        if (!more) break;
        if (cpWpShared() != s_cpRp) gpViCheck();  // (bursts during the spin: written after the kick)
    }
    if (s_parkHook) s_parkHook();  // (gpSync: Aurora has caught up before the game hears of it)
    gpPublish();
    gpPost(MAIL_CPIRQ);
    s_gpPerf.execTb += gpTick() - t0;
    s_parkReason.store(reason, std::memory_order_relaxed);
    // Parked. The write pointer is read after the state is stored, and burst() reads the state
    // after it stored the write pointer (both sequentially consistent): one of the two sees the
    // other, so no burst is lost. Whoever moves GP_IDLE on first owns the next run.
    s_gpState.store(GP_IDLE, std::memory_order_seq_cst);
    s_gpState.notify_all();
    if (reason == PARK_WP && cpWpShared(__ATOMIC_SEQ_CST) != s_cpRp) {
        u32 e = GP_IDLE;
        if (s_gpState.compare_exchange_strong(e, GP_RUN, std::memory_order_acq_rel)) return true;
    }
    return false;
}

// Level 3, game thread, holding the GP (GP_STOP): start it if there is work (the state at the
// kick snapshotted first), else leave it parked with the reason a burst or a write looks at.
void gpKickHeld(int cause) {
    if (cpHasWork()) {
        if (s_gpMode == 0 || (!s_gpStarted && !gpStart())) {  // (the mode dropped to 0: today's path)
            s_gpState.store(GP_IDLE, std::memory_order_release);
            cpRun(cause);
            return;
        }
        s_kickCause = cause;
        (cause ? s_gpPerf.kicksBurst : s_gpPerf.kicksReg)++;
        gpTakeViSnap();
        s_parkReason.store(PARK_NONE, std::memory_order_relaxed);
        s_gpClaim = s_cpRp;  // (gpCpWriteAhead: handed over by gpSet's release)
        s_gpBpPark.store(false, std::memory_order_relaxed);
        gpSet(GP_RUN);
        return;
    }
    s_parkReason.store(cpParkReason(), std::memory_order_relaxed);
    gpSet(GP_IDLE);
}
// Level 3, game thread: hold the GP parked (GP_STOP), serving its main jobs while it finishes
// a chunk. Counted as a wait only if it was running.
void gpHold() {
    const u64 t0 = gpTick();
    bool waited = false;
    for (;;) {
        u32 s = s_gpState.load(std::memory_order_acquire);
        if (s == GP_IDLE) {
            if (s_gpState.compare_exchange_strong(s, GP_STOP, std::memory_order_acq_rel)) break;
            continue;
        }
        if (s == GP_JOB) {
            gpServiceJob();
            continue;
        }
        if (s == GP_STOP) {  // (cannot happen: only this thread holds it)
            static bool once = false;
            if (!once) once = true, logf("gx", "GP: gpStop found the GP already held");
            break;
        }
        waited = true;
        s_stopReq.store(true, std::memory_order_release);
        gpAwait(GP_RUN);
    }
    s_stopReq.store(false, std::memory_order_relaxed);
    if (waited) {
        s_gpPerf.waitTb += gpTick() - t0;
        s_gpPerf.stopsWaited++;
        s_gpPerf.stopsHold++;
        if (s_holdCpw) s_gpPerf.stopsHoldCpw++;
        gpServiceMail();  // (what it posted up to its park, before the game thread acts)
    }
}

// Level 3, game thread: the game reads the GP's read pointer or the read-write distance. Below
// level 3 the GP has by then run as far as it can (to the write pointer, to the breakpoint, or
// reading is off), so the value is exact. Here the GP thread may still be running, or may not
// have seen the last burst yet, and the published read pointer is the one of its last park.
// The SDK keeps what it reads: GXSaveCPUFifo flushes (32 NOPs, one burst) and stores the read
// pointer in the FIFO object, and the next GXSetGPFifo with that object writes it back.
// Rebel Strike's FIFO switch (0x7F3B7528) saved the boot FIFO 32 bytes short that way, and the
// switch back about 8 s later (leaving the title screen) made the GP read those 32 bytes
// again, from memory the game had given to its virtual memory meanwhile: an unknown opcode or
// a bogus draw that swallowed every later command, the draw dones with it (the stage 3 freeze,
// December 3). So: wait until the GP is parked with nothing left to fetch, serving its main
// jobs meanwhile (as gpHold), and publish. Usually it is parked already and this costs a CAS.
void gpSettle() {
    if (t_onGp || !s_gpStarted || s_gpDepth > 0 || s_inJob) return;  // (held or on the GP side: live values)
    const u64 t0 = gpTick();
    bool waited = false;
    for (;;) {
        u32 s = s_gpState.load(std::memory_order_acquire);
        if (s == GP_IDLE) {
            if (!s_gpState.compare_exchange_strong(s, GP_STOP, std::memory_order_acq_rel)) continue;
            const bool work = cpHasWork();  // (parked for a stop, or a burst it has not started on)
            if (!work) gpPublish();
            gpKickHeld(0);  // runs on, or parks with the reason
            if (!work) break;
            waited = true;
            continue;
        }
        if (s == GP_JOB) {
            gpServiceJob();
            continue;
        }
        if (s == GP_STOP) break;  // (cannot happen: only this thread holds it, and s_gpDepth is 0)
        waited = true;
        s_settleReq.store(true, std::memory_order_release);
        gpAwait(GP_RUN);
    }
    s_settleReq.store(false, std::memory_order_relaxed);
    if (waited) {
        s_gpPerf.waitTb += gpTick() - t0;
        s_gpPerf.stopsWaited++;
        s_gpPerf.stopsSettle++;
        gpServiceMail();  // (what it posted up to its park: below level 3 that came before the read)
    }
}

// Level 3, game thread, holding the GP (the outermost gpStop, GP_STOP): let it fetch and execute
// everything up to the breakpoint or the write pointer as it would under CP_CR `cr`, then hold
// it again; its jobs and mail are served meanwhile. Nothing to do (no wait) when it has nothing
// left to fetch, which is the usual case: the game waits for the GP to go idle before it moves
// the GP FIFO.
void gpSettleHeld(u16 cr) {
    if (!s_gpStarted || s_gpDepth != 1 || s_inJob || s_gpState.load(std::memory_order_acquire) != GP_STOP) return;
    const u16 cur = s_cpCr;
    s_cpCr = cr;  // (the GP thread reads it while it runs: handed over by gpSet's release)
    if (!cpHasWork()) {
        s_cpCr = cur;
        return;
    }
    const u64 t0 = gpTick();
    const u32 from = s_cpRp;
    s_settleReq.store(true, std::memory_order_relaxed);  // (no spin at the write pointer)
    s_parkReason.store(PARK_NONE, std::memory_order_relaxed);
    s_gpClaim = s_cpRp;
    s_gpBpPark.store(false, std::memory_order_relaxed);
    gpSet(GP_RUN);  // (the VI snapshot is the one this gpStop took)
    for (;;) {
        u32 s = gpAwait(GP_RUN);
        if (s == GP_JOB) {
            gpServiceJob();
            continue;
        }
        if (s == GP_IDLE) {  // parked: hold it again (nothing else starts it: bursts are this thread's)
            if (s_gpState.compare_exchange_strong(s, GP_STOP, std::memory_order_acq_rel)) break;
            continue;
        }
        break;  // (GP_STOP: cannot happen, only this thread holds it)
    }
    s_settleReq.store(false, std::memory_order_relaxed);
    s_cpCr = cur;
    s_gpPerf.waitTb += gpTick() - t0;
    s_gpPerf.stopsWaited++;
    s_gpPerf.stopsSettleHeld++;
    gpServiceMail();  // (its fences and the CP's line, before the write goes on)
    static int n = 0;
    if (n++ < 8)
        logf("gx", "GP: FIFO pointer write found the GP %s short: fetched %08X..%08X first", cr != cur ? "cut" : "stopped", from, s_cpRp);
}

// Level 3, gxCpWrite under its bracket, before the write: a FIFO pointer write (base, end,
// write or read pointer: GXSetGPFifo) drops whatever the GP has not fetched yet - the read
// pointer write moves it and clears the partial command, base and end change where it wraps.
// Below level 3 the GP had run to its breakpoint or write pointer before any write, so nothing
// was dropped; here a gpStop may hold it short (the stage 3 freeze's last open case). The read
// disable GXSetGPFifo begins with is only noted (s_cutCr): every frame's GXEnableBreakPt does
// the same and then reads on, where the GP simply goes on.
void gpCpWriteSettle(u32 off, u16 v) {
    if (off == 0x02) {
        if (v & CR_READ) s_cutCr = 0;  // (reading on again: the GP goes on from where it was)
        else if ((s_cpCr & CR_READ) && cpHasWork()) s_cutCr = s_cpCr;
        return;
    }
    if (!((off >= 0x20 && off <= 0x26) || (off >= 0x34 && off <= 0x3A))) return;
    const u16 cr = s_cutCr ? s_cutCr : s_cpCr;
    s_cutCr = 0;
    gpSettleHeld(cr);
}
}  // namespace

// Level 3, game thread, before a state is saved (savestate.cpp service): the GP runs on to its
// breakpoint or write pointer and parks there, serving its jobs and mail, as it stands at every
// safepoint below level 3. Without it a save could catch the GP held short (gpStop stops it
// between two chunks): the state then has a read pointer behind the work the game already
// handed over, which only a kick at level 3 takes up again; loaded at level 0-2 nothing fetches
// it until the game's next burst or CP write, and a game waiting for a draw done in those bytes
// waits for ever. Also a read disable that cut the GP short (s_cutCr), which the state does not
// keep. R2_GP_SAVE_SETTLE=0 undoes it (s_saveSettle).
void gpSettleForSave() {
    if (s_gpMode < 3 || !s_saveSettle || t_onGp || s_inJob || s_gpDepth > 0 || !s_gpStarted) return;
    gpSettle();
    if (s_cutCr) {
        const u16 cr = s_cutCr;
        s_cutCr = 0;
        gpStop();
        gpSettleHeld(cr);
        gpResume();  // (reading is off: it stays parked)
    }
}

void gpStop() {
    if (s_gpMode < 2 || t_onGp) return;  // (the GP thread owns the bridge while it runs)
    if (s_gpMode >= 3) {
        if (s_gpDepth++ || s_inJob) return;
        if (s_gpStarted) gpHold();
        else s_gpState.store(GP_STOP, std::memory_order_relaxed);  // (no thread yet: nothing to wait for)
        gpTakeViSnap();
        return;
    }
    // (lockstep: the GP thread is parked whenever this thread runs; nothing to wait for)
    if (s_gpDepth++ == 0 && !s_inJob && !t_onGp) viSnapshot(s_viSnap);  // (bridge work under the bracket)
}
void gpResume() {
    if (s_gpMode < 2 || t_onGp) return;
    if (s_gpDepth <= 0) {
        static int n = 0;
        if (n++ < 4) logf("gx", "GP: gpResume without gpStop");
        return;
    }
    if (--s_gpDepth || s_inJob) return;
    if (s_gpMode >= 3) {  // held (GP_STOP): publish what the writes changed, then kick or park
        const bool pending = s_runPending, noKick = s_noKick;
        s_runPending = false;
        s_noKick = false;
        if (!cpHasWork() && pending) cpRunLocal();  // (bookkeeping only: the breakpoint flag, the line)
        gpPublish();
        if (noKick) {  // (R2_GP_BP_NOSTOP: the completing write kicks; a burst may start it first)
            if (cpHasWork()) s_gpPerf.kicksSkipped++;
            s_parkReason.store(cpParkReason(), std::memory_order_relaxed);
            gpSet(GP_IDLE);
            return;
        }
        gpKickHeld(0);
        return;
    }
    if (s_runPending) {
        s_runPending = false;
        cpRun();
    }
    gpPublish();  // (what the writes changed: read pointer, breakpoint flag)
}

bool gpPerfTimers() { return s_gpPerfOn; }
void gpViChanged() {
    if (s_gpMode >= 3) s_viGen.fetch_add(1, std::memory_order_relaxed);  // (game thread; ordered by the bursts' stores)
}
void gpOnMain(void (*fn)()) {
    const u64 t0 = gpTick();
    if (!t_onGp) {
        fn();
    } else {  // the game thread waits in gpHandoff (level 3: or runs; it serves the job at its next
              // safepoint or while it waits in gpStop) - it runs the job and sets GP_RUN
        s_gpJob = fn;
        gpSet(GP_JOB, std::memory_order_seq_cst);  // (before wakeGuest's raise: threads.cpp safepoint)
        if (s_gpMode >= 3) wakeGuest();
        gpAwait(GP_JOB);
    }
    s_gpPerf.jobTb += gpTick() - t0;
    s_gpPerf.jobs++;
}
u64 gpTick() {
    if (!s_gpPerfOn) return 0;
#if defined(__x86_64__) || defined(_M_X64)
    return __builtin_ia32_rdtsc();
#else
    return tbHostNow();
#endif
}
void gpPerfSync(u64 ticks) {
    if (s_gpMode >= 3 ? t_onGp : s_inStretch) {  // (level 3: the GP thread's are inside its runs)
        s_gpPerf.syncTb += ticks;
        s_gpPerf.syncs++;
    } else {
        s_gpPerf.readSyncTb += ticks;
        s_gpPerf.readSyncs++;
    }
}
// Timer fields come back in time-base units: ticks scaled by the host time base that passed
// between two takes (tbHostNow: tbNow jumps with the idle skip).
GpPerf gpPerfTake() {
    GpPerf p = s_gpPerf;
    s_gpPerf = GpPerf{};
    const u64 tick = gpTick(), tb = tbHostNow();
    if (s_gpPerfOn && s_perfTick0 && tick > s_perfTick0 && tb > s_perfTb0) {
        const double k = double(tb - s_perfTb0) / double(tick - s_perfTick0);
        for (u64* f : {&p.execTb, &p.syncTb, &p.jobTb, &p.handoffTb, &p.readSyncTb, &p.waitTb, &p.jobMainTb}) *f = u64(double(*f) * k);
    } else {
        p.execTb = p.syncTb = p.jobTb = p.handoffTb = p.readSyncTb = p.waitTb = p.jobMainTb = 0;
    }
    s_perfTick0 = tick, s_perfTb0 = tb;
    return p;
}

// --- gather pipe ------------------------------------------------------------------------
// The CPU's write-gather buffer: memory sees 32-byte bursts (the SDK pads with NOPs to flush).
namespace {
u8 s_gp[64];
u32 s_gpLen = 0;

void burst() {
    const u32 wp = s_piWp & 0x03FFFFE0;
    u8* dst = physPtr(wp, 32);
    if (!dst || !s_piEnd) {
        static int n = 0;
        if (n++ < 8) logf("gx", "gather pipe burst lost: no CPU FIFO (base %08X end %08X wp %08X)", s_piBase, s_piEnd, s_piWp);
        return;
    }
    memcpy(dst, s_gp, 32);
    u32 nwp = wp + 32;
    u32 wrap = s_piWp & 0x20000000u;
    if (nwp >= s_piEnd + 32) {  // past the end of the buffer: wrap
        nwp = s_piBase;
        wrap ^= 0x20000000u;
    }
    s_piWp = nwp | wrap;
    if ((s_cpCr & CR_LINK) && s_gpMode >= 3) {  // level 3: the GP thread may be reading
        u32 cwp = s_cpWp + 32;
        if (cwp >= s_cpEnd + 32) cwp = s_cpBase;
        __atomic_store_n(&s_cpWp, cwp, __ATOMIC_SEQ_CST);  // (after the bytes; see gpRunOverlap's park)
        if (s_gpState.load(std::memory_order_seq_cst) == GP_IDLE &&
            s_parkReason.load(std::memory_order_relaxed) == PARK_WP) [[unlikely]] {
            u32 e = GP_IDLE;  // parked at the write pointer: wake it (unless it started itself)
            if (s_gpState.compare_exchange_strong(e, GP_STOP, std::memory_order_acq_rel)) gpKickHeld(1);
        }
        cpUpdateIrq();  // watermarks, from the published read pointer
        return;
    }
    if (s_cpCr & CR_LINK) {  // linked: each burst also advances the GP's write pointer
        s_cpWp += 32;
        if (s_cpWp >= s_cpEnd + 32) s_cpWp = s_cpBase;
        cpRun(1);
        cpUpdateIrq();  // watermarks (cpRun returns early while reading is off)
    }
}
}  // namespace

void gxFifoWrite(u32 v, int size) {
    s_stats.bytes += u32(size);
    u8* d = s_gp + s_gpLen;  // big-endian into the pipe (s_gp has room past 32 bytes)
    if (size == 4) {
        const u32 b = __builtin_bswap32(v);
        memcpy(d, &b, 4);
    } else if (size == 2) {
        const u16 b = __builtin_bswap16(u16(v));
        memcpy(d, &b, 2);
    } else {
        *d = u8(v);
    }
    s_gpLen += u32(size);
    if (s_gpLen >= 32) {
        burst();
        s_gpLen -= 32;
        if (s_gpLen) memcpy(s_gp, s_gp + 32, s_gpLen);
    }
}

void gxFlushGatherPipe() {
    if (!s_gpLen) return;
    memset(s_gp + s_gpLen, 0, 32 - s_gpLen);  // NOPs
    s_gpLen = 0;
    burst();
}

void gxResetGatherPipe() {
    static int n = 0;
    if (s_gpLen && n++ < 16) {
        char b[100] = {};
        for (u32 i = 0; i < s_gpLen && i < 32; i++) snprintf(b + 3 * i, 4, "%02X ", s_gp[i]);
        logf("gx", "gather pipe reset with %u bytes pending: %s", s_gpLen, b);
    }
    s_gpLen = 0;
}

// --- PI FIFO registers (0xCC00300C..0x14) ---------------------------------------------------
u32 gxPiRead(u32 off) {
    switch (off) {
    case 0x0C: return s_piBase;
    case 0x10: return s_piEnd;
    case 0x14: return s_piWp;
    default: return 0;
    }
}
bool fifoLog() {
    static const bool on = envFlag("R2_FIFO_LOG");
    return on;
}

void gxPiWrite(u32 off, u32 v) {
    if (fifoLog()) logf("fifo", "PI %02X = %08X (gp pending %u)", off, v, s_gpLen);
    switch (off) {
    case 0x0C: s_piBase = v & 0x03FFFFE0; break;
    // Battle of Hoth records display lists with base 0, end 0x04000000 (past all memory: no wrap)
    // and the write pointer at the list; masked to 26 bits that end read as 0, "no FIFO", and
    // every burst of the list was dropped. (Dolphin keeps all bits of these registers.)
    case 0x10: s_piEnd = v & 0x07FFFFE0; break;
    case 0x14: s_piWp = v & 0x23FFFFE0; break;
    case 0x18:  // FIFO reset: the write pointer goes back to the base
        if (v & 1) s_piWp = s_piBase;
        break;
    }
}

// --- CP registers (0xCC000000) ------------------------------------------------------------
namespace {
// Level 2: gxCpRead from the published read pointer and breakpoint flag (the GP thread drained
// the renderer before it published them). Same formulas as below.
u16 gpCpReadVisible(u32 off) {
    const bool bpHit = s_visBpHit.load(std::memory_order_acquire);
    const u32 rp = s_visRp.load(std::memory_order_relaxed);
    const u32 size = s_cpEnd + 32 - s_cpBase;
    const u32 dist = !s_cpEnd || s_cpEnd <= s_cpBase ? 0 : s_cpWp >= rp ? s_cpWp - rp : s_cpWp + size - rp;
    switch (off) {
    case 0x00: {
        const bool readIdle = rp == s_cpWp;
        const bool cmdIdle = readIdle || !(s_cpCr & CR_READ);
        return u16((dist > s_cpHi ? 1 : 0) | (dist < s_cpLo ? 2 : 0) | (readIdle ? 4 : 0) | (cmdIdle ? 8 : 0) |
                   (bpHit ? 0x10 : 0));
    }
    case 0x02: return s_cpCr;
    case 0x30: case 0x32: {
        const u32 d = s_cpWp >= rp ? s_cpWp - rp : s_cpWp + size - rp;  // (as below: no base/end check)
        return off == 0x30 ? u16(d) : u16(d >> 16);
    }
    case 0x34: return u16(s_cpWp);
    case 0x36: return u16(s_cpWp >> 16);
    case 0x38: return u16(rp);
    case 0x3A: return u16(rp >> 16);
    default: return s_cpReg[off / 2];
    }
}
}  // namespace

u16 gxCpRead(u32 off) {
    off &= 0x7E;
    if (s_gpMode >= 2) {
        // (level 3: the read pointer and the distance are exact only once the GP has parked)
        if (s_gpMode >= 3 && s_readSettle && (off == 0x30 || off == 0x32 || off == 0x38 || off == 0x3A)) gpSettle();
        return gpCpReadVisible(off);
    }
    if (s_syncHook) s_syncHook();
    switch (off) {
    case 0x00: {  // status: overflow, underflow, read idle, command idle, breakpoint
        // A GP halted at a breakpoint with commands still behind it is not idle: before moving
        // the GP FIFO the game spins on GXGetGPStatus until read+command idle, while its
        // interrupt callback releases the queued frames one breakpoint at a time. Reporting
        // idle at the breakpoint made it switch FIFOs with two frames (and their draw-dones)
        // still unread, so its frames-in-flight counter never drained.
        const bool readIdle = s_cpRp == s_cpWp;
        const bool cmdIdle = readIdle || !(s_cpCr & CR_READ);
        return u16((cpOverflow() ? 1 : 0) | (cpUnderflow() ? 2 : 0) | (readIdle ? 4 : 0) | (cmdIdle ? 8 : 0) |
                   (s_bpHit ? 0x10 : 0));
    }
    case 0x02: return s_cpCr;
    case 0x30: case 0x32: {  // read-write distance: what is still unread (behind a breakpoint)
        const u32 size = s_cpEnd + 32 - s_cpBase;
        const u32 d = s_cpWp >= s_cpRp ? s_cpWp - s_cpRp : s_cpWp + size - s_cpRp;
        return off == 0x30 ? u16(d) : u16(d >> 16);
    }
    case 0x34: return u16(s_cpWp);
    case 0x36: return u16(s_cpWp >> 16);
    case 0x38: return u16(s_cpRp);
    case 0x3A: return u16(s_cpRp >> 16);
    default: return s_cpReg[off / 2];
    }
}
namespace {
// A register write that may let the GP go on: at once below level 2, else at the write's gpResume.
void cpKick() {
    if (s_gpMode >= 2) s_runPending = true;
    else cpRun();
}
// The breakpoint from its two registers (0x3C, 0x3E): it moved, the GP may go on.
void cpSetBp() {
    s_bpLoPending = false;
    s_cpBp = regPair(0x3C, 0x3E) & 0x03FFFFE0;
    if (s_bpHit && s_cpRp != s_cpBp) {
        s_bpHit = false;
        cpUpdateIrq();
    }
}
// Level 3, game thread, after storing a new breakpoint or CP_CR (seq_cst): can the running GP go
// on with it? Yes if it is not parking at its old breakpoint and `bp` (when the breakpoint is on)
// lies strictly after its claim and no later than the write pointer.
bool gpAheadOk(bool bpOn, u32 bp) {
    if (s_gpBpPark.load(std::memory_order_seq_cst)) return false;
    if (!bpOn) return true;
    const u32 claim = __atomic_load_n(&s_gpClaim, __ATOMIC_SEQ_CST);
    const u32 size = s_cpEnd + 32 - s_cpBase;
    auto dist = [&](u32 a, u32 b) { return b >= a ? b - a : b + size - a; };
    const u32 toBp = dist(claim, bp), toWp = dist(claim, s_cpWp);
    return toBp > 0 && toBp <= toWp;
}
// Level 3 (R2_GP_BP_AHEAD): a breakpoint write done without stopping the GP; false: write it as
// before (held). See s_bpAhead.
bool gpCpWriteAhead(u32 off, u16 v) {
    if (t_onGp || s_gpDepth > 0 || s_inJob || !s_gpStarted) return false;
    if (off == 0x3C) {  // the low half: it takes effect with the high half (or the next held write)
        s_cpReg[off / 2] = v;
        s_bpLoPending = true;
        return true;
    }
    if (s_gpState.load(std::memory_order_acquire) != GP_RUN || s_visBpHit.load(std::memory_order_acquire)) return false;
    if (!s_cpEnd || s_cpEnd <= s_cpBase || !(s_cpCr & CR_READ)) return false;
    if (off == 0x3E) {
        const u32 bp = ((u32(v & 0x3FF) << 16) | s_cpReg[0x3C / 2]) & 0x03FFFFE0;
        __atomic_store_n(&s_cpBp, bp, __ATOMIC_SEQ_CST);
        if (!gpAheadOk(s_cpCr & CR_BP, bp)) return false;  // (the held write stores it again)
        s_cpReg[off / 2] = v;
        s_bpLoPending = false;
        return true;
    }
    // off == 0x02: only the breakpoint and its interrupt change, reading stays on
    const u16 old = s_cpCr;
    if (!(v & CR_READ) || ((old ^ v) & ~(CR_BP | CR_BPINT)) || s_bpLoPending) return false;
    __atomic_store_n(&s_cpCr, v, __ATOMIC_SEQ_CST);
    if (!gpAheadOk(v & CR_BP, s_cpBp)) return false;  // (the held write stores it again)
    s_cpReg[off / 2] = v;
    s_cutCr = 0;
    if ((old ^ v) & CR_BPINT) cpUpdateIrq();
    return true;
}
// Level 3 (R2_GP_RUN_NOSTOP): CP_CLEAR, or a CP_CR that keeps reading and the breakpoint enable,
// written while the GP thread runs, without stopping it; false: write it as before (held). See
// s_runNoStop.
bool gpCpWriteNoStop(u32 off, u16 v) {
    if (t_onGp || s_gpDepth > 0 || s_inJob || !s_gpStarted) return false;  // (held already, or no thread)
    if (off == 0x02) {
        if (((s_cpCr ^ v) & (CR_READ | CR_BP)) || !(v & CR_READ)) return false;  // (what the GP reads)
        // (with the breakpoint off the held write also drops the hit flag, which is the GP's)
        if (!(v & CR_BP) && s_visBpHit.load(std::memory_order_acquire)) return false;
    }
    const u32 s = s_gpState.load(std::memory_order_acquire);
    if (s == GP_IDLE) return false;  // (parked: the held write costs a CAS, and kicks it if it has work, as before)
    if (s != GP_RUN || s_bpLoPending) {  // (waiting for a main job; a breakpoint low half to apply first)
        s_gpPerf.runsFallback++;
        return false;
    }
    s_cpReg[off / 2] = v;
    if (off == 0x02) {
        const u16 old = s_cpCr;
        __atomic_store_n(&s_cpCr, v, __ATOMIC_RELEASE);  // (its read and breakpoint bits as they were)
        if (s_log && (old ^ v)) logf("gx", "CP_CR %04X (read %d, link %d)", v, v & 1, (v >> 4) & 1);
    }
    cpUpdateIrq();  // (the published read pointer and hit flag, as a burst's watermark check)
    return true;
}
}  // namespace

void gxCpWrite(u32 off, u16 v) {
    off &= 0x7E;
    if (s_runNoStop && (off == 0x02 || off == 0x04) && gpCpWriteNoStop(off, v)) {
        s_gpPerf.runsNoStop++;
        if (fifoLog()) logf("fifo", "CP %02X = %04X (the GP runs on: published rp %08X, wp %08X)", off, v,
                            s_visRp.load(std::memory_order_relaxed), s_cpWp);
        return;
    }
    const u16 crBefore = s_cpCr;
    if (s_bpAhead && s_gpMode >= 3 && (off == 0x3C || off == 0x3E || off == 0x02)) {
        if (gpCpWriteAhead(off, v)) {
            s_gpPerf.bpAhead++;
            if (fifoLog()) logf("fifo", "CP %02X = %04X (the GP runs on: published rp %08X, wp %08X)", off, v,
                                s_visRp.load(std::memory_order_relaxed), s_cpWp);
            return;
        }
        if (off != 0x3C) s_gpPerf.bpAheadHeld++;
    }
    s_holdCpw = true;
    GpBracket own;  // (level 2: the GP stopped at a command boundary for the write)
    s_holdCpw = false;
    if (s_bpLoPending && off != 0x3C && off != 0x3E) cpSetBp();  // (a held write: the low half takes effect first)
    if (s_gpMode >= 3 && s_ptrSettle) gpCpWriteSettle(off, v);  // (before the write; usually no wait)
    // (R2_GP_BP_NOSTOP: only this write's own bracket, the outermost; in a main job gpResume does nothing)
    if (s_bpNoStop && s_gpMode >= 3 && s_gpDepth == 1 && !s_inJob && !t_onGp &&
        (off == 0x3C || off == 0x34 || off == 0x38 || off == 0x20 || off == 0x24 || (off == 0x02 && !(v & CR_READ))))
        s_noKick = true;
    if (fifoLog() && off >= 0x02) {
        logf("fifo", "CP %02X = %04X (rp %08X wp %08X pi wp %08X)", off, v, s_cpRp, s_cpWp, s_piWp);
        if (s_cmdLog >= 3 && (off == 0x02 || off == 0x20 || off == 0x3C)) logf("fifo", "  from %s", traceRing(10).c_str());
    }
    s_cpReg[off / 2] = v;
    switch (off) {
    case 0x02: {
        const u16 old = crBefore;
        s_cpCr = v;
        if (s_log && (old ^ v)) logf("gx", "CP_CR %04X (read %d, link %d)", v, v & 1, (v >> 4) & 1);
        if (!(v & CR_BP)) s_bpHit = false;  // disabling the breakpoint releases the GP
        cpUpdateIrq();
        cpKick();
        break;
    }
    case 0x04:  // CP_CLEAR: the watermark flags are live; re-evaluate
        cpUpdateIrq();
        break;
    case 0x20: case 0x22: s_cpBase = regPair(0x20, 0x22) & 0x03FFFFE0; if (off == 0x20) s_gpFifoSets++; break;
    case 0x24: case 0x26: s_cpEnd = regPair(0x24, 0x26) & 0x03FFFFE0; break;
    case 0x28: case 0x2A: s_cpHi = regPair(0x28, 0x2A); break;
    case 0x2C: case 0x2E: s_cpLo = regPair(0x2C, 0x2E); break;
    case 0x30: case 0x32: break;  // read-write distance: derived from the pointers
    case 0x34: case 0x36:
        s_cpWp = regPair(0x34, 0x36) & 0x03FFFFE0;
        if (off == 0x36) cpKick();
        break;
    case 0x38: case 0x3A:
        s_cpRp = regPair(0x38, 0x3A) & 0x03FFFFE0;
        s_cmd.clear();
        break;
    case 0x3C: case 0x3E:
        cpSetBp();  // (moved: the GP may go on)
        if (off == 0x3E) cpKick();
        break;
    }
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "../savestate.h"
namespace rt {
void gxFifoSaveState(state::Writer& w) {
    w.section("GXFF");
    w.pod(s_piBase);
    w.pod(s_piEnd);
    w.pod(s_piWp);
    w.pod(s_cpReg);
    w.pod(s_cpBase);
    w.pod(s_cpEnd);
    w.pod(s_cpWp);
    w.pod(s_cpRp);
    w.pod(s_cpHi);
    w.pod(s_cpLo);
    const u32 bp = s_bpLoPending ? regPair(0x3C, 0x3E) & 0x03FFFFE0 : s_cpBp;  // (a low half not yet in it)
    w.pod(bp);
    w.pod(s_cpCr);
    w.vec(s_cmd);
    w.pod(s_vcdLo);
    w.pod(s_vcdHi);
    w.pod(s_vatA);
    w.pod(s_vatB);
    w.pod(s_vatC);
    w.pod(s_bpHit);
    w.pod(s_gp);
    w.pod(s_gpLen);
    w.pod(s_gpFifoSets);
}

void gxFifoLoadState(state::Reader& r) {
    r.section("GXFF");
    r.pod(s_piBase);
    r.pod(s_piEnd);
    r.pod(s_piWp);
    r.pod(s_cpReg);
    r.pod(s_cpBase);
    r.pod(s_cpEnd);
    r.pod(s_cpWp);
    r.pod(s_cpRp);
    r.pod(s_cpHi);
    r.pod(s_cpLo);
    r.pod(s_cpBp);
    r.pod(s_cpCr);
    r.vec(s_cmd);
    r.pod(s_vcdLo);
    r.pod(s_vcdHi);
    r.pod(s_vatA);
    r.pod(s_vatB);
    r.pod(s_vatC);
    r.pod(s_bpHit);
    r.pod(s_gp);
    r.pod(s_gpLen);
    r.pod(s_gpFifoSets);
    s_cutCr = 0;  // (level 3: a read disable cut short belongs to the state left behind)
    s_bpLoPending = false;
    s_gpClaim = s_cpRp;
    gpPublish();  // (level 2's published values from the loaded ones)
    cpUpdateIrq();
}
}  // namespace rt
