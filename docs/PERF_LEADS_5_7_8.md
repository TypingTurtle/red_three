# Performance Phase 1: leads 5, 7, 8 (and notes for 9)

Code reading only (no builds, no runs). Sources: /tmp/perfwt (branch perf), generated code
/home/claude/bl/gen (same generation as the built /home/claude/bl/red_three, which I only
disassembled with objdump), the game's DOLs in /home/claude/rs (main.dol, vm.dol) for constants.
Red Two's repo is not on this machine, so nothing below comes from it.
Scripts I used are in /home/claude/keep/perf/scripts:
- callers.sh: direct callers of a guest function.
- vmstatic.py: classifies the static memory accesses by base register.
- dol.py: reads values from a DOL.
- findf.py: finds float constants in a DOL.
- substep.py: a heuristic scan for fixed-step loops.

"Safe" = no change to what the game draws or how it behaves. "Trade-off" = changes behavior or timing in
some way the player could notice, or gives up something such as a debugging feature.

---------------------------------------------------------------------------------------------------

## Lead 5: frame time step, stutter, and the "late frame causes catch-up steps" theory

### What the game does (found in the generated code)

**There are no catch-up sub-steps.** Each frame runs one update with a variable time step `dt`. A
late frame never causes more simulation passes in the next frame, so there is no spiral. What
does happen is that the size of `dt` changes after missed retraces.

Chain (USA rev 0 addresses):

| Address | Role |
|---|---|
| 0x7F200620 | Mission frame (phase marker at obj+0x6C8 = 1..5). Calls the frame-time function once, multiplies `dt` by a global time scale (0x7F20FE08: `dt *= *(float*)0x7F814EFC`), runs every subsystem update once with that `dt`, then draws. |
| 0x7F3A8DA4 | Frame time: `dt = GetFrameDelta()`, then 0x7F3B3A74 adds it to the game clock (r13-0x7B00 object: +0 frame count, +4 accumulated time; 0 when paused) and runs the clock-driven updates. Returns `dt`. |
| 0x7F3AB7A8 | The same call for the other loops (callers 0x7F200D10, 0x7F3EF374, 0x7F3EF704, 0x7F3EF994, 0x7F3EFB28). |
| **0x80009D00** | **GetFrameDelta** (main.dol, display manager `dm = *(u32*)0x800A08B8` = r13-0x7FE8). See below. |
| 0x80009300 | The display manager's pre-retrace callback (set with VISetPreRetraceCallback 0x8002BE0C from 0x80009B0C). It flips the XFB and measures missed retraces. |
| 0x80009EA8 | Frame flip / end of frame: waits while frames in flight (byte +0x4A) >= 2 or 3, then waits in VIWaitForRetrace (0x8002C5E4) until the buffer's state is 2. Stores the OSGetTick time it waited at +0x64. |
| 0x80009E08 | GP draw-done wait (fence), returns the ticks it waited. |
| 0x7F2071AC | SetVideoRate(isPal): rate = 50 or **59.94** (0x7F6879BC/0x7F6879C0) at **0x800A0928** (r13-0x7F78), period = 1/rate at **0x800A092C** (r13-0x7F74). Called from 0x7F3A80A4 and 0x7F3EF144. |
| 0x7F210700 | The game's own profiling timer (OSGetTick start/stop by id, called with ids 9, 0x36, 3, 0x3A, 0, 8 in the mission frame). Harmless. |

GetFrameDelta (0x80009D00), with `p = period` (1/59.94) and `R = rate` (59.94):
1. If `dm+0x50 != 0` (a countdown, set to 10 at init by 0x80009BA4 and in a few other places):
   decrement it, set the miss-rate `dm+0x9C = 0`, and return `p`. Fixed steps for the first frames after a reset.
2. Normal mode (`dm+0xC4 == 0`): `lost = min(dm+0x9C, R * 0.5)`; `dt = 1 / (R - lost)`.
3. Grab mode (`dm+0xC4 != 0`, set by 0x80009FA8 from 0x7F3EF230 and cleared by 0x8000A084 from
   0x7F3EF374: it takes over an XFB, probably for a frozen background or transition):
   `dt = dm+0xC8`, where the pre-retrace callback stores `(retraces since the last flip) * p`.
4. Final clamp: `dt = min(max(dt, p), 10 * p)`, so `dt` is between 1/59.94 and 0.1668 s.

The value at `dm+0x9C` is "missed retraces per second", kept by the pre-retrace callback (0x80009300). Here
`tbps = *(u32*)0x800000F8 / 4`:
- A retrace with **no** new frame ready (path 0x800095B0): `dm+0x9C = tbps / (now - lastMiss)`,
  then `lastMiss = now`. This is the instantaneous miss rate.
- A retrace that shows a new frame (path 0x80009454): `est = tbps / (now - lastMiss)`. If
  `est < dm+0x9C`, it stores `est`, so the rate decays like 1/t. Once `est <= 1.0` it sets
  `dm+0x9C = 0` and `lastMiss = now - 1 s`.

Same design as Rogue Leader (Red Two's hle_GameFrameDelta comment: `1 / (59.94 - lost)`, lost
capped at 29.97).

### What that means for stutter

- **One isolated slow frame**: the flip waits for the next retrace, so the picture holds for 33 ms.
  The miss rate becomes `1 / (time since the previous miss)`, which is tiny after a long smooth
  stretch. So `dt` barely changes: the game **loses** about 16.7 ms of game time. Hitches look
  like a freeze, not a jump forward, and there is no extra work in the next frame.
- **Two or more misses close together**: the miss rate jumps (two consecutive misses = 59.94/s,
  capped at 29.97), so `dt` becomes 1/30 s right away.
- **After a burst of misses the game runs fast for up to about 1 s.** On good frames the rate decays
  as 1/t (for example, 50 ms after the last miss the rate is 20/s, so `dt = 1/39.9` while frames
  come every 1/59.94 s: about 50% faster). This is a "rubber band": game speed wobbles after
  every hitch cluster. It is the original game's behavior (same on hardware), so changing it is a
  trade-off. But it means **host hitches cause visible speed wobble beyond the hitch itself**.
- More work after a long `dt`: only where subsystems scale work with time. Example: the
  particle emitter 0x7F3079DC spawns one particle per interval from an accumulator at +0x54 (loop
  at 0x7F307B00). That is bounded by the 10-retrace clamp. substep.py found no game-wide
  fixed-step accumulator. Its candidate list (200 loops, mostly large math loops) is noisy; the small
  ones I read are emitters or iterative math, not simulation catch-up.

### The runtime's pacing (src/runtime/hw/hw.cpp, src/runtime/events.cpp)

- Retraces come from a host timer (EV_VI, `kViPeriod`; `onVi` schedules the next one early by the
  average lateness, at most 1/8 period). The game thread sleeps in the OS idle loop (hooked `idle
  80026020` -> `idleWait`, which waits up to 4 ms for `signalGuest`).
- `timerThread` sleeps until 150 us before an event, then **spins** (`cpuRelax`). Any wait under
  300 us is a pure spin. On the 2-core test machine this spin competes with the guest and render
  threads. Rough worst case: 60 VI + about 200 AI-block events per second, up to 300 us of spinning each,
  so up to about 8% of a core. Worth measuring (per-thread CPU time from /proc/self/task/*/stat).
- Presentation: `cfg.vsync = false` (gx_bridge.cpp:2884). Aurora then picks Mailbox (or Immediate).
  The emulated retrace is 59.94 Hz and a 60 Hz display beats against it every 1/0.06 Hz = **16.7 s**:
  about once every 16.7 s a game frame is shown twice (Mailbox) or a tear line passes
  (Immediate). This periodic micro-stutter is independent of CPU load. Fixes are trade-offs:
  run the retrace at the display's rate (the game then runs 0.1% fast, because its period stays
  1/59.94 unless 0x800A0928/C are patched; audio and cutscene sync drift by about 0.06 s per minute),
  or use a VRR display.
- `idleSkip` (Fast loading) only warps guest time while the VI is off or no frame came for 40 ms,
  and at most 150 ms per stretch. It does not affect play.

### Measuring this (no regeneration needed)

In `hleFrame` (hle_game_glre64.cpp, once per frame), read
`dm = rd32(0x800A08B8)`, then `dm+0x9C` (miss rate), `dm+0x50`, `dm+0xC4` and `dm+0x64` (flip wait ticks).
Log `dt = 1/(59.94 - min(rate, 29.97))` next to host frame times behind a switch
(e.g. `R2_FRAME_DT=1`). That shows directly whether stutters come with speed wobble. A
`replaceFn` hook on 0x80009D00 would also work, but direct calls to it are compiled as direct
calls, so the table swap won't see them; use the hleFrame read.

### Running above 60 fps: what has to change

settings.h keeps Rebel Strike at 60 ("runs its game logic per frame in places"). What I found:
1. **GetFrameDelta clamps `dt >= p` (1/59.94).** At a 120 Hz retrace the game would step 1/59.94 s
   per frame and run 2x fast. The lost-rate formula also assumes R = 59.94.
2. **Best lever: hook SetVideoRate 0x7F2071AC** (hooks.txt `hle`, needs regeneration) so that
   0x800A0928 = N and 0x800A092C = 1/N for the chosen retrace rate N. GetFrameDelta's own math then
   works natively (cap N/2, clamp [1/N, 10/N]). **184 direct uses** of 0x800A0928/0x800A092C
   (r13-0x7F78/-0x7F74) in 31 gen files would scale too. Most are presumably "per-frame amount =
   rate x period", which then stay correct in real time. Each use still needs a look, since some may
   be tuned constants.
3. Alternatively, do it the Red Two way: replace GetFrameDelta's result with real time (Red Two's
   `frameDelta`). Simpler, but the 184 period users would keep 1/59.94 and run fast.
4. What remains either way: **pure per-frame counters** (integer countdowns such as `dm+0x50`, HUD
   flashes, AI ticks, input repeat). Find them by differential testing: same save state and inputs
   at 60 vs 120 Hz (`R2_DETERMINISTIC=1`), compare game-time-based state (mission timer, positions)
   and look for what runs 2x. Also check the hold-B skip (uses real time: fine), `R2_INPUT` retrace
   counts (scripts would need rescaling), and frames in flight (unchanged).
5. Above 60 Hz the guest thread must finish a frame in 1/N s. That is where lead 8 matters.

### Ranking (lead 5)

| Idea | Gain | Risk | Verify | Kind |
|---|---|---|---|---|
| Measure first: per-frame dt / miss-rate log in hleFrame + host frame times | diagnosis | none | read the log around stutters | safe |
| Shorter spin window in timerThread (e.g. spin only the last 50 us; Linux timer slack is already 1 us) | frees ~0-8% of a core on 2-core machines | retrace jitter up (onVi compensates the average) | per-thread CPU time; VI lateness stats `g_viLateSumTb/MaxTb` before/after | safe (timing only) |
| Retrace at the display refresh / vsync-locked pacing | removes the 16.7 s beat stutter | game 0.1% fast; audio drift | look at a 60 s pan for repeated frames | trade-off |
| >60 fps via SetVideoRate hook + counter audit | the >60 goal | medium-high (per-frame logic) | 60 vs 120 differential runs | trade-off until proven |
| Smoothing the post-hitch speed-up (e.g. clamp the miss rate's decay) | less rubber-banding after hitches | changes game behavior | play feel + dt log | trade-off |

---------------------------------------------------------------------------------------------------

## Lead 7: disc reads on their own thread (item 23 / E4)

### Current path (red3/perf)

`diWrite(DICR)` calls `diStart`. That records the DI history and schedules EV_DI after an overhead
(0.5 ms, or 0.05 ms with Fast loading; `R2_DVD_OVERHEAD` in us) plus a transfer time (3 MB/s, or 200 MB/s
with Fast loading; `R2_DVD_SPEED`; divided by `s_dvdBoost` during skips). Then `onDi` (on the game thread, at a
safepoint) calls `discRead` **synchronously** into guest memory and raises TCINT. `discRead` is
`disc::Image::read`:
- ISO: an fseek/fread, usually from the OS page cache.
- RVZ: decodes a whole group with zstd on a miss, with a 48-group cache (src/common/disc_image.cpp).

### What the reverted change did (426e441, reverted by 9a58c25)

It ported Red Two's disc_reader.cpp: a reader thread, 64 KiB blocks, a 32 MiB LRU, and 512 KiB
read-ahead. `diStart` calls `discPrefetch`. `onDi` calls `discTake`, and if the data is not in yet it does
`schedule(EV_DI, now + 0.1 ms)` and returns: the read completes later and the game runs on.

### What it would gain per frame in missions

Missions do read the disc during play:
- music and speech streams (`Rogue3/dg00NNN.vsp`, small pieces about every second);
- movies (`.vid` through the async loader thread 0x7F205520, only in cinematics);
- bursts of the texture pool's 4 KiB reads at cuts (1087 in half a second at Relics of Geonosis, 5600 for a mission
  load: KNOWN_ISSUES, hw.cpp comment).

- On an SSD/NVMe with an ISO in the page cache, a read costs about 5-30 us on the game thread.
  **Steady flight gains about 0 ms per frame.**
- RVZ: a stream crossing into a new group costs one zstd decode (a few ms) on that frame. That
  is rare in streaming (music is tens of KB/s) but adds up at cuts.
- A slow drive (HDD spin-up, USB, network share) is where it matters: Red Two's issue #25 was
  ~340 ms stalls every second. Then the gain is large.

So the expected gain on Sam's setup is likely small. Measure it before porting (below).

### Likely causes of the test freezes and the crash

From PROGRESS_2026-11-26.md, PHASE1_SUMMARY and the code:
1. Most "freezes" were the machine's OOM kills (5ee8f53), not the reader.
2. **The title-screen crash** (a loader page record with a zero pool pointer, in the title's resource
   free) fits the bug that **dd58bcf** fixed seven minutes before the revert. The item-40 read-done hook
   (cddce53) cleared the stream's stop flag unconditionally, so "a stream closed meanwhile... its
   loader could go on reading into buffers being freed". The reader thread moves completions to other
   moments, which widens exactly that window. So the crash was probably cddce53's hook bug, exposed by
   the timing change, and it is now fixed. That's a hypothesis: the crash was never reproduced (0 of 7 runs).
3. **"Front end with a DI interrupt pending and never delivered"** matches the SDK's DVD
   **timeout**. DVDLow's commands (0x8002B168 read, 0x8002B650) set an OSAlarm of `10 * tbps` with
   handler **0x8002B0F8**. That handler calls `__OSMaskInterrupts(0x400)` (DI masked) and reports
   error 0x10 (timeout) through the stored callback, which it clears. Any completion later than 10 s of guest
   time leaves TCINT pending behind a masked DI interrupt forever: exactly the reported state.
   - With synchronous reads the game thread blocks inside `onDi`, so this can't happen.
   - With the reader, a host stall over 10 s (swap thrashing near the OOM limit, a sleeping disk) or
     time jumps around a save-state load would trigger it.
4. The 0.1 ms re-poll keeps EV_DI permanently under 300 us away, so `timerThread` **spins a whole
   core** while a read is late. It also raises `g_irqPending` up to 10,000 times a second (a safepoint each
   time). On 2 cores that starves the reader and the guest, which makes the late read later still.
5. Completion order becomes host-dependent, so runs are no longer reproducible (R2_DETERMINISTIC), and the
   game's own loader has known races (item 40) that depend on completion timing.

### A safer design

**A. Prefetch-only (safe):**
- Keep the emulated completion schedule exactly as today.
- The reader thread only warms the cache: the demand range when `diStart` fires, plus 512 KiB of read-ahead.
- At `onDi`:
  - cached: memcpy;
  - being read: wait on the CV for that block (bounded, e.g. 50 ms);
  - otherwise: read synchronously as today.
- Guest-visible timing and order are identical to today, with no SDK timeout exposure and no
  polling. Stream reads become memcpys from the read-ahead.
- Keep `discRead` (boot) under the same image mutex. In `R2_DETERMINISTIC`, skip the CV wait.

**B. Late completion only for slow drives (trade-off, opt-in or automatic after a measured slow read):**
- Allow deferral, but signal it: the reader calls a host-safe `wakeGuest` and the guest schedules EV_DI
  at once, instead of 0.1 ms polling.
- **Cap the total deferral far below 10 s** (e.g. 2 s), then block.
- No `idleSkip` warps while a read is late.
- Drain pending reads before saving or loading a state.

### Measuring before porting (one small change)

Time each `discRead` in `onDi` and keep per-second count/sum/max plus a slow-read log line (> 5 ms).
Run a mission with Sam's real disc format and drive. If the sum stays under 0.5 ms per second and the max
under 2 ms, the reader buys nothing on that machine. The `R2_STALL_MS=50` + `R2_STALL_DETAIL=1` reports
would also show `discRead` / ZSTD in a hitch's function shares.

### Ranking (lead 7)

| Idea | Gain | Risk | Verify | Kind |
|---|---|---|---|---|
| Measure `discRead` time per second / max | decides whether to port at all | none | log in a mission (ISO and RVZ) | safe |
| A: prefetch-only reader | ~0 on SSD+ISO; removes RVZ group decodes and slow-drive stalls from most reads | low (no guest-visible timing change) | `R2_DISC_DELAY=300` test: stalls only on cache misses; deterministic runs identical with and without | safe |
| B: bounded late completion | hides slow drives fully | medium (SDK 10 s timeout, loader races) | `R2_DISC_DELAY`, a forced 12 s delay test must not freeze; split-screen versus to the end | trade-off |

---------------------------------------------------------------------------------------------------

## Lead 8: the cost of the virtual-memory emulation

### What one access costs now (objdump of /home/claude/bl/red_three, f_7F200000 and f_80009B0C)

Store `wr32` (stack store in a prologue):
```
cmp  byte [g_watch],0 ; jne slow        <- watch check (a load every store)
lea  eax,[a+0x37FFFFxx] ; cmp eax,0x17FFFFFF ; jbe io      <- isIo
cmp  a,0x7E000000 ; jl mem1             <- isVm (signed compare: clang merged it nicely)
-- VM path:  and/cmp 0xFFD/jae split ; bswap ; lea/shr ; mov rax,[g_vmWrite+i*8] ; test/jne ; (call vmMiss)
-- MEM1 path: bswap ; mov rax,[g_base]  <- g_base reloaded every access
mov [rax+rcx],val
```
- MEM1 store: **about 10 instructions: 2 extra loads (`g_watch`, `g_base`), 3 branches, then the store**.
  Native would be 1 (`movbe`).
- VM store: **about 17 instructions** and two dependent loads (table entry, then data).
- Loads: about 8-9 (MEM1) and about 14 (VM). Loads do use `movbe`.
- All branches are well predicted. The cost is instruction count, front-end bandwidth and code size.

Hidden costs that matter as much:
1. **Everything is reloaded after each access.** A guest store through `u8*` may alias anything, and
   the inline slow-path calls (`vmMiss`, `ioWrite`, `watchStore`) are opaque. So after each access
   the compiler reloads `g_base`, `g_watch` and every `c.r[]` it needs. In f_80009B0C, after the stmw it
   reloads `c.r[0]` and `c.r[1]` it had just stored (`mov ebp,[rbx]; mov r12d,[rbx+4]`).
2. **Constants don't fold.** In f_7F200000, five `lfs` from `0x7F68xxxx` with `lis`-set bases:
   after the first access's possible `vmMiss` call, `c.r[11]` (just set to 0x7F680000) is reloaded
   from memory (`mov eax,[rbx+0x2c]`). The isIo/isVm/crossesPage checks then run at run time on a
   compile-time-known address.
3. **Code size.** Generated functions take **152 MB** of x86 for **1,566,123** guest instructions
   (about 97 bytes per PowerPC instruction; .text is 177 MB). One function, f_7F519FAC, is 10.8 MB (76k
   guest instructions). Instruction cache, uop cache and iTLB pressure are likely large.
4. **`s2d` (every lfs/psq float load) is about 35 instructions inline** (bit assembly plus an inline
   denormal path with lzcnt). There are 97,112 `s2d(` sites.
5. **`stmw`/`lmw`** (prologues and epilogues, so on every call) check each word separately: 9,631 stmw and
   10,146 lmw sites, 92k of the 583k static accesses.

### How much traffic hits the VM region (static sample; run-time share needs counters)

vmstatic.py: 582,797 static accesses = **37% of guest instructions**. By base register:

| Base | Share of static accesses | Region |
|---|---|---|
| r1 (stack) | 16.2% (13.0 game + 3.2 SDK) | MEM1 or VM, depending on where each thread's stack was allocated (not static) |
| r13 (0x800A88A0) | 3.8% | MEM1 (SDK small data) |
| `lis 0x7E../0x7F..` constant in the same block | 6.3% | VM (game globals, .data/.bss in 0x7F68xxxx-0x7F86xxxx) |
| `lis 0x80..` constant | 0.7% | MEM1 |
| `lis 0xCC00/0xCC01` constant | 0.8% | I/O (788 sites on 0xCC010000-0x8000 = gather pipe) |
| other (pointers) | 72.4% | unknown statically; game objects live in the VM heap and in MEM1 |

The game's code and data are in the VM region (code at 0x7F2xxxxx, globals at 0x7F68xxxx and up, the VM heap at 0x7E0xxxxx,
e.g. the GP fence queue 0x7E0001E8 and the loader buffers 0x7E0CA000). So the dynamic VM share is probably large.

**Measuring at run time** (a separate perf build; codegen changes, so not the shipping build):
- `#define R2_MEMSTATS` in ctx.h: each `rd*`/`wr*` increments `g_memStats[class]`, with class = MEM1 /
  VM-hit / VM-miss / IO-gather / IO-other / page-split / locked-cache. These are plain u64 globals: the guest
  runs on one host thread.
- Optionally, sample `curFn` every Nth access into a small histogram, to find the hottest functions.
- Print per second with the frame count. Also log `s_faults` (vmMiss DSI count; `R2_VM_LOG` exists),
  `tlbie`/`mtsr`/`vmFlushAll` counts, and gather-pipe bytes per frame (`s_stats.bytes`, `R2_GX_LOG`).
- **Without a rebuild**: `perf record -g` on the existing binary over a mission, then `perf annotate` on the top
  `f_*` functions. Count samples on check instructions vs the actual load or store.
- First, confirm the guest thread is the bottleneck at all. The session log's "game thread busy"
  (`g_idleTb`) says how much of each frame the guest thread idles. At a 60 cap on a fast PC
  it may idle most of the frame. Then these changes only help slow machines (Steam Deck) and >60 fps.

### Cheaper designs with identical behavior

1. **Local copies of `g_base` and `g_watch` in each generated function.** Emit
   `u8* const B = g_base; const bool W = g_watch;` at entry and use rd/wr overloads that take them.
   Or make the base a compile-time constant (`kFixedGuestBase` is already the norm; the fallback base is
   only for a failed fixed mapping, and could become a fatal error or a slower path).
   - Removes one or two loads per access and lets the compiler keep the base in a register.
   - R2_WATCH would then take effect at the next function entry; it is set at startup, so no
     difference. Alternatively keep R2_WATCH only in a debug flavor (no check at all in release).
2. **Recompiler constant propagation for `lis`/`addi`/`ori` bases** (same basic block, no redefinition in between).
   Emit `rd32(0x7F687130u)` instead of `rd32(c.r[9] + 0x7130)`.
   - isIo, isVm and crossesPage fold at compile time even after earlier opaque calls.
   - A VM global becomes about 4 instructions (constant table slot, test, branch, access).
   - An MEM1 constant becomes a plain access.
   - The 788 gather-pipe sites can call an **inline gather-pipe append** (buffer store, length += 4, out-of-line burst
     at 32), instead of the isIo check, a call to `ioWrite`, a compare and a call to `gxFifoWrite`.
3. **Block checks for stmw/lmw/stfd/lfd/psq pairs.** Check once that `[ea, ea+n)` is not I/O, sits in one
   region and does not cross a 4 KiB page; then do straight stores. Fall back to today's per-word path
   otherwise.
   - Identical semantics (watch: call `watchStore` per word in the slow path).
   - Prologues and epilogues get about 8x cheaper.
4. **`s2d` fast path.** If `(x & 0x7F800000) != 0x7F800000`, `cvtss2sd` is exact, denormals included,
   as long as DAZ is off. No MXCSR changes are in the runtime; check Aurora's threads don't share it.
   NaN and Inf keep the exact bit path out of line.
   - About 5 instructions instead of about 35, on 97k sites, and several MB less code.
   - Verify with an exhaustive 2^32 comparison against the old `s2d` in a unit test.
5. **Slow-path helpers marked cold, with a register-preserving calling convention.** Use
   `__attribute__((cold, preserve_most))` on `vmMiss`, `ioRead`, `ioWrite`, `watchStore`, `rdSplit`, `wrSplit`
   (clang; check clang-cl x64 support for `preserve_most` on the Windows toolchain version).
   - The inline hot path no longer saves registers around the rare call (e.g. the `mov r13,r9 ... movabs r13`
     around vmMiss in f_7F200000). Smaller code, same behavior.
6. **Guest registers in C++ locals** (recompiler change). Load `c.r[N]` into locals on entry or first use and
   write them back before calls, dispatch, poll/safepoint, savectx and returns. The slow-path stubs write
   everything back before `vmMiss`: `pageFault` builds the fault frame from `c.r[]`, and `curCtx()` users
   read `c` directly.
   - This is the classic big win for C-emitting recompilers. With fault semantics kept exact
     (write-back before every slow call) it is behavior-identical.
   - Medium risk: spill-point correctness, setjmp/OSSaveContext. Verify by trace equality
     (`R2_DETERMINISTIC`, per-function register dumps).
   - A cheaper partial alternative is `Ctx& __restrict c`, but `vmMiss` -> `pageFault` and `ctxResumed`
     reach the same Ctx through `curCtx()`, which breaks the restrict contract. Not recommended without
     an audit.
7. **Host-MMU mapping of the VM region** (fastmem for 0x7E000000-0x7FFFFFFF).
   - How it works:
     - The 32 MiB VM range in the guest reservation starts as PROT_NONE.
     - On a fill, mmap the MEM1 memfd page `frame` at `g_base + va` (MAP_FIXED|MAP_SHARED). It is read-only
       until the C bit is set; on the first write fault, set C and mprotect RW.
     - `tlbie`, `mtsr` and SDR1 changes go back to PROT_NONE.
   - Then every access is `g_base + a` with only the isIo check: VM and MEM1 share one path, the
     isVm and crossesPage checks and the table lookup go away, and code shrinks a lot.
   - Faults: the SIGSEGV / vectored handler must not run the game's pager inside the signal context.
     Redirect the faulting thread's context to an asm trampoline instead. The trampoline saves all GPRs
     and XMMs, calls `vmMiss(a, write)` on the normal stack (which may run the game's DSI pager), restores,
     and re-executes the faulting instruction.
   - Page-crossing accesses fault per page, as on hardware.
   - Risks:
     - **Windows**: section-view offsets are aligned to the 64 KiB allocation granularity, so 4 KiB guest
       frames can't each be mapped with MapViewOfFile. Whether the placeholder APIs lift this needs
       checking; otherwise keep the software TLB on Windows, which is Sam's platform.
     - 16 KiB host pages (Apple Silicon, some Android): same fallback.
     - A syscall per fill and flush: count `s_faults`, `tlbie` and `vmFlushAll` per second first.
       `mtsr` flushes all 8192 pages, and that becomes one big mprotect.
     - Faults on host threads reading VM-region addresses (Aurora reads guest memory via physical addresses, which
       should be fine; verify).
   - Highest gain, highest effort.
8. **Drop the isIo check where it is provably not needed.** For constant bases (item 2) it folds anyway.
   For r1-based accesses (16%), "the stack never points at I/O" is an assumption, not a proof. Verify it
   in a debug build with an assert, then emit `rdS`/`wrS` without isIo for r1. About 3 instructions saved
   on 16% of accesses. Low risk with the assert run.
9. **Smaller TLB tables**: u32 frame offsets instead of 8-byte pointers (64 KiB -> 32 KiB per table), or read and
   write merged into one tagged entry. Better L1 density. Small gain, and it only matters if the hot
   page set is large.

### Ranking (lead 8)

Gains are estimates in guest-thread CPU time and assume the guest thread is busy (measure first).
| # | Idea | Expected gain | Risk | Verify | Kind |
|---|---|---|---|---|---|
| 1 | Local `g_base`/`g_watch` (or constexpr base) | 3-8% | very low | deterministic run checksums; perf before/after | safe |
| 4 | `s2d` fast path | 3-10% in float-heavy code; several MB less code | very low (DAZ must be off) | exhaustive 2^32 unit test | safe |
| 3 | Block checks for stmw/lmw/stfd/lfd/psq | 3-8% (on every call) | low | trace equality; watch still reports | safe |
| 5 | cold + preserve_most on slow helpers | 2-6%, smaller code | low (toolchain support) | asm diff, perf | safe |
| 2 | Constant-address propagation + inline gather pipe | 3-10% (globals and GX-heavy frames) | low-medium (recompiler change) | trace equality; GX dump compare (`R2_GX_DUMP`) | safe |
| 8 | No isIo on r1 (after an assert run) | 1-3% | low | assert build over all missions | safe after proof |
| 6 | Guest registers in locals | 15-40% | medium | trace equality, long soak runs, save states | safe if correct |
| 7 | Host-MMU VM mapping (Linux first) | 10-30% for VM-heavy code, large code-size cut | high (signals, Windows granularity) | stress page faults (`R2_VM_SLOTS`), all missions, save states | safe if correct |
| 9 | Smaller TLB tables | 0-2% | low | perf | safe |

Recommended order: measure (perf + R2_MEMSTATS build + "game thread busy"), then 1, 4, 3, 5 (each a small change to
ctx.h or the recompiler), then 2, then decide on 6 vs 7.

---------------------------------------------------------------------------------------------------

## Notes for lead 9 (compiler flags for the generated code)

Current: `-O2 -march=x86-64-v3 -ffp-contract=off -fno-strict-aliasing -fno-stack-protector
-fcf-protection=none -fno-pie`, RelWithDebInfo `-g` (clang-cl: `/O2 /Ob2`, the same via `/clang:`).
code_049 alone takes over 30 minutes to compile.

- **Code size is the elephant.** 152 MB of generated host code. The flags matter less than the per-access
  inline expansion (lead 8, items 1-5 and 7 shrink it).
- **PGO** (clang `-fprofile-instr-generate` / `-use`, or sample-based AutoFDO from `perf` on Linux).
  Hot/cold block layout and function ordering on a 152 MB text should help most of all the flags (typically 5-15%
  for big branchy code). It doesn't change semantics. Risks: pipeline complexity, profiles must come from
  representative missions, and the Windows build needs its own profile run (clang-cl + lld-link support
  it). Verify: same deterministic checksums, perf on fixed save-state benchmarks. **Safe.**
- **Function ordering without PGO**: `-ffunction-sections` + `--symbol-ordering-file` (lld) from a
  `perf`-derived hot list, plus 2 MiB pages for text on Linux. That targets iTLB misses. Low risk, **safe**.
- **-O3**: little to vectorize in this code; more unrolling and inlining grows already-huge code. Expect
  -2% to +3%, with much longer builds and more memory (cloud builds are tight: 3 GB per run). Low priority.
  No semantic risk as long as `-ffp-contract=off` stays and no fast-math flags are added.
- **LTO (ThinLTO)**: could inline small guest leaf functions across code_*.cpp files (OSGetTick,
  OSDisable/RestoreInterrupts and small getters are direct calls across files). But link-time memory and time on
  150 MB of IR are a real problem for the 2-core cloud machine.
  - Inlining blurs host-stack-based attribution (`R2_STALL_DETAIL`, backtraces).
  - `returns_twice` / savectx sites must keep working.
  - Save states already require the same build, so no new constraint there.
  - Medium-low priority; try ThinLTO on Sam's PC only after PGO.
- **`-fno-strict-aliasing`** costs little here, because guest accesses are char-typed (memcpy) and alias
  everything anyway. Turning it off would not fix the reloads (lead 8, hidden cost 1).
- **`-g`** has no run-time cost. `-gline-tables-only` for r2game would cut compile time and memory
  (backtraces keep function names and lines; local variable info is lost). **Safe** (build-only).
- **MOVBE**: clang uses `movbe` for loads but `bswap`+`mov` for stores with the default tuning. A `-mtune` for
  the target CPU might change that. Tiny.
- Never `-ffast-math`, `-ffp-contract=fast` or DAZ/FTZ: the FP results must stay bit-exact.

---------------------------------------------------------------------------------------------------

## Open questions / next measurements

1. Guest-thread utilization ("game thread busy") in a busy mission on Sam's PC and on the Deck.
2. `perf record` on a headless mission from a save state (when the test slot allows): share of `f_*` vs
   Aurora vs runtime, and the top 20 `f_*` functions.
3. The R2_MEMSTATS build: dynamic VM / MEM1 / IO shares, vmMiss and flush rates, gather-pipe words per frame.
4. The `discRead` timing log on Sam's disc image and drive.
5. The per-frame `dt` / miss-rate log around stutters.
