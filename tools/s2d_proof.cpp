#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
typedef uint32_t u32; typedef uint64_t u64;
static inline double bdbl(u64 v){double d;memcpy(&d,&v,8);return d;}
static inline float bflt(u32 v){float f;memcpy(&f,&v,4);return f;}
static inline u64 dbits(double d){u64 v;memcpy(&v,&d,8);return v;}
bool g_perfS2d=false;
#define CTX_S2D_BODY
inline double s2d(u32 x) {
    // R2_PERF_S2D=1 (perf test switch, off by default): normal numbers and zeros take the hardware
    // conversion, which is exact and gives the same bits (in Red Two the careful path below was ~20%
    // of the game code's time on a Steam Deck: every lfs / psq_l). NaNs (payloads kept, signaling
    // ones not quieted), infinities and denormals take that path. * Ported from Red Two (fdee314,
    // MIT, Copyright (c) 2026 fhclimited).
    const u32 e = x & 0x7F800000u;
    if (g_perfS2d && e != 0x7F800000u && (e != 0 || (x & 0x7FFFFFu) == 0)) [[likely]]
        return double(bflt(x));
    const u64 v = x;
    const u32 exp = (x >> 23) & 0xFF;
    const u32 frac = x & 0x7FFFFF;
    if (exp == 0 && frac != 0) {  // denormal single -> normal double
        u64 e = 1023 - 126;
        u64 f = frac;
        do {
            f <<= 1;
            e -= 1;
        } while ((f & 0x800000) == 0);
        return bdbl(((v & 0x80000000u) << 32) | (e << 52) | ((f & 0x7FFFFF) << 29));
    }
    const u64 y = (exp > 0 && exp < 255) ? u64(!(exp >> 7)) : u64(exp >> 7);
    const u64 z = (y << 61) | (y << 60) | (y << 59);
    return bdbl(((v & 0xC0000000u) << 32) | z | ((v & 0x3FFFFFFFu) << 29));
}
int main(){ std::mt19937_64 r(1); u64 bad=0, n=0;
 auto chk=[&](u32 x){ g_perfS2d=false; u64 a=dbits(s2d(x)); g_perfS2d=true; u64 b=dbits(s2d(x)); n++; if(a!=b){ if(bad<5) printf("diff %08X %016llX %016llX\n",x,(unsigned long long)a,(unsigned long long)b); bad++;} };
 for(u64 i=0;i<=0xFFFFFFFFull;i+=1) chk(u32(i));
 printf("checked %llu, differences %llu\n",(unsigned long long)n,(unsigned long long)bad); }
