// R2_FAST_MEM equivalence test (tools/fastmem_test/run.sh): the real vm.cpp and ctx.h, built
// once as the default build and once with -DR2_FAST_MEM=1, run the same random sequence of
// guest accesses (all sizes, reads and writes, MEM1, VM, page crossings, I/O and the GX gather
// pipe, rd64/wr64, psq_l/psq_st pairs) against a PowerPC hashed page table that a stub pager
// edits the way the game's does (pages in on a DSI with random protection, makes pages
// writable on a store fault, and between accesses unmaps, write-protects, clears C, moves pages
// to other frames, with tlbie; sometimes mtsr / SDR1 flushes). Every value read, page fault,
// I/O access, gather-pipe burst and watch report goes to stdout, with a hash of MEM1 and of the
// page table at the end: the two builds' outputs must be identical.
#include <sys/mman.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <ctime>

#include "runtime.h"
#include "game.h"

namespace rt {

u8* g_base = nullptr;
volatile u32 g_irqPending = 0;
bool g_watch = false;
bool g_trace = false;
#ifdef R2_FAST_MEM
u8 g_gxPipe[64];
u32 g_gxPipeLen = 0;
u64 g_gxPipeBytes = 0;
#else
static u8 g_gxPipe[64];
static u32 g_gxPipeLen = 0;
static u64 g_gxPipeBytes = 0;
#endif

static Ctx s_ctx;
static bool s_quiet = false;  // bench: no burst logs
static u64 s_rng = 0;
static u32 rnd() {  // xorshift64*
    s_rng ^= s_rng >> 12;
    s_rng ^= s_rng << 25;
    s_rng ^= s_rng >> 27;
    return u32((s_rng * 0x2545F4914F6CDD1Dull) >> 32);
}

void logf(const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("[%s] ", tag);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}
void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("FATAL ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
    exit(2);
}
std::string describeAddr(u32 a) { return std::to_string(a); }
std::string guestBacktrace() { return ""; }
bool envFlag(const char*) { return false; }
u64 tbNow() { return 0; }
Ctx& curCtx() { return s_ctx; }
void deliverException(Ctx&, u32 exc, u32) { fatal("exception %u", exc); }
u8* physPtr(u32 phys, u32 len) {
    phys &= 0x3FFFFFFF;
    if (phys >= kMem1Mapped || len > kMem1Mapped - phys) return nullptr;
    return g_base + 0x80000000u + phys;
}

// --- I/O, as hw.cpp/gx_fifo.cpp would see it ---------------------------------------------
[[gnu::noinline]] u32 ioRead(u32 a, int size) {
    const u32 v = rnd();
    printf("ioRead %08X/%d -> %08X\n", a, size, v);
    return v;
}
[[gnu::noinline]] static void gxFifoWrite(u32 v, int size);
[[gnu::noinline]] void ioWrite(u32 a, u32 v, int size) {  // (out of line, as hw.cpp is)
    if ((a & 0xFFFFFFF8u) == 0xCC008000u) return gxFifoWrite(v, size);
    printf("ioWrite %08X/%d = %08X\n", a, size, v);
}
[[gnu::noinline]] static void gxFifoWrite(u32 v, int size) {  // as gx_fifo.cpp
    {
        g_gxPipeBytes += u32(size);
        u8* d = g_gxPipe + g_gxPipeLen;
        if (size == 4) {
            const u32 b = __builtin_bswap32(v);
            memcpy(d, &b, 4);
        } else if (size == 2) {
            const u16 b = __builtin_bswap16(u16(v));
            memcpy(d, &b, 2);
        } else {
            *d = u8(v);
        }
        g_gxPipeLen += u32(size);
        if (g_gxPipeLen >= 32) {
            if (s_quiet) {
                g_gxPipeLen -= 32;
                return;
            }
            printf("burst");
            for (int i = 0; i < 32; i++) printf(" %02X", g_gxPipe[i]);
            printf(" (total %llu)\n", (unsigned long long)g_gxPipeBytes);
            g_gxPipeLen -= 32;
            if (g_gxPipeLen) memcpy(g_gxPipe, g_gxPipe + 32, g_gxPipeLen);
        }
    }
}
void watchStore(u32 a, u32 v, int size) { printf("watch %08X/%d = %08X\n", a, size, v); }

// --- the guest's page table and pager ------------------------------------------------------
constexpr u32 kHtab = 0x00800000;  // physical, 64 KiB, SDR1 mask 0
constexpr u32 kVsid = 0x00ABCDE;
constexpr u32 kPages = 48;          // VM pages in play: 0x7F000000 + i * 0x1000 (and a few at 0x7E000000)
constexpr u32 kFrame0 = 0x00400000; // physical frames for them
static u32 pageVa(u32 i) { return (i < 40 ? 0x7F000000u : 0x7E000000u - 40 * 0x1000u) + i * 0x1000u; }
static u32 be32(u32 pa) { return __builtin_bswap32(*reinterpret_cast<u32*>(physPtr(pa, 4))); }
static void setBe32(u32 pa, u32 v) { *reinterpret_cast<u32*>(physPtr(pa, 4)) = __builtin_bswap32(v); }
static u32 ptegFor(u32 ea, u32 h) {
    const u32 pageIndex = (ea >> 12) & 0xFFFF;
    u32 hash = (kVsid & 0x7FFFF) ^ pageIndex;
    if (h) hash = ~hash;
    return kHtab | ((hash & 0x3FF) << 6);
}
// the PTE address of page ea, or 0
static u32 findPte(u32 ea) {
    for (u32 h = 0; h < 2; h++)
        for (u32 i = 0; i < 8; i++) {
            const u32 pa = ptegFor(ea, h) + i * 8, w0 = be32(pa);
            if ((w0 >> 31) && ((w0 >> 7) & 0xFFFFFF) == kVsid && ((w0 >> 6) & 1) == h && (w0 & 0x3F) == ((ea >> 22) & 0x3F))
                return pa;
        }
    return 0;
}
static void mapPage(u32 ea, u32 frame, u32 pp) {
    for (u32 h = 0; h < 2; h++)
        for (u32 i = 0; i < 8; i++) {
            const u32 pa = ptegFor(ea, h) + i * 8;
            if (be32(pa) >> 31) continue;
            setBe32(pa + 4, frame | pp);
            setBe32(pa, 0x80000000u | (kVsid << 7) | (h << 6) | ((ea >> 22) & 0x3F));
            return;
        }
    fatal("PTEG full");
}
static u32 s_nextFrame[kPages];

void dispatch(Ctx& c, u32 addr) {
    if (addr != 0x8003D190u) fatal("dispatch %08X", addr);
    const u32 ea = c.dar & ~0xFFFu;
    printf("DSI %08X dsisr %08X r1 %08X\n", c.dar, c.dsisr, c.r[1]);
    if (c.dsisr & 0x40000000u) {  // not mapped: page in (random protection that allows the access)
        u32 i = 0;
        while (i < kPages && pageVa(i) != ea) i++;
        // (pages next to the test pages, reached by page-crossing accesses: frames of their own)
        const u32 frame = i < kPages ? s_nextFrame[i] : kFrame0 + (kPages * 2 + ((ea >> 12) & 15)) * 0x1000u;
        const bool write = c.dsisr & 0x02000000u;
        const u32 pp = write ? 2 : (rnd() % 3 == 0 ? 1 : 2);
        mapPage(ea, frame, pp);
    } else {  // protection: make it writable
        const u32 pte = findPte(ea);
        setBe32(pte + 4, (be32(pte + 4) & ~3u) | 2);
        tlbie(c, ea);
    }
}

static void pagerChurn() {
    const u32 i = rnd() % kPages, ea = pageVa(i), pte = findPte(ea);
    switch (rnd() % 6) {
    case 0:  // evict
        if (pte) {
            setBe32(pte, 0);
            tlbie(s_ctx, ea);
            printf("evict %08X\n", ea);
        }
        break;
    case 1:  // write-protect
        if (pte) {
            setBe32(pte + 4, (be32(pte + 4) & ~3u) | 1);
            tlbie(s_ctx, ea);
        }
        break;
    case 2:  // clear C (dirty tracking), with tlbie
        if (pte) {
            setBe32(pte + 4, be32(pte + 4) & ~0x80u);
            tlbie(s_ctx, ea);
        }
        break;
    case 3:  // next page-in of it goes to another frame (the pager's frame reuse)
        s_nextFrame[i] = kFrame0 + (rnd() % (kPages * 2)) * 0x1000u;
        break;
    case 4:  // clear C without tlbie (a stale entry: both builds must keep it the same way)
        if (pte && rnd() % 4 == 0) setBe32(pte + 4, be32(pte + 4) & ~0x80u);
        break;
    case 5:
        if (rnd() % 16 == 0) mtsr(s_ctx, 7, kVsid);  // flushes everything
        break;
    }
}

static u32 randAddr(int size) {
    const u32 r = rnd() % 100;
    if (r < 70) {  // VM, mostly near page ends
        const u32 off = rnd() % 4 == 0 ? 0x1000u - u32(rnd() % 12) : (rnd() % 0x1000u);
        return pageVa(rnd() % kPages) + off;
    }
    if (r < 88) return 0x80100000u + (rnd() % 0x2000u) + (rnd() % 2 ? 0 : 0x40000000u);  // MEM1, both views
    if (r < 96) return 0xCC008000u + (rnd() % 8 == 0 ? rnd() % 8 : 0);                   // gather pipe
    (void)size;
    return 0xCC003000u + (rnd() % 0x40u) * 4;                                             // other I/O
}

}  // namespace rt

using namespace rt;

// bench: generated-code-like blocks (registers in Ctx, as the recompiler emits them)
[[gnu::noinline]] static void blkLoad(Ctx& c) {
    for (u32 i = 0; i < 1024; i++) {
        c.r[3] = rd32(c.r[4] + 0x10);
        c.r[5] += c.r[3];
        c.r[4] += 4;
    }
}
[[gnu::noinline]] static void blkLoad4(Ctx& c) {  // a struct read: four fields off one base
    for (u32 i = 0; i < 256; i++) {
        c.r[3] = rd32(c.r[4] + 0x10);
        c.r[5] = rd32(c.r[4] + 0x14);
        c.r[6] = rd32(c.r[4] + 0x18);
        c.r[7] = rd32(c.r[4] + 0x1C);
        c.r[8] += c.r[3] ^ c.r[5] ^ c.r[6] ^ c.r[7];
        c.r[4] += 16;
    }
}
[[gnu::noinline]] static void blkStore4(Ctx& c) {  // a struct write: the base is reloaded after each store
    for (u32 i = 0; i < 256; i++) {
        wr32(c.r[4] + 0x10, c.r[3]);
        wr32(c.r[4] + 0x14, c.r[5]);
        wr32(c.r[4] + 0x18, c.r[6]);
        wr32(c.r[4] + 0x1C, c.r[7]);
        c.r[4] += 16;
    }
}
[[gnu::noinline]] static void blkStore(Ctx& c) {
    for (u32 i = 0; i < 1024; i++) {
        wr32(c.r[4] + 0x10, c.r[5]);
        c.r[5] += 3;
        c.r[4] += 4;
    }
}
[[gnu::noinline]] static void blkLfd(Ctx& c) {
    for (u32 i = 0; i < 512; i++) {
        c.f[1] += bdbl(rd64(c.r[4] + 0x10));
        c.r[4] += 8;
    }
}
[[gnu::noinline]] static void blkPipe(Ctx& c) {
    for (u32 i = 0; i < 1024; i++) wr32(0xCC008000u, c.r[5] + i);
}
static double nowNs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}
static void bench() {
    // every test page mapped writable with C set (one write each), then timed loops
    for (u32 i = 0; i < 40; i++) wr32(pageVa(i), 0);
    s_quiet = true;
    struct { const char* name; void (*fn)(Ctx&); u32 base; u32 n; } cases[] = {
        {"rd32 MEM1", blkLoad, 0x80100000u, 1024},   {"rd32 VM hit", blkLoad, 0x7F000000u, 1024},
        {"wr32 MEM1", blkStore, 0x80100000u, 1024},  {"wr32 VM hit", blkStore, 0x7F000000u, 1024},
        {"rd64 MEM1", blkLfd, 0x80100000u, 512},     {"rd64 VM hit", blkLfd, 0x7F000000u, 512},
        {"rd32x4 MEM1", blkLoad4, 0x80100000u, 1024}, {"rd32x4 VM hit", blkLoad4, 0x7F000000u, 1024},
        {"wr32x4 MEM1", blkStore4, 0x80100000u, 1024}, {"wr32x4 VM hit", blkStore4, 0x7F000000u, 1024},
        {"wr32 GX pipe", blkPipe, 0, 1024},
    };
    for (auto& k : cases) {
        double best = 1e30;
        for (int rep = 0; rep < 7; rep++) {
            const double t0 = nowNs();
            for (int it = 0; it < 2000; it++) {
                s_ctx.r[4] = k.base;
                k.fn(s_ctx);
            }
            const double ns = (nowNs() - t0) / (2000.0 * k.n);
            if (ns < best) best = ns;
        }
        fprintf(stderr, "%-14s %.3f ns/access\n", k.name, best);
    }
}

int main(int argc, char** argv) {
    s_rng = argc > 1 ? strtoull(argv[1], nullptr, 0) : 1;
    const long steps = argc > 2 ? atol(argv[2]) : 200000;
    if (getenv("WATCH")) g_watch = true;
#ifdef R2_FAST_MEM
    void* want = reinterpret_cast<void*>(kGuestBase);
#else
    void* want = reinterpret_cast<void*>(0x0000030000000000ull);  // elsewhere on purpose
#endif
    g_base = static_cast<u8*>(mmap(want, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0));
    if (g_base != want) return printf("mmap failed\n"), 1;
    for (u32 at : {0x80000000u, 0xC0000000u}) mprotect(g_base + at, kMem1Mapped, PROT_READ | PROT_WRITE);
    // (the two MEM1 views are separate here: stores through one are not seen through the other in
    // either build, which is fine for a comparison)
    setBe32(game::kGame.pagerPtr & 0x3FFFFFFF, 0x8003D190u);
    for (u32 i = 0; i < kPages; i++) s_nextFrame[i] = kFrame0 + i * 0x1000u;
    for (u32 p = 0x80100000u; p < 0x80104000u; p += 4) *reinterpret_cast<u32*>(g_base + p) = rnd();
    for (u32 f = 0; f < kPages * 2 + 16; f++)
        for (u32 o = 0; o < 0x1000; o += 4) *reinterpret_cast<u32*>(physPtr(kFrame0 + f * 0x1000 + o, 4)) = rnd();
    mtsr(s_ctx, 7, kVsid);
    vmSetSdr1(kHtab);
    s_ctx.r[1] = 0x80300000u;
    for (int i = 0; i < 8; i++) s_ctx.gqr[i] = 0;

    if (argc > 3 && !strcmp(argv[3], "bench")) {
        bench();
        return 0;
    }
    for (long step = 0; step < steps; step++) {
        if (rnd() % 8 == 0) pagerChurn();
        const u32 op = rnd() % 16;
        int size = 1 << (rnd() % 4);  // 1 2 4 8
        const u32 a = randAddr(size), v = rnd();
        if ((a >> 24) == 0xCC && size == 8 && rnd() % 2) size = 4;
        if (op < 7) {
            u64 x = 0;
            switch (size) {
            case 1: x = rd8(a); break;
            case 2: x = rd16(a); break;
            case 4: x = rd32(a); break;
            default: x = rd64(a); break;
            }
            printf("rd%d %08X -> %llX\n", size * 8, a, (unsigned long long)x);
        } else if (op < 14) {
            switch (size) {
            case 1: wr8(a, v); break;
            case 2: wr16(a, v); break;
            case 4: wr32(a, v); break;
            default: wr64(a, (u64(v) << 32) | rnd()); break;
            }
            printf("wr%d %08X\n", size * 8, a);
        } else if (op == 14) {  // psq_l / psq_st float, single or pair
            const bool w = rnd() % 2;
            psqLoad(s_ctx, 1, a, w, 0);
            printf("psql %08X %d -> %016llX %016llX\n", a, w, (unsigned long long)dbits(s_ctx.f[1]), (unsigned long long)dbits(s_ctx.ps1[1]));
        } else {
            const bool w = rnd() % 2;
            psqStore(s_ctx, 1, a, w, 0);
            printf("psqst %08X %d\n", a, w);
        }
    }
    // final state: MEM1 (with the page table and every frame), pipe
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < kMem1Mapped; i++) h = (h ^ g_base[0x80000000u + i]) * 1099511628211ull;
    for (u32 i = 0; i < kMem1Mapped; i++) h = (h ^ g_base[0xC0000000u + i]) * 1099511628211ull;
    printf("END mem1 %016llX pipe %u bytes %llu\n", (unsigned long long)h, g_gxPipeLen, (unsigned long long)g_gxPipeBytes);
    return 0;
}
