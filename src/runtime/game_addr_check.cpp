// Compile-time proof that the address table (game_addr.h) holds exactly the values the runtime
// used as literals before it existed. Every USA entry (kAddrGLRE64, the USA column, whatever
// release this build is for) is compared with the literal it replaced, and in a USA build the
// places that now read the table are compared too, so a wrong entry or a wrong use stops the
// build instead of changing what the game does. This file makes no code.
#include "ctx.h"
#include "game.h"
#include "game_addr.h"

namespace {

constexpr const rt::game::Addrs& kUsa = rt::game::kAddrGLRE64;

// The literals as they were written in game.h, ctx.h and hle_perf.h (rel-0.3.2).
static_assert(kUsa.pagerPtr == 0x800A1C28u);
static_assert(kUsa.vmSlotArrayPtr == 0x800A1BFCu);
static_assert(kUsa.vmSlotMapPtr == 0x800A1C10u);
static_assert(kUsa.vmBase == 0x7E000000u);
static_assert(kUsa.salAIBufferBase == 0x800A27E4u);
static_assert(kUsa.salLogicIsWaiting == 0x800A27DCu);
static_assert(kUsa.salLogicActive == 0x800A27D8u);
static_assert(kUsa.sdkTextLo == 0x80003100u);
static_assert(kUsa.sdkTextHi == 0x80041E60u);
static_assert(kUsa.vmTextLo == 0x7F200000u);
static_assert(kUsa.vmTextHi == 0x7F6670A8u);
static_assert(kUsa.psMtxUnit01 == 0x8005F604u);

// hle_game_glre64.cpp as written at e0019af: small-data slots and r13.
static_assert(kUsa.sdaBase == 0x800A88A0u);
static_assert(kUsa.sdaGpuRing == 0x7FE0u);
static_assert(kUsa.sdaMovieManager == 0x7AA0);
static_assert(kUsa.sdaGameObject == 0x7F98);
static_assert(kUsa.sdaPlayer2Craft == 0x5C94u);
static_assert(kUsa.sdaCpuFifo == 0x7AE0);
static_assert(kUsa.sdaFifoMem == 0x7ADC);
static_assert(kUsa.sdaFifoSize == 0x7AD8);
static_assert(kUsa.sdaFifoReady == 0x7AD0);
// Added with the European port (no literal before it): r13-32632, the f32 SetRefreshRate
// (0x7F2071AC, the same in both releases) writes, read from the code.
static_assert(kUsa.sdaRefreshHz == 0x7F78u && rt::game::kAddrGLRP64.sdaRefreshHz == 0x7F78u &&
              rt::game::kAddrGWXJ13.sdaRefreshHz == 0x7F78u);
// Added for Tatooine Training's time of day (no literal before it): r13-31888, written by
// 0x7F326940 (stw r0,-31888(r13)) and read by the level's setup 0x7F325E24. Europe and Japan: the
// same offset assumed (no small-data offset moved, docs/REGIONS.md) but not checked in their code
// (no regional data map in the repo), so only the USA build writes it (settings.h
// kTatooineTimeVerified).
static_assert(kUsa.sdaTimeOfDay == 0x7C90u && rt::game::kAddrGLRP64.sdaTimeOfDay == 0x7C90u &&
              rt::game::kAddrGWXJ13.sdaTimeOfDay == 0x7C90u);
// Added for any_craft (no literal before it): r13-31880, the mission BuildHangar (0x7F334490)
// stored at 0x7F334534. Europe and Japan: the same offset assumed, not checked in their code, so
// only the USA build reads it (settings.h kAnyCraftVerified).
// Added for same_craft (no literal before it): r13-32660, the level object (0x7F4B63C8 reads it;
// the co-op notes' "level object r13-0x7F94"). Europe and Japan as above (kAnyCraftVerified).
static_assert(kUsa.sdaLevelObject == 0x7F94u && rt::game::kAddrGLRP64.sdaLevelObject == 0x7F94u &&
              rt::game::kAddrGWXJ13.sdaLevelObject == 0x7F94u);
// Added for same_craft (no literal before it): r13-31908, the level number the level factory
// 0x7F31ACE8 stores (0x7F31AE88 and three more), before the new level's pointers are stored.
// Europe and Japan as above (kAnyCraftVerified).
static_assert(kUsa.sdaLevelNumber == 0x7CA4u && rt::game::kAddrGLRP64.sdaLevelNumber == 0x7CA4u &&
              rt::game::kAddrGWXJ13.sdaLevelNumber == 0x7CA4u);
static_assert(kUsa.sdaHangarMission == 0x7C78u && rt::game::kAddrGLRP64.sdaHangarMission == 0x7C78u &&
              rt::game::kAddrGWXJ13.sdaHangarMission == 0x7C78u);

// hle_game_glre64.cpp as written at e0019af: The GPU ring and the matrix streams' stores.
static_assert(kUsa.streamFlushLr == 0x7F3A95DCu);
static_assert(kUsa.ringDestroyRetGxCallback == 0x8000AB78u);
static_assert(kUsa.ringDestroyRetSecond == 0x8000AB80u);
static_assert(kUsa.ringDestroyRetFreeObject == 0x8000AB90u);

// hle_game_glre64.cpp as written at e0019af: The wide view's callers, by return address; the heap check.
static_assert(kUsa.tileLoopRet == 0x7F35E2A0u);
static_assert(kUsa.particleViewsRet == 0x7F346960u && kUsa.terrainViewsRet == 0x7F35AA6Cu && kUsa.sdaDistanceFade == 0x7B80u);
static_assert(kUsa.targetingScale == 0x7F864E40u && kUsa.targetingPlace == 0x7F86510Cu);
static_assert(kUsa.spanSizeRet == 0x7F35CD9Cu);
static_assert(kUsa.heapMallocState == 0x8005FC64u);
static_assert(kUsa.cameraUpdateRet == 0x7F3AA480u);
static_assert(kUsa.sceneCameraRet == 0x7F5BC940u);

// hle_game_glre64.cpp as written at e0019af: Data: HUD, cutscenes, the save's progress block, the hangar.
static_assert(kUsa.hudPanelState == 0x7F863F50u);
static_assert(kUsa.csSceneVtable == 0x7F756630u);
static_assert(kUsa.progressBlock == 0x7F824EA8u);
static_assert(kUsa.fadeState == 0x7F814EACu);  // the 0.3.2 instant skip (skip-instant)
static_assert(kUsa.sceneRowValue == 0x7F66C9F0u);
static_assert(kUsa.sceneRowTable == 0x7F7391ECu);
static_assert(kUsa.targetingHud == 0x7F5B4298u);
static_assert(kUsa.targetingHudEnd == 0x7F5B59B0u);
static_assert(kUsa.hudTransform == 0x8009EEACu);
static_assert(kUsa.hangarShown == 0x7F66CE44u);
static_assert(kUsa.hangarFlyable == 0x7F66CE88u);
static_assert(kUsa.hangarOffered == 0x7F66CECCu);

// hle_game_glre64.cpp as written at e0019af: Stream reads; GfxFifoSetup's return addresses and FIFO objects.
static_assert(kUsa.streamReadDoneRet == 0x7F3E80C0u);
static_assert(kUsa.fifoSetupRetGetCpuFifo == 0x7F3B7340u);
static_assert(kUsa.fifoSetupRetGetFifoBase == 0x7F3B734Cu);
static_assert(kUsa.fifoState == 0x7F840000u - 0x7ED4u);
static_assert(kUsa.fifoSetupRetClear1 == 0x7F3B7364u);
static_assert(kUsa.fifoState2 == 0x7F840000u - 0x7E54u);
static_assert(kUsa.fifoSetupRetClear2 == 0x7F3B7374u);
static_assert(kUsa.fifoSetupRetAlloc == 0x7F3B7388u);
static_assert(kUsa.fifoSetupRetInitBase == 0x7F3B73A0u);
static_assert(kUsa.fifoSetupRetWatermarks == 0x7F3B73B0u);
static_assert(kUsa.fifoSetupRetSwitch == 0x7F3B73B8u);
static_assert(kUsa.fifoSetupRetToVm == 0x7F3B7358u);

// hle_game_glre64.cpp as written at e0019af: Functions hleInit replaces.
static_assert(kUsa.streamReadDoneFn == 0x7F3E80A0u);
static_assert(kUsa.progressLoadFn == 0x7F316454u);
static_assert(kUsa.textPauseUpdateFn == 0x7F383450u);
static_assert(kUsa.objectPauseUpdateFn == 0x7F3854B0u);
static_assert(kUsa.atstAimFn == 0x7F474C68u);
static_assert(kUsa.atstAim2Fn == 0x7F47A7ECu);
static_assert(kUsa.turretAim1Fn == 0x7F4539E4u);
static_assert(kUsa.turretAim2Fn == 0x7F455A5Cu);
static_assert(kUsa.turretAim3Fn == 0x7F45B2A8u);
static_assert(kUsa.turretAim4Fn == 0x7F45D638u);
static_assert(kUsa.turretAim5Fn == 0x7F46FDF8u);

// hle_game_glre64.cpp as written at e0019af: the addresses in two log messages' text.
static_assert(kUsa.ringLendFn == 0x8000A7A4u);
static_assert(kUsa.viewMapRowsFn == 0x7F20C4CCu);

// hle_game_glre64.cpp of the VR / flight stick line (hotas-menu-nav 171e054) as written there.
static_assert(kUsa.sdaGameClock == 0x7B00u && kUsa.sdaBase - kUsa.sdaGameClock == 0x800A0DA0u);
static_assert(kUsa.sdaBase - kUsa.sdaRefreshHz == 0x800A0928u && kUsa.sdaBase - kUsa.sdaRefreshPeriod == 0x800A092Cu);
static_assert(kUsa.sdaBase - kUsa.sdaPlayers == 0x800A88A0u - 0x790Cu);
static_assert(kUsa.videoPeriodConst == 0x7F6879C4u);
static_assert(kUsa.terrainRowsAngle == 0x7F687CA8u);
static_assert(kUsa.sdaBase - kUsa.sdaTerrain == 0x800A88A0u - 0x6B0Cu && kUsa.sdaBase - kUsa.sdaTerrainViews == 0x800A88A0u - 0x6B10u);
// (the level number the VR camera log reads is sceneRowValue's word, 0x7F66C9F0, pinned above)
static_assert(kUsa.viewports == 0x7F837F1Cu && kUsa.viewportCount == 0x7F837F7Du);
static_assert(kUsa.padRecords == 0x7F812BC8u);
static_assert(kUsa.worldUp == 0x7F814E30u);
static_assert(kUsa.playerObjects == 0x7F845158u);
static_assert(kUsa.fighterPitchFloor == 0x7F7711C8u);
static_assert(kUsa.fighterLimitsRet == 0x7F441020u);
static_assert(kUsa.targetingMarks == 0x7F5B4AB4u && kUsa.targetingMarksEnd == 0x7F5B51C8u);
static_assert(kUsa.cmdCrossIcons == 0x7F5B670Cu && kUsa.cmdCrossDraw == 0x7F5B6A1Cu && kUsa.cmdCrossDrawEnd == 0x7F5B705Cu &&
              kUsa.sdaBase - kUsa.sdaCmdCross == 0x800A88A0u - 0x66D0u);
// (the D-pad's three: Europe and Japan inferred from the shift of TargetingHud and sceneCameraRet
// around them, game_addr.h - this pins that they were written that way)
constexpr bool crossShift(const rt::game::Addrs& a) {
    const uint32_t d = a.targetingHud - kUsa.targetingHud;
    return a.sceneCameraRet - kUsa.sceneCameraRet == d && a.cmdCrossIcons - kUsa.cmdCrossIcons == d &&
           a.cmdCrossDraw - kUsa.cmdCrossDraw == d && a.cmdCrossDrawEnd - kUsa.cmdCrossDrawEnd == d &&
           a.sdaCmdCross == kUsa.sdaCmdCross;
}
static_assert(crossShift(rt::game::kAddrGLRP64) && crossShift(rt::game::kAddrGWXJ13), "game_addr.h: a D-pad address off its shift");
static_assert(kUsa.fighterRatesFn == 0x7F43F5ECu && kUsa.fighterLimitsFn == 0x7F440FE4u && kUsa.fighterRotateFn == 0x7F441AB4u);
static_assert(kUsa.fighterSpeed1Fn == 0x7F4478ECu && kUsa.fighterSpeed2Fn == 0x7F44C3E0u && kUsa.fighterSpeed3Fn == 0x7F451B5Cu &&
              kUsa.fighterSpeed4Fn == 0x7F46448Cu && kUsa.fighterSpeed5Fn == 0x7F46A494u && kUsa.fighterSpeed6Fn == 0x7F48CC0Cu);
// The return address and the target loops keep their offsets in every release (the functions'
// instructions are the USA ones).
constexpr bool sameVrOffsets(const rt::game::Addrs& a) {
    return a.fighterLimitsRet - a.fighterLimitsFn == kUsa.fighterLimitsRet - kUsa.fighterLimitsFn &&
           a.targetingMarks - a.targetingHud == kUsa.targetingMarks - kUsa.targetingHud &&
           a.targetingMarksEnd - a.targetingHud == kUsa.targetingMarksEnd - kUsa.targetingHud;
}
static_assert(sameVrOffsets(rt::game::kAddrGLRP64) && sameVrOffsets(rt::game::kAddrGWXJ13),
              "game_addr.h: a VR line return address or loop bound does not keep its USA offset");

// Japan (GWXJ13): the functions these return addresses sit in have the USA's instructions (read
// from both discs), so each address keeps its offset from the function's start or from its
// neighbours, and TargetingHud keeps its length. A typo in the Japan column fails here.
constexpr const rt::game::Addrs& kJp = rt::game::kAddrGWXJ13;
constexpr bool sameOffsets(const rt::game::Addrs& a) {
    return a.ringDestroyRetSecond - a.ringDestroyRetGxCallback == kUsa.ringDestroyRetSecond - kUsa.ringDestroyRetGxCallback &&
           a.ringDestroyRetFreeObject - a.ringDestroyRetGxCallback == kUsa.ringDestroyRetFreeObject - kUsa.ringDestroyRetGxCallback &&
           a.targetingHudEnd - a.targetingHud == kUsa.targetingHudEnd - kUsa.targetingHud &&
           a.streamReadDoneRet - a.streamReadDoneFn == kUsa.streamReadDoneRet - kUsa.streamReadDoneFn &&
           a.fifoSetupRetGetFifoBase - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetGetFifoBase - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetToVm - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetToVm - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetClear1 - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetClear1 - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetClear2 - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetClear2 - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetAlloc - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetAlloc - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetInitBase - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetInitBase - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetWatermarks - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetWatermarks - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoSetupRetSwitch - a.fifoSetupRetGetCpuFifo == kUsa.fifoSetupRetSwitch - kUsa.fifoSetupRetGetCpuFifo &&
           a.fifoState2 - a.fifoState == 0x80u && a.cameraUpdateRet != a.sceneCameraRet;
}
static_assert(sameOffsets(kJp), "game_addr.h: a Japan return address does not keep its USA offset");
// Japan's small-data area is the USA one (r13 0x800A88A0, no offset moved), and so are the
// main.dol data the loader owns (the pager, MusyX's flags, the heap, the HUD transform).
static_assert(kJp.sdaBase == kUsa.sdaBase && kJp.sdaGpuRing == kUsa.sdaGpuRing &&
              kJp.sdaMovieManager == kUsa.sdaMovieManager && kJp.sdaGameObject == kUsa.sdaGameObject &&
              kJp.sdaPlayer2Craft == kUsa.sdaPlayer2Craft && kJp.sdaCpuFifo == kUsa.sdaCpuFifo &&
              kJp.sdaFifoMem == kUsa.sdaFifoMem && kJp.sdaFifoSize == kUsa.sdaFifoSize &&
              kJp.sdaFifoReady == kUsa.sdaFifoReady && kJp.pagerPtr == kUsa.pagerPtr &&
              kJp.salAIBufferBase == kUsa.salAIBufferBase && kJp.heapMallocState == kUsa.heapMallocState &&
              kJp.hudTransform == kUsa.hudTransform);
// The terrain's small-data slots: the same in Europe and Japan (TerrainSetup at 0x7F35CE74 and
// 0x7F35CF5C there reads r13-0x6B0C and stores r13-0x6B10 as the USA one does).
static_assert(kJp.sdaTerrain == kUsa.sdaTerrain && kJp.sdaTerrainViews == kUsa.sdaTerrainViews &&
              rt::game::kAddrGLRP64.sdaTerrain == kUsa.sdaTerrain && rt::game::kAddrGLRP64.sdaTerrainViews == kUsa.sdaTerrainViews);

// An entry added to the table without a check above fails here: count the entries.
#define R2_GAME_ADDR_COUNT(name, glre64, glrp64, gwxj13, why) +1
constexpr int kEntries = 0 R2_GAME_ADDRS(R2_GAME_ADDR_COUNT);
#undef R2_GAME_ADDR_COUNT
static_assert(kEntries == 106, "a new game_addr.h entry needs its check in game_addr_check.cpp");

#if !defined(R2_GAME_ID) || defined(R2_GAME_GLRE64)
// A USA build reads the USA column.
using rt::game::kAddr;
#define R2_GAME_ADDR_SAME(name, glre64, glrp64, gwxj13, why) static_assert(kAddr.name == kUsa.name);
R2_GAME_ADDRS(R2_GAME_ADDR_SAME)
#undef R2_GAME_ADDR_SAME

// ctx.h's VM region, which reads the table, is still 0x7E000000 + 32 MiB.
static_assert(rt::kVmStart == 0x7E000000u && rt::kVmLen == 0x02000000u);

// game.h's profile, which reads the table, still holds the old literals.
using rt::game::kGame;
static_assert(kGame.pagerPtr == 0x800A1C28u);
static_assert(kGame.vmSlotArrayPtr == 0x800A1BFCu && kGame.vmSlotMapPtr == 0x800A1C10u);
static_assert(kGame.vmSlots == 2816 && kGame.vmMapBase == 0x7E000000u);
static_assert(kGame.salAIBufferBase == 0x800A27E4u && kGame.salLogicIsWaiting == 0x800A27DCu &&
              kGame.salLogicActive == 0x800A27D8u);
static_assert(kGame.stallLevelAddr == 0);
static_assert(kGame.sdkTextLo == 0x80003100u && kGame.sdkTextHi == 0x80041E60u);
static_assert(kGame.vmTextLo == 0x7F200000u && kGame.vmTextHi == 0x7F6670A8u);
#endif

}  // namespace
