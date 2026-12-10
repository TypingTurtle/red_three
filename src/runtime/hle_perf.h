// R2_PERF_HLE=1 (off by default): native versions of the hottest SDK matrix routines, with the
// two halves of each paired single in one SSE register. Each does the translated function's
// operations in its order (the same IEEE double multiplies, fmas and adds, each rounded to
// single, lane by lane), so the results are the same bits; tools/hle_test proves it against the
// translated functions (registers, memory, runtime calls).
//
// A native version runs only where that is certain, and otherwise returns false before it has
// changed anything the translated function would not change the same way (the caller then runs
// the translated function):
//  - no R2_WATCH, no tracing, GQR0 float loads and stores (the SDK's setting);
//  - every range touched is plain host memory for the translated code's rd32/wr32 too (MEM1,
//    the locked cache, or a VM page mapped for that access; no I/O, page misses or page splits);
//  - no NaN among the singles loaded: a load keeps a signaling NaN as it is where the SSE
//    conversion would quiet it, and with two NaN operands x86 returns the first one, which the
//    compiler may have swapped in the translated code. Without NaN inputs, a NaN can only be
//    made by an operation (inf * 0, inf - inf): the default NaN, the same either way.
#pragma once
#include "ctx.h"
#include "game_addr.h"

#if defined(__FMA__) && defined(__SSSE3__)
#include <immintrin.h>
#define R2_PERF_HLE_NATIVE 1

namespace rt {

// Host pointers for a guest range of n bytes at a, for reading (r) and writing (w, when wr):
// false unless the translated code's rd32/wr32 would reach plain host memory there for every
// access in the range without calling anything (vmMiss, ioRead/ioWrite, rdSplit/wrSplit):
// MEM1, the locked cache, or one VM page mapped for the access (4-byte aligned).
inline bool perfHost(u32 a, u32 n, bool wr, u8*& r, u8*& w) {
    const u32 e = a + n;
    if (e < a) return false;
    if ((a >= 0x80000000u && e <= 0x81800000u) || (a >= 0xE0000000u && e <= 0xE0004000u)) {
        r = w = hp(a);  // (g_base + a, or the fixed base under R2_FAST_MEM)
        return true;
    }
    if (isVm(a) && !(a & 3) && ((a & 0xFFF) + n) <= 0x1000) {
        // the TLB entries the translated code uses (g_vmRead/g_vmWrite, or R2_FAST_MEM's deltas)
        u8* pr = vmCached(a, false);
        u8* pw = wr ? vmCached(a, true) : nullptr;
        if (!pr || (wr && !pw)) return false;
        r = pr;
        w = pw;
        return true;
    }
    return false;
}

namespace perf {
using V = __m128d;  // (ps0, ps1)
inline __m128i bswap32x4(__m128i v) {
    return _mm_shuffle_epi8(v, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
}
// all ones in the lanes that hold a NaN
inline __m128i nanMask(__m128i f) {
    return _mm_cmpgt_epi32(_mm_and_si128(f, _mm_set1_epi32(0x7FFFFFFF)), _mm_set1_epi32(0x7F800000));
}
// four big-endian singles at p; nan collects NaN lanes
inline __m128 ld4(const u8* p, __m128i& nan) {
    const __m128i v = bswap32x4(_mm_loadu_si128((const __m128i*)p));
    nan = _mm_or_si128(nan, nanMask(v));
    return _mm_castsi128_ps(v);
}
// two big-endian singles at p
inline __m128 ld2(const u8* p, __m128i& nan) {
    const __m128i v = bswap32x4(_mm_loadl_epi64((const __m128i*)p));
    nan = _mm_or_si128(nan, _mm_unpacklo_epi64(nanMask(v), _mm_setzero_si128()));
    return _mm_castsi128_ps(v);
}
inline V lo(__m128 f) { return _mm_cvtps_pd(f); }                  // singles 0, 1 (exact: s2d)
inline V hi(__m128 f) { return _mm_cvtps_pd(_mm_movehl_ps(f, f)); }  // singles 2, 3
inline V rs(V x) { return _mm_cvtps_pd(_mm_cvtpd_ps(x)); }          // rsingle, both lanes
inline V b0(V x) { return _mm_unpacklo_pd(x, x); }
inline V b1(V x) { return _mm_unpackhi_pd(x, x); }
inline V mul(V a, V c) { return rs(_mm_mul_pd(a, c)); }
inline V madd(V a, V c, V b) { return rs(_mm_fmadd_pd(a, c, b)); }  // a * c + b
// psq_st of a pair already rounded to single (d2s is then the exact conversion)
inline void st2(u8* p, V x) {
    _mm_storel_epi64((__m128i*)p, bswap32x4(_mm_castps_si128(_mm_cvtpd_ps(x))));
}
inline void st1(u8* p, V x) {  // stfs of ps0
    const u32 v = __builtin_bswap32(u32(_mm_cvtsi128_si32(_mm_castps_si128(_mm_cvtpd_ps(x)))));
    memcpy(p, &v, 4);
}
inline void setFr(Ctx& c, int n, V x) {
    c.f[n] = _mm_cvtsd_f64(x);
    c.ps1[n] = _mm_cvtsd_f64(_mm_unpackhi_pd(x, x));
}
inline void wrBE32(u8* p, u32 v) {
    v = __builtin_bswap32(v);
    memcpy(p, &v, 4);
}
inline void wrBE64(u8* p, u64 v) {
    wrBE32(p, u32(v >> 32));
    wrBE32(p + 4, u32(v));
}
inline u64 rdBE64(const u8* p) {
    u32 a, b;
    memcpy(&a, p, 4);
    memcpy(&b, p + 4, 4);
    return (u64(__builtin_bswap32(a)) << 32) | __builtin_bswap32(b);
}
inline bool sdkState(const Ctx& c) {
    return !g_trace && !g_watch && ((c.gqr[0] >> 16) & 7) < 4 && (c.gqr[0] & 7) < 4;
}
}  // namespace perf

// 0x8003EBA8 PSMTXConcat (a r4, b r5, ab r3; 3x4 matrices of singles). The translated function
// first stores its stack frame (back chain, f14, f15, f31: the same values whenever it runs, so
// a fallback after that changes nothing), then loads a, b and the (0, 1) at 0x8005F604
// (game_addr.h's psMtxUnit01), then stores ab, then reloads f14, f15, f31 (ps0 only) from the
// frame.
inline bool perfMtxConcat(Ctx& c) {
    using namespace perf;
    if (!sdkState(c)) return false;
    const u32 sp = c.r[1] - 0x40;
    u8 *sr, *sw, *ar, *aw, *br, *bw, *kr, *kw, *dr, *dw;
    if (!perfHost(sp, 0x30, true, sr, sw) || !perfHost(c.r[4], 0x30, false, ar, aw) ||
        !perfHost(c.r[5], 0x30, false, br, bw) ||
        !perfHost(game::kAddr.psMtxUnit01, 8, false, kr, kw) ||
        !perfHost(c.r[3], 0x30, true, dr, dw))
        return false;
    wrBE32(sw, c.r[1]);
    wrBE64(sw + 0x08, dbits(c.f[14]));
    wrBE64(sw + 0x10, dbits(c.f[15]));
    wrBE64(sw + 0x28, dbits(c.f[31]));
    __m128i nan = _mm_setzero_si128();
    const __m128 a01 = ld4(ar, nan), a23 = ld4(ar + 0x10, nan), a45 = ld4(ar + 0x20, nan);
    const __m128 b01 = ld4(br, nan), b23 = ld4(br + 0x10, nan), b45 = ld4(br + 0x20, nan);
    const __m128 kk = ld2(kr, nan);
    if (!_mm_testz_si128(nan, nan)) [[unlikely]] return false;
    const V A0 = lo(a01), A1 = hi(a01), A2 = lo(a23), A3 = hi(a23), A4 = lo(a45), A5 = hi(a45);
    const V B0 = lo(b01), B1 = hi(b01), B2 = lo(b23), B3 = hi(b23), B4 = lo(b45), B5 = hi(b45);
    const V K = lo(kk);
    V F12 = mul(B0, b0(A0));
    V F13 = mul(B1, b0(A0));
    V F14 = mul(B0, b0(A2));
    V F15 = mul(B1, b0(A2));
    F12 = madd(B2, b1(A0), F12);
    F14 = madd(B2, b1(A2), F14);
    F13 = madd(B3, b1(A0), F13);
    F15 = madd(B3, b1(A2), F15);
    F12 = madd(B4, b0(A1), F12);
    F13 = madd(B5, b0(A1), F13);
    F14 = madd(B4, b0(A3), F14);
    F15 = madd(B5, b0(A3), F15);
    F13 = madd(K, b1(A1), F13);
    F15 = madd(K, b1(A3), F15);
    V F2 = mul(B0, b0(A4));
    V F0 = mul(B1, b0(A4));
    F2 = madd(B2, b1(A4), F2);
    F0 = madd(B3, b1(A4), F0);
    F2 = madd(B4, b0(A5), F2);
    F0 = madd(B5, b0(A5), F0);
    F0 = madd(K, b1(A5), F0);
    st2(dw + 0x00, F12);
    st2(dw + 0x10, F14);
    st2(dw + 0x08, F13);
    st2(dw + 0x18, F15);
    st2(dw + 0x20, F2);
    st2(dw + 0x28, F0);
    setFr(c, 0, F0);
    setFr(c, 1, A1);
    setFr(c, 2, F2);
    setFr(c, 3, A3);
    setFr(c, 4, A4);
    setFr(c, 5, A5);
    setFr(c, 6, B0);
    setFr(c, 7, B1);
    setFr(c, 8, B2);
    setFr(c, 9, B3);
    setFr(c, 10, B4);
    setFr(c, 11, B5);
    setFr(c, 12, F12);
    setFr(c, 13, F13);
    setFr(c, 14, F14);
    setFr(c, 15, F15);
    setFr(c, 31, K);
    c.f[14] = bdbl(rdBE64(sr + 0x08));  // (after the stores: ab may overlap the frame)
    c.f[15] = bdbl(rdBE64(sr + 0x10));
    c.f[31] = bdbl(rdBE64(sr + 0x28));
    c.r[6] = game::kAddr.psMtxUnit01;
    return true;
}

// 0x8003E7A0 PSMTXMultVec (m r4, src r5, dst r3): dst = m x (src, 1). All its loads come before
// its stores.
inline bool perfMtxMultVec(Ctx& c) {
    using namespace perf;
    if (!sdkState(c)) return false;
    u8 *mr, *mw, *vr, *vw, *dr, *dw;
    if (!perfHost(c.r[4], 0x30, false, mr, mw) || !perfHost(c.r[5], 0x0C, false, vr, vw) ||
        !perfHost(c.r[3], 0x0C, true, dr, dw))
        return false;
    __m128i nan = _mm_setzero_si128();
    const __m128 m01 = ld4(mr, nan), m23 = ld4(mr + 0x10, nan), m45 = ld4(mr + 0x20, nan);
    const __m128 v01 = ld2(vr, nan);
    u32 z;
    memcpy(&z, vr + 8, 4);
    z = __builtin_bswap32(z);
    if ((z & 0x7FFFFFFFu) > 0x7F800000u) [[unlikely]] return false;
    if (!_mm_testz_si128(nan, nan)) [[unlikely]] return false;
    const V A0 = lo(m01), A1 = hi(m01), A2 = lo(m23), A3 = hi(m23), A4 = lo(m45), A5 = hi(m45);
    const V F6 = lo(v01);
    const V F7 = _mm_setr_pd(double(bflt(z)), 1.0);  // psq_l with W set: (z, 1)
    V F8 = mul(F6, A0), F9 = mul(F6, A2), F10 = mul(F6, A4);
    F8 = madd(F7, A1, F8);
    F9 = madd(F7, A3, F9);
    F10 = madd(F7, A5, F10);
    // ps_sum0: (ps0 + ps1 rounded to single, ps1)
    F8 = _mm_move_sd(F8, rs(_mm_add_sd(F8, b1(F8))));
    F9 = _mm_move_sd(F9, rs(_mm_add_sd(F9, b1(F9))));
    F10 = _mm_move_sd(F10, rs(_mm_add_sd(F10, b1(F10))));
    st1(dw + 0, F8);
    st1(dw + 4, F9);
    st1(dw + 8, F10);
    setFr(c, 0, A0);
    setFr(c, 1, A1);
    setFr(c, 2, A2);
    setFr(c, 3, A3);
    setFr(c, 4, A4);
    setFr(c, 5, A5);
    setFr(c, 6, F6);
    setFr(c, 7, F7);
    setFr(c, 8, F8);
    setFr(c, 9, F9);
    setFr(c, 10, F10);
    return true;
}

// 0x8004136C (src r3: a 3x4 matrix and a scale at +0x40; dst r4): dst = the matrix with its
// columns regrouped, scaled when the scale is not 1. All its loads come before its stores.
inline bool perfMtx43Scaled(Ctx& c) {
    using namespace perf;
    if (!sdkState(c)) return false;
    u8 *mr, *mw, *sr, *sw, *dr, *dw;
    if (!perfHost(c.r[3], 0x30, false, mr, mw) || !perfHost(c.r[3] + 0x40, 4, false, sr, sw) ||
        !perfHost(c.r[4], 0x30, true, dr, dw))
        return false;
    __m128i nan = _mm_setzero_si128();
    const __m128 m01 = ld4(mr, nan), m23 = ld4(mr + 0x10, nan), m45 = ld4(mr + 0x20, nan);
    u32 s;
    memcpy(&s, sr, 4);
    s = __builtin_bswap32(s);
    if ((s & 0x7FFFFFFFu) > 0x7F800000u) [[unlikely]] return false;
    if (!_mm_testz_si128(nan, nan)) [[unlikely]] return false;
    const V F6 = _mm_setr_pd(double(bflt(s)), 1.0);  // psq_l with W set: (s, 1)
    V F0 = lo(m01), F1 = hi(m01), F2 = lo(m23), F3 = hi(m23), F4 = lo(m45);
    const V F5 = hi(m45);
    c.fcmp(0, _mm_cvtsd_f64(F6), 1.0);
    if (!(c.cr[0] & 2)) {
        const V k = b0(F6);
        F0 = mul(F0, k);  // ps_muls0
        F1 = mul(F1, k);
        F2 = mul(F2, k);
        F3 = mul(F3, k);
        F4 = mul(F4, F6);  // ps_mul: (ps0 * s, ps1 * 1)
    }
    const V F7 = _mm_move_sd(F1, F0);  // ps_merge01: (a ps0, b ps1)
    const V F8 = _mm_move_sd(F4, F3);
    const V F9 = _mm_shuffle_pd(F0, F2, 1);  // ps_merge10: (a ps1, b ps0)
    const V F10 = _mm_shuffle_pd(F3, F5, 1);
    const V F11 = _mm_move_sd(F2, F1);
    const V F12 = _mm_move_sd(F5, F4);
    st2(dw + 0x00, F7);
    st2(dw + 0x08, F8);
    st2(dw + 0x10, F9);
    st2(dw + 0x18, F10);
    st2(dw + 0x20, F11);
    st2(dw + 0x28, F12);
    setFr(c, 0, F0);
    setFr(c, 1, F1);
    setFr(c, 2, F2);
    setFr(c, 3, F3);
    setFr(c, 4, F4);
    setFr(c, 5, F5);
    setFr(c, 6, F6);
    setFr(c, 7, F7);
    setFr(c, 8, F8);
    setFr(c, 9, F9);
    setFr(c, 10, F10);
    setFr(c, 11, F11);
    setFr(c, 12, F12);
    c.r[3] = c.r[4];
    return true;
}

}  // namespace rt
#endif
