# Facts for the release notes: performance section and Red Two credits

(Written by Claude for Sam, Dec 1 night. Sam writes the notes; these are the facts to draw on.
Numbers from Sam's PC (RTX 4090), benchmark scenes from boot with fixed inputs, uncapped.
They will be re-measured on the final release-candidate build overnight; update if they differ.)

## What's faster
- The game's own code (the "game thread") does the same work in about 9-20% less time.
  Measured overnight on the final release-candidate build against v0.3.1, both capped at 60 fps,
  same scripted play, game-thread busy time over the same stretch (Sam's PC, RTX 4090):
  Trials of a Jedi 54% -> 46% (-15%), Battlefield Hoth 29% -> 27% (-9%),
  Guns of Dubrillion 53% -> 42% (-20%). (v0.3.1: 3 runs each; release candidate: 1 run each.)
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
- Steam Deck: "Full CPU speed" (Settings, on by default on SteamOS) keeps the CPU at full speed
  while the game runs. Uses more battery and runs warmer; turn it off to save battery. *
- Unchanged tip: on the Steam Deck and some AMD cards, turning off "Hide glows behind objects"
  (Display page) gains speed; engine glows then show through what's in front of them.

## Red Two credits (an asterisk on anything copied from Red Two)
- \* Float loads converted directly for normal numbers: Red Two (github.com/gminustwo/red_two,
  gminustwo and rengar-91948), commit fdee314. MIT, Copyright (c) 2026 fhclimited.
- \* Full CPU speed on SteamOS: Red Two, commit fdee314. MIT, Copyright (c) 2026 fhclimited.
- \* Palette hashing once per load: Red Two, commit fdee314. Ships switched off (test switch
  R2_PERF_TLUT=1 only; no gain measured here). Credit it if the code ships, or ask Claude to
  remove it.
- \* Due events run at the next safepoint: Red Two, commit fee44ce, which took it from ZeDctr's
  Red Two Plus (github.com/ZeDctr/red_two_plus). Ships switched off (test switch R2_PERF_EVNOW=1
  only). Same choice as the palette code.
- Not included and not credited: Red Two's GX worker (1590509): tried, no gain with Rebel
  Strike, removed.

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
- Faster matrix functions (~2%), and the bigger graphics-thread work: later.
