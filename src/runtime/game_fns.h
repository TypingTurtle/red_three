// Generated functions the runtime calls by name, by release.
//
// r2recomp names each function it translates after its guest address (f_<address>, funcs.h), so
// the same game function has another name in each release's generated code: GXGetCPUFifo is
// f_7F6360A0 in the USA build and f_7F63654C in the European one. The runtime calls these
// through gfn::<name>, a reference to this build's generated function: the call is the direct
// call it was (no wrapper, no table), template arguments name the same function, and one source
// compiles for every release.
//
// R2_GAME_FNS(X) lists them as X(name, GLRE64, GLRP64, GWXJ13, why), each column the function's
// address as 8 hex digits without 0x (it becomes both the identifier f_<column> and the number
// 0x<column>), 0 for not mapped yet. France (GLRF64) and Germany (GLRD64) use the GLRP64 column
// (game_addr.h: the same main.dol). A build for a release with a 0 in its column stops below.
//
// Hooked functions (config/<ID>/hooks.txt: hle) are not listed: r2recomp writes orig_<name>()
// into funcs.h for each, which runs the game's own body under any release (call those instead of
// f_<address>_orig).
//
// The Europe and Japan columns come from those releases' main.dols (each function matched by its
// code, all high confidence, all present in that build's functions.txt; Japan's also checked as
// the callee at each return address game_addr.h lists).
#pragma once
#include <cstdint>

#include "funcs.h"      // this build's generated functions (gen/: from this release's main.dol)
#include "game_addr.h"  // R2_GAME_PAL, kAddr (checked against below)

// clang-format off
#define R2_GAME_FNS(X) \
    /* OS (hle_game_glre64.cpp: the GPU ring) */ \
    X(OSDisableInterrupts, 80022F20, 80022FC0, 80022FC0, "OSDisableInterrupts") \
    X(OSRestoreInterrupts, 80022F48, 80022FE8, 80022FE8, "OSRestoreInterrupts") \
    X(HeapAlloc,          80004330, 80004330, 80004330, "the main heap's allocator (GfxFifoSetup: the new FIFO's memory)") \
    X(FreeObject,         800049B0, 800049B0, 800049B0, "frees an object (GpuRingDestroy's third call)") \
    X(ClearBytes,         8003D410, 8003D554, 8003D554, "clears a block of memory (GfxFifoSetup)") \
    X(MemToVm,            80007754, 800077E8, 800077E8, "hands memory to the VM as a pool of frames (GfxFifoSetup)") \
    /* GpuRingDestroy's calls (it is replaced; these are its own) */ \
    X(RingCallbackOff,    7F637E20, 7F6382CC, 7F63854C, "GpuRingDestroy's first call: the GX callback off") \
    X(RingDestroySecond,  80021D04, 80021DA4, 80021DA4, "GpuRingDestroy's second call") \
    /* GfxFifoSetup's calls (GX and the switch) */ \
    X(GXGetCPUFifo,       7F6360A0, 7F63654C, 7F6367CC, "GXGetCPUFifo") \
    X(GXGetFifoBase,      7F635D44, 7F6361F0, 7F636470, "GXGetFifoBase") \
    X(GXInitFifoBase,     7F6357F8, 7F635CA4, 7F635F24, "GXInitFifoBase") \
    X(GXFifoWatermarks,   7F6358D4, 7F635D80, 7F636000, "sets the FIFO's watermarks") \
    X(FifoSwitch,         7F3B7528, 7F3B774C, 7F3B7834, "waits for the GPU, then moves the CPU and GP to the new FIFO") \
    /* Save, scenes, streams */ \
    X(SceneSeen,          7F318380, 7F3184B0, 7F3184F8, "the save's seen bit for a scene id") \
    X(ProgressLoad,       7F316454, 7F316530, 7F316554, "loads the save's progress block (hle_ProgressLoad's original)") \
    X(StreamRecordLookup, 7F2064BC, 7F2064BC, 7F2064BC, "the I/O request's record (the stream read callback's lookup)") \
    X(StreamReadDone,     7F3E80A0, 7F3E8104, 7F3E81EC, "the stream read callback (hle_StreamReadDone's original)") \
    X(HandleLookup,       7F2FC4E0, 7F2FC554, 7F2FC578, "the game's handle lookup (a scene's paused object)") \
    X(TextPauseUpdate,    7F383450, 7F383660, 7F383748, "a scene's text pause event (hle_TextPauseUpdate's original)") \
    X(ObjectPauseUpdate,  7F3854B0, 7F3856C0, 7F3857A8, "a scene's object pause event (hle_ObjectPauseUpdate's original)") \
    /* Aiming (replaced by replaceFn; the originals) */ \
    X(AtstAim,            7F474C68, 7F474D80, 7F474E74, "the player's AT-ST aim") \
    X(AtstAim2,           7F47A7EC, 7F47A904, 7F47A9F8, "its twin for the other walker") \
    X(TurretAim1,         7F4539E4, 7F453AFC, 7F453BF0, "a turret's aim") \
    X(TurretAim2,         7F455A5C, 7F455B74, 7F455C68, "a turret's aim") \
    X(TurretAim3,         7F45B2A8, 7F45B3C0, 7F45B4B4, "a turret's aim") \
    X(TurretAim4,         7F45D638, 7F45D750, 7F45D844, "a turret's aim") \
    X(TurretAim5,         7F46FDF8, 7F46FF10, 7F470004, "a turret's aim") \
    /* The flight stick's flight model (replaced by replaceFn; the originals) */ \
    X(FighterRates,       7F43F5EC, 7F43F704, 7F43F7EC, "the fighters' rate step") \
    X(FighterLimits,      7F440FE4, 7F4410FC, 7F4411E4, "the fighters' step limiter") \
    X(FighterRotate,      7F441AB4, 7F441BCC, 7F441CB4, "the fighters' rotation step") \
    X(FighterSpeed1,      7F4478EC, 7F447A04, 7F447AF8, "a fighter class's speed step") \
    X(FighterSpeed2,      7F44C3E0, 7F44C4F8, 7F44C5EC, "a fighter class's speed step") \
    X(FighterSpeed3,      7F451B5C, 7F451C74, 7F451D68, "a fighter class's speed step") \
    X(FighterSpeed4,      7F46448C, 7F4645A4, 7F464698, "a fighter class's speed step") \
    X(FighterSpeed5,      7F46A494, 7F46A5AC, 7F46A6A0, "a fighter class's speed step") \
    X(FighterSpeed6,      7F48CC0C, 7F48CD24, 7F48CE18, "a fighter class's speed step")
// clang-format on

// The column token as a number (0x<token>) and as the generated function (f_<token>).
#define R2_GAME_FN_NUM_(a) 0x##a##u
#define R2_GAME_FN_NUM(a) R2_GAME_FN_NUM_(a)
#define R2_GAME_FN_ID_(a) f_##a
#define R2_GAME_FN_ID(a) R2_GAME_FN_ID_(a)
// Whether a column token is 0 (not mapped): R2_GAME_FN_UNMAPPED(0) is 1, of an address 0.
#define R2_GAME_FN_PROBE_0 ~, 1
#define R2_GAME_FN_SECOND_(a, b, ...) b
#define R2_GAME_FN_SECOND(...) R2_GAME_FN_SECOND_(__VA_ARGS__)
#define R2_GAME_FN_UNMAPPED_(a) R2_GAME_FN_SECOND(R2_GAME_FN_PROBE_##a, 0, ~)
#define R2_GAME_FN_UNMAPPED(a) R2_GAME_FN_UNMAPPED_(a)
#define R2_GAME_FN_CAT_(a, b) a##b
#define R2_GAME_FN_CAT(a, b) R2_GAME_FN_CAT_(a, b)
// One alias: a reference to the generated function, or (not mapped) a deleted function of that
// name, so a call names what is missing.
#define R2_GAME_FN_ALIAS_0(name, a) inline constexpr void (&name)(Ctx&) = R2_GAME_FN_ID(a);
#define R2_GAME_FN_ALIAS_1(name, a) void name(Ctx&) = delete;
#define R2_GAME_FN_ALIAS(name, a) R2_GAME_FN_CAT(R2_GAME_FN_ALIAS_, R2_GAME_FN_UNMAPPED(a))(name, a)

namespace rt {

namespace game {
// Every release's column as numbers, whatever this build is for.
struct Fns {
#define R2_GAME_FN_FIELD(name, glre64, glrp64, gwxj13, why) uint32_t name;
    R2_GAME_FNS(R2_GAME_FN_FIELD)
#undef R2_GAME_FN_FIELD
};
#define R2_GAME_FN_COL_E(name, glre64, glrp64, gwxj13, why) R2_GAME_FN_NUM(glre64),
#define R2_GAME_FN_COL_P(name, glre64, glrp64, gwxj13, why) R2_GAME_FN_NUM(glrp64),
#define R2_GAME_FN_COL_J(name, glre64, glrp64, gwxj13, why) R2_GAME_FN_NUM(gwxj13),
inline constexpr Fns kFnGLRE64 = {R2_GAME_FNS(R2_GAME_FN_COL_E)};
inline constexpr Fns kFnGLRP64 = {R2_GAME_FNS(R2_GAME_FN_COL_P)};
inline constexpr Fns kFnGWXJ13 = {R2_GAME_FNS(R2_GAME_FN_COL_J)};
#undef R2_GAME_FN_COL_E
#undef R2_GAME_FN_COL_P
#undef R2_GAME_FN_COL_J

namespace detail {
constexpr bool complete(const Fns& f) {
    return true
#define R2_GAME_FN_SET(name, glre64, glrp64, gwxj13, why) && f.name != 0
        R2_GAME_FNS(R2_GAME_FN_SET)
#undef R2_GAME_FN_SET
        ;
}
// The functions game_addr.h also has (hleInit replaces them by address): the same in a column.
constexpr bool agrees(const Fns& f, const Addrs& a) {
    return (!f.ProgressLoad || f.ProgressLoad == a.progressLoadFn) &&
           (!f.StreamReadDone || f.StreamReadDone == a.streamReadDoneFn) &&
           (!f.TextPauseUpdate || f.TextPauseUpdate == a.textPauseUpdateFn) &&
           (!f.ObjectPauseUpdate || f.ObjectPauseUpdate == a.objectPauseUpdateFn) &&
           (!f.AtstAim || f.AtstAim == a.atstAimFn) && (!f.AtstAim2 || f.AtstAim2 == a.atstAim2Fn) &&
           (!f.TurretAim1 || f.TurretAim1 == a.turretAim1Fn) && (!f.TurretAim2 || f.TurretAim2 == a.turretAim2Fn) &&
           (!f.TurretAim3 || f.TurretAim3 == a.turretAim3Fn) && (!f.TurretAim4 || f.TurretAim4 == a.turretAim4Fn) &&
           (!f.TurretAim5 || f.TurretAim5 == a.turretAim5Fn) &&
           (!f.FighterRates || f.FighterRates == a.fighterRatesFn) && (!f.FighterLimits || f.FighterLimits == a.fighterLimitsFn) &&
           (!f.FighterRotate || f.FighterRotate == a.fighterRotateFn) &&
           (!f.FighterSpeed1 || f.FighterSpeed1 == a.fighterSpeed1Fn) && (!f.FighterSpeed2 || f.FighterSpeed2 == a.fighterSpeed2Fn) &&
           (!f.FighterSpeed3 || f.FighterSpeed3 == a.fighterSpeed3Fn) && (!f.FighterSpeed4 || f.FighterSpeed4 == a.fighterSpeed4Fn) &&
           (!f.FighterSpeed5 || f.FighterSpeed5 == a.fighterSpeed5Fn) && (!f.FighterSpeed6 || f.FighterSpeed6 == a.fighterSpeed6Fn);
}
}  // namespace detail
static_assert(detail::agrees(kFnGLRE64, kAddrGLRE64) && detail::agrees(kFnGLRP64, kAddrGLRP64) &&
                  detail::agrees(kFnGWXJ13, kAddrGWXJ13),
              "game_fns.h and game_addr.h disagree on a function both list");

// This build's column (as game_addr.h picks kAddr).
#if defined(R2_GAME_PAL)
inline constexpr const Fns& kFn = kFnGLRP64;
#elif defined(R2_GAME_GWXJ13)
inline constexpr const Fns& kFn = kFnGWXJ13;
#else
inline constexpr const Fns& kFn = kFnGLRE64;
#endif
static_assert(detail::complete(kFn),
              "game_fns.h: this release's column still has 0 entries (not mapped yet): fill them in "
              "from its disc (tools/region_map.py: runtime_addresses.txt, docs/REGIONS.md)");
}  // namespace game

// gfn::<name>(c): this build's generated function.
namespace gfn {
#if defined(R2_GAME_PAL)
#define R2_GAME_FN_PICK(name, glre64, glrp64, gwxj13, why) R2_GAME_FN_ALIAS(name, glrp64)
#elif defined(R2_GAME_GWXJ13)
#define R2_GAME_FN_PICK(name, glre64, glrp64, gwxj13, why) R2_GAME_FN_ALIAS(name, gwxj13)
#else
#define R2_GAME_FN_PICK(name, glre64, glrp64, gwxj13, why) R2_GAME_FN_ALIAS(name, glre64)
#endif
R2_GAME_FNS(R2_GAME_FN_PICK)
#undef R2_GAME_FN_PICK
}  // namespace gfn

}  // namespace rt
