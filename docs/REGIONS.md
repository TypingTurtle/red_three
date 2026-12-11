# Other releases of Rebel Strike: Europe, France, Germany, Japan

Status: the USA release (GLRE64, revision 0) is supported. Each other release has a build of its
own (`-DR2_GAME=<ID>`). Europe (GLRP64) and Japan (GWXJ13) boot and play (December 2026); France
(GLRF64) and Germany (GLRD64) use Europe's main.dol and are being checked. This file is the plan
and the record.

## The releases

| ID | Region | Languages | Released | State |
| --- | --- | --- | --- | --- |
| GLRE64 | USA | English | 15 Oct 2003 | supported (revision 0) |
| GLRP64 | Europe | English, French, German, Spanish, Italian | 7 Nov 2003 | boots and plays (EURGB60, below) |
| GLRF64 | France | French | 7 Nov 2003 | Europe's main.dol: builds from GLRP64's port; being checked |
| GLRD64 | Germany | German | 7 Nov 2003 | Europe's main.dol: builds from GLRP64's port; being checked |
| GWXJ13 | Japan | Japanese | 21 Nov 2003 | boots and plays |

What is known and what is not:

- The IDs come from public disc databases (GameTDB lists all five; the three European discs
  also appear as separate dumps with different checksums). All five have since been read from discs.
- **Japan's disc has another game code, GWX, and another publisher code, 13**: it is not
  `GLRJ64`. Anything that recognizes the game by the `GLR` prefix misses it.
- Revisions: only revision 0 ("1.00") is listed for the discs that state one. Whether a
  revision 1 of any release exists is not known; the runtime refuses any revision but the one it
  was built from, and says so.
- GLRF64 and GLRD64 carry the same `main.dol` as GLRP64 (one SHA-1, `26736d56...`; apploader
  and bi2 the same too). France differs from Europe only in its region marker (`disk.fr`);
  Germany in its marker (`disk.de`), its voice bank (German instead of French), 28 movies with
  German speech, `data.dat` (text) and one level pack.
- The demo discs (the USA preview disc, the European bonus disc DLSP64) are other programs and
  are out of scope.

## Why each release is its own port

A static recompilation turns one specific `main.dol` into C++. Another release is the same game
linked again: its functions and data sit at other addresses, and some functions differ (video
mode, languages, fixes). Nothing generated for GLRE64 runs another release's code, and every
address Red Three uses has to be found again:

| Where | What | USA count |
| --- | --- | --- |
| `config/GLRE64/symbols.txt` | function names by address | 30 |
| `config/GLRE64/hooks.txt` | hooks by name (carry over), two by address | 2 |
| `config/GLRE64/layout.txt` | where the zlib-packed main code is | 1 |
| `src/runtime/game.h` (`kGame`) | pager pointer, VM tables, MusyX flags, code ranges | 12 |
| `src/runtime/hle_game_glre64.cpp` | return addresses, data, patch sites, small-data offsets | about 215 written (code and comments) |
| other runtime files | `hle_perf.h`, `vm.cpp`, `hw/hw.cpp`, `gfx/gx_bridge.cpp`... | about 60 |

## What is in place

1. **Detection.** A disc of another release is named for what it is, in the launcher's picker,
   on Android and at boot (`--disc`): "this is the European release of ...: this build plays
   the USA release (GLRE64) only (each release has a build of its own)". `game.h` (`kReleases`) holds the list, Japan's GWXJ13 included.
2. **`tools/region_map.py`**, the address mapper (below), with tests.
3. **Build plumbing.** `-DR2_GAME=GLRP64` (or GLRF64, GLRD64, GWXJ13) is accepted. Until
   `config/<ID>/` exists CMake stops and says how to make it; `game.h` has that release's
   `kGame` with a `static_assert` until its addresses are filled in, and `game_addr.h` /
   `game_fns.h` stop a build whose column still has 0s (Japan's today). GLRF64 and GLRD64 build
   from `config/GLRP64` (below). The default USA build is unchanged.

## The address mapper

```
python tools/region_map.py <USA main.dol or disc> <other main.dol or disc> --id GLRP64 \
    --functions <USA build>/gen/functions.txt --out <dir>
```

It loads both executables (the zlib-packed image inside each is found without being told
where), reduces every instruction to a token that does not depend on link addresses (branch
displacements, `lis` pairs and r13 / r2 offsets masked), and finds each USA function in the
other release: unique matches first, then neighbors of matched functions, then the call graph
(a matched pair's calls name each other's targets), then a diff of whatever lies between two
matched functions. From matched code it reads the data addresses and small-data offsets that
moved. It writes:

- `address_map.txt`: every USA function start, the other release's, a confidence and the method
- `data_map.txt`: data addresses and r13 / r2 offsets, with how many uses agree
- `config/<ID>/symbols.txt`, `hooks.txt`, `layout.txt`: translated; lines that need a look are
  marked `CHECK`, lines without an answer `UNMAPPED`
- `runtime_addresses.txt`: every guest address written in `src/runtime` (code and comments)
  with its mapped value, confidence and how it was found, or `unmapped`
- `summary.txt`: counts, both section tables, the small-data bases, the runs of functions that
  moved by the same amount

Confidence: **high** is an exact match of the masked code, placed uniquely, by a matched
neighbor or by a caller. **medium** and **low** are functions whose code changed (found through
callers or the diff), exact matches the diff alone placed, data named by a single use, and
interpolated data. Everything not high gets read by a person.

Tests (`python tools/region_map_test.py [<USA main.dol> <functions.txt>]`): a generated
executable, and with the arguments the real USA one. Each is mapped onto itself (everything
must map to itself) and onto a copy relinked by the test: filler functions inserted between
functions, an instruction inserted into some functions, a constant changed in others, data and
r13 offsets moved, all branches and address pairs fixed up. On the USA executable: 19,876
functions, all mapped to themselves; relinked, 19,865 of them moved and 539 edited, all 19,876
recovered, none wrong, 19,221 at high confidence, every edited one reported as changed.

What the test cannot show is how different a real release is. A relink moves code; a release
built from changed source also changes it. Expect the SDK, MusyX and most of the engine to map
exactly, and the functions around video mode, language selection, text and memory card
messages to come out as changed or unmapped.

Limits of the tool:

- Data nothing in the code names by `lis` pair or r13 / r2 offset is interpolated only between
  two named addresses that moved alike; otherwise it is `unmapped` with the nearest evidence.
- Pointers stored in data (virtual tables, jump tables) are not followed. A function only ever
  reached through a table is found by its unique code or by its neighbors.
- Offsets into structures (`+0x34`, `+0xD0`) are not addresses and are not checked. A release
  that changed a structure's layout shows up as changed functions, not as a mapped offset.
- Addresses in comments are reported like those in code; constants that only look like
  addresses are marked `n/a`.

## What needs hands

1. **`hle_game_glre64.cpp`'s addresses.** The file compares return addresses, reads data and
   patches code at USA addresses. Before the first port, move those literals into one table per
   release (a header of named constants, the USA values first: no behavior change, checked by
   the bench scenarios giving the same frames), then fill the other release's table from
   `runtime_addresses.txt`. This step needs no disc and can be done ahead.
2. **Changed functions that are hooked.** Each `hle` replacement assumes the USA function's
   arguments and frame. For every hooked function the tool reports as changed, read both
   versions.
3. **Code in the resources.** The cinematics' code lives in `Rogue3/bData.pool` and
   `Rogue3/data.dat`, not in `main.dol`. `tools/extract_resource_code.py` reads it from the disc,
   so it runs as it is on another release's disc; check that it finds a similar number of
   functions (USA: about 420 entries) and that the trampoline it documents (USA `0x8003A6AC`) maps.
   File names and the packs' layout may differ per release.
4. **PAL video (GLRP64, GLRF64, GLRD64).** The boot code sets the TV format at `0x800000CC` to
   NTSC and the retrace to 59.94 Hz. A PAL release expects PAL there and offers 50 or 60 Hz on
   start (the SDK reads the console's 60 Hz flag from SRAM). Plan: boot it as PAL60 (format 5 and
   the SRAM flag, as emulators do; to be confirmed on the disc) so timing, picture heights and the letterbox rules measured on the USA
   picture (480 / 304 lines, the halves of the XFB copy) stay as they are, then deal with the
   50 / 60 Hz screen (answer it, or skip it with a hook). True 50 Hz (more lines, another time
   step) is a later option, not part of the port.
5. **Languages.** The European disc picks its language from SRAM (`hw/hw.cpp` sets byte 0x12
   to 0, English). A language setting writes it (Gameplay page, "Language"): English by default on
   the European disc, French on the French disc, German on the German disc.
6. **Saves.** A save belongs to its release (the card's files carry the game and publisher
   codes), and the card image is already named by disc ID (`<ID>_A.raw`), so releases do not
   mix. Importing a save across releases is not planned.
7. **Texture packs and button prompts.** Packs are found by disc ID or the three-letter prefix:
   `GLR` covers the European discs, Japan needs `GWX` (already in its `kGame`). Textures are
   matched by content, so shared art works and translated art does not. The button-prompt
   replacements (`gfx/button_icons.cpp`) match USA textures by hash and need the other
   release's hashes where the art differs.
8. **Achievements.** The disc hash differs per release, and achievement conditions are written
   against USA memory addresses. Unless the achievement set lists the other release's hash,
   keep achievements off for it.
9. **Codes.** Gecko / Action Replay codes are per release; USA codes must not load on another
   release (check how `codes.cpp` picks them, and the built-in ones).
10. **Messages and packaging.** `main.cpp` writes "(USA, <ID>)" in several messages;
    `recomplauncher.json` lists the supported IDs; `tools/make_appimage.sh`,
    `tools/make_release_win.ps1` and `tools/steamdeck_build.sh` check for GLRE64; release files
    need the release in their names; the README names the USA disc. One executable per release
    keeps each as small and as tested as the USA one.
11. **The game switch in shared code.** `gfx/gx_bridge.cpp` tests `R2_GAME_GLRE64` for behavior
    that belongs to the game, not the release; such tests become "any Rebel Strike release".

## How to verify a port

1. The mapper's summary: unmapped and low-confidence counts, and every `CHECK` / `UNMAPPED`
   line in the translated config resolved.
2. r2recomp on the new `main.dol` with the translated config: no hook name without a function,
   no entry that does not decode. Compare its `functions.txt` count with the USA one.
3. Boot to the main menu with logging on: no fatal, no interpreter fallback outside the
   resource code, the VM pager reports its tables (`kGame`), sound plays (the MusyX flags).
4. The bench scenarios (`tools/bench/scenarios.sh`: dubrillion, geonosis, hoth, trials). Their
   inputs are timed in retraces and assume the USA menus, so an extra screen (language, 50 /
   60 Hz) needs its own lead-in; then each must run to its end without a fatal.
5. Frame dumps against USA: the scenarios' reference frames (`R2_GX_DUMP`) from both releases,
   compared as pictures. In-mission frames should match except for text; a difference in
   geometry, culling or the HUD points at a wrong address in a widescreen hook.
6. The same disc in Dolphin for anything that looks wrong, to tell a port bug from a difference
   in the release.
7. Widescreen at 16:9, 21:9 and 48:9, a level load and exit (the GPU ring hooks), one cinematic
   (resource code), a save and a load.

## Effort, once a disc is available

Estimates, in working sessions of this project; the spread is what the tool will only show on
the real executable.

| Release | Work | Estimate |
| --- | --- | --- |
| any (ahead, no disc) | per-release address table for `hle_game_glre64.cpp` and the other runtime files | 1 |
| GLRP64 | mapper run and review, config, `kGame`, address table | 1 |
| | PAL60 boot, the 50 / 60 Hz and language screens, language setting | 1 to 2 |
| | resource code, changed hooked functions, verification, packaging | 1 to 2 |
| GLRF64, GLRD64 | same `main.dol` as GLRP64: packaging and a boot test only | well under 1 each |
| | different `main.dol`: mapper run against GLRP64's finished port, review, verification | 1 each |
| GWXJ13 | as GLRP64 without the PAL work; more changed code is likely (latest release, other publisher, Japanese text); button prompts; `GWX` prefix | 2 to 3 |

Order: GLRP64 first (five languages, most European players), then check GLRF64 / GLRD64
against it, then Japan.

**Needed to start:** your own dump of the release's disc. Nothing of it goes into the
repository; the repository gets addresses only, as it does for the USA release.

## GLRP64 (Europe): what is mapped so far

From the European disc's `main.dol` (revision 0, 3,009,792 bytes), 7 Dec 2026. Nothing has been
booted yet; this is the state of the addresses.

- **`config/GLRP64/`** is `region_map.py`'s translation of `config/GLRE64/`: no line unmapped, and
  the three it marked `CHECK` (CullingVolume, TargetingHud, GfxFifoSetup) read in both releases.
  All three have the same instructions at the same offsets; only call targets and data
  displacements moved. The notes are in `symbols.txt`.
- **r2recomp** on the European `main.dol` with that folder: 19,876 functions (USA: 19,876), 44
  jump tables, the same 2 notes as USA, and all 20 `hle` hooks, the `savectx`, the `idle` and the
  `noentry` entries resolve. Text: `0x80003100-0x80003440`, `0x80004000-0x80041FC0`, VM
  `0x7F200000-0x7F667554`.
- **How different the code is.** Compared word by word at the mapped addresses, 19,835 of the
  19,876 USA functions are the same instructions with only relocations changed (branch targets,
  address halves, displacements). 39 have other differences (among them the video mode function with
  its region check, the graphics init and the front end; the rest are not classified yet); none
  of them is hooked.
  No r13 or r2 offset moved; r13 is `0x800A88A0` in both. The VM bss starts 0x1000 later
  (`0x7F806000`), so most VM variables move by +0x1000.
- **The runtime's addresses.** Every guest address written in `src/runtime` has a European value
  checked this way: 105 literals in code (21 are constants, not addresses), 4 sums, 39
  generated-function names the runtime calls and 20 r13 offsets; 77 literals and names change. The two fake return addresses the mapper could not place are GfxFifoSetup's start
  plus the USA offsets (`0x7F3B75C4`, `0x7F3B75D4`), and the FIFO object is at `0x7F83912C`.
- **A flaw in the mapper to know about.** 13 USA functions in `0x7F4A7A3C-0x7F4A9230` (copies of
  the same code) are mapped onto the European copy of an earlier twin (`0x7F4A32C4...`) instead
  of their own (USA + 0x118). `address_map.txt` therefore has 13 duplicate targets, all at medium
  or low confidence. Nothing in the config or the runtime uses them; check a function from that
  range by hand before hooking it.
- **PAL60 boot** (item 4 above), confirmed in the code: `VIInit` (`0x8002C1D4`) makes the EURGB60
  format only when `0x800000CC` holds 1 and the VI's display configuration register already has
  its enable bit set with NTSC format bits; with the enable bit clear it resets the VI to NTSC
  and the game stops with "RUNNING PAL SOFTWARE ON NTSC HARDWARE". The value 5 at `0x800000CC`
  is not what the SDK tests. So the runtime sets `0x800000CC = 1` and the register to `0x0001`
  before the game starts, and leaves the SRAM's EuRGB60 flag (byte 0x11, bit 6) clear so the
  50 / 60 Hz screen stays away (it also appears when B is held on controller 1 at the first
  front-end tick). The language is SRAM byte 0x12.

## Building and running the European releases

Each release is its own executable. Configure a build folder per release:

| Release | CMake | Code from | Save card |
| --- | --- | --- | --- |
| USA | `-DR2_GAME=GLRE64` (default) | `config/GLRE64` | `saves/GLRE64_A.raw` |
| Europe | `-DR2_GAME=GLRP64 -DR2_DOL=<your GLRP64 disc or main.dol>` | `config/GLRP64` | `saves/GLRP64_A.raw` |
| France | `-DR2_GAME=GLRF64 -DR2_DOL=<your GLRF64 disc>` | `config/GLRP64` (same main.dol) | `saves/GLRF64_A.raw` |
| Germany | `-DR2_GAME=GLRD64 -DR2_DOL=<your GLRD64 disc>` | `config/GLRP64` (same main.dol) | `saves/GLRD64_A.raw` |

`R2_DOL` defaults to `orig/<ID>/sys/main.dol`, `orig/<ID>.iso` or `orig/<ID>.rvz` when one exists.
Give `-DR2_EXTRA_CODE=<folder>` from `tools/extract_resource_code.py` run on that release's disc,
as for USA (the cinematics' code). On all five discs it is the same: 419 functions, byte for byte
the same rescode.bin (checked 7 Dec 2026), so one extraction serves every release. Each
build accepts its own disc only (ID and revision 0) and says what another disc is.

How the runtime tells releases apart:

- `src/runtime/game_addr.h`: every game address the runtime uses, one column per release
  (GLRE64, GLRP64, GWXJ13); France and Germany use GLRP64's. All 67 Europe values were read from
  the European `main.dol`.
- `src/runtime/game_fns.h`: the generated functions the runtime calls by name. r2recomp names a
  function after its address (`f_7F6360A0` is GXGetCPUFifo in the USA build, `f_7F63654C` in
  the European one), so the table lists each function's address per release and `gfn::<name>`
  is a reference to this build's `f_<address>`. Hooked functions' own bodies are called as
  `orig_<name>`, which r2recomp writes into each release's `funcs.h`. A column with a 0 stops
  the build.
- `R2_GAME_PAL` (the three European discs): the EURGB60 boot, the 50 Hz follow and the language
  setting below. The region in messages, the codes file (`codes_<ID>.ini`: codes are written for
  one release's addresses), Dolphin's region folders (`GC/EUR`) and the RecompLauncher profile
  (`<build>/recomplauncher.json`, with the disc's ID and the language row) follow `R2_GAME`.
- Every release's build checks the same GitHub releases (`game.h`: `updateRepo`; not on Android,
  where only the USA build checks) and installs only its own release's download, by its exact
  name, checked against that name's line in `SHA256SUMS.txt`. A release without this build's file
  (a USA-only fix, say) is no update for it: the menu says the release has no download for this
  build's disc release and offers the release page. The download names
  (`src/runtime/update_asset.h`, `tools/make_release_win.ps1`, `tools/make_appimage.sh`): USA `RedThree-windows-x64.zip`, `RedThree-x86_64.AppImage`; another
  release `RedThree-GLRP64-WindowsPC.zip`, `RedThree-GLRP64-linux.AppImage`. Only the USA files end
  in `-windows-x64.zip` / `-x86_64.AppImage`, because the USA updater of 0.3.1 and before takes the
  last asset ending that way; the updater since 0.3.2 takes its own file by its exact name and
  nothing else. The other names also leave out the words RecompLauncher scores as Windows or as a
  64-bit PC (`windows`, `win64`, `pc`, `x64`, `amd64`, ...), so the launcher always ranks the USA
  file first and never updates a USA copy to another release's build. The launcher has no way to
  take another release's file for a folder, so another release's `recomplauncher.json` names no
  `repo`: the launcher is then never sure such a folder is Red Three and leaves the choice to the
  player, who should keep it untracked (a folder matched to Red Three by hand would be updated to
  the USA build). Such a copy gets its updates from the in-game updater when started on its own
  (the launcher turns the in-game updater off) or from the release page.
- Hooks added after the other releases were mapped: `DitherStage` (the sky's dither, the
  `game_dither` setting), USA `0x7F3B5674`, Europe `0x7F3B5898`, Japan `0x7F3B5980`. Its other
  addresses were read from each release's generated code (functions.txt and the recompiled
  bodies): 91 instructions between a 30- and a 26-instruction neighbor in all three, the same
  words except branch displacements and one address low half, the same r13 offset (-0x7B00). The
  runtime builds a hook only where r2recomp defines `R2_HOOK_<name>`, so a release whose
  `hooks.txt` lacks one still builds, keeps the game's own behavior and says so in the log (and,
  for this one, has no menu or launcher row). To add a later hook to the other releases:
  `region_map.py` (or the neighbors' offsets, then the code compared word by word as for
  GfxFifoSetup), the lines in `config/GLRP64` and `config/GWXJ13` `symbols.txt` and `hooks.txt`,
  and that release's code generated again.
- Achievements are keyed by the disc's RetroAchievements hash: another release's achievements load
  only if RetroAchievements lists that disc's hash for the set, otherwise the menu says it does
  not know the disc.

### PAL behaviour (European discs)

- **Boot at 60 Hz (EURGB60).** `0x800000CC = 1`, the VI's DCR `0x0001` before the game starts,
  SRAM byte 0x11 bit 6 (the console's EuRGB60 flag) clear. The game's `VIInit` makes the TV format
  EURGB60, the mode function returns 2, and graphics init sets `hz = 59.94`: 640x480, the same
  timing and picture heights as the USA release. No 50 / 60 Hz question at boot.
- **Holding B at boot.** The front end checks B on controller 1 once, at its first tick (after
  the logos and the opening movie start): held, it shows the game's own 50 / 60 Hz screen (12 s,
  Yes = 60 Hz, No = 50 Hz; the timeout takes the highlighted item, which one is first was not
  traced), as a PAL console does. This
  is left as on the console. A player holding B to skip the opening may see it; answering Yes
  keeps 60 Hz. (To suppress it, mask B on port 1 until the front end's "boot check done" word,
  EU `0x7F844978`, reads 1.)
- **50 Hz.** If the player picks 50 Hz (that screen, or the options' video row), the game
  switches to PAL 640x528 and calls `SetRefreshRate`, which writes `hz` (`0x800A0928`) as 50.0.
  The runtime reads `hz` every retrace and runs the retrace at 50 Hz while it reads 50.0, at the
  settings' rate otherwise, and logs each switch (`vi: the game switched to ...`). The game's
  time step follows its own `hz`, so it runs at real speed. The 528-line picture has not been
  checked against the letterbox and movie rules (they count lines: under 400 = letterboxed).
  SRAM is not saved between runs, so every start is at 60 Hz again.
- **Language.** Gameplay page, "Language": English, Francais, Deutsch, Espanol, Italiano
  (settings.ini `language=english|french|german|spanish|italian`, default English). It is SRAM
  byte 0x12 (the SDK's numbers: 0 English, 1 German, 2 French, 3 Spanish, 4 Italian), which the
  game reads once at boot: a change in game applies from the next start. The voices are the
  disc's: English and French on the European and French discs, English and German on the German
  one.

## Japan (GWXJ13)

From the Japanese disc's `main.dol` (revision 0), 7 Dec 2026. Nothing has been booted yet.

- **Build:** `-DR2_GAME=GWXJ13 -DR2_DOL=<your GWXJ13 disc or main.dol> -DR2_EXTRA_CODE=<from the
  GWXJ13 disc>` in a build folder of its own. Code from `config/GWXJ13`; card
  `saves/GWXJ13_A.raw`, save states `GWXJ13_slotN.r2s`, codes `codes_GWXJ13.ini`, Dolphin's
  `GC/JAP` and `MemoryCardA.JAP.raw` for imports (saves are copied file by file into Red Three's
  own card, so Dolphin's Shift-JIS card format does not matter), RecompLauncher profile
  `<build>/recomplauncher.json` with the disc's ID and no language row.
- **NTSC software, like the USA disc.** The same boot (`0x800000CC = 0`, 59.94 Hz, 480 lines),
  the same NTSC check ("RUNNING NTSC SOFTWARE ON PAL HARDWARE" on a PAL flag only), the same
  `SetRefreshRate` and `hz` slot. No PAL work and no language setting: the text language comes
  from the disc (`disk.jp` in its root makes the game pick Japanese), and the options' own
  screen picks English or Japanese voices. The console's NTSC-J bit stays 0 (a USA console,
  ANSI cards); the game runs so.
- **Addresses.** Every one of the 67 `game_addr.h` entries and 27 `game_fns.h` functions mapped
  with high confidence, and checked against the generated Japanese code: each return address is
  the USA one's offset in the same function, and the call before it goes to the mapped callee.
  r13 is `0x800A88A0` and no small-data offset moved. `game_addr_check.cpp` checks that the
  Japan return addresses keep their USA spacing.
- **A structure that grew.** The per-player state array has 9,964-byte elements in Japan (USA
  and Europe 9,960): a field was added at +9952, so USA fields at +9952 and above are 4 later
  (8 later past the second element). Another object's fields at USA +3160..+3163 are 20 lower.
  The runtime uses none of these offsets today. **Any branch that reads player state at +9952
  or above, or an element stride of 9960 (third person, co-op, HOTAS, VR), needs a per-release
  value before it builds for GWXJ13.**
- **Texture packs.** Japan's game code is GWX: its packs are `<textures>/GWXJ13`,
  `<textures>/GWX` or marked `GWXJ13.txt` / `GWX.txt` / `all.txt`. With none of those, a Japanese
  build takes a USA pack (`GLRE64` / `GLR` folder or marker; `game::kPackFallbackId`): packs
  replace by the pixels' hash, and most of the disc's textures are the USA disc's, so it fits
  wherever the picture is the same and leaves the Japanese art alone.
- **Button prompts.** The four 32x32 face-button icons are probably the USA pixels. SELECT
  CRAFT's bottom row (`kBaked`, 608x48 CMPR) carries text, so Japan's has another hash and maybe
  the icon elsewhere: until it is added, that one screen shows the GameCube icon.

### Tests on the Japanese disc

1. Boots to the front end at 59.94 Hz; no region panic; the opening and logos play.
2. Japanese text draws in menus, briefings, subtitles and the HUD (two-byte glyphs through the
   HUD / 2D paths the widescreen hooks touch), and wraps correctly at 16:9 and wider.
3. The movies with Japanese subtitles in the picture keep the letterbox rules.
4. **Button prompts:** a texture dump (`R2_TEX_DUMP`) at SELECT CRAFT and at an in-mission
   prompt; add Japan's 608x48 row to `kBaked` (hash, icon rectangle) in `gfx/button_icons.cpp`,
   and its icons to `kIcons` if their hashes differ.
5. Saves: a new `GWXJ13_A.raw` formats, saves and loads; a Dolphin import from `GC/JAP`.
6. A USA HD pack loads without a GWX pack (the log names the fallback) and a GWX pack wins over it.
7. The hooks: widescreen (HUD panels, reticle, cameras), cutscene skip and pause, the stream reads,
   AT-ST and turret aim, two-player hangar.
