// R2_FLAT_CALLS equivalence test (tools/flatcalls_test/run.sh): the real cpu.cpp (tableInit,
// lookupFn, replaceFn, dispatch) and ctx.h, built once as the default build and once with
// -DR2_FLAT_CALLS=1, call the same addresses through dispatch and log what ran: a recompiled
// function (by its id), the interpreter, or a fatal error. The logs must be identical; with
// R2_FLAT_CALLS_CHECK=1 cpu.cpp's own check must find no mismatch either.
// The function table (table_test.cpp) is written by run.sh: the addresses of a real
// gen/table.cpp, or a layout like the game's, each with tf<id>, which leaves its id in r3.
// Usage: flatcalls_test <seed> <calls> [corrupt]   (corrupt: shift a flat range by a word,
// which must show as a difference: the test of the test)
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "flatcalls_test.h"
#include "hw/gx_fifo.h"
#include "mods.h"
#include "runtime.h"
#include "savestate.h"
#include "table.h"

namespace rt {
struct Fatal {};
static Ctx s_ctx;

// --- what cpu.cpp refers to (the test calls none of it but logf, fatal, interpret) ----------
bool g_detLoops = false;  // (the deterministic clock: never on here)
void detAdvanceOn(u64) {}
bool deterministic() { return false; }
void logf(const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%s] ", tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
[[noreturn]] void fatal(const char*, ...) { throw Fatal{}; }
void interpret(Ctx& c, u32 addr) { c.r[3] = 0xEEEE0000u, c.r[4] = addr; }
bool envFlag(const char* name) {
    const char* v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}
std::string describeAddr(u32 a) {
    char b[16];
    snprintf(b, sizeof b, "%08X", a);
    return b;
}
const char* symName(u32) { return nullptr; }
std::string guestBacktrace() { return {}; }
Ctx& curCtx() { return s_ctx; }
u8* g_base = nullptr;
volatile u32 g_irqLine = 0;
#ifdef R2_FAST_MEM
intptr_t g_vmReadDelta[1u << 20], g_vmWriteDelta[1u << 20];
u32 vmRdSlow(u32, int) { fatal("vmRdSlow"); }
void vmWrSlow(u32, u32, int) { fatal("vmWrSlow"); }
#else
u8* g_vmRead[kVmLen >> 12];
u8* g_vmWrite[kVmLen >> 12];
#endif
u8* vmMiss(u32, bool) { fatal("vmMiss"); }
u32 ioRead(u32, int) { fatal("ioRead"); }
void ioWrite(u32, u32, int) { fatal("ioWrite"); }
void gxFifoWrite(u32, int) { fatal("gxFifoWrite"); }
void gxResetGatherPipe() {}
u32 peekGuest32(u32) { return 0; }
u8* physPtr(u32, u32) { return nullptr; }
void heapCheckAfterWrite(u32, u32, const char*) {}
u32 lockedCacheStoreLimit(u32, u32 bytes) { return bytes; }
u64 tbNow() { return 0; }
u64 tbHostNow() { return 0; }
u32 decRead() { return 0; }
void decWrite(u32) {}
void vmSetSdr1(u32) {}
void safepoint(Ctx&, u32) {}
void vmSaveState(state::Writer&) {}
void vmLoadState(state::Reader&) {}
namespace mods {
std::string userDir() { return "."; }
}  // namespace mods
}  // namespace rt

using namespace rt;

// one call: what ran
static std::string call(u32 addr) {
    s_ctx.r[3] = 0xDEAD0000u, s_ctx.r[4] = 0;
    char b[64];
    try {
        dispatch(s_ctx, addr);
    } catch (Fatal&) {
        snprintf(b, sizeof b, "%08X fatal", addr);
        return b;
    }
    if (s_ctx.r[3] == 0xEEEE0000u) snprintf(b, sizeof b, "%08X interp %08X", addr, s_ctx.r[4]);
    else snprintf(b, sizeof b, "%08X fn %u", addr, s_ctx.r[3]);
    return b;
}

int main(int argc, char** argv) {
    const unsigned seed = argc > 1 ? unsigned(atoi(argv[1])) : 1;
    const long calls = argc > 2 ? atol(argv[2]) : 1000000;
    const bool corrupt = argc > 3 && !strcmp(argv[3], "corrupt");
    tableInit();
#ifdef R2_FLAT_CALLS
    if (corrupt) g_flatCalls[0].base += 4;
#else
    (void)corrupt;
#endif
    std::vector<u32> addrs(g_funcCount);
    for (u32 i = 0; i < g_funcCount; i++) addrs[i] = g_funcTable[i].addr;
    std::mt19937 rng(seed);
    auto pick = [&]() -> u32 {
        const u32 a = addrs[rng() % addrs.size()];
        switch (rng() % 16) {
        case 0: return a + 4 * (rng() % 64) - 128;  // (near a function: inside one, or a gap)
        case 1: return a + 1 + rng() % 3;           // unaligned
        case 2: return u32(rng());                  // anywhere
        case 3: return 0x80000000u + (rng() % 0x01800000u & ~3u);  // MEM1 (heap code)
        case 4: return 0x7E000000u + (rng() % 0x02000000u & ~3u);  // VM
        default: return a;                          // a function (most calls)
        }
    };
    // the edges of every cluster of addresses (gaps over 1 MiB: tableInit's regions)
    std::vector<u32> edges;
    for (u32 i = 0; i < g_funcCount; i++) {
        const u32 a = addrs[i];
        if (i == 0 || a - addrs[i - 1] >= 0x100000u)
            for (u32 d : {0u, 1u, 2u, 3u, 4u}) edges.push_back(a - d), edges.push_back(a + d);
        if (i + 1 == g_funcCount || addrs[i + 1] - a >= 0x100000u)
            for (u32 d : {0u, 1u, 2u, 3u, 4u, 8u}) edges.push_back(a - d), edges.push_back(a + d);
    }
    unsigned long long h = 1469598103934665603ull;
    auto out = [&](const std::string& s, bool print) {
        for (char ch : s) h = (h ^ u8(ch)) * 1099511628211ull;
        if (print) puts(s.c_str());
    };
    for (u32 a : edges) out(call(a), true);
    for (long i = 0; i < calls; i++) out(call(pick()), i < 2000);
    // a hook (replaceFn, as hleInit does) in each cluster: seen by every later call
    for (u32 i = 0, n = 0; i < g_funcCount && n < 8; i += std::max(1u, g_funcCount / 8), n++) {
        replaceFn(addrs[i], &tf<kTestFns - 1>);
        out(call(addrs[i]), true);
    }
    for (long i = 0; i < calls / 4; i++) out(call(pick()), false);
    printf("hash %016llX\n", h);
    return 0;
}
