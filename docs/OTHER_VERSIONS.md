# Other versions of Rebel Strike: Europe and Japan

Status: plan only. Red Three supports the USA release (GLRE64, revision 0). Picking another
release's disc now names it ("This is the European release ... only supports the USA release so
far") instead of a generic wrong-disc message.

## The releases

| ID | Region | Languages | Released |
| --- | --- | --- | --- |
| GLRE64 | USA | English | 15 Oct 2003 (supported) |
| GLRP64 | Europe | English, French, German, Spanish, Italian | 7 Nov 2003 |
| GLRF64 | France | French | 7 Nov 2003 |
| GLRD64 | Germany | German | 7 Nov 2003 |
| GLRJ?? | Japan | Japanese | 21 Nov 2003 (ID not confirmed) |

## Why each one is its own port

A static recompilation turns one specific `main.dol` into C++. Another release has a different
`main.dol`: the same game, but built at a different time, with its code and data at different
addresses. Nothing generated for GLRE64 runs another release's code. Each release needs:

1. **Its own generated code**: r2recomp run on that release's DOL (and the zlib-packed VM text
   inside it, `config/<ID>/layout.txt`). Mechanical once the next items exist.
2. **Its own addresses** for everything Red Three hooks by address. For GLRE64 that is:
   - `config/GLRE64/symbols.txt`: 26 functions (Dolphin SDK, MusyX, the camera functions).
     The SDK and MusyX functions are the same code in every release, so they can be found by
     their instruction patterns, without guessing. A small tool can do it: take each function's
     bytes from the USA DOL, mask the relative branches and the addresses loaded into registers,
     and search the other DOL.
   - `src/runtime/game.h` (`kGame`): the pager pointer, the MusyX flags, the code ranges.
   - `src/runtime/hle_game_glre64.cpp`: 12 game addresses (camera, culling, menus).
   - `config/GLRE64/hooks.txt` uses names only, so it carries over.
3. **A build per release**: `R2_GAME=GLRP64` already selects the game at configure time. One
   executable per release keeps each build as small and as tested as the USA one; a single
   executable that holds several releases' generated code is possible later, and roughly doubles
   the size.

## What differs beyond addresses

- **PAL video (Europe).** The game can run at 50 Hz with 528 lines or at 60 Hz (PAL60, which the
  game offers on start). Red Three's widescreen and display rules were measured on the USA
  picture sizes: the 480/304 letterbox, the 226/224-line halves of the XFB copy. These must be
  checked against PAL captures; forcing PAL60 at boot would keep most of them as they are.
- **Languages.** The European disc picks its language from the console's setting, a byte in
  SRAM (`OSSram.language`, offset 0x12) that Red Three's SRAM (`hw/hw.cpp`) leaves at 0,
  English. A language setting would write it.
- **Japan.** Text is drawn from the game's own textures, so it needs nothing from Red Three, but
  the button-prompt replacements (`gfx/button_icons.cpp`) match the USA textures and would need
  the Japanese ones. The Japanese release came out five weeks after the USA one and may contain
  fixes, so its code may differ more.
- **The launcher** (`recomplauncher.json`): `game.check.ids` lists the supported IDs, and the
  release files would carry the release in their name.

## Order of work

1. **GLRP64 first.** One port covers five languages and most European players. First check
   whether GLRF64 and GLRD64 have the same `main.dol` as GLRP64 (compare its hash): if they do,
   they come at no extra cost.
2. The pattern-matching tool for `symbols.txt` (testable on the USA DOL against itself and on
   Rogue Leader against Red Two's known symbols before any European disc is involved).
3. The game addresses in `hle_game` and `kGame`, found by matching the code around each one.
4. Build, boot, and compare against Dolphin with the same disc.
5. Japan after Europe works, the same way.

**Needed to start:** a copy of the European disc (your own dump) to read its `main.dol`. Nothing
of it goes into the repository; the repository only gets the addresses, as it does for the USA.
