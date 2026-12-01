// Proof that the native versions of R2_PERF_HLE (src/runtime/hle_perf.h) are bit-identical to
// the translated functions: each is run against the translated function (orig.cpp, extracted
// from the generated code by run.sh) from the same random guest state, and the whole Ctx, every
// byte of guest memory that can be reached and the log of runtime calls (I/O, page misses,
// quantized paired singles, R2_WATCH, tracing) must come out the same. Everything but a few
// windows of guest memory is unmapped, so a stray access of either version crashes.
//
// Inputs: floats with every class (half the cases with no NaN anywhere, so that the native
// versions run: their inputs then still have infinities and zeros, whose products make NaNs) (zeros, denormals, normals near the over/underflow edges,
// infinities, quiet and signaling NaNs with payloads, random bits), registers holding values
// that are not singles, pointers that overlap each other and the stack frame, misaligned ones,
// the locked cache, VM pages mapped, read-only, unmapped and across a page, I/O addresses,
// quantized GQR0, R2_WATCH and tracing on.
#include <sys/mman.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "hle_perf.h"

namespace rt {

// --- the runtime the translated code links against (the parts it can reach) ---------------
volatile u32 g_irqPending = 0;
bool g_watch = false;
bool g_trace = false;
bool g_perfS2d = false;  // R2_PERF_S2D (on by default in the game: both are tested)
#ifndef R2_FAST_MEM
u8* g_base;
u8* g_vmRead[kVmLen >> 12];
u8* g_vmWrite[kVmLen >> 12];
#else
intptr_t g_vmReadDelta[1u << 20];
intptr_t g_vmWriteDelta[1u << 20];
#endif

static std::vector<u64> s_log;  // runtime calls, in order
static void logv(u64 tag, u64 a, u64 b = 0) {
    s_log.push_back(tag);
    s_log.push_back(a);
    s_log.push_back(b);
}
void watchStore(u32 a, u32 v, int size) { logv(1, a, (u64(v) << 8) | size); }
void watchHost(u32, u32, const char*) {}
u32 ioRead(u32 a, int size) {
    logv(2, a, size);
    return (a * 2654435761u) ^ 0x3F800000u;
}
void ioWrite(u32 a, u32 v, int size) { logv(3, a, (u64(v) << 8) | size); }
static u8* s_missPage;
u8* vmMiss(u32 a, bool write) {
    logv(4, a, write);
    return s_missPage;  // (the game's page fault handler would map a page)
}
u32 rdSplit(u32 a, int n) {
    logv(5, a, n);
    u32 v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | *(vmr(a + i));
    return v;
}
void wrSplit(u32 a, u32 v, int n) {
    logv(6, a, (u64(v) << 8) | n);
    for (int i = 0; i < n; i++) *vmw(a + i) = u8(v >> (8 * (n - 1 - i)));
}
void traceEnter(Ctx&, u32 addr) { logv(7, addr); }
void psqLoadQ(Ctx& c, u32 fd, u32 addr, bool w, u32 gqr) {
    logv(8, addr, (u64(gqr) << 8) | (w << 5) | fd);
    c.f[fd] = double(addr);
    c.ps1[fd] = w ? 1.0 : double(gqr);
}
void psqStoreQ(Ctx&, u32 fs, u32 addr, bool w, u32 gqr) { logv(9, addr, (u64(gqr) << 8) | (w << 5) | fs); }
#ifdef R2_FAST_MEM
// R2_FAST_MEM's out-of-line paths, as vm.cpp has them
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
u64 rd64Slow(u32 a) {
    const u64 hi = rd32(a);
    return (hi << 32) | rd32(a + 4);
}
void wr64Slow(u32 a, u64 v) {
    wr32(a, u32(v >> 32));
    wr32(a + 4, u32(v));
}
void gxFifoWrite(u32 v, int size) { logv(3, 0xCC008000u, (u64(v) << 8) | size); }  // (as ioWrite's)
#endif
double fres(double v) { return double(float(1.0 / v)); }  // (cpu.cpp)
double frsqrte(double v) { return 1.0 / std::sqrt(v); }

}  // namespace rt

using namespace rt;

namespace rt {
void f_8003EBA8(Ctx& c);
void f_8003E7A0(Ctx& c);
void f_8004136C(Ctx& c);
}  // namespace rt

static u8* gbase() { return hp(0); }  // g_base, or R2_FAST_MEM's fixed base

// --- guest memory: small windows, everything else unmapped (a stray access crashes) -------
struct Win {
    u32 a, n;
};
static const Win kWins[] = {
    {0x80038000u, 0x1000},   // MtxQuatScaleTrans's constants (0x80038C28)
    {0x8005F000u, 0x1000},   // MtxConcat's (0.0, 1.0) (0x8005F604)
    {0x80100000u, 0x10000},  // data and stacks
    {0xE0000000u, 0x4000},   // locked cache
};
constexpr u32 kVmBase = 0x7E100000u;  // VM pages: 0, 1 mapped; 2 read-only; 3 unmapped; 4 mapped
constexpr int kVmPages = 5;
static u8* s_vmHost[kVmPages];

static std::mt19937_64 rng(12345);
static u32 rnd(u32 n) { return u32(rng() % n); }

static bool s_noNan = false;  // this case: no NaN anywhere
static u32 randFloatBits0();
static u32 randFloatBits() {
    for (;;) {
        const u32 v = randFloatBits0();
        if (!s_noNan || (v & 0x7FFFFFFFu) <= 0x7F800000u) return v;
    }
}
static u32 randFloatBits0() {
    static const u32 special[] = {
        0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000,
        0xFFC00000, 0x7F800001, 0xFF800001, 0x7FA00000, 0x7FFFFFFF, 0xFFBFFFFF, 0x00000001,
        0x80000001, 0x007FFFFF, 0x807FFFFF, 0x00800000, 0x80800000, 0x7F7FFFFF, 0xFF7FFFFF,
        0x00400000, 0x34000000, 0x5F000000, 0x1F800000, 0x20000000, 0x60000000, 0x3F000000,
    };
    switch (rnd(8)) {
    case 0: return special[rnd(sizeof special / 4)];
    case 1: return u32(rng());                                     // any bits
    case 2: return (rnd(2) << 31) | rnd(0x800000);                  // denormal
    case 3: return (rnd(2) << 31) | ((1 + rnd(24)) << 23) | rnd(0x800000);    // tiny normal
    case 4: return (rnd(2) << 31) | ((230 + rnd(25)) << 23) | rnd(0x800000);  // huge normal
    case 5: return (rnd(2) << 31) | 0x7F800000 | (1 + rnd(0x7FFFFF));         // NaN
    default: {  // ordinary values
        float f = float(std::ldexp(double(rng() % 2000001) / 1000000.0 - 1.0, int(rnd(16)) - 8));
        return __builtin_bit_cast(u32, f);
    }
    }
}
static double randDouble() {
    switch (rnd(4)) {
    case 0: return s2d(randFloatBits());
    case 1: {  // not a single
        const double d = bdbl(rng());
        if (s_noNan && d != d) return 3.0;
        return d;
    }
    case 2: return std::ldexp(double(rng() >> 11), -40);
    default: return s2d(randFloatBits());
    }
}

static void fillMemory() {
    for (auto& w : kWins)
        for (u32 o = 0; o < w.n; o += 4) {
            const u32 v = randFloatBits();
            memcpy(gbase() + w.a + o, &v, 4);  // (byte order is irrelevant for random data)
        }
    for (int p = 0; p < kVmPages; p++)
        for (u32 o = 0; o < 0x1000; o += 4) {
            const u32 v = randFloatBits();
            memcpy(s_vmHost[p] + o, &v, 4);
        }
    memset(s_missPage, 0x5A, 0x1000);
}

// A pointer for a function argument; `others` are the earlier pointers (for overlaps).
static u32 randPtr(const std::vector<u32>& others, u32 len) {
    const u32 k = rnd(100);
    if (k < 45) return 0x80100000u + 0x100 + rnd((0x10000 - 0x300 - len) / 4) * 4;
    if (k < 65 && !others.empty()) {  // overlapping another pointer
        u32 p = others[rnd(u32(others.size()))] + (s32(rnd(25)) - 12) * 4;
        if (p - 0x80100100u < 0xF000u) return p;
        return 0x80108000u;
    }
    if (k < 72) return 0x80100000u + 0x100 + rnd(0xF000) ;  // misaligned
    if (k < 77) return 0xE0000000u + rnd((0x4000 - len) / 4) * 4;  // locked cache
    if (k < 87) return kVmBase + rnd(kVmPages) * 0x1000 + rnd((0x1000 - len) / 4) * 4;
    if (k < 92) return kVmBase + (1 + rnd(kVmPages - 1)) * 0x1000 - 4 * (1 + rnd(len / 4));  // across pages
    if (k < 95) return kVmBase + rnd(kVmPages - 1) * 0x1000 + 0x400 + 1 + rnd(3);  // misaligned VM
    if (k < 97) return 0xCC008000u;  // I/O (the GX FIFO)
    return 0x80100000u + 0x100;
}

struct Snapshot {
    Ctx c;
    std::vector<u8> mem;
    std::vector<u64> log;
};
static void snapMemory(std::vector<u8>& m) {
    m.clear();
    for (auto& w : kWins) m.insert(m.end(), gbase() + w.a, gbase() + w.a + w.n);
    for (int p = 0; p < kVmPages; p++) m.insert(m.end(), s_vmHost[p], s_vmHost[p] + 0x1000);
    m.insert(m.end(), s_missPage, s_missPage + 0x1000);
}
static void restoreMemory(const std::vector<u8>& m) {
    size_t o = 0;
    for (auto& w : kWins) memcpy(gbase() + w.a, &m[o], w.n), o += w.n;
    for (int p = 0; p < kVmPages; p++) memcpy(s_vmHost[p], &m[o], 0x1000), o += 0x1000;
    memcpy(s_missPage, &m[o], 0x1000);
}

struct Fn {
    const char* name;
    void (*orig)(Ctx&);
    bool (*native)(Ctx&);
    std::vector<int> ptrRegs;
    u32 len;
    u32 frame;
};

static long s_nativeNan;  // native runs whose result registers hold a NaN made by an operation
static bool testOne(const Fn& fn, long iters, long& nativeRuns) {
    Snapshot in, a, b;
    long fails = 0;
    for (long it = 0; it < iters; it++) {
        s_noNan = it & 1;
        fillMemory();
        Ctx& c = in.c;
        memset(&c, 0, sizeof c);
        for (int i = 0; i < 32; i++) {
            c.r[i] = u32(rng());
            c.f[i] = randDouble();
            c.ps1[i] = randDouble();
        }
        for (int i = 0; i < 8; i++) c.cr[i] = u8(rnd(16));
        c.fpscr = u32(rng());
        c.so = rnd(2);
        std::vector<u32> ptrs;
        // the stack: in the data window, 8-aligned, with room for the frame
        c.r[1] = rnd(10) ? 0x80100000u + 0x200 + fn.frame + rnd((0xF000 - fn.frame) / 8) * 8
                         : randPtr(ptrs, 8) & ~7u;
        if (c.r[1] - 0x80100000u >= 0x10000 || c.r[1] - fn.frame - 0x80100000u >= 0x10000)
            c.r[1] = 0x80108000u;
        ptrs.push_back(c.r[1] - fn.frame);
        for (int r : fn.ptrRegs) {
            c.r[r] = randPtr(ptrs, fn.len);
            ptrs.push_back(c.r[r]);
        }
        c.gqr[0] = rnd(20) ? 0 : u32(rng()) & 0x3F073F07u;
        g_watch = rnd(50) == 0;
        g_trace = rnd(50) == 0;
        snapMemory(in.mem);

        // the translated function
        s_log.clear();
        a.c = in.c;
        fn.orig(a.c);
        snapMemory(a.mem);
        a.log = s_log;

        // the native one, or the translated one when its guard fails (as hle_game_glre64.cpp)
        restoreMemory(in.mem);
        s_log.clear();
        b.c = in.c;
        if (fn.native(b.c)) {
            nativeRuns++;
            for (int i = 0; i < 16; i++)
                if (b.c.f[i] != b.c.f[i] || b.c.ps1[i] != b.c.ps1[i]) {
                    s_nativeNan++;
                    break;
                }
        }
        else fn.orig(b.c);
        snapMemory(b.mem);
        b.log = s_log;

        const bool same = !memcmp(&a.c, &b.c, sizeof a.c) && a.mem == b.mem && a.log == b.log;
        if (!same) {
            if (fails++ < 5) {
                fprintf(stderr, "%s: MISMATCH at iteration %ld (r1 %08X r3 %08X r4 %08X r5 %08X r6 %08X r7 %08X gqr0 %08X)\n",
                        fn.name, it, in.c.r[1], in.c.r[3], in.c.r[4], in.c.r[5], in.c.r[6], in.c.r[7], in.c.gqr[0]);
                const u8* pa = (const u8*)&a.c;
                const u8* pb = (const u8*)&b.c;
                for (size_t i = 0; i < sizeof a.c; i++)
                    if (pa[i] != pb[i]) {
                        fprintf(stderr, "  ctx byte %zu differs", i);
                        if (i >= 128 && i < 640) {
                            const size_t k = (i - 128) / 8 * 8 + 128;
                            u64 x, y;
                            memcpy(&x, pa + k, 8), memcpy(&y, pb + k, 8);
                            fprintf(stderr, ": %016llX (translated) vs %016llX", (unsigned long long)x, (unsigned long long)y);
                        }
                        fprintf(stderr, "\n");
                        break;
                    }
                for (size_t i = 0; i < a.mem.size(); i++)
                    if (a.mem[i] != b.mem[i]) {
                        fprintf(stderr, "  memory byte %zu differs\n", i);
                        break;
                    }
                if (a.log != b.log) fprintf(stderr, "  log differs (%zu vs %zu)\n", a.log.size(), b.log.size());
            }
        }
        restoreMemory(in.mem);
    }
    return fails == 0;
}

// Speed: the same call over and over on a fixed state (MEM1 pointers), translated vs native.
static void bench(const Fn& fn) {
    fillMemory();
    Ctx c{};
    for (int i = 0; i < 32; i++) c.f[i] = c.ps1[i] = 1.0;
    c.r[1] = 0x80108000u;
    u32 p = 0x80101000u;
    for (int r : fn.ptrRegs) c.r[r] = p, p += 0x100;
    // ordinary floats everywhere (as in play)
    for (u32 o = 0; o < 0x10000; o += 4) {
        float f = float(rnd(2000)) / 1000.f - 1.f;
        u32 v = __builtin_bswap32(__builtin_bit_cast(u32, f));
        memcpy(gbase() + 0x80100000u + o, &v, 4);
    }
    g_watch = g_trace = false;
    c.gqr[0] = 0;
    const Ctx c0 = c;
    const int N = 2000000;
    double t[2];
    for (int k = 0; k < 2; k++) {
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < N; i++) {
            memcpy(c.r, c0.r, sizeof c.r);
            if (k == 0) fn.orig(c);
            else fn.native(c);
            asm volatile("" ::: "memory");
        }
        t[k] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / N;
    }
    printf("  %-18s translated %6.1f ns  native %6.1f ns  (%.2fx)\n", fn.name, t[0], t[1], t[0] / t[1]);
}

int main(int argc, char** argv) {
    const long iters = argc > 1 ? atol(argv[1]) : 200000;
#ifdef PERF_HLE_BENCH
    const bool benchOnly = true;
#else
    const bool benchOnly = false;
#endif
#ifndef R2_FAST_MEM
    g_base = (u8*)mmap(nullptr, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (g_base == MAP_FAILED) return 1;
#else
    if (mmap(R2_GMEM, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1,
             0) != R2_GMEM)
        return 1;
#endif
    for (auto& w : kWins) mprotect(gbase() + w.a, w.n, PROT_READ | PROT_WRITE);
    for (int p = 0; p < kVmPages; p++) {
        s_vmHost[p] = (u8*)aligned_alloc(4096, 4096);
#ifndef R2_FAST_MEM
        const u32 i = (kVmBase - kVmStart) / 0x1000 + p;
        if (p != 3) g_vmRead[i] = s_vmHost[p];
        if (p != 3 && p != 2) g_vmWrite[i] = s_vmHost[p];
#else
        const u32 ga = kVmBase + p * 0x1000;
        const intptr_t d = intptr_t(s_vmHost[p]) - intptr_t(ga);
        if (p != 3) g_vmReadDelta[ga >> 12] = d;
        if (p != 3 && p != 2) g_vmWriteDelta[ga >> 12] = d;
#endif
    }
    printf("memory: %s, guest stores %s R2_WATCH\n",
#ifdef R2_FAST_MEM
           "R2_FAST_MEM",
#else
           "default",
#endif
#ifdef R2_STORE_WATCH
           "test"
#else
           "skip"
#endif
    );
    s_missPage = (u8*)aligned_alloc(4096, 4096);

    const Fn fns[] = {
        {"MtxConcat", f_8003EBA8, perfMtxConcat, {3, 4, 5}, 0x30, 0x40},
        {"MtxMultVec", f_8003E7A0, perfMtxMultVec, {3, 4, 5}, 0x30, 0},
        {"Mtx43ToMtxScaled", f_8004136C, perfMtx43Scaled, {3, 4}, 0x44, 0},
    };
    bool ok = true;
    for (int s2d = 0; s2d < 2 && !benchOnly; s2d++) {
        g_perfS2d = s2d;  // the float loads' careful path, then R2_PERF_S2D's fast one
        for (auto& fn : fns) {
            long native = 0;
            s_nativeNan = 0;
            const bool r = testOne(fn, iters, native);
            printf("%-18s S2D %d %s: %ld cases, %ld through the native version (%ld of them making NaNs)\n",
                   fn.name, s2d, r ? "identical" : "DIFFERS", iters, native, s_nativeNan);
            ok &= r;
        }
    }
    g_perfS2d = true;  // (the game's default, for the speed test)
    if (benchOnly) {
        printf("speed (one thread, same state each call):\n");
        for (auto& fn : fns) bench(fn);
        return 0;
    }
    printf(ok ? "ALL IDENTICAL\n" : "FAILED\n");
    return ok ? 0 : 1;
}
