// The game this build is for: Rebel Strike, one release per build (CMake: R2_GAME=GLRE64, the
// default, GLRP64 / GLRF64 / GLRD64, the European discs, or GWXJ13, Japan; Rogue Leader is Red Two's). The recompiled code, config/<ID>/ (symbols, hooks, layout) and the game's
// own hooks (hle_game_<id>.cpp) are per game; the runtime asks this header for everything else
// about the game: names, the disc to look for, and addresses in the game's loader the runtime
// itself relies on.
#pragma once
#include <cstdint>
#include <cstring>

#include "game_addr.h"  // the addresses below, per release

namespace rt::game {

struct Profile {
    const char* id;         // disc ID: "GLRE64"
    const char* prefix;     // the game in any region: "GLR" (texture packs, Dolphin settings)
    const char* title;      // short name in messages: "Rebel Strike"
    const char* fullTitle;  // "Star Wars: Rogue Squadron III - Rebel Strike"
    const char* app;        // the port: window title, user folder name ("Red Three")
    const char* exe;        // program file name without extension ("red_three")
    const char* updateRepo; // GitHub owner/repo whose releases the updater follows; null: none
    uint8_t revision;       // the disc revision the build is made from

    // The loader's VM pager (vm.cpp): where the game keeps its DSI handler's pager function, and
    // (for R2_VM_SLOTS reports only; 0: not known) its slot array, page map, slot count and the
    // first virtual page the map covers.
    uint32_t pagerPtr;
    uint32_t vmSlotArrayPtr, vmSlotMapPtr, vmSlots, vmMapBase;
    // MusyX's AI interrupt state (hw.cpp; 0: not known - the AI DMA is never taken for MusyX's):
    // salAIBufferBase (four 0x280-byte blocks), salLogicIsWaiting and salLogicActive
    uint32_t salAIBufferBase, salLogicIsWaiting, salLogicActive;
    // A byte the stall reports show as "level" (profiler.cpp; 0: none)
    uint32_t stallLevelAddr;
    // The game's own code for Gecko/AR codes that write into code (codes.cpp): the SDK text and
    // the VM text
    uint32_t sdkTextLo, sdkTextHi, vmTextLo, vmTextHi;
};

// The release in messages, as string literals (so they join other literals): R2_GAME_REGION as
// in "Rebel Strike (USA, GLRE64)", R2_GAME_RELEASE as in "only supports the USA release (GLRE64)"
// (kReleases' name), R2_GAME_RELEASE_TAIL what follows that (": each release has a build of its own").
#if defined(R2_GAME_GLRP64)
#define R2_GAME_REGION "Europe"
#define R2_GAME_RELEASE "the European release"
#elif defined(R2_GAME_GLRF64)
#define R2_GAME_REGION "France"
#define R2_GAME_RELEASE "the French release"
#elif defined(R2_GAME_GLRD64)
#define R2_GAME_REGION "Germany"
#define R2_GAME_RELEASE "the German release"
#elif defined(R2_GAME_GWXJ13)
#define R2_GAME_REGION "Japan"
#define R2_GAME_RELEASE "the Japanese release"
#else
#define R2_GAME_REGION "USA"
#define R2_GAME_RELEASE "the USA release"
#endif
// Per-release file and folder names, as literals. R2_GAME_CODES_FILE: the cheat codes in the user
// folder (codes.cpp), which all releases' builds may share: Gecko / Action Replay codes write to one
// release's addresses, so another release keeps its own file. R2_GAME_DOLPHIN_REGION: the region
// folder Dolphin keeps this release's memory cards under (GC/<region>, MemoryCardA.<region>.raw).
#if defined(R2_GAME_ID) && !defined(R2_GAME_GLRE64)
#define R2_GAME_CODES_FILE "codes_" R2_GAME_ID ".ini"
#else
#define R2_GAME_CODES_FILE "codes.ini"
#endif
#if defined(R2_GAME_PAL)
#define R2_GAME_DOLPHIN_REGION "EUR"
#define R2_GAME_DOLPHIN_REGION_LC "eur"
#elif defined(R2_GAME_GWXJ13)
#define R2_GAME_DOLPHIN_REGION "JAP"
#define R2_GAME_DOLPHIN_REGION_LC "jap"
#else
#define R2_GAME_DOLPHIN_REGION "USA"
#define R2_GAME_DOLPHIN_REGION_LC "usa"
#endif

// The European discs' voices (the language setting's help): the European and French discs carry
// English and French speech, the German one English and German (its own voice bank and movies).
#if defined(R2_GAME_GLRD64)
#define R2_GAME_VOICES "English and German"
#elif defined(R2_GAME_PAL)
#define R2_GAME_VOICES "English and French"
#endif
#define R2_GAME_RELEASE_TAIL ": each release has a build of its own"

// The European discs (Europe, France, Germany: R2_GAME_PAL, game_addr.h) are PAL software: they
// boot as a PAL console set to 60 Hz hands them over (EURGB60: main.cpp, hw.cpp), follow the
// game when it switches to 50 Hz, and take their language from the console's SRAM (a setting).
#if defined(R2_GAME_PAL)
inline constexpr bool kPal = true;
#else
inline constexpr bool kPal = false;
#endif
// The folder under config/ this build's code was generated with: the European discs share
// GLRP64's (one main.dol).
inline constexpr const char* kConfigId = R2_GAME_ADDR_RELEASE;

#if defined(R2_GAME_GLRP64) || defined(R2_GAME_GLRF64) || defined(R2_GAME_GLRD64) || defined(R2_GAME_GWXJ13)
// Another release (Europe, France, Germany, Japan). Its executable is linked at other
// addresses: they come from this release's column in game_addr.h (Europe's for France and
// Germany: the same main.dol), mapped from its disc (tools/region_map.py: runtime_addresses.txt;
// docs/REGIONS.md). The slot count is not known yet (0: no R2_VM_SLOTS reports). Japan's disc has
// its own game code (GWX), which texture packs and Dolphin's settings files are named by (a
// Japanese build also takes a USA pack when it has none of its own: kPackFallbackId). Japan is
// NTSC software like the USA disc: no PAL boot, and its text language comes from the disc
// (disk.jp in the root), not from a setting.
// Its updater follows the same GitHub releases as the USA build but takes only this release's own
// download, by its exact name (update_asset.h: RedThree-<ID>-WindowsPC.zip,
// RedThree-<ID>-linux.AppImage). A release without that file (a USA-only hotfix, say) is no update
// for this build: the menu says so and offers the release page, never another release's file.
// Android keeps no updater for these releases, as before (its update rules are the Android
// line's: the USA Android build checks and only points to the release page).
#if defined(__ANDROID__)
#define R2_GAME_UPDATE_REPO nullptr
#else
#define R2_GAME_UPDATE_REPO "TypingTurtle/red_three"
#endif
inline constexpr Profile kGame = {
    R2_GAME_ID,
#if defined(R2_GAME_GWXJ13)
    "GWX",
#else
    "GLR",
#endif
    "Rebel Strike", "Star Wars: Rogue Squadron III - Rebel Strike", "Red Three", "red_three",
    R2_GAME_UPDATE_REPO, 0,
    kAddr.pagerPtr,
    kAddr.vmSlotArrayPtr, kAddr.vmSlotMapPtr, 0, kAddr.vmBase,
    kAddr.salAIBufferBase, kAddr.salLogicIsWaiting, kAddr.salLogicActive,
    0,
    kAddr.sdkTextLo, kAddr.sdkTextHi, kAddr.vmTextLo, kAddr.vmTextHi,
};
inline constexpr bool kUsaRelease = false;
static_assert(kGame.pagerPtr != 0 && kGame.vmTextLo != 0,
              "this release's addresses are not mapped yet: run tools/region_map.py on its disc and fill in its column in game_addr.h (docs/REGIONS.md)");
#else
// Star Wars: Rogue Squadron III - Rebel Strike (USA). Its main code (VM text 0x7F200000,
// kAddr.vmTextLo) is stored zlib-compressed in main.dol (layout.txt: embedded_zlib); the pager
// pointer (kAddr.pagerPtr) is the one its DSI entry 0x8003D190 calls (lis 0x800A / lwz 0x1C28).
// The addresses come from game_addr.h, which has them for each release.
inline constexpr Profile kGame = {
    "GLRE64", "GLR", "Rebel Strike", "Star Wars: Rogue Squadron III - Rebel Strike", "Red Three", "red_three",
    "TypingTurtle/red_three", 0,
    kAddr.pagerPtr,
    // The pager is Rogue Leader's (0x800069E0 pages in; r13 = 0x800A88A0): slot array r13-0x6CA4,
    // page map r13-0x6C90 (u16 per page from 0x7E000000, kAddr.vmBase: 32 MiB). Its boot report
    // names them ("ARAM management at 0x800b3a80, effective address ARAM mapping at 0x800bbe80"):
    // 0x8400 bytes of 12-byte records apart, 2816 slots (11 MiB of ARAM; Rogue Leader has 1536).
    kAddr.vmSlotArrayPtr, kAddr.vmSlotMapPtr, 2816, kAddr.vmBase,
    // MusyX (in the VM text): salCallback 0x7F65A6E0, r13 = 0x800A88A0. The flags come before
    // the buffer pointer here: active r13-24776, waiting r13-24772, buffer r13-24764
    kAddr.salAIBufferBase, kAddr.salLogicIsWaiting, kAddr.salLogicActive,
    0,
    kAddr.sdkTextLo, kAddr.sdkTextHi, kAddr.vmTextLo, kAddr.vmTextHi,
};
inline constexpr bool kUsaRelease = true;
#endif

// Texture packs of another release this build also takes, when the user has none of its own
// (mods.cpp: no <textures>/<id> or <prefix> folder, no <id>.txt / <prefix>.txt marker): Japan's
// disc has its own game code (GWX), but most of its textures are the USA disc's pixels, and
// packs replace by the hash of the pixels, so a USA pack (GLRE64 / GLR) fits wherever the
// picture is the same and leaves the Japanese art (text drawn into a texture) alone. Null: none.
#if defined(R2_GAME_GWXJ13)
inline constexpr const char* kPackFallbackId = "GLRE64";
inline constexpr const char* kPackFallbackPrefix = "GLR";
#else
inline constexpr const char* kPackFallbackId = nullptr;
inline constexpr const char* kPackFallbackPrefix = nullptr;
#endif

// Every disc release of the game (docs/REGIONS.md). Each is its own executable, so a
// build plays kGame's only; the others are listed so that a player who picks one is told which
// it is instead of "this is not Rebel Strike". Japan's was published under another game code.
struct Release {
    const char* id;    // disc ID
    const char* what;  // as in "This is <what> of Rebel Strike"
};
inline constexpr Release kReleases[] = {
    {"GLRE64", "the USA release"},
    {"GLRP64", "the European release"},
    {"GLRF64", "the French release"},
    {"GLRD64", "the German release"},
    {"GWXJ13", "the Japanese release"},
};

// id: the 6 characters at the start of a disc. What that disc is when it is this game but not
// the release this build plays ("the European release"); null for kGame's own disc and for
// other games.
inline const char* otherRelease(const char* id) {
    if (!memcmp(id, kGame.id, 6)) return nullptr;
    for (const Release& r : kReleases)
        if (!memcmp(id, r.id, 6)) return r.what;
    return memcmp(id, kGame.prefix, 3) ? nullptr : "another region's release";
}

}  // namespace rt::game
