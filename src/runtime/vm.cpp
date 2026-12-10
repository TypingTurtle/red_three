// Software MMU for the VM region (0x7E000000-0x7FFFFFFF).
//
// Rogue Leader runs its main code and keeps its data in virtual memory backed by ARAM: it
// builds a PowerPC hashed page table (SDR1, segment registers), and its DSI handler pages
// 4 KiB frames in from ARAM on demand. We walk that page table on a TLB miss, keep the
// referenced/changed bits the game's pager relies on, and deliver page faults to the game's
// own handler (exception 2) exactly where the access happens.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>

#include "runtime.h"
#include "game.h"

namespace rt {

#ifndef R2_FAST_MEM
u8* g_vmRead[kVmLen >> 12];
u8* g_vmWrite[kVmLen >> 12];
// the software TLB: page `a` (VM region) reads/writes at host page r/w (null: not cached)
static inline void tlbSet(u32 a, u8* r, u8* w) {
    const u32 i = (a - kVmStart) >> 12;
    g_vmRead[i] = r;
    g_vmWrite[i] = w;
}
static inline void tlbClearAll() {
    memset(g_vmRead, 0, sizeof g_vmRead);
    memset(g_vmWrite, 0, sizeof g_vmWrite);
}
#else
#ifdef R2_VM_TEST_TWICE
volatile u32 g_vmProbeZero = 0;  // ctx.h vmProbe (the host-MMU gain probe build): never written
#endif
// R2_FAST_MEM (ctx.h): the same TLB as host-minus-guest deltas by guest page; only the VM's
// entries are ever written.
alignas(64) intptr_t g_vmReadDelta[1u << 20];
alignas(64) intptr_t g_vmWriteDelta[1u << 20];
static inline intptr_t tlbDelta(u32 a, u8* host) { return host ? intptr_t(host) - intptr_t(a & ~0xFFFu) : 0; }
static inline void tlbSet(u32 a, u8* r, u8* w) {
    g_vmReadDelta[a >> 12] = tlbDelta(a, r);
    g_vmWriteDelta[a >> 12] = tlbDelta(a, w);
}
static inline void tlbClearAll() {
    memset(&g_vmReadDelta[kVmStart >> 12], 0, (kVmLen >> 12) * sizeof(intptr_t));
    memset(&g_vmWriteDelta[kVmStart >> 12], 0, (kVmLen >> 12) * sizeof(intptr_t));
}
#endif

// R2_VM_STATS=1 (test, the cost side of a host-MMU decision): software TLB misses (read,
// write), page faults, tlbie, full flushes and page-crossing VM accesses, per presented frame,
// on the 30 s perf line (vmStatsText). Off: one predictable test of a constant on paths that
// are already out of line.
namespace {
const bool s_vmStats = [] {
    const char* e = getenv("R2_VM_STATS");
    return e && *e && atoi(e) != 0;
}();
enum { VS_MISS_R, VS_MISS_W, VS_FAULT, VS_TLBIE, VS_FLUSH, VS_CROSS, VS_COUNT };
std::atomic<u64> s_vs[VS_COUNT];
inline void vmStat(int i) {
    if (s_vmStats) [[unlikely]] s_vs[i].fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

namespace {
u32 s_sr[16];
u32 s_sdr1 = 0;
u64 s_faults = 0;
bool s_log = false;

inline u32 physRd32(u32 pa) {
    const u8* p = physPtr(pa, 4);
    if (!p) fatal("page table read outside MEM1 at %08X", pa);
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
}
inline void physWr32(u32 pa, u32 v) {
    u8* p = physPtr(pa, 4);
    p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v);
}

struct Walk {
    bool found = false;
    u32 pteAddr = 0;  // physical address of the PTE
    u32 w1 = 0;       // second PTE word (RPN, R, C, WIMG, PP)
};

Walk walk(u32 ea) {
    Walk r;
    const u32 sr = s_sr[ea >> 28];
    if (sr & 0x80000000u) return r;  // direct-store segment: not used
    const u32 vsid = sr & 0xFFFFFF;
    const u32 pageIndex = (ea >> 12) & 0xFFFF;
    const u32 api = pageIndex >> 10;
    const u32 htabOrg = s_sdr1 & 0xFFFF0000u, htabMask = s_sdr1 & 0x1FF;
    for (u32 h = 0; h < 2; h++) {
        u32 hash = (vsid & 0x7FFFF) ^ pageIndex;
        if (h) hash = ~hash;
        const u32 pteg = htabOrg | ((((hash >> 10) & htabMask) | ((htabOrg >> 16) & ~htabMask & 0x1FF)) << 16) |
                         ((hash & 0x3FF) << 6);
        for (u32 i = 0; i < 8; i++) {
            const u32 pa = pteg + i * 8;
            const u32 w0 = physRd32(pa);
            if (!(w0 >> 31)) continue;
            if (((w0 >> 7) & 0xFFFFFF) != vsid || ((w0 >> 6) & 1) != h || (w0 & 0x3F) != api) continue;
            r.found = true;
            r.pteAddr = pa;
            r.w1 = physRd32(pa + 4);
            return r;
        }
    }
    return r;
}

bool ppAllows(u32 sr, u32 pp, bool write) {
    const bool key = (sr >> 30) & 1;  // Ks: supervisor (the GameCube never runs in user mode)
    if (!key) return write ? pp != 3 : true;
    switch (pp) {
    case 0: return false;
    case 2: return true;
    default: return !write;
    }
}
// The game patches the hardware DSI vector (0x80000300, see 0x800098EC) with a stub that
// sends faults on 0x7xxxxxxx to its own entry at 0x800097AC. That entry builds an OSContext-like
// frame on the current stack, calls the pager whose address it keeps at 0x80095D00 as
// pager(2, frame), restores every register from the frame and returns with rfi. We do the
// same around the recompiled pager. (The ISI path is 0x800099A4 / 0x80095D04 / 3; recompiled
// code never fetches instructions, so it is never taken.)
constexpr u32 kPagerPtr = game::kGame.pagerPtr;  // Rebel Strike: 0x800A1C28 (entry 0x8003D190)
constexpr u32 kFrameSize = 716;

// The pager's swap state (r13 = 0x8009ADA0): slot array (12-byte records: u16 next, prev,
// flags (state in the top 4 bits), u32 virtual page), the virtual page -> slot map (u16 per
// page from 0x7F000000, 0xFFFF = none) and the list counts. Every page the game touches takes
// a slot when it is paged in (0x8000831C) and keeps it until VMFreeRange (0x80008B9C, from
// HeapFree of the VM heap) releases it; when the free list and the two reclaimable lists are
// empty the game stops: "FATAL VM ERROR: Out of ARAM memory" (0x800082D4).
constexpr u32 kSlotArrayPtr = game::kGame.vmSlotArrayPtr, kSlotMapPtr = game::kGame.vmSlotMapPtr,
              kSlots = game::kGame.vmSlots, kGsysVmBase = game::kGame.vmMapBase;  // 0: not known (no reports)
int s_aramLog = -1;  // R2_VM_SLOTS: 1 new pages + slot counts every 2 s

void noteNewPage(Ctx& c) {
    const u32 a = c.dar, map = rd32(kSlotMapPtr);
    if (!map || a < kGsysVmBase) return;
    if (rd16(map + ((a - kGsysVmBase) >> 12) * 2) != 0xFFFF) return;  // has a slot: paged in again
    std::string chain = guestBacktrace();
    if (!chain.empty() && chain.back() == '\n') chain.pop_back();
    logf("vmslot", "new page %08X (%s %08X) in %s; %s", a & ~0xFFFu, c.dsisr & 0x02000000u ? "write" : "read", a,
         describeAddr(c.curFn).c_str(), chain.c_str());
}

void pageFault(Ctx& c) {
    const u32 pager = rd32(kPagerPtr);
    if (!pager) {
        deliverException(c, 2, c.curFn);  // not installed yet: the OS reports it
        return;
    }
    if (s_aramLog < 0) s_aramLog = kSlotMapPtr && getenv("R2_VM_SLOTS") ? atoi(getenv("R2_VM_SLOTS")) : 0;
    if (s_aramLog) noteNewPage(c);
    const Ctx saved = c;
    const u32 sp = c.r[1] - kFrameSize;
    const u32 frame = sp + 8;
    wr32(sp, c.r[1]);  // back chain
    for (int i = 0; i < 32; i++) wr32(frame + 4 * i, c.r[i]);
    wr32(frame + 0x80, c.getcr());
    wr32(frame + 0x84, c.lr);
    wr32(frame + 0x88, c.ctr);
    wr32(frame + 0x8C, c.getxer());
    wr32(frame + 0x198, c.curFn);  // SRR0 (the recompiled code has no exact PC)
    wr32(frame + 0x19C, c.msr);
    c.srr0 = c.curFn;
    c.srr1 = c.msr;
    c.msr = (c.msr & ~0x8000u) | 0x2032;  // exception: interrupts off; IR DR FP RI
    c.r[1] = sp;
    c.r[3] = 2;  // OS_EXCEPTION_DSI
    c.r[4] = frame;
    c.lr = 0;
    dispatch(c, pager);
    // the entry's epilogue reloads everything from the frame; the pager does not edit it
    const u32 curFn = c.curFn;
    c = saved;
    c.curFn = curFn;
}
}  // namespace

// R2_VM_SLOTS: the pager's slots by state and, for slots holding a page, by 1 MiB of the VM
// (Rogue Leader 0x7F0..0x7FF, Rebel Strike 0x7E0..0x7FF), with the 64 KiB regions that changed
// since the last report.
void vmAramReport() {
    if (s_aramLog <= 0) return;
    const u32 arr = rd32(kSlotArrayPtr);
    if (!arr) return;
    u32 byState[16] = {}, byMiB[32] = {};
    static u32 last64[512], cur64[512];
    memset(cur64, 0, sizeof cur64);
    for (u32 i = 0; i < kSlots; i++) {
        const u32 st = rd16(arr + i * 12 + 4) >> 12, va = rd32(arr + i * 12 + 8);
        byState[st]++;
        if (st && va >= kGsysVmBase && va - kGsysVmBase < (32u << 20))
            byMiB[(va - kGsysVmBase) >> 20]++, cur64[(va - kGsysVmBase) >> 16]++;
    }
    std::string mib, diff;
    char b[48];
    for (u32 i = 0; i < 32; i++)
        if (byMiB[i]) snprintf(b, sizeof b, " %X:%u", (kGsysVmBase >> 20) + i, byMiB[i]), mib += b;
    for (u32 i = 0; i < 512; i++)
        if (cur64[i] != last64[i])
            snprintf(b, sizeof b, " %04X:%+d", (kGsysVmBase >> 16) + i, int(cur64[i]) - int(last64[i])), diff += b;
    memcpy(last64, cur64, sizeof last64);
    logf("vmslot", "slots: free %u, reclaimable %u/%u, held %u, written %u | by MiB:%s | changed:%s", byState[0],
         byState[0xC], byState[0x8], byState[0xF], byState[0x4], mib.c_str(), diff.empty() ? " none" : diff.c_str());
}

// R2_VM_PEAK=1: how close the pager comes to "FATAL VM ERROR: Out of ARAM memory", cheaply enough
// for any run (one pass over the slot records a frame, a line every 30 s of game time). The game
// stops when no slot is free or reclaimable (states 0, 8 and C): the rest are in use. The line
// gives the most in use and the fewest free over those 30 s, the most since the start, and the
// page faults taken (paging traffic: how often the game waits on ARAM).
void vmSlotPeak() {
    static const bool on = kSlotArrayPtr && envFlag("R2_VM_PEAK");
    if (!on) return;
    const u32 arr = rd32(kSlotArrayPtr);
    if (!arr) return;
    u32 inUse = 0, freeSlots = 0;
    for (u32 i = 0; i < kSlots; i++) {
        const u32 st = rd16(arr + i * 12 + 4) >> 12;
        if (st == 0) freeSlots++;
        else if (st != 0x8 && st != 0xC) inUse++;
    }
    static u32 peak = 0, peakEver = 0, fewestFree = ~0u;
    static u64 lastTb = 0, lastFaults = 0;
    peak = std::max(peak, inUse);
    fewestFree = std::min(fewestFree, freeSlots);
    if (inUse > peakEver) {
        // a new high past 80%: said at once (a run that ends in the fatal error has it in the log)
        if (inUse * 5 > kSlots * 4 && inUse >= peakEver + 16) logf("vmpeak", "new high: %u of %u slots in use", inUse, kSlots);
        peakEver = inUse;
    }
    const u64 now = tbNow();
    if (!lastTb) lastTb = now;
    if (now - lastTb < 30 * kTbClock) return;
    logf("vmpeak", "ARAM slots over the last %.0f s: most in use %u of %u (%.0f%%), fewest free %u; most since the start %u; %llu page faults",
         double(now - lastTb) / double(kTbClock), peak, kSlots, 100.0 * peak / kSlots, fewestFree, peakEver,
         (unsigned long long)(s_faults - lastFaults));
    lastTb = now;
    lastFaults = s_faults;
    peak = 0;
    fewestFree = ~0u;
}

void vmFlushAll() {
    vmStat(VS_FLUSH);
    tlbClearAll();
}

// Per presented frame (profiler.cpp diagFramePresented): the counts since the last frame, summed
// for the perf line, with the most in one frame.
static u64 s_vsLast[VS_COUNT], s_vsSum[VS_COUNT], s_vsMax[VS_COUNT], s_vsFrames;
void vmStatsFrame() {
    if (!s_vmStats) return;
    for (int i = 0; i < VS_COUNT; i++) {
        const u64 v = s_vs[i].load(std::memory_order_relaxed), d = v - s_vsLast[i];
        s_vsLast[i] = v;
        s_vsSum[i] += d;
        s_vsMax[i] = std::max(s_vsMax[i], d);
    }
    s_vsFrames++;
}
// ", VM per frame: ..." for the 30 s perf line ("" without R2_VM_STATS); starts a new window.
std::string vmStatsText() {
    if (!s_vmStats || !s_vsFrames) return {};
    const double n = double(s_vsFrames);
    char b[320];
    snprintf(b, sizeof b,
             ", VM per frame (avg/max): misses %.1f/%llu read %.1f/%llu write, faults %.2f/%llu, tlbie %.1f/%llu, flushes %.2f/%llu, "
             "page-crossing %.1f/%llu",
             s_vsSum[VS_MISS_R] / n, (unsigned long long)s_vsMax[VS_MISS_R], s_vsSum[VS_MISS_W] / n,
             (unsigned long long)s_vsMax[VS_MISS_W], s_vsSum[VS_FAULT] / n, (unsigned long long)s_vsMax[VS_FAULT],
             s_vsSum[VS_TLBIE] / n, (unsigned long long)s_vsMax[VS_TLBIE], s_vsSum[VS_FLUSH] / n,
             (unsigned long long)s_vsMax[VS_FLUSH], s_vsSum[VS_CROSS] / n, (unsigned long long)s_vsMax[VS_CROSS]);
    for (int i = 0; i < VS_COUNT; i++) s_vsSum[i] = s_vsMax[i] = 0;
    s_vsFrames = 0;
    return b;
}

void vmSetSdr1(u32 v) {
    s_sdr1 = v;
    vmFlushAll();
    s_log = envFlag("R2_VM_LOG");
    if (s_log) logf("vm", "SDR1 = %08X", v);
}

void mtsr(Ctx&, u32 n, u32 v) {
    s_sr[n & 15] = v;
    vmFlushAll();
}
u32 mfsr(Ctx&, u32 n) { return s_sr[n & 15]; }

void tlbie(Ctx&, u32 ea) {
    vmStat(VS_TLBIE);
    if (isVm(ea)) tlbSet(ea, nullptr, nullptr);
}

// R2_RWATCH=<addr>,<len> (hex, VM region): log guest reads of that range, by function (with
// tracing on) and LR. Its pages stay out of the read TLB so every read comes through here.
// Each reader (function, LR, address) is logged at most once a second, with its read count.
static u32 s_rwLo = 0, s_rwHi = 0;
static bool rwatchPage(u32 a) { return s_rwHi && (a & ~0xFFFu) < s_rwHi && (a | 0xFFFu) >= s_rwLo; }
static void rwatchNote(u32 a) {
    if (a < s_rwLo || a >= s_rwHi) return;
    struct Seen { u64 logged; u64 count; };
    static std::unordered_map<u64, Seen> seen;
    const Ctx& c = curCtx();
    const u64 key = (u64(c.curFn) << 32) ^ (u64(c.lr) << 12) ^ a, now = tbNow();
    auto [it, fresh] = seen.try_emplace(key, Seen{now, 0});
    it->second.count++;
    if (fresh || now - it->second.logged > kTbClock) {
        logf("rwatch", "read %08X in %s (lr %08X), %llu reads", a, describeAddr(c.curFn).c_str(), c.lr,
             (unsigned long long)it->second.count);
        it->second.logged = now;
    }
}

bool vmMapped(u32 a) { return isVm(a) && walk(a).found; }

u8* vmMiss(u32 a, bool write) {
    static const bool rwInit = [] {
        if (const char* s = getenv("R2_RWATCH")) {
            char* end;
            s_rwLo = u32(strtoul(s, &end, 16));
            s_rwHi = s_rwLo + (*end == ',' ? u32(strtoul(end + 1, nullptr, 16)) : 4);
            logf("rwatch", "watching reads of %08X-%08X", s_rwLo, s_rwHi);
        }
        return true;
    }();
    (void)rwInit;
    vmStat(write ? VS_MISS_W : VS_MISS_R);
    if (!write && rwatchPage(a)) rwatchNote(a);
    for (int attempt = 0; attempt < 8; attempt++) {
        const Walk w = walk(a);
        u32 dsisr;
        if (w.found) {
            const u32 pp = w.w1 & 3;
            if (!write || ppAllows(s_sr[a >> 28], pp, true)) {
                u32 w1 = w.w1 | 0x100;  // R
                if (write) w1 |= 0x80;   // C
                if (w1 != w.w1) physWr32(w.pteAddr + 4, w1);
                const u32 frame = w1 & 0xFFFFF000u;
                u8* host = physPtr(frame, 0x1000);
                if (!host) fatal("VM page %08X maps to frame %08X outside MEM1", a & ~0xFFFu, frame);
                // writes go straight through once C is set and the page is writable
                tlbSet(a, rwatchPage(a) ? nullptr : host,
                       ((w1 & 0x80) && ppAllows(s_sr[a >> 28], pp, true)) ? host : nullptr);
                return host;
            }
            dsisr = 0x08000000u | 0x02000000u;  // protection violation on a store
        } else {
            dsisr = 0x40000000u | (write ? 0x02000000u : 0);  // no translation
        }
        // Page fault: the game's DSI handler pages the frame in (or maps it writable).
        Ctx& c = curCtx();
        c.dar = a;
        c.dsisr = dsisr;
        s_faults++;
        vmStat(VS_FAULT);
        if (s_log) logf("vm", "DSI %s %08X (dsisr %08X), fault #%llu", write ? "write" : "read", a, dsisr, (unsigned long long)s_faults);
        pageFault(c);
    }
    fatal("the page fault handler did not map %08X (%s)", a, write ? "write" : "read");
}

u32 rdSplit(u32 a, int n) {
    vmStat(VS_CROSS);
    u32 v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | *vmr(a + u32(i));
    return v;
}
void wrSplit(u32 a, u32 v, int n) {
    vmStat(VS_CROSS);
    for (int i = 0; i < n; i++) *vmw(a + u32(i)) = u8(v >> (8 * (n - 1 - i)));
}

#ifdef R2_FAST_MEM
// The VM accesses ctx.h's inline fast path does not finish (TLB miss or page crossing), as the
// default build's inline code does them.
u32 vmRdSlow(u32 a, int n) {
    if (n > 1 && crossesPage(a, u32(n))) return rdSplit(a, n);
    const u8* p = vmr(a);
    if (n == 1) return *p;
    if (n == 2) {
        u16 v;
        memcpy(&v, p, 2);
        return __builtin_bswap16(v);
    }
    u32 v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
void vmWrSlow(u32 a, u32 v, int n) {
    if (n > 1 && crossesPage(a, u32(n))) return wrSplit(a, v, n);
    u8* p = vmw(a);
    if (n == 1) {
        *p = u8(v);
    } else if (n == 2) {
        const u16 s = __builtin_bswap16(u16(v));
        memcpy(p, &s, 2);
    } else {
        const u32 s = __builtin_bswap32(v);
        memcpy(p, &s, 4);
    }
}
// rd64/wr64 that are not one access in one page: the default build's two 32-bit accesses
u64 rd64Slow(u32 a) {
    // (a word that crosses is counted in rdSplit/wrSplit instead)
    if (isVm(a) && crossesPage(a, 8) && !crossesPage(a, 4) && !crossesPage(a + 4, 4)) vmStat(VS_CROSS);
    const u64 hi = rd32(a);
    return (hi << 32) | rd32(a + 4);
}
void wr64Slow(u32 a, u64 v) {
    // (a word that crosses is counted in rdSplit/wrSplit instead)
    if (isVm(a) && crossesPage(a, 8) && !crossesPage(a, 4) && !crossesPage(a + 4, 4)) vmStat(VS_CROSS);
    wr32(a, u32(v >> 32));
    wr32(a + 4, u32(v));
}
#endif

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "savestate.h"
namespace rt {
void vmSaveState(state::Writer& w) {
    w.pod(s_sr);
    w.pod(s_sdr1);
}
void vmLoadState(state::Reader& r) {
    r.pod(s_sr);
    r.pod(s_sdr1);
    vmFlushAll();  // the page table in guest memory changed: walk it again
}
}  // namespace rt
