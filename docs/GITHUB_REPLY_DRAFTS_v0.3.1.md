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

Thanks for the report and the log. We found the cause and fixed it in v0.3.1: [link]. In the heavy AT-ST part of Triumph of the Rebellion, the wider widescreen view makes the game draw a lot more. One of its rendering buffers then ran past its end and damaged a neighboring block of the game's memory, and the game crashed the next time it checked that memory. It wasn't your PC, GPU or OS: I reproduced it on Windows with an NVIDIA card too. Red Three now stops that write at the buffer's end. If you still see a crash there, please send the new log.
