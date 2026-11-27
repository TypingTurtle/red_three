# Phase 1 summary (Nov 26 15:35 – Nov 27)

Status words: **fixed** = built, tested headless, merged on red3 and built on Sam's PC;
**awaiting Sam** = fixed but only Sam can confirm (his screen, his hardware, or a mode headless can't reach);
**likely original** = investigated, the evidence says the game itself does this; **set aside** = open, with next steps.

All builds on Sam's PC ran through the build watcher (`Testing\start_build_watcher.bat`); the last one is the red3 tip.

## Crashes and freezes
| # | Item | Status | Commit | Notes |
|---|---|---|---|---|
| 40 | Freeze after a split-screen versus match | fixed | cddce53, dd58bcf | The loader queued a stream's first read without its lock and counted it after; a read that finished at once (host disc) was queued again and overwrote the data under zlib, which then looped forever. The I/O callback now suppresses the duplicate; dd58bcf keeps a stream closed meanwhile stopped. Reproduced headless with instant reads (froze without, clean with). Found with Sam's minidump (zscan). |
| 23 | Disc reads on their own thread (Red Two e4cd07c) | reverted for the release | 426e441, 9a58c25 | Ported and tested. Later most of the headless "freezes" turned out to be the machine's memory limit killing runs (all shaders precompiled on the software GPU, ~6.2 GB; fixed for headless runs by 5ee8f53's precompile_shaders=0), but one real crash (a loader page record with a zero pool pointer at the title screen) stayed unexplained after 7 targeted runs. Judgment call: keep the tested synchronous reads for the release; retry the port in Phase 4. |
| 22 | Red Two's wait-loop nopoll | closed (not needed) | baf8684 | Rebel Strike has no such loop; notes in DEBUGGING.md. |
| 3 | Crash after the results screen | awaiting Sam | 7708f53 (earlier) | Probably fixed by the ARAM change; Sam hasn't hit it since. |
| 4 | Fondor freeze | closed | – | Sam played past the take-off. |

## Widescreen, culling, split screen
| # | Item | Status | Commit | Notes |
|---|---|---|---|---|
| 38, 37 | Split screen: line ~15% from the left; AT-ST cockpit cut off | fixed (37 awaiting Sam) | b49ef83 | Each 512x224 half went through the small-pass row stretch, so its camera aspect missed Aurora's match and the scene was widened twice. 38 confirmed headless at 1.896; Walker Rampage (37) not reached headless. |
| 39 | Clouds as a hard-edged column / over the canopy | fixed | b49ef83 | Before/after at 1.896 on versus Gas Platform. Canopy glass at 4K: Sam to look. |
| 32, 36, 11 | Split-screen side wedges; mission select black corners; Fondor hangar | fixed (awaiting Sam) | b49ef83, c6663be | Same double widening. Mission select corners gone at 21:9 headless. |
| – | Black 2-px band at the top/left of every picture | fixed | c6663be | Full-size viewports now go exactly where the hardware draws them; black share 1.02% → 0.28%. Also the full-size alpha copies the on-foot lighting uses. |
| 17, 5 (jump) | Cutscenes jumped on their first frame (Emperor, co-op) | fixed, awaiting Sam | 691f386 (Aurora 0064) | A camera widened mid-frame reached Aurora a frame late and was widened twice. The jump itself can't be caught headless. |
| 33 | P2's targeting-computer tint wider than its frame | fixed, awaiting Sam | b49ef83 | Same double widening (the bezel was squeezed). |
| 28 | Intro: room behind Vader black | likely original | – | The black band is inside the 4:3 area where culling is the game's own; one camera, normal path. Sam: compare on Dolphin at 4:3. |
| 12, 14 | Yavin terrain edge / skyline divide | likely original | – | Same Yavin moment: terrain reaches as far at 1.896 (our culling) as at 4:3. |
| 29 | Ralltiir cinematic wall flicker | not reproduced | – | 110 consecutive frames at 4:3 and 30 at 1.896 of the opening cinematic: no flicker, and the speckled light panel in Sam's frame never appears on the software GPU. Most likely depth fighting or pop-in on his real GPU at 4K. Sam: does it flicker at 4:3 too, and at a smaller resolution? |
| 19 (left edge) | Dagobah trees/ground missing at the left | set aside | – | Projection matches; strip outside 4:3. Jedi trials not reachable from the test cards. Next: a Dagobah run with the R2_CULL_DIAG diagnostic (/tmp/inv-vis-out/cull-diag.diff). |
| – | Mission select pop-in (pilots, doors, walls) | set aside | – | A 5% culling margin showed no visible effect (not merged). Next: the culling path that rebuilds side planes from the projection window. |

## Reticles and targeting computer
| # | Item | Status | Commit | Notes |
|---|---|---|---|---|
| 13 | AT-ST reticle | deferred (Sam) | e2e7d4b, be1e066 | Reticle drawn exactly where the game aims; bolts pass through it. Sam wants shots to land in the centre: after the release. be1e066 fixes a 5-px offset. |
| 26 | X-wing targeting computer ~5% off | likely original | – | The tint samples a same-frame copy at its own screen position; the "arch" compared is a different object. |
| 34 | Vader's green view below the reticle | likely original | – | A 1:1 window at the game's own vertical place; width fixed with 33. |
| 35 | Vader's TIE glows when P2's targeting computer is open | likely original; Sam to decide | – | The game tags targeted ships (constant alpha) for the targeting computer and the glow pass picks the tags up, for the whole frame. Could be filtered per half if Sam wants. |

## Menus, skipping, cheats, other
| # | Item | Status | Commit | Notes |
|---|---|---|---|---|
| 18 | Opening skip | fixed | e55f2ef | On by default; no skips from held B in menus or play (tested). |
| 16 | Co-op skip lag | not reproduced | – | Co-op intro skipped in 0.3–0.4 s headless. |
| 5 (noise) | Loud noise after the Battle of Endor skip | not reproduced | – | Audio recorded with and without the skip: no extra noise in the stereo mix. Sam: record with play_record_audio.bat if it recurs. |
| 15a | Results screen flashes larger | fixed, awaiting Sam | 3dcedb9 | A half-picture copy was shown at its own height while the VI was off. |
| 15b | B-wing zoom leaving Options | fixed | a6c68f3 | Menu tiling copied the B-wing sprites as background. |
| – | Cheats tab | fixed | 0dfafea, 9434e65 | 28 passcode switches in one alphabetical list. |
| – | Jedi Starfighter vs Raid on Bespin's A-wing | fixed | 103cec2 | With the passcode on, P2 can fly the Jedi Starfighter in place of the A-wing the first time; off = two A-wings. |
| 10 | F10 / screen reads with anti-aliasing | fixed, awaiting Sam | e639ca6 (Aurora 0063) | MSAA hangs the headless software renderer, so untested here. |
| 7, 8, 27, 30582 | Dark boxes, black wall, Yavin shadow flicker, Death Star streaks | awaiting Sam | c6663be, b49ef83, 694d79a | All of Sam's frames predate the lightmap/viewport fixes; no current repro. |
| 19 (trees, collisions) | Dagobah tree pop-in, collisions | set aside | – | Needs back-to-back F10s while a tree pops, and a log for collisions. |
| 20 | Sail Barge sand too white | needs an F10 | – | No frame exists yet. |
| – | Headless tests at any screen shape | done | a3c3b8d | `R2_ASPECT=1.896` behaves like Sam's TV (camera 1.8960, pictures 640x338). |

## Judgment calls
- Reverted the disc-reader thread for the release rather than ship an intermittent freeze/crash.
- Did not merge the culling margin (no visible effect) or a per-half filter for item 35 (would change the game's own behaviour).
- Kept at most two agents after 21:42: every build and run shares one slot.

## Needs Sam (exact steps)
1. **Split screen** (co-op Raid on Bespin, versus Walker Rampage and Rampage): no line ~15% from the left; AT-ST cockpit fills the view; no black side wedges; P2's targeting-computer tint fits its frame; canopy glass with clouds looks right.
2. **Freeze:** play a split-screen versus match to the end and back to the menu. A log line "a read finished before the loader counted it" means the fix acted.
3. **Results screen:** fail or quit a mission → no larger flash; also cutscene in/out.
4. **Item 3:** finish a mission, press A on the results screen.
5. **Opening:** hold B to skip it; holding B in menus or play must not skip.
6. **Cutscene starts** (Emperor's hologram, a co-op cutscene): no jump on the first frame.
7. **Death Star on foot / Yavin ending:** no black wall, dark boxes, streaks, shadow flicker; on-foot lock-on reticle and engine glows as before.
8. **Cheats tab:** rows and toggles; Jedi Starfighter on → co-op Raid on Bespin P2 can fly it; off → two A-wings. Developer commentary appears in Options > Special Features.
9. **Anti-aliasing on:** F10 saves a picture; shadows/lens flares look right.
10. **Comparisons on Dolphin at 4:3 (or a GameCube):** intro behind Vader (28), Yavin horizon (frame 6776's spot), Vader's TIE glow in versus (35), Vader's green targeting view position (34).
11. **F10s wanted:** Sail Barge sand (20); two back-to-back F10s while a Dagobah tree pops (19); the Ralltiir wall if still flickering (29).
12. Ralltiir (29): does the wall flicker at 4:3 too, and at a lower resolution?
13. Delete `Testing\red_three\src\runtime\disc_reader.cpp` (no longer built).
