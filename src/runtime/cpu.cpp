// CPU helpers called by recompiled code: SPRs, cache ops, paired-single quantization,
// estimates, indirect dispatch.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <limits>
#include <vector>

#include <unordered_map>
#include <cstdio>
#include "mods.h"
#include "runtime.h"
#include "table.h"
#include "hw/gx_fifo.h"
#include <string>

namespace rt {

bool g_trace = false;
volatile u32 g_irqPending = 0;

// ---------------------------------------------------------------------------------------
// Function lookup: dense tables over each cluster of code addresses.
// ---------------------------------------------------------------------------------------
namespace {
struct Region {
    u32 base = 0, end = 0;
    std::vector<GuestFn> fns;
    size_t count = 0;  // functions in it
};
std::vector<Region> s_regions;
std::vector<std::pair<u32, GuestFn>> s_orig;
#ifdef R2_FLAT_CALLS
FlatCalls s_flatTables[2] = {};  // the two ranges, whether or not g_flatCalls uses them (the check)
bool s_flatCheck = false;        // R2_FLAT_CALLS_CHECK=1
std::atomic<u64> s_flatChecked{0}, s_flatFast{0}, s_flatBad{0};
#endif
}  // namespace

#ifdef R2_FLAT_CALLS
FlatCalls g_flatCalls[2] = {};

// The two regions with the most functions as flat ranges (ctx.h). They point at the regions' own
// tables, so later replaceFn writes are seen; s_regions is not changed after this.
static void flatCallsInit() {
    std::vector<const Region*> by(s_regions.size());
    for (size_t i = 0; i < s_regions.size(); i++) by[i] = &s_regions[i];
    std::stable_sort(by.begin(), by.end(), [](const Region* a, const Region* b) { return a->count > b->count; });
    for (size_t i = 0; i < 2 && i < by.size(); i++)
        s_flatTables[i] = {by[i]->base, by[i]->end - by[i]->base, const_cast<GuestFn*>(by[i]->fns.data())};
    const char* e = getenv("R2_FLAT_CALLS");
    const bool on = !(e && *e == '0');  // (on unless R2_FLAT_CALLS=0)
    s_flatCheck = envFlag("R2_FLAT_CALLS_CHECK");
    if (on && !s_flatCheck) memcpy(g_flatCalls, s_flatTables, sizeof g_flatCalls);
    logf("perf", "R2_FLAT_CALLS: %s; ranges %08X-%08X, %08X-%08X (%zu regions)",
         s_flatCheck ? "check (every indirect call compares the flat and the region lookups)" : on ? "on" : "off (=0)",
         s_flatTables[0].base, s_flatTables[0].base + s_flatTables[0].size, s_flatTables[1].base,
         s_flatTables[1].base + s_flatTables[1].size, s_regions.size());
}
#endif

void tableInit() {
    std::vector<FuncEntry> all(g_funcTable, g_funcTable + g_funcCount);
    std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.addr < b.addr; });
    for (size_t i = 0; i < all.size();) {
        size_t j = i + 1;
        while (j < all.size() && all[j].addr - all[j - 1].addr < 0x100000) j++;
        Region r;
        r.base = all[i].addr;
        r.end = all[j - 1].addr + 4;
        r.fns.assign((r.end - r.base) / 4, nullptr);
        for (size_t k = i; k < j; k++) r.fns[(all[k].addr - r.base) / 4] = all[k].fn;
        r.count = j - i;
        s_regions.push_back(std::move(r));
        i = j;
    }
    for (const FuncEntry* e = g_origTable; e->fn; e++) s_orig.push_back({e->addr, e->fn});
#ifdef R2_FLAT_CALLS
    flatCallsInit();
#endif
}

GuestFn lookupFn(u32 addr) {
    for (auto& r : s_regions)
        if (addr >= r.base && addr < r.end && !(addr & 3)) return r.fns[(addr - r.base) / 4];
    return nullptr;
}

// A game hook for a function that is only ever called indirectly (a callback): it takes the
// function's place in the table, so no code is regenerated (hle_game_*.cpp, hleInit)
void replaceFn(u32 addr, GuestFn fn) {
    for (auto& r : s_regions)
        if (addr >= r.base && addr < r.end && !(addr & 3) && r.fns[(addr - r.base) / 4]) {
            r.fns[(addr - r.base) / 4] = fn;
            return;
        }
    fatal("replaceFn: no function at %08X", addr);
}

GuestFn lookupOrig(u32 addr) {
    for (auto& [a, f] : s_orig)
        if (a == addr) return f;
    return nullptr;
}

#ifdef R2_FLAT_CALLS
// R2_FLAT_CALLS_CHECK=1: every indirect call comes here (g_flatCalls is empty) and the flat
// lookup of the same ranges is compared with the region walk; the call itself goes on as always
static void flatCheck(Ctx& c, u32 addr) {
    const GuestFn flat = flatLookup(s_flatTables, addr);
    const GuestFn walk = lookupFn(addr);
    const u64 n = s_flatChecked.fetch_add(1, std::memory_order_relaxed) + 1;
    if (flat) s_flatFast.fetch_add(1, std::memory_order_relaxed);
    if (flat && flat != walk) {  // (none: the call would take dispatchSlow, the default build's path)
        const u64 bad = s_flatBad.fetch_add(1, std::memory_order_relaxed) + 1;
        if (bad <= 20)
            logf("perf", "R2_FLAT_CALLS_CHECK: MISMATCH at %08X (from %s, lr=%08X): flat %p, walk %p", addr,
                 describeAddr(c.curFn).c_str(), c.lr, (void*)flat, (void*)walk);
    }
    if (n >= (1u << 20) && !(n & (n - 1)))  // (at 2^20 calls, then each doubling)
        logf("perf", "R2_FLAT_CALLS_CHECK: %llu indirect calls, %llu by the flat ranges, %llu mismatches",
             (unsigned long long)n, (unsigned long long)s_flatFast.load(), (unsigned long long)s_flatBad.load());
}

// the default build's dispatch (ctx.h's inline dispatch comes here for what the flat ranges do
// not give)
void dispatchSlow(Ctx& c, u32 addr) {
    if (s_flatCheck) [[unlikely]] flatCheck(c, addr);
#else
void dispatch(Ctx& c, u32 addr) {
#endif
    if (GuestFn f = lookupFn(addr)) [[likely]] {
        f(c);
        return;
    }
    // No recompiled function: code built at runtime (the game's heap modules) or an entry the
    // analysis missed. Interpret it; calls out of it reach recompiled code again.
    if (!isMem1(addr) && !isVm(addr))
        fatal("indirect call to %08X, outside memory (from %s, lr=%08X)", addr, describeAddr(c.curFn).c_str(), c.lr);
    interpret(c, addr);
}

static u32 s_ring[64];
static volatile u32 s_ringPos;
static std::vector<u32> s_logFns;  // R2_LOGFN=addr,addr,...
static std::vector<u32> s_logFnLr;  // the caller filter of each (0: any)
static u32 s_watchLo = 0, s_watchHi = 0;
static u32 s_watchValLo = 0, s_watchValHi = 0;  // R2_WATCH_VALUE: 32-bit stores of such values
static double s_watchValFrom = 0;
static u32 s_watchValMinAddr = 0;
bool g_watch = false;
// s2d's fast path (ctx.h), on by default since Dec 1: checked bit for bit against the careful path
// for all 2^32 inputs (0 differences), and 17% of the game thread in Trials of a Jedi on the test PC.
// R2_PERF_S2D=0 turns it off. * Ported from Red Two (fdee314, MIT, Copyright (c) 2026 fhclimited).
bool g_perfS2d = [] {
    const char* v = getenv("R2_PERF_S2D");
    return !(v && *v && strcmp(v, "0") == 0);
}();

void debugInit() {
    if (const char* v = getenv("R2_LOGFN")) {  // addr[@lr],...: @lr logs only calls returning there
        for (const char* p = v; *p;) {
            s_logFns.push_back(u32(strtoul(p, const_cast<char**>(&p), 16)));
            u32 lr = 0;
            if (*p == '@') lr = u32(strtoul(p + 1, const_cast<char**>(&p), 16));
            s_logFnLr.push_back(lr);
            while (*p == ',' || *p == ' ') p++;
        }
        if (!s_logFns.empty()) g_trace = true;
    }
    if (const char* v = getenv("R2_WATCH")) {
        char* end = nullptr;
        s_watchLo = u32(strtoul(v, &end, 16));
        u32 len = 4;
        if (end && *end == ',') len = u32(strtoul(end + 1, nullptr, 16));
        s_watchHi = s_watchLo + len;
        g_watch = true;
    }
    // R2_WATCH_VALUE=<lo>,<hi>[,<from seconds>[,<lowest address>]] (hex but the seconds): every
    // 32-bit guest store of a value in [lo, hi), e.g. a pointer past the end of memory (who
    // wrote it), and DMA writes carrying such a word; the first 20 with the guest call chain
    if (const char* v = getenv("R2_WATCH_VALUE")) {
        char* end = nullptr;
        s_watchValLo = u32(strtoul(v, &end, 16));
        s_watchValHi = end && *end == ',' ? u32(strtoul(end + 1, &end, 16)) : s_watchValLo + 1;
        if (end && *end == ',') s_watchValFrom = strtod(end + 1, &end);
        if (end && *end == ',') s_watchValMinAddr = u32(strtoul(end + 1, nullptr, 16));
        g_watch = true;
    }
#ifndef R2_STORE_WATCH
    if (g_watch) logf("watch", "built with R2_NO_STORE_WATCH: guest stores are not watched, only DMA/HLE writes");
#endif
}

// R2_WATCH_PTR (main.cpp): the watched range follows a pointer the game keeps
void watchSet(u32 lo, u32 len) {
    s_watchLo = lo;
    s_watchHi = lo + len;
    g_watch = len != 0;
}

void watchStore(u32 a, u32 v, int size) {
    if (size == 4 && v >= s_watchValLo && v < s_watchValHi && a < 0xCC000000 && a >= s_watchValMinAddr) {
        static int n = 0;
        static const u64 t0 = tbNow();
        if (n < 200 && double(tbNow() - t0) / double(kTbClock) >= s_watchValFrom) {
            const Ctx& c = curCtx();
            logf("watch", "value store %08X = %08X in %s (lr %08X)%s%s", a, v, describeAddr(c.curFn).c_str(), c.lr,
                 n < 20 ? " " : "", n < 20 ? guestBacktrace().c_str() : "");
            n++;
        }
    }
    if (a + u32(size) <= s_watchLo || a >= s_watchHi) return;
    const Ctx& c = curCtx();
    logf("watch", "store%d %08X = %08X in %s (lr %08X)", size * 8, a, v, describeAddr(c.curFn).c_str(), c.lr);
    // R2_WATCH_BT=<n>: the guest call chain with the first n stores (who got there)
    static int bt = getenv("R2_WATCH_BT") ? atoi(getenv("R2_WATCH_BT")) : 0;
    if (bt > 0) {
        bt--;
        logf("watch", "  r1 %08X %s", c.r[1], guestBacktrace().c_str());
    }
}

// (diagnostic, R2_HEAP_CHECK) The last kHostWrites writes into guest RAM that do not go through
// a guest store: DMA (disc, ARAM, DSP, locked cache) and dcbz. When the game's
// heap check (hle_game_glre64.cpp) finds a chunk broken, the writes that touched it name the
// writer; none means a guest store did it. Recorded only with R2_HEAP_CHECK (one test otherwise).
bool g_heapCheck = [] {
    const char* v = getenv("R2_HEAP_CHECK");
    return v && *v && strcmp(v, "0") != 0;
}();
namespace {
struct HostWrite {
    u64 tb;
    u32 phys, len, lr, fn, r31;
    const char* who;
};
constexpr u32 kHostWrites = 65536;
HostWrite s_hostWrites[kHostWrites];
std::atomic<u32> s_hostWritePos{0};
}  // namespace

void heapCheckAfterWrite(u32 phys, u32 len, const char* who);  // hle_game_glre64.cpp (R2_HEAP_CHECK=2)
static const bool heapCheckLevel2 = getenv("R2_HEAP_CHECK") && atoi(getenv("R2_HEAP_CHECK")) >= 2;

void heapNoteWrite(u32 phys, u32 len, const char* who) {
    phys &= 0x1FFFFFFFu;
    if (phys >= kMem1Mapped || !len) return;
    const Ctx& c = curCtx();
    // (a run of writes by the same code, each right after the last - dcbz over a buffer - is one
    // entry, so they do not push everything else out; best effort across threads)
    const u32 pos = s_hostWritePos.load(std::memory_order_relaxed);
    if (pos) {
        HostWrite& l = s_hostWrites[(pos - 1) % kHostWrites];
        if (l.who == who && l.lr == c.lr && l.phys + l.len == phys && l.len < 0x100000u) {
            l.len += len, l.tb = tbNow();
            if (heapCheckLevel2) heapCheckAfterWrite(phys, len, who);
            return;
        }
    }
    HostWrite& w = s_hostWrites[s_hostWritePos.fetch_add(1, std::memory_order_relaxed) % kHostWrites];
    w.tb = tbNow(), w.phys = phys, w.len = len, w.lr = c.lr, w.fn = c.curFn, w.r31 = c.r[31], w.who = who;
    if (heapCheckLevel2) heapCheckAfterWrite(phys, len, who);
}

// the recorded writes since sinceTb that touched physical [lo, hi), oldest first (at most max)
std::vector<std::string> heapWritesTouching(u32 lo, u32 hi, u64 sinceTb, size_t max) {
    std::vector<std::string> out;
    const u32 end = s_hostWritePos.load(std::memory_order_relaxed);
    const u32 n = std::min(end, kHostWrites);
    for (u32 k = end - n; k != end; k++) {
        const HostWrite& w = s_hostWrites[k % kHostWrites];
        if (w.tb < sinceTb || w.phys >= hi || w.phys + w.len <= lo) continue;
        char b[200];
        snprintf(b, sizeof b, "%s %08X+%X at %.3f s (lr %08X, r31 %08X, in %s)", w.who, w.phys, w.len,
                 double(w.tb) / double(kTbClock), w.lr, w.r31, describeAddr(w.fn).c_str());
        out.emplace_back(b);
        if (out.size() > max) out.erase(out.begin());
    }
    return out;
}

// Host-side writes into guest memory (DMA, HLE): same R2_WATCH range, physical addresses.
void watchHost(u32 phys, u32 len, const char* who) {
    if (g_heapCheck) [[unlikely]] heapNoteWrite(phys, len, who);
    if (!g_watch) return;
    if (s_watchValHi > s_watchValLo) {  // R2_WATCH_VALUE: words of the DMA'd data
        const u8* d = physPtr(phys & 0x1FFFFFFC, len);
        static int n = 0;
        for (u32 i = 0; d && i + 4 <= len && n < 50; i += 4) {
            const u32 w = u32(d[i] << 24 | d[i + 1] << 16 | d[i + 2] << 8 | d[i + 3]);
            if (w >= s_watchValLo && w < s_watchValHi && (0x80000000u | ((phys & 0x1FFFFFFC) + i)) >= s_watchValMinAddr) {
                logf("watch", "%s wrote %08X at %08X (in %s)", who, w, (phys & 0x1FFFFFFC) + i,
                     describeAddr(curCtx().curFn).c_str());
                n++;
            }
        }
    }
    if (s_watchHi <= s_watchLo) return;
    const u32 lo = s_watchLo & 0x1FFFFFFF, hi = lo + (s_watchHi - s_watchLo);
    phys &= 0x1FFFFFFF;
    if (phys + len <= lo || phys >= hi) return;
    const u8* p = physPtr(lo, 4);
    logf("watch", "%s writes %08X+%X; watched word now %08X (in %s)", who, phys, len,
         p ? u32(p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]) : 0, describeAddr(curCtx().curFn).c_str());
}

// R2_TRACE_COUNT=<from>-<to>[,<from>-<to>...] (seconds since start; needs R2_TRACE=1): how often
// each function ran in each window, written to logs/calls_<from>-<to>.txt when the window ends.
// Comparing two windows (a cutscene and play) shows what only one of them runs.
namespace {
struct CountWindow {
    double from, to;
    bool written = false;
};
std::vector<CountWindow> s_countWindows;
std::unordered_map<u32, u64> s_counts;
int s_countWin = -1;
u64 s_countCheck = 0;
void countCalls(u32 addr) {
    static const bool parsed = [] {
        if (const char* e = getenv("R2_TRACE_COUNT"))
            for (const char* p = e; *p;) {
                char* end;
                const double a = strtod(p, &end);
                if (*end != '-') break;
                const double b = strtod(end + 1, &end);
                s_countWindows.push_back({a, b});
                p = *end == ',' ? end + 1 : end;
            }
        return true;
    }();
    (void)parsed;
    if (s_countWindows.empty()) return;
    if ((++s_countCheck & 0xFFF) == 0) {  // (the clock now and then)
        const double t = double(tbHostNow()) / double(kTbClock);
        if (s_countWin >= 0 && t >= s_countWindows[size_t(s_countWin)].to) {
            CountWindow& w = s_countWindows[size_t(s_countWin)];
            std::vector<std::pair<u32, u64>> v(s_counts.begin(), s_counts.end());
            std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
            char name[64];
            snprintf(name, sizeof name, "/logs/calls_%g-%g.txt", w.from, w.to);
            if (FILE* f = fopen((mods::userDir() + name).c_str(), "w")) {
                for (auto& [a, n] : v) fprintf(f, "%08X %llu\n", a, (unsigned long long)n);
                fclose(f);
            }
            logf("trace", "calls %g-%g s: %zu functions written to logs%s", w.from, w.to, v.size(), name + 5);
            w.written = true;
            s_counts.clear();
            s_countWin = -1;
        }
        if (s_countWin < 0)
            for (size_t i = 0; i < s_countWindows.size(); i++)
                if (!s_countWindows[i].written && t >= s_countWindows[i].from && t < s_countWindows[i].to) s_countWin = int(i);
    }
    if (s_countWin >= 0) s_counts[addr]++;
}
}  // namespace

void traceEnter(Ctx& c, u32 addr) {
    c.curFn = addr;
    countCalls(addr);
    s_ring[s_ringPos & 63] = addr;
    s_ringPos = s_ringPos + 1;
    if (!s_logFns.empty()) [[unlikely]] {
        for (size_t i = 0; i < s_logFns.size(); i++)
            if (s_logFns[i] == addr && (!s_logFnLr[i] || s_logFnLr[i] == c.lr)) {
                logf("call", "%s(r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X f1=%g f2=%g f3=%g) lr=%08X r1=%08X r2=%08X r13=%08X",
                     describeAddr(addr).c_str(), c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.f[1], c.f[2], c.f[3], c.lr, c.r[1],
                     c.r[2], c.r[13]);
                // the first words r3 and r4 point to (a structure argument: e.g. zlib's stream state)
                for (int r = 3; r <= 4; r++) {
                    const u32 p = u32(c.r[r]);
                    if ((p >> 24) != 0x80 && (p >> 24) != 0x81 && !isVm(p)) continue;
                    logf("call", "  [r%d] %08X %08X %08X %08X %08X %08X %08X %08X", r, peekGuest32(p), peekGuest32(p + 4),
                         peekGuest32(p + 8), peekGuest32(p + 12), peekGuest32(p + 16), peekGuest32(p + 20), peekGuest32(p + 24),
                         peekGuest32(p + 28));
                }
                break;
            }
    }
}
void printTraceRing(FILE* f, int n) {
    const u32 pos = s_ringPos;
    for (int i = n; i >= 1; i--) {
        const u32 a = s_ring[(pos - u32(i)) & 63];
        if (!a) continue;
        const char* nm = symName(a);
        fprintf(f, "  %08X %s\n", a, nm ? nm : "");
    }
}
std::string traceRing(int n) {
    std::string out;
    const u32 pos = s_ringPos;
    for (int i = n; i >= 1; i--) {
        const u32 a = s_ring[(pos - u32(i)) & 63];
        if (!a) continue;
        out += describeAddr(a);
        out += i > 1 ? " > " : "";
    }
    return out;
}

// ---------------------------------------------------------------------------------------
// Special purpose registers
// ---------------------------------------------------------------------------------------
u32 lockedCacheStoreLimit(u32 mem, u32 bytes);  // hle_game_glre64.cpp

namespace {
u32 s_spr[1024];
u64 s_tbOffset = 0;  // guest TB = host TB + offset (TBL/TBU writes)
#ifdef __ANDROID__
// (guestTbHoldAfterLastRead, below mftb)
u64 s_tbLastLow = 0;    // the guest time base at the game's last read of its low word
u64 s_tbHold = 0;       // what the game's next reading of the time base returns
u32 s_tbHoldState = 0;  // 2: held until the low word was read; 1: the read after that ends the hold
#endif

void lockedCacheDma() {
    const u32 u = s_spr[922], l = s_spr[923];
    u32 lines = ((u & 0x1F) << 2) | ((l >> 2) & 3);
    if (!lines) lines = 128;
    const u32 mem = u & ~0x1Fu;
    const u32 lc = l & ~0x1Fu;
    const bool load = (l >> 4) & 1;
    u32 bytes = lines * 32;
    // MEM_ADDR is physical; LC_ADDR is the locked cache's effective address (0xE00xxxxx).
    u8* lcp = g_base + kLockedCache + (lc & (kLockedCacheSize - 1));
    if ((lc & (kLockedCacheSize - 1)) + bytes > kLockedCacheSize) fatal("locked cache DMA past the cache: lc=%08X len=%u", lc, bytes);
    if (!load) bytes = lockedCacheStoreLimit(mem, bytes);  // issue #9 (hle_game_glre64.cpp)
    if (bytes) {  // (a store the ring clamp drops whole has none left)
        u8* mp = physPtr(mem, bytes);
        if (!mp) fatal("locked cache DMA to unmapped memory %08X (len %u)", mem, bytes);
        if (load) memcpy(lcp, mp, bytes);
        else memcpy(mp, lcp, bytes);
        if (!load) watchHost(mem, bytes, "locked cache DMA store");
    }
    s_spr[923] &= ~3u;  // T and F clear: done
}
}  // namespace

u32 mfspr(Ctx& c, u32 spr) {
    switch (spr) {
    case 18: return c.dsisr;
    case 19: return c.dar;
    case 22: return decRead();
    case 26: return c.srr0;
    case 27: return c.srr1;
    case 272: case 273: case 274: case 275: return c.sprg[spr - 272];
    // (mfspr 268/269 does not take part in Android's held reading, mftb's below: the SDK reads
    // the time base with mftb, and the hold is for its AI clock measurement only)
    case 268: return u32(tbNow() + s_tbOffset);
    case 269: return u32((tbNow() + s_tbOffset) >> 32);
    case 287: return 0x00083214;  // PVR: Gekko
    case 920: return s_spr[920] & ~0x0F000000u;  // HID2: DMA queue length 0
    case 921: return s_spr[921] & ~1u;           // WPAR: buffer empty
    default: return s_spr[spr & 1023];
    }
}

void mtspr(Ctx& c, u32 spr, u32 v) {
    switch (spr) {
    case 18: c.dsisr = v; return;
    case 19: c.dar = v; return;
    case 22: decWrite(v); return;
    case 26: c.srr0 = v; return;
    case 27: c.srr1 = v; return;
    case 272: case 273: case 274: case 275: c.sprg[spr - 272] = v; return;
    case 284: s_tbOffset = (s_tbOffset & ~0xFFFFFFFFull) + v - u32(tbNow()); return;  // TBL write (approximate)
    case 285: return;                                                                // TBU write
    case 25:
        s_spr[25] = v;
        vmSetSdr1(v);
        return;
    case 921:
        s_spr[921] = v;
        gxResetGatherPipe();
        return;
    case 923:
        s_spr[923] = v;
        if (v & 2) lockedCacheDma();
        return;
    default: s_spr[spr & 1023] = v; return;
    }
}

#ifdef __ANDROID__
u32 mftb(Ctx&, u32 which) {
    if (s_tbHoldState) [[unlikely]] {  // (guestTbHoldAfterLastRead)
        const u64 h = s_tbHold;
        if (s_tbHoldState == 2) {
            if (which != 269) s_tbHoldState = 1;
        } else {
            s_tbHoldState = 0;
            s_tbOffset = h - tbNow();  // the game's time goes on from the held value
        }
        if (which != 269) s_tbLastLow = h;
        return which == 269 ? u32(h >> 32) : u32(h);
    }
    const u64 t = tbNow() + s_tbOffset;
    if (which != 269) s_tbLastLow = t;
    return which == 269 ? u32(t >> 32) : u32(t);
}

// The game's next reading of the time base (OSGetTime: high word, low word, high word again) is
// its last reading plus `plusTb`, whatever the host's clock says, and its time goes on from
// there. For hw.cpp's AI clock measurement, where the SDK accepts only what the console's timing
// gives and a host with slow clock reads never gets there. Only the game's view moves, back by
// the time the host took too long (s_tbOffset: events, retraces and the decrementer run on
// tbNow), and never behind a value the game has read. False, and nothing changes, when there is
// no last reading or it is not within `maxBackTb` before now.
bool guestTbHoldAfterLastRead(u64 plusTb, u64 maxBackTb) {
    if (!s_tbLastLow || s_tbHoldState) return false;
    const u64 h = s_tbLastLow + plusTb, cur = tbNow() + s_tbOffset;
    if (cur < h || cur - h > maxBackTb) return false;
    s_tbHold = h;
    s_tbHoldState = 2;
    return true;
}
#else
u32 mftb(Ctx&, u32 which) {
    const u64 t = tbNow() + s_tbOffset;
    return which == 269 ? u32(t >> 32) : u32(t);
}
#endif

// --- The console's clock --------------------------------------------------------------------
// A GameCube's boot ROM sets the time base from the real-time clock before the game starts: the
// local date and time, counted from 2000-01-01 00:00, in time base ticks. The game reads it with
// OSGetTime (0x80026C84) and OSTicksToCalendarTime (0x80026EFC): Tatooine Training's morning /
// day / evening / night (0x7F326940), a level's day or night and another's music (0x7F32D504,
// 0x7F334490), and the memory card's file times. Before this the guest time base started at 0,
// so the game's clock read midnight, January 1 2000, for the first six hours of every session,
// and Tatooine Training was always at night.
// Only the guest's view moves (s_tbOffset: mftb and mfspr 268/269). Frame pacing, events and the
// decrementer use tbNow() and are unchanged; time base differences (OSGetTick) are the same.
// Automated runs (R2_INPUT, R2_HEADLESS, R2_BACKGROUND, R2_DETERMINISTIC) without R2_CLOCK are
// left exactly as before: the offset stays 0 (the clock counts from 2000-01-01 00:00 at the
// process start) and the EXI real-time clock reads the PC's UTC time (rtcSeconds), so their
// results do not depend on when they run. R2_CLOCK=HH:MM starts the clock at that time on
// 2000-01-01 (tests: each time of day); R2_CLOCK=local the PC's clock.
// For whoever merges this into the experimental line: netplay must count as an automated
// (deterministic) run here (netplay::active() / deterministic()), or the host must send its
// start seconds and tatooine_time in SetupInfo (bump kProtocol). Otherwise the two players get
// different times of day, card file times and the record 0x7F3EBBD4 keeps, and the memory hash
// reports a desync.
namespace {
// days from 1970-01-01 to a date of the (proleptic) Gregorian calendar
s64 daysFromCivil(s64 y, unsigned m, unsigned d) {
    y -= m <= 2;
    const s64 era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + s64(doe) - 719468;
}
constexpr s64 kUnix2000 = 946684800;  // 2000-01-01 00:00 in Unix seconds
bool s_clockAsBefore = false;  // an automated run without R2_CLOCK: offset 0, RTC in UTC
}  // namespace

void timeBaseInit() {
    const char* env = getenv("R2_CLOCK");
    const bool automated = envFlag("R2_BACKGROUND") || envFlag("R2_HEADLESS") || getenv("R2_INPUT") ||
                           envFlag("R2_DETERMINISTIC");
    s64 secs = 0;  // local time since 2000-01-01 00:00
    const char* how = "fixed for an automated run: 2000-01-01 00:00 at start, as before; R2_CLOCK sets it";
    int hh = 0, mm = 0;
    if (env && *env && strcmp(env, "local") != 0) {
        if (sscanf(env, "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh < 24 && mm >= 0 && mm < 60) {
            secs = hh * 3600 + mm * 60;
            how = "R2_CLOCK";
        } else {
            logf("clock", "R2_CLOCK=%s: wants HH:MM or local; the PC's clock is used", env);
            env = "local";
        }
    }
    if ((env && !strcmp(env, "local")) || (!automated && !(env && *env))) {
        const time_t now = time(nullptr);
        tm lt{};
#ifdef _WIN32
        localtime_s(&lt, &now);
#else
        localtime_r(&now, &lt);
#endif
        // the local date and time read as if it were UTC: what the console's clock holds
        secs = daysFromCivil(lt.tm_year + 1900, unsigned(lt.tm_mon + 1), unsigned(lt.tm_mday)) * 86400 +
               lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec - kUnix2000;
        if (secs < 0) secs = 0;
        how = "the PC's local time";
    }
    if (automated && !(env && *env)) {
        // as before this change: nothing moved (the clock reads 2000-01-01 00:00 plus the time
        // since the process started)
        s_clockAsBefore = true;
        logf("clock", "the game's clock starts at 2000-01-01 00:00:00 plus the time since start (%s)", how);
        return;
    }
    s_tbOffset = u64(secs) * kTbClock - tbNow();
    const s64 s = secs % 86400, days = secs / 86400 + kUnix2000 / 86400;
    // (the date back from the day count, for the log)
    s64 z = days + 719468;
    const s64 era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    const s64 y = s64(yoe) + era * 400 + (m <= 2);
    logf("clock", "the game's clock starts at %04lld-%02u-%02u %02lld:%02lld:%02lld (%s)", (long long)y, m, d,
         (long long)(s / 3600), (long long)(s / 60 % 60), (long long)(s % 60), how);
}

// the game's clock now, in seconds since 2000-01-01 00:00
u32 guestClockSeconds() { return u32((tbNow() + s_tbOffset) / kTbClock); }
// the EXI real-time clock: the game's clock; an automated run without R2_CLOCK the PC's UTC time,
// as before this change
u32 rtcSeconds() { return s_clockAsBefore ? u32(time(nullptr) - kUnix2000) : guestClockSeconds(); }

extern volatile u32 g_irqLine;
void mtmsr(Ctx& c, u32 v, u32 pc) {
    c.msr = v;
    if ((v & 0x8000) && (g_irqPending || g_irqLine)) safepoint(c, pc);
}

void dcbz(Ctx&, u32 a) {
    a &= ~31u;
    if (isIo(a)) return;
    memset(hpw(a), 0, 32);
    if (g_heapCheck && isMem1(a)) [[unlikely]] heapNoteWrite(a, 32, "dcbz");
}
void dcbzl(Ctx&, u32 a) {
    a &= ~31u;
    memset(g_base + kLockedCache + (a & (kLockedCacheSize - 1)), 0, 32);
}
void dcbi(Ctx&, u32) {}
void icbi(Ctx&, u32) {}

// System call (PPCSync): nothing to do. Draining a partly filled gather buffer here was tried
// for the post-menu stall and did not help; the SDK pads with NOPs (GXFlush) before syncing.
void sc(Ctx&, u32) {}

void trap(Ctx& c, u32 pc) { logf("cpu", "trap at %08X (lr=%08X)", pc, c.lr); }

void illegal(Ctx& c, u32 pc, u32 word) {
    fatal("illegal instruction %08X at %08X (fn %s)", word, pc, describeAddr(c.curFn).c_str());
}

void rfi(Ctx& c, u32 pc) {
    fatal("rfi at %08X outside the HLE'd context switch (srr0=%08X)", pc, c.srr0);
}

void lswi(Ctx& c, u32 rd, u32 ea, u32 n) {
    u32 r = rd - 1, sh = 0;
    for (u32 i = 0; i < n; i++) {
        if (sh == 0) {
            r = (r + 1) & 31;
            c.r[r] = 0;
            sh = 32;
        }
        sh -= 8;
        c.r[r] |= rd8(ea + i) << sh;
    }
}
void stswi(Ctx& c, u32 rs, u32 ea, u32 n) {
    u32 r = rs - 1, sh = 0;
    for (u32 i = 0; i < n; i++) {
        if (sh == 0) {
            r = (r + 1) & 31;
            sh = 32;
        }
        sh -= 8;
        wr8(ea + i, (c.r[r] >> sh) & 0xFF);
    }
}

// ---------------------------------------------------------------------------------------
// Floating point
// ---------------------------------------------------------------------------------------
double fres(double v) { return double(float(1.0 / v)); }
double frsqrte(double v) { return 1.0 / std::sqrt(v); }

u32 fctiw(Ctx& c, double v, bool truncate) {
    if (v != v) return 0x80000000u;
    double r;
    if (truncate) r = std::trunc(v);
    else {
        switch (c.fpscr & 3) {
        case 0: r = std::nearbyint(v); break;  // host default: round to nearest even
        case 1: r = std::trunc(v); break;
        case 2: r = std::ceil(v); break;
        default: r = std::floor(v); break;
        }
    }
    if (r >= 2147483648.0) return 0x7FFFFFFFu;
    if (r < -2147483648.0) return 0x80000000u;
    return u32(s32(r));
}

static inline s32 sext6(u32 v) { return (v & 0x20) ? s32(v | ~0x3Fu) : s32(v); }

// GQR scale fields (6-bit signed exponents) -> 2^-e for loads, 2^e for stores. A table: ldexp
// was a hot spot (psq_l runs for most float loads in the game's vector code).
struct QuantScales {
    float load[64], store[64];
    QuantScales() {
        for (u32 i = 0; i < 64; i++) {
            load[i] = std::ldexp(1.0f, -sext6(i));
            store[i] = std::ldexp(1.0f, sext6(i));
        }
    }
};
static const QuantScales s_quant;

void psqLoadQ(Ctx& c, u32 fd, u32 a, bool w, u32 gqr) {
    const u32 type = (gqr >> 16) & 7;
    double p0, p1 = 1.0;
    const float scale = s_quant.load[(gqr >> 24) & 0x3F];
    switch (type) {
    case 4:
        p0 = float(rd8(a)) * scale;
        if (!w) p1 = float(rd8(a + 1)) * scale;
        break;
    case 5:
        p0 = float(rd16(a)) * scale;
        if (!w) p1 = float(rd16(a + 2)) * scale;
        break;
    case 6:
        p0 = float(s8(rd8(a))) * scale;
        if (!w) p1 = float(s8(rd8(a + 1))) * scale;
        break;
    case 7:
        p0 = float(s16(rd16(a))) * scale;
        if (!w) p1 = float(s16(rd16(a + 2))) * scale;
        break;
    default:
        p0 = s2d(rd32(a));
        if (!w) p1 = s2d(rd32(a + 4));
        break;
    }
    c.f[fd] = p0;
    c.ps1[fd] = p1;
}

template <typename T>
static T quantize(double v, float scale) {
    float f = float(v) * scale;
    const float lo = float(std::numeric_limits<T>::min()), hi = float(std::numeric_limits<T>::max());
    if (!(f >= lo)) f = lo;  // also NaN
    if (f > hi) f = hi;
    return T(f);
}

void psqStoreQ(Ctx& c, u32 fs, u32 a, bool w, u32 gqr) {
    const u32 type = gqr & 7;
    const float scale = s_quant.store[(gqr >> 8) & 0x3F];
    const double p0 = c.f[fs], p1 = c.ps1[fs];
    switch (type) {
    case 4:
        wr8(a, quantize<u8>(p0, scale));
        if (!w) wr8(a + 1, quantize<u8>(p1, scale));
        break;
    case 5:
        wr16(a, quantize<u16>(p0, scale));
        if (!w) wr16(a + 2, quantize<u16>(p1, scale));
        break;
    case 6:
        wr8(a, u8(quantize<s8>(p0, scale)));
        if (!w) wr8(a + 1, u8(quantize<s8>(p1, scale)));
        break;
    case 7:
        wr16(a, u16(quantize<s16>(p0, scale)));
        if (!w) wr16(a + 2, u16(quantize<s16>(p1, scale)));
        break;
    default:
        wr32(a, d2s(p0));
        if (!w) wr32(a + 4, d2s(p1));
        break;
    }
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "savestate.h"
namespace rt {
void vmSaveState(state::Writer& w);
void vmLoadState(state::Reader& r);

void cpuSaveState(state::Writer& w) {
    w.section("CPU ");
    w.pod(s_spr);
    w.pod(s_tbOffset);
    vmSaveState(w);
}

void cpuLoadState(state::Reader& r) {
    r.section("CPU ");
    r.pod(s_spr);
    r.pod(s_tbOffset);
    // the guest's time base goes on from where it was saved (host time moved on by tbDelta)
    s_tbOffset = u64(s64(s_tbOffset) - r.tbDelta);
    vmLoadState(r);
}
}  // namespace rt
