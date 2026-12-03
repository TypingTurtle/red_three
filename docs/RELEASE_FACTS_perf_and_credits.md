# Facts for the release notes: performance section and Red Two credits

(Written by Claude for Sam, Dec 1 night; speed numbers redone Dec 3. Sam writes the notes; these are the facts to draw on.
Numbers from Sam's PC (RTX 4090), benchmark scenes from boot with fixed inputs, uncapped.
They will be re-measured on the final release-candidate build overnight; update if they differ.)

## What's faster
- The game's own code (the "game thread") does the same work in about 17% less time on average
  (14-19% across the three test missions).
  Measured Dec 3 on the release-candidate build against v0.3.1, both capped at 60 fps, same scripted
  play, game-thread busy time over the same 2 minutes (121-241 s from start), 3 alternating pairs per
  mission (Sam's PC, RTX 4090); the pairs agree within about 1 percentage point:
  Trials of a Jedi 58.4% -> 48.3% busy (9.75 -> 8.06 ms a frame, -17%),
  Battlefield Hoth 57.8% -> 49.6% (9.63 -> 8.27 ms, -14%),
  Guns of Dubrillion 55.8% -> 45.1% (9.31 -> 7.52 ms, -19%).
  (Earlier figures in the status doc and the Dec 2 facts came from single runs or an older build:
  don't use them.)
  Uncapped, the release candidate runs those scenes at about 96-109, 97-101 and 88-93 fps.
  On a fast PC this mostly shows as headroom (the game is capped at 60 fps); on slower machines
  such as the Steam Deck, where the game thread is the limit, it should mean more frames. The Deck
  gain hasn't been measured yet.
- Where it comes from:
  1. Float loads: the game's single-precision numbers are converted to the PC's format by a
     direct path for normal numbers (checked identical to the old conversion for all 4.3 billion
     possible inputs). Alone: about 9-17% less game-thread time. *
  2. Faster memory access: the game's memory sits at a fixed place, so every memory access in the
     recompiled code is shorter. Red Three's own work. (If a PC or Deck refuses to start because
     that address range is taken, the log says so; tell us.)
  3. Native matrix functions: three of the game's hottest math functions run as native PC code
     with bit-identical results (about 1-3%; R2_PERF_HLE=0 turns it off). Red Three's own work.
- Steam Deck: "Full CPU speed" (Settings, on by default on SteamOS) keeps the CPU at full speed
  while the game runs. Uses more battery and runs warmer; turn it off to save battery. *
- Unchanged tip: on the Steam Deck and some AMD cards, turning off "Hide glows behind objects"
  (Display page) gains speed; engine glows then show through what's in front of them.

## Red Two credits (an asterisk on anything copied from Red Two)
- \* Float loads converted directly for normal numbers: Red Two (github.com/gminustwo/red_two,
  gminustwo and rengar-91948), commit fdee314. MIT, Copyright (c) 2026 fhclimited.
- \* Full CPU speed on SteamOS: Red Two, commit fdee314. MIT, Copyright (c) 2026 fhclimited.
- \* Due events run at the next safepoint: Red Two, commit fee44ce, which took it from ZeDctr's
  Red Two Plus (github.com/ZeDctr/red_two_plus). Ships switched off (test switch R2_PERF_EVNOW=1
  only). Credit it if the code ships, or ask Claude to remove it.
- Not included and not credited: Red Two's GX worker (1590509) and palette hashing (fdee314's
  palette part): tried, no gain with Rebel Strike, removed.

## Crash fix (issue #9)
- Fixed: crash to desktop in Triumph of the Rebellion (the heavy AT-ST part), on any PC or GPU,
  with "Draw the whole wide view" on. With the wider view the game draws much more, and one of its
  rendering buffers ran past its end into a neighboring block of the game's memory; the game
  crashed the next time it checked its memory. Red Three now stops that write at the buffer's end.
  Verified on Sam's PC: two 15-minute runs that crashed every time before ran clean through the
  same stretch (20,000-23,000 draws a frame), with the fix trimming the write 1-2 times per run.
  Red Three's own fix (no credit needed).

## Not in this release
- Versus: engine glow through the other player's dash for a moment (fix written, on its own branch).
- The bigger graphics-thread work (game thread ~30% -> ~24% busy in Hoth in tests): later.
