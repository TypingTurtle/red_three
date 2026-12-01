# A graphics thread made for Rebel Strike: the GP as its own thread (design, December 1, 2026)

Status: design only. Nothing here is implemented. It replaces the idea of tuning Red Two's GX worker.

## Why Red Two's worker gives nothing here (measured on Sam's PC, Trials of a Jedi, uncapped, ~8,780 draws)

| | game thread busy | fps |
|---|---|---|
| switch off | 10.04-10.11 ms | 86-92 |
| R2_PERF_GXWORKER=1 (as Red Two) | 10.37-10.72 ms | 84-87 |
| R2_PERF_GXWORKER=2 (texture copies on the worker too) | 10.40 ms | 87 |

Profile with the worker on: the bridge's own work leaves the game thread (about -12%), and 14-15% comes
back as `workerDrain` (the game thread waiting for the worker). With mode 2 there are only 3 waits a
frame instead of 19, and the total wait is the same. So the worker never runs beside the game thread: it
gets a whole frame at once and the game thread waits for all of it.

The reason is how Rebel Strike drives the GP (docs/DEBUGGING.md, "GP fence queue", and gx_fifo.cpp):

- The CPU FIFO is linked to the GP, but the game keeps a GP breakpoint trailing its write pointer. The
  commands of a frame pile up behind the breakpoint while the game builds it.
- At the end of a frame the game registers a fence (0x80008E7C: writes a draw done, flushes, records the
  FIFO position; up to 128 fences in flight at 0x7E0001E8). Its draw-done callback (0x80008D1C) retires
  the oldest fence and moves the breakpoint to the next.
- On a GameCube the GP then draws that frame while the CPU builds the next one. The game was written for
  a GP that runs beside it.
- In our runtime, moving the breakpoint calls `cpRun`, which parses and executes the whole stretch at
  once on the game thread (parse ~4%, bridge ~17-20%, then a wait for Aurora's FIFO worker at the draw
  done). The game thread does the GP's work in one block, inside the callback.

So a queue between the bridge and the game thread cannot help: the block ends with a draw done, and the
game thread must wait for it. The parallelism the game was designed around is lost one level up, in
`cpRun` being synchronous.

## The design: `cpRun` hands the stretch to a GP thread and returns

1. **GP thread.** Owns everything that executes GX commands: the command splitter (`execute`,
   display lists), the bridge (`onCommand` and all its state), and the writes into Aurora's FIFO. The
   game thread never touches bridge state directly again.
2. **Kick.** When the read pointer may advance (breakpoint moved, write pointer moved with no
   breakpoint), the game thread only publishes the new limit (an atomic) and wakes the GP thread.
3. **Progress the game can see.** `s_cpRp`, "breakpoint hit", read idle / command idle, and the
   read-write distance become atomics the GP thread updates as it goes. `gxCpRead` returns them without
   waiting (today it drains the renderer on every CP read). The game's own wait loops (it spins on
   GXGetGPStatus before switching FIFOs) then wait exactly as long as the GP thread needs.
4. **Interrupts.** Draw done, draw sync tokens and the breakpoint interrupt are raised when the GP
   thread reaches them, after Aurora's FIFO worker has caught up (as `gpSync` does now), through the
   event queue (`schedule(EV_..., now)` + `raisePending`, both already safe from other threads: the
   timer thread uses them). The game sees "draw done" when the frame really is done, as on hardware,
   so it never reuses memory early. The two-interrupts-at-once fix (hw.cpp keeps one PE interrupt up
   at a time) stays where it is, on the game thread's side of the event.
5. **Game thread -> bridge messages.** Today hooks call into the bridge between frames
   (`setHudAnchoring`, `noteWidenedAspect`, the VR stereo poses and layers, cinematic skip, menu
   tiling, HUD panel state). They take effect for the frame that is executed at the next kick. In the
   new design each becomes a small message appended to the same queue as the kick, so the GP thread
   applies it in the same order as now. Reads the game thread needs from the bridge (`stats`, EFB peeks,
   save states, frame dumps on F10) wait for the GP thread to be idle, as Red Two's `workerDrain` does.
6. **Frame end.** The display copy that completes a frame runs on the GP thread: `endFrame` (Aurora's
   end of frame and present). What must stay on the game thread moves behind a per-frame event: SDL
   event polling, hotkeys, the menu's input, the perf counters, VI-dependent decisions. The one hard
   part: the copy's "is this the XFB the VI shows" test (`viLocateCopy`) reads VI state; the game
   thread records what it needs with the kick (a snapshot), the GP thread uses the snapshot.
7. **EFB depth peeks.** A peek waits for the GP thread only if a frame is in flight; the value comes
   from the last finished frame, as now ("a frame or two late").

Memory safety is the game's own: the GP thread reads the FIFO, display lists, arrays and textures from
guest memory while the game writes the next frame, exactly what the hardware did. The fence queue is
the game's guarantee that it does not reuse that memory before the draw done.

## Expected gain

- Flat (profile above): the game thread sheds parse + bridge + the wait at draw done, about 25% of its
  frame (10.0 -> ~7.5 ms in Trials of a Jedi). Frame time becomes max(game, GP thread).
- VR / stereo after the stereo batching fix (inv-heavy): GX execution is 3.9 ms of a 12.9 ms busy frame:
  about 30% more headroom. Before that fix it was 18 of 28 ms.
- Steam Deck: the same shares on slower cores; this is where Red Two measured its gain (their game
  feeds the GP as it goes, so their simpler worker overlaps; ours cannot).

## Risks

- Every game-thread call into the bridge must become a message or a wait. There are about 30 (widescreen,
  HUD edges, the VR family, skip, menu, dumps, save states, peeks). One missed call is a data race that
  shows as rare flicker or a crash. A thread-ownership assert in debug builds (every bridge entry checks
  it runs on the GP thread or with the GP thread idle) finds them quickly.
- Frame pacing and presentation move threads; the 60 lock is driven by the VI on the game thread and
  does not change, but `endFrame` side effects (menu, toasts, hotkeys, VR frame submit) must be split.
- Save states must stop the GP thread at a frame boundary.
- Interrupt timing changes from "instant" to "when done". The soft-freeze fixes (two PE interrupts at
  once; the idle test at a breakpoint) were made for the instant model and need retesting.

## Stages (each testable on its own, behind R2_PERF_ASYNC_GP, off by default)

1. Thread-ownership asserts and the message queue for game-thread -> bridge calls, still executing
   synchronously (no behavior change; proves the inventory is complete).
2. GP thread executes kicks; the game thread waits for it at every kick (still no overlap; proves the
   thread move, save states, dumps).
3. Asynchronous progress registers and interrupts; overlap begins. Benchmarks and the soft-freeze tests.
4. `endFrame` split; VR and HOTAS branch couplings.

Rough effort: 4-6 working days with verification; stage 1 and 2 are about a day and carry no risk to
behavior.

## Decision asked of Sam

Whether to spend that time. On a 4090 flat play is already at 85-95 fps uncapped in the heaviest
scenes, so the gain matters for the Steam Deck and for VR headroom, not for flat play on this PC.
