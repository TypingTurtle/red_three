# Draft replies for when the release ships (not posted)

Written by Claude for Sam to edit and post himself. [Brackets] = fill in or delete.

## #7 Poor Performance (Steam Deck)

v0.3.1 is out: [link]. It has the first round of speed work:

- The game's own code runs about 15% faster (float conversion borrowed from Red Two, plus faster memory access).
- On the Steam Deck, "Full CPU speed" is now on by default. It keeps the CPU at full speed while you play; turn it off in Settings if you'd rather save battery.
- The depth read you tested with `R2_NO_EFB_PEEKS=1` is now a setting: "Hide glows behind objects" on the Display page. On the Deck, turning it off is the big one (your 23 -> 35 fps). You can drop the launch option.

On your Windows PC (RX 9070 XT) I'd try the same setting off first. That depth read has been slow on some AMD cards.

This is the small step. The bigger one is moving the game's graphics work onto its own thread, and that will take a few days. I'll keep this issue open until then. If you can, send a log from v0.3.1 on the Deck at the same spot so I can compare.

## #8 Cutscene skip doesn't work (Steam Deck)

Fixed in v0.3.1: [link]. The Revenge on Yavin opening paused itself while waiting for a page of text, and the skip waited on it forever. The skip now ends that wait. As a safety net, any skip that makes no progress for 3 seconds is called off with a message, instead of leaving you stuck.

If you still see it on the Deck, please reopen with the log.

## #9 Crash to desktop during "Triumph of the Rebellion"

[If the fix made it in:]
Thanks for the log. This was a bug in Red Three, not your setup: [one line on the cause from the fix]. I could reproduce it on my own PC too, and it's fixed in v0.3.1: [link]. If it happens again, please send the new log.

[If it didn't:]
Thanks for the log. I can reproduce this on my own PC too (Windows, NVIDIA), so it isn't your Arc card or Linux: the game reads from a bad memory address at the same point. It's not fixed in v0.3.1 yet; I'm working on it for the next update. Until then, [saving right before / workaround if one is found].
