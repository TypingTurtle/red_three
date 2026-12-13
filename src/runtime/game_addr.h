// Guest addresses inside the game's own executable that the runtime relies on, by release.
//
// Each release of the game (USA GLRE64, Europe GLRP64, Japan GWXJ13) links its main.dol and its
// embedded VM code at slightly different addresses, so every address the runtime takes from the
// game's code or data comes from one table with a column per release instead of a literal in the
// source. Low memory (0x80000000-0x800030FF), hardware registers (0xCC000000...), MEM1's bounds
// and the VM region's bounds used as a pointer plausibility check are the same on every disc and
// stay where they are used.
//
// R2_GAME_ADDRS(X) lists the entries as X(name, GLRE64, GLRP64, GWXJ13, why). Every column is
// filled in; a release whose column has a 0 (not mapped yet) stops the build below. France
// (GLRF64) and Germany (GLRD64) carry Europe's main.dol byte for byte and use the GLRP64 column.
// game_addr_check.cpp pins every USA value to the literal it replaced, so the table cannot drift
// from the code it came from. The Europe and Japan columns were read from their main.dols
// (docs/REGIONS.md): every value checked against the disassembly or matched code, r13 the same
// (0x800A88A0) and no small-data offset moved. In Japan each return address is the USA one's
// offset in the same function (the same instructions; each call checked to go to the mapped
// callee) and the data moved by whole blocks (the FIFO objects 0x7F83912C / 0x7F8391AC, the HUD
// panels +0x1000, the cutscene vtable 0x7F756690). Addresses in the comments below are USA ones.
#pragma once
#include <cstdint>

// clang-format off
#define R2_GAME_ADDRS(X)                                                                          \
    /* The loader's VM pager (vm.cpp). */                                                         \
    X(pagerPtr,          0x800A1C28u, 0x800A1C28u, 0x800A1C28u, "the pointer to the pager function the DSI handler calls") \
    X(vmSlotArrayPtr,    0x800A1BFCu, 0x800A1BFCu, 0x800A1BFCu, "the pager's ARAM slot array, for R2_VM_SLOTS reports") \
    X(vmSlotMapPtr,      0x800A1C10u, 0x800A1C10u, 0x800A1C10u, "the pager's page map, for R2_VM_SLOTS reports")     \
    X(vmBase,            0x7E000000u, 0x7E000000u, 0x7E000000u, "the start of the VM region the pager maps; also the page map's base") \
    /* MusyX's AI interrupt state (hw.cpp). */                                                    \
    X(salAIBufferBase,   0x800A27E4u, 0x800A27E4u, 0x800A27E4u, "MusyX's pointer to its four 0x280-byte AI buffers") \
    X(salLogicIsWaiting, 0x800A27DCu, 0x800A27DCu, 0x800A27DCu, "MusyX's salLogicIsWaiting flag")                    \
    X(salLogicActive,    0x800A27D8u, 0x800A27D8u, 0x800A27D8u, "MusyX's salLogicActive flag")                       \
    /* The game's code, for Gecko/AR codes that write into it (codes.cpp). */                     \
    X(sdkTextLo,         0x80003100u, 0x80003100u, 0x80003100u, "the start of main.dol's text (the SDK and the loader)") \
    X(sdkTextHi,         0x80041E60u, 0x80041FC0u, 0x80041FC0u, "the end of main.dol's text section that starts at 0x80004000") \
    X(vmTextLo,          0x7F200000u, 0x7F200000u, 0x7F200000u, "the start of the VM text (the main code, packed in the dol)") \
    X(vmTextHi,          0x7F6670A8u, 0x7F667554u, 0x7F6677D4u, "the end of the VM text")                            \
    /* Native SDK matrix routines (hle_perf.h). */                                                \
    X(psMtxUnit01,       0x8005F604u, 0x8005F604u, 0x8005F604u, "the paired single (0, 1) PSMTXConcat loads and leaves in r6") \
    /* Small-data slots: offsets below r13 (at r13 - value), and r13 (hle_game_glre64.cpp). */ \
    X(sdaBase,           0x800A88A0u, 0x800A88A0u, 0x800A88A0u, "r13, the small-data base (for slots read without a guest r13 at hand)") \
    X(sdaGpuRing,        0x7FE0u, 0x7FE0u, 0x7FE0u, "the GPU ring object's pointer (made by GpuRingCreate)") \
    X(sdaMovieManager,   0x7AA0u, 0x7AA0u, 0x7AA0u, "the movie manager object's pointer") \
    X(sdaGameObject,     0x7F98u, 0x7F98u, 0x7F98u, "the game object's pointer (its +4: the scene manager)") \
    X(sdaPlayer2Craft,   0x5C94u, 0x5C94u, 0x5C94u, "player 2's craft byte in the mission's hangar (BuildHangar)") \
    X(sdaCpuFifo,        0x7AE0u, 0x7AE0u, 0x7AE0u, "GfxFifoSetup: the boot CPU FIFO object") \
    X(sdaFifoMem,        0x7ADCu, 0x7ADCu, 0x7ADCu, "GfxFifoSetup: the new FIFO's memory") \
    X(sdaFifoSize,       0x7AD8u, 0x7AD8u, 0x7AD8u, "GfxFifoSetup: the new FIFO's size") \
    X(sdaFifoReady,      0x7AD0u, 0x7AD0u, 0x7AD0u, "GfxFifoSetup: set to 1 once the new FIFO is in use") \
    X(sdaTimeOfDay,      0x7C90u, 0x7C90u, 0x7C90u, "Tatooine Training's time of day (s32: 0 morning, 1 day, 2 evening, 3 night), set from the clock by 0x7F326940") \
    X(sdaLevelObject,    0x7F94u, 0x7F94u, 0x7F94u, "the level object cast to the hangar class (0 in other levels; set by the main loop at 0x7F20039C and left stale after the level is deleted): +0x108 players, +0x750 each player's locked bay") \
    X(sdaLevelNumber,    0x7CA4u, 0x7CA4u, 0x7CA4u, "the level number the factory 0x7F31ACE8 is building or has built (stw at 0x7F31AE88); the level initializer copies it to sceneRowValue later") \
    X(sdaHangarMission,  0x7C78u, 0x7C78u, 0x7C78u, "the mission whose craft lists BuildHangar last built (stw r28,-31880(r13) at 0x7F334534)") \
    X(sdaRefreshHz,      0x7F78u, 0x7F78u, 0x7F78u, "the game's refresh rate hz (f32: 59.94, or 50.0 on a PAL disc switched to 50 Hz), SetRefreshRate 0x7F2071AC") \
    /* The GPU ring and the matrix streams' stores (hle_game_glre64.cpp). */ \
    X(ringDestroyRetGxCallback,0x8000AB78u, 0x8000AC0Cu, 0x8000AC0Cu, "GpuRingDestroy (0x8000AB4C): the return address after its GX callback off") \
    X(ringDestroyRetSecond,0x8000AB80u, 0x8000AC14u, 0x8000AC14u, "GpuRingDestroy: the return address after its second call (0x80021D04)") \
    X(ringDestroyRetFreeObject,0x8000AB90u, 0x8000AC24u, 0x8000AC24u, "GpuRingDestroy: the return address after it frees the object") \
    X(streamFlushLr,     0x7F3A95DCu, 0x7F3A9800u, 0x7F3A98E8u, "the lr of the matrix streams' flush store (LCStoreBlocks from 0x7F3A95D8)") \
    /* The wide view's callers, by return address; the heap check (hle_game_glre64.cpp). */ \
    X(tileLoopRet,       0x7F35E2A0u, 0x7F35E430u, 0x7F35E518u, "TileCellNext's return into the map cell loop (0x7F35DEF0)") \
    X(particleViewsRet,  0x7F346960u, 0x7F346AF0u, 0x7F346BD8u, "ViewCount's return in the particles' draw (0x7F3468D0): their far distance, 5000 with one view, 2000 with two") \
    X(terrainViewsRet,   0x7F35AA6Cu, 0x7F35ABFCu, 0x7F35ACE4u, "ViewCount's return in the terrain's distance scale (0x7F35AA5C): 1 with one view, the level's own with two") \
    X(sdaDistanceFade,   0x7B80u, 0x7B80u, 0x7B80u, "the distance fade data's pointer (its +0x44: the fade object, distance at +0x794), set by DistanceFadeInit") \
    X(targetingScale,    0x7F864E40u, 0x7F865E40u, 0x7F865E40u, "the targeting computer's frame scales (3 floats x 3 layouts; 1: two views, 1.4 x 1.1 x 1.1)") \
    X(targetingPlace,    0x7F86510Cu, 0x7F86610Cu, 0x7F86610Cu, "the targeting computer's frame places (side, up, ahead x 3 layouts), set by TargetingSetup") \
    X(spanSizeRet,       0x7F35CD9Cu, 0x7F35CF2Cu, 0x7F35D014u, "ViewMapRows' return in the level load that sizes the span tables") \
    X(cameraUpdateRet,   0x7F3AA480u, 0x7F3AA6A4u, 0x7F3AA78Cu, "ViewportAspect's return in the camera update (call at 0x7F3AA47C)") \
    X(sceneCameraRet,    0x7F5BC940u, 0x7F5BCA58u, 0x7F5BCB70u, "ViewportAspect's return at 0x7F5BC93C (aspect straight to MTXPerspective)") \
    X(heapMallocState,   0x8005FC64u, 0x8005FC64u, 0x8005FC64u, "the main heap's dlmalloc malloc_state (R2_HEAP_CHECK)") \
    /* Data: HUD, cutscenes, the save's progress block, the hangar (hle_game_glre64.cpp). */ \
    X(hudPanelState,     0x7F863F50u, 0x7F864F50u, 0x7F864F50u, "the HUD panels' state (+0x10 shown, +0x12 hidden) for hud_edges") \
    X(csSceneVtable,     0x7F756630u, 0x7F756678u, 0x7F756690u, "the word at a real-time cutscene's +0x1014 (class CSObjServices)") \
    X(progressBlock,     0x7F824EA8u, 0x7F825EA8u, 0x7F825EA8u, "the save's progress block (scene seen bits, cheat bits at +0x2AE8)") \
    X(fadeState,         0x7F814EACu, 0x7F815EACu, 0x7F815EACu, "the screen transition's state (+0x3C..0x44 levels, +0x48 no-fade)") \
    X(sceneRowValue,     0x7F66C9F0u, 0x7F66C9F0u, 0x7F66C9F0u, "the word the seen-bit row lookup starts from; also the level number now (the first of 8 recent ones; R2_VR_CAM_LOG)") \
    X(sceneRowTable,     0x7F7391ECu, 0x7F739204u, 0x7F73921Cu, "the seen-bit row table (ended by 74)") \
    X(targetingHud,      0x7F5B4298u, 0x7F5B43B0u, 0x7F5B44C8u, "TargetingHud's start: HudElementDraw called from [targetingHud, targetingHudEnd) draws a reticle piece") \
    X(targetingHudEnd,   0x7F5B59B0u, 0x7F5B5AC8u, 0x7F5B5BE0u, "the end of TargetingHud (the next function's start)") \
    X(hudTransform,      0x8009EEACu, 0x8009EEACu, 0x8009EEACu, "the HUD's 2D transform: f32 x, y (NDC), x scale, y scale") \
    X(hangarShown,       0x7F66CE44u, 0x7F66CE44u, 0x7F66CE44u, "the hangar's shown craft list") \
    X(hangarFlyable,     0x7F66CE88u, 0x7F66CE88u, 0x7F66CE88u, "the hangar's flyable craft list") \
    X(hangarOffered,     0x7F66CECCu, 0x7F66CECCu, 0x7F66CECCu, "the hangar's offered craft list") \
    /* Stream reads; GfxFifoSetup's return addresses and FIFO objects (hle_game_glre64.cpp). */ \
    X(streamReadDoneRet, 0x7F3E80C0u, 0x7F3E8124u, 0x7F3E820Cu, "the stream read callback's return after its record lookup (0x7F2064BC)") \
    X(fifoSetupRetGetCpuFifo,0x7F3B7340u, 0x7F3B7564u, 0x7F3B764Cu, "GfxFifoSetup (0x7F3B7324): return after GXGetCPUFifo") \
    X(fifoSetupRetGetFifoBase,0x7F3B734Cu, 0x7F3B7570u, 0x7F3B7658u, "GfxFifoSetup: return after GXGetFifoBase") \
    X(fifoSetupRetToVm,  0x7F3B7358u, 0x7F3B757Cu, 0x7F3B7664u, "GfxFifoSetup: return after the boot FIFO goes to the VM (0x80007754)") \
    X(fifoSetupRetClear1,0x7F3B7364u, 0x7F3B7588u, 0x7F3B7670u, "GfxFifoSetup: return after clearing the FIFO object") \
    X(fifoSetupRetClear2,0x7F3B7374u, 0x7F3B7598u, 0x7F3B7680u, "GfxFifoSetup: return after clearing the second 0x80-byte block") \
    X(fifoSetupRetAlloc, 0x7F3B7388u, 0x7F3B75ACu, 0x7F3B7694u, "GfxFifoSetup: return after allocating the new FIFO's memory") \
    X(fifoSetupRetInitBase,0x7F3B73A0u, 0x7F3B75C4u, 0x7F3B76ACu, "GfxFifoSetup: return after GXInitFifoBase") \
    X(fifoSetupRetWatermarks,0x7F3B73B0u, 0x7F3B75D4u, 0x7F3B76BCu, "GfxFifoSetup: return after setting the watermarks") \
    X(fifoSetupRetSwitch,0x7F3B73B8u, 0x7F3B75DCu, 0x7F3B76C4u, "GfxFifoSetup: return after the switch to the new FIFO") \
    X(fifoState,         0x7F840000u - 0x7ED4u, 0x7F83912Cu, 0x7F83912Cu, "the new FIFO object (0x7F83812C)") \
    X(fifoState2,        0x7F840000u - 0x7E54u, 0x7F8391ACu, 0x7F8391ACu, "the second 0x80-byte block GfxFifoSetup clears (0x7F8381AC)") \
    /* Functions hleInit replaces (replaceFn; aiming: template arguments too). */ \
    X(streamReadDoneFn,  0x7F3E80A0u, 0x7F3E8104u, 0x7F3E81ECu, "the stream read callback (hle_StreamReadDone)") \
    X(progressLoadFn,    0x7F316454u, 0x7F316530u, 0x7F316554u, "loading the save's progress block (hle_ProgressLoad)") \
    X(textPauseUpdateFn, 0x7F383450u, 0x7F383660u, 0x7F383748u, "a scene's text pause event (hle_TextPauseUpdate)") \
    X(objectPauseUpdateFn,0x7F3854B0u, 0x7F3856C0u, 0x7F3857A8u, "a scene's object pause event (hle_ObjectPauseUpdate)") \
    X(atstAimFn,         0x7F474C68u, 0x7F474D80u, 0x7F474E74u, "the player's AT-ST aim (pitch +0xAB8)") \
    X(atstAim2Fn,        0x7F47A7ECu, 0x7F47A904u, 0x7F47A9F8u, "its twin for the other walker (pitch +0xA8C)") \
    X(turretAim1Fn,      0x7F4539E4u, 0x7F453AFCu, 0x7F453BF0u, "a turret's aim (hle_TurretAim)") \
    X(turretAim2Fn,      0x7F455A5Cu, 0x7F455B74u, 0x7F455C68u, "a turret's aim") \
    X(turretAim3Fn,      0x7F45B2A8u, 0x7F45B3C0u, 0x7F45B4B4u, "a turret's aim") \
    X(turretAim4Fn,      0x7F45D638u, 0x7F45D750u, 0x7F45D844u, "a turret's aim") \
    X(turretAim5Fn,      0x7F46FDF8u, 0x7F46FF10u, 0x7F470004u, "a turret's aim") \
    /* The VR / flight stick line (hle_game_glre64.cpp; experimental). Europe and Japan read from    \
       their main.dols: the functions match the USA ones instruction for instruction (branch and     \
       data immediates aside), the return address keeps its offset, the data moved with its block. */ \
    X(sdaGameClock,      0x7B00u, 0x7B00u, 0x7B00u, "the mission frame's clock pointer (+0 frame count, +4 game time; R2_GAME_HZ, R2_HZ_LOG)") \
    X(sdaRefreshPeriod,  0x7F74u, 0x7F74u, 0x7F74u, "the game's frame period P (f32) SetRefreshRate writes beside hz (R2_GAME_HZ)") \
    X(sdaPlayers,        0x790Cu, 0x790Cu, 0x790Cu, "the players' records (9960 bytes each, 9964 in Japan; +4 craft, +0xC body), R2_VR_CAM_LOG") \
    X(videoPeriodConst,  0x7F6879C4u, 0x7F6879C4u, 0x7F6879C4u, "SetRefreshRate's constant: P = [this] / hz (R2_GAME_HZ)") \
    X(terrainRowsAngle,  0x7F687CA8u, 0x7F687CA8u, 0x7F687CA8u, "ViewMapRows' half angle (f32 1.0908 rad), widened for VR culling") \
    X(sdaTerrain,        0x6B0Cu, 0x6B0Cu, 0x6B0Cu, "the tile map terrain TerrainSetup (0x7F35CCE4) keeps (+0xA4 u8 x +0x14 u16 views)") \
    X(sdaTerrainViews,   0x6B10u, 0x6B10u, 0x6B10u, "the terrain's views (596-byte records; +0xC8 rows used - 1, +0xCC room)") \
    X(viewports,         0x7F837F1Cu, 0x7F838F1Cu, 0x7F838F1Cu, "the frame's viewport records (16 bytes: +4 camera, +8 viewport); VR cameras") \
    X(viewportCount,     0x7F837F7Du, 0x7F838F7Du, 0x7F838F7Du, "the viewport count (u8)") \
    X(padRecords,        0x7F812BC8u, 0x7F813BC8u, 0x7F813BC8u, "the pads' stick records (36 bytes a port: f32 x, y), flight stick axes") \
    X(worldUp,           0x7F814E30u, 0x7F815E30u, 0x7F815E30u, "the world's up vector (the fighters' yaw axis)") \
    X(playerObjects,     0x7F845158u, 0x7F846158u, 0x7F846158u, "the player objects by player index (R2_SPEED_LOG)") \
    X(fighterPitchFloor, 0x7F7711C8u, 0x7F771258u, 0x7F771270u, "the fighters' limiter's smallest step (f32 0.01; read at its +0x44)") \
    X(fighterLimitsRet,  0x7F441020u, 0x7F441138u, 0x7F441220u, "a return address in the fighters' limiter (its getter call), for calls made the game's way") \
    X(targetingMarks,    0x7F5B4AB4u, 0x7F5B4BCCu, 0x7F5B4CE4u, "TargetingHud's loops over targets: from here") \
    X(targetingMarksEnd, 0x7F5B51C8u, 0x7F5B52E0u, 0x7F5B53F8u, "... to here") \
    /* The wingman D-pad (the command cross), one per HUD player (hle_game_glre64.cpp cmdCrossMark). */ \
    /* Europe / Japan: not read from their dols - the USA values moved by the shift every entry */ \
    /* around them has (TargetingHud's three and sceneCameraRet: +0x118 / +0x230); each use also */ \
    /* checks the object it reads against the game's own list, so a wrong value marks nothing. */ \
    X(cmdCrossIcons,     0x7F5B670Cu, 0x7F5B6824u, 0x7F5B693Cu, "the D-pad's icons (r3 its object, kept in r29): HudElementDraw called from here") \
    X(cmdCrossDraw,      0x7F5B6A1Cu, 0x7F5B6B34u, 0x7F5B6C4Cu, "the D-pad's draw (r3 its object, kept in r31): its arms, highlight and halo; the icons' function ends here") \
    X(cmdCrossDrawEnd,   0x7F5B705Cu, 0x7F5B7174u, 0x7F5B728Cu, "the end of the D-pad's draw (the next function: its update)") \
    X(sdaCmdCross,       0x66D0u, 0x66D0u, 0x66D0u, "the D-pad objects, one word per HUD player (made by 0x7F5B9650; object +0 its player index)") \
    X(fighterRatesFn,    0x7F43F5ECu, 0x7F43F704u, 0x7F43F7ECu, "the fighters' rate step (vtable slot 0x810; hle_FighterRates)") \
    X(fighterLimitsFn,   0x7F440FE4u, 0x7F4410FCu, 0x7F4411E4u, "the fighters' step limiter (slot 0x618; hle_FighterLimits)") \
    X(fighterRotateFn,   0x7F441AB4u, 0x7F441BCCu, 0x7F441CB4u, "the fighters' rotation step (slot 0x630; hle_FighterRotate)") \
    X(fighterSpeed1Fn,   0x7F4478ECu, 0x7F447A04u, 0x7F447AF8u, "a fighter class's speed step (hle_FighterSpeed)") \
    X(fighterSpeed2Fn,   0x7F44C3E0u, 0x7F44C4F8u, 0x7F44C5ECu, "a fighter class's speed step") \
    X(fighterSpeed3Fn,   0x7F451B5Cu, 0x7F451C74u, 0x7F451D68u, "a fighter class's speed step") \
    X(fighterSpeed4Fn,   0x7F46448Cu, 0x7F4645A4u, 0x7F464698u, "a fighter class's speed step") \
    X(fighterSpeed5Fn,   0x7F46A494u, 0x7F46A5ACu, 0x7F46A6A0u, "a fighter class's speed step") \
    X(fighterSpeed6Fn,   0x7F48CC0Cu, 0x7F48CD24u, 0x7F48CE18u, "a fighter class's speed step") \
    /* Addresses the logs name (hle_game_glre64.cpp). */ \
    X(ringLendFn,        0x8000A7A4u, 0x8000A838u, 0x8000A838u, "the function that lends the GPU ring's last bytes out (ring log)") \
    X(viewMapRowsFn,     0x7F20C4CCu, 0x7F20C4CCu, 0x7F20C4CCu, "ViewMapRows (the wide view's span rows log)")
// clang-format on

namespace rt::game {

// One field per entry, in the list's order.
struct Addrs {
#define R2_GAME_ADDR_FIELD(name, glre64, glrp64, gwxj13, why) uint32_t name;
    R2_GAME_ADDRS(R2_GAME_ADDR_FIELD)
#undef R2_GAME_ADDR_FIELD
};

// Every release's column, whatever this build is for (game_addr_check.cpp checks the USA one).
inline constexpr Addrs kAddrGLRE64 = {
#define R2_GAME_ADDR_COL(name, glre64, glrp64, gwxj13, why) glre64,
    R2_GAME_ADDRS(R2_GAME_ADDR_COL)
#undef R2_GAME_ADDR_COL
};
inline constexpr Addrs kAddrGLRP64 = {
#define R2_GAME_ADDR_COL(name, glre64, glrp64, gwxj13, why) glrp64,
    R2_GAME_ADDRS(R2_GAME_ADDR_COL)
#undef R2_GAME_ADDR_COL
};
inline constexpr Addrs kAddrGWXJ13 = {
#define R2_GAME_ADDR_COL(name, glre64, glrp64, gwxj13, why) gwxj13,
    R2_GAME_ADDRS(R2_GAME_ADDR_COL)
#undef R2_GAME_ADDR_COL
};

namespace detail {
constexpr bool sameId(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
// whether every entry of a column is filled in (a column not mapped yet has 0s)
constexpr bool complete(const Addrs& a) {
    return true
#define R2_GAME_ADDR_SET(name, glre64, glrp64, gwxj13, why) && a.name != 0
        R2_GAME_ADDRS(R2_GAME_ADDR_SET)
#undef R2_GAME_ADDR_SET
        ;
}
}  // namespace detail

// The values for the release this build is for, picked by its R2_GAME_<ID> definition (CMake).
// The generated code sees no R2_GAME_* and gets the USA column; of the table it uses only vmBase
// (through ctx.h), which every release has the same (checked below). Each release's kAddr sits
// in an inline namespace of its own, so TUs built for different columns never define one entity
// twice.
// The European discs: Europe (GLRP64), France (GLRF64) and Germany (GLRD64) carry the same
// main.dol (one SHA-1), so they build from one column and one config (config/GLRP64) and differ
// in the disc ID, the voices and the region marker only. They are PAL software (R2_GAME_PAL:
// the EURGB60 boot in main.cpp and hw.cpp, the language setting).
#if defined(R2_GAME_GLRP64) || defined(R2_GAME_GLRF64) || defined(R2_GAME_GLRD64)
#define R2_GAME_PAL 1
inline namespace glrp64 {
inline constexpr Addrs kAddr = kAddrGLRP64;
}
#define R2_GAME_ADDR_RELEASE "GLRP64"
#elif defined(R2_GAME_GWXJ13)
inline namespace gwxj13 {
inline constexpr Addrs kAddr = kAddrGWXJ13;
}
#define R2_GAME_ADDR_RELEASE "GWXJ13"
#else
inline namespace glre64 {
inline constexpr Addrs kAddr = kAddrGLRE64;
}
#define R2_GAME_ADDR_RELEASE "GLRE64"
#endif

// The runtime's sources see the disc ID (R2_GAME_ID, from CMake). A disc ID without a column
// stops the build here rather than running with another release's addresses, and so does a
// column that still has 0s.
#if defined(R2_GAME_ID)
static_assert(detail::sameId(R2_GAME_ID, R2_GAME_ADDR_RELEASE) ||
                  (detail::sameId(R2_GAME_ADDR_RELEASE, "GLRP64") &&
                   (detail::sameId(R2_GAME_ID, "GLRF64") || detail::sameId(R2_GAME_ID, "GLRD64"))),
              "game_addr.h has no column for this release: map its addresses from its disc and add "
              "its column to R2_GAME_ADDRS first (docs/REGIONS.md)");
static_assert(detail::complete(kAddr),
              "game_addr.h: this release's column still has 0 entries (not mapped yet): fill them in "
              "from its disc (tools/region_map.py, docs/REGIONS.md)");
#endif

// The generated code takes vmBase from the USA column in every build (above): a release that
// has it must agree.
static_assert((kAddrGLRP64.vmBase == 0 || kAddrGLRP64.vmBase == kAddrGLRE64.vmBase) &&
                  (kAddrGWXJ13.vmBase == 0 || kAddrGWXJ13.vmBase == kAddrGLRE64.vmBase),
              "vmBase must be the same in every release (the generated code uses the USA column)");

}  // namespace rt::game
