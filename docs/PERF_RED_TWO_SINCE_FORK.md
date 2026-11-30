# Red Two since the fork: what could speed up Red Three

This is from reading code only. Nothing was built or run, and `/tmp/red3-heavy.lock` was never taken.
- Red Two: `/home/claude/red_two_upstream`, the upstream `main` at `5b35d67` (2026-11-28). I looked at `git log --since=2026-11-19`, which lists 50 commits.
- Red Three: `/tmp/perfwt`, branch `perf`. I only read it. Its `docs/PERF_2026-11-30.md` and `docs/PERF_LEADS_5_7_8.md` give the hot spots.

"Safe" means the game draws and behaves the same. "Trade-off" means the player could notice a change in visuals or timing.

## Where the fork is

Red Three's history contains Red Two's commits up to and including **`354ae8b`** (2026-11-19 19:13, the merge of `v1.2.1-dev`). The README says the same: "Every commit before `354ae8b` is Red Two's history". So 13 of the 50 commits are already in Red Three: `1b86c3d`, `35ac4b3`, `9e9ed14`, `495eee6`, `cc44462`, `0197b11`, `b464235`, `9d2e2e7` and their merges. That includes ubershaders on by default and the starter shader list. Red Three's release scripts already package `initial_pipeline_cache.db`.

Red Three later took a few commits by hand:
- ARAM 16 MiB (`7708f53`, from `e80431a`)
- Aurora patches 0037/0038/0039 as Red Three 0056/0057/0058 (`9fb5867`, from `1dc6989`, `db4d14f`, `d88b057`)
- the `nopoll` directive (`ccd420d`, from `e80431a`)
- the disc reader thread (`426e441`, from `e4cd07c`), reverted in `9a58c25`

The other 37 commits are not in Red Three.

None of the Red Two commits since the fork changes the recompiler's code generation for performance. The only recompiler change is `nopoll`, which is already ported. None touches `vm.cpp`/`memory.cpp` paging (only the macOS platform layer), `CMakeLists` optimization flags, PGO/LTO, the timer thread's spin, or `idleWait`. Red Three's own leads 8 and 9 (g_base/g_watch locals, block checks, constant addresses, register caching, PGO) have no counterpart in Red Two, so that work has to be done fresh.

## Ranked: what to port first

| # | Red Two commit | What | Expected gain for Red Three | Port effort | Kind |
|---|---|---|---|---|---|
| 1 | `fdee314` (ctx.h part) | `s2d` fast path: normal numbers and zeros use the hardware conversion | Red Two: the old path was "~20% of the game code's time on a Steam Deck". It hits every lfs/psq_l (97,112 sites in Red Three's generated code) | Trivial: 6 lines in ctx.h, applies cleanly. Needs a full recompile of r2game (no regeneration) | **safe** (bit-exact) |
| 2 | `fdee314` (gx_bridge part) | Palette (TLUT) hashed once per load instead of on every draw. A palette texture no longer redoes all of `prepareTextures` on every draw | Red Two: ~7 ms a frame at the dock on a Deck (~7,500 draws). Probably a real part of Red Three's "onCommand self 5.7%", because hashBytes/bindTlut/prepareTextures are inlined there | Small. Red Three's bindTlut/prepareTextures still match Red Two's pre-change code; the dry run applies with offsets only | **safe** (matches hardware's TMEM copy) |
| 3 | `fdee314` (frame log) | `R2_FRAME_LOG` shows the game thread's waits on Aurora: gpSync drains and `aurora_begin_frame` | A measurement tool: shows how much of "busy" is waiting on Aurora | Comes with #2 | safe (logging only) |
| 4 | `1590509` | **GX worker**: the bridge's per-command work moves to its own thread through a 16 MiB ring | Red Two: Deck 54.1 -> 58.7 fps (+8.5%). For Red Three this takes onCommand (5.7%), the texture rehash XXH3 (2.8%), execute and prepare* (about 9-10% of all process samples) off the game thread. A rough guess is 10-20% less game-thread busy time | **Medium-high.** The patch applies textually, but Red Three's bridge has game-thread state and direct Aurora calls that Red Two's doesn't (see below). These must be drained or sent through the ring, or the port brings back old bugs | safe if done right; a trade-off until A/B tested |
| 5 | `fee44ce` (events.cpp `schedule` part) | An event already due when scheduled raises `g_irqPending`, so the next safepoint runs it instead of the timer thread's next pass (up to 0.2 ms later) | Lower latency for DI/AI/EXI completions. Small fps gain | Trivial: 6 lines, Red Three's `schedule` is unchanged since the fork | safe (timing only, events run earlier and never later) |
| 6 | `3a5ad46` (V-Sync part) + `fee44ce` (AI catch-up) | V-Sync setting. With it on, the emulated retrace follows the display: its refresh, or a whole fraction within 1 Hz. During a cutscene skip, V-Sync is off. With AI catch-up, due audio blocks start at safepoints, wait up to 100 ms for MusyX and catch up through stalls of 16 blocks | Removes the 59.94-vs-60 beat stutter, about once every 16.7 s (lead 5). Paces frames to the TV | Medium: settings/menu/retraceHz/viSetRateHz/presentPaced plus hw.cpp/threads.cpp catch-up. Aurora already has `aurora_enable_vsync` | **trade-off**: Rebel Strike's GetFrameDelta keeps a fixed 1/59.94 period, so at 60.00 Hz the game runs 0.1% fast and audio/cutscenes drift ~0.06 s a minute (lead 5) |
| 7 | `e4cd07c` | Disc reads on a reader thread (item 23). Red Three already ported and reverted it | ~0 on Sam's SSD with an ISO. Only slow drives gain | See below: Red Three's port **deviated** (0.1 ms re-poll instead of Red Two's 1 ms) | trade-off as shipped. The prefetch-only variant from lead 7 is safe |
| 8 | `fdee314` (cpu_speed.cpp) | SteamOS: CPU governor "performance" while running | Deck only: 2.41 -> 3.48 GHz on a busy core (Red Two's measurement) | Easy, self-contained new file plus a setting/menu row | trade-off (battery) |
| 9 | `a78cb3f` | Aurora patch 0036: CPU name from the registry/CPUID instead of WMI | Startup only: ~24 ms -> ~1 ms, and no hang when WMI is stuck (Windows) | Easy (an Aurora patch; Red Three's `extern/aurora/lib/system_info.cpp` still uses WMI) | safe |
| 10 | `2775b3d` | The log goes to a file; a captured output (RecompLauncher) gets a copy from a follower thread, so the game never blocks on a pipe | Prevents game-thread stalls if a parent stops reading the pipe. On Windows, Red Three logs straight to a captured stderr | Medium (main.cpp log setup diverged) | safe |

Recommended order: #1 and #2/#3 together as one commit (one rebuild, one benchmark), then #5, then #4 with the Red Three-specific changes listed below. #6 is a separate decision for Sam because it is a trade-off. #7 only after the `discRead` timing log from lead 7.

---------------------------------------------------------------------------------------------------

## Details per commit

### `fdee314`: Steam Deck: full CPU speed, faster float loads and palette binds
2026-11-28, rengar (rengar-91948). Files: `src/runtime/ctx.h`, `src/runtime/gfx/gx_bridge.cpp`, new `src/runtime/cpu_speed.{h,cpp}`, `main.cpp`, `settings.{h,cpp}`, `gfx/menu.cpp`, `CMakeLists.txt`.
Claimed: Battle of Hoth on a Steam Deck went from 51.6 to 54.1 fps at the same clock (s2d and palette together, without the governor).

**a) `s2d` fast path (ctx.h)**
```cpp
const u32 e = x & 0x7F800000u;
if (e != 0x7F800000u && (e != 0 || (x & 0x7FFFFFu) == 0)) [[likely]]
    return double(bflt(x));
```
- Normal numbers and ±0 convert through `cvtss2sd`, which is exact. NaN payloads (signaling NaNs not quieted), infinities and denormals keep the old path.
- Red Three has no equivalent. `ctx.h` at line 119 is still the bit-assembly version, and Red Three changed only one line of ctx.h since the fork.
- Port: paste the 3 lines. There's no conflict.
- Cost: a full recompile of the generated code, because ctx.h is inlined into every code_*.cpp. No regeneration is needed.
- Risk: very low. Denormals stay on the exact path, so DAZ doesn't matter.
- Red Three's lead 8 item 4 proposed the same idea but with denormals also on the fast path. Red Two's version is more conservative, and I'd take it as is.
- Optional Red Three extra, not in Red Two: move the slow path into a `[[gnu::cold, gnu::noinline]]` helper. Red Two leaves it inline, so the 97k sites keep their code size.
- Kind: **safe**.

**b) Palettes hashed once per load (gx_bridge.cpp)**
- `TlutLoad` gains `hash`/`hashed`. `bindTlut` computes XXH3 the first time a load is bound, instead of a byte-by-byte FNV-1a of up to 512 bytes on every bind. `TexMap` remembers the Aurora palette slot and id it was sent with. `prepareTextures` then skips a palette texture whose registers, frame and bound palette didn't change.
- Before, every palette texture ran the whole body on every draw: the copy-dest check, the R2_TEX_LOG/button-icon checks, and the textureIdentity lookup.
- Red Three's bindTlut, TlutLoad and prepareTextures (gx_bridge.cpp lines 124-135, 686-725 and 805-870) are still Red Two's pre-change code. A `patch --dry-run` of this hunk against Red Three's file succeeds with offsets only.
- Check after porting:
  - The save-state path (line 3195) rebuilds `s_tlutLoads` with `hashed=false`, which is correct.
  - Red Three's `paletteFrameCopyDraw` and R2_TEX_DUMP read `s_tlutLoads` but don't depend on the per-draw rehash.
- Rule: the hardware copies a palette into TMEM at load time, so memory changed afterward never counted. Rebel Strike's dynamic palettes still go through a new TX_LOADTLUT, which resets `hashed`.
- Kind: **safe**. Verify with an `R2_GX_DUMP` frame compare and a look at palette-heavy scenes: the HUD, the binoculars/targeting computer, and menus.

**c) Frame-log counters**: `s_syncs`, `s_syncTb` and `s_beginTb` in `gpSync`/`ensureFrame`, printed by `frameLog`. This is a useful measurement of Red Three's 33% "waiting". Safe.

**d) `cpu_speed.cpp`**: SteamOS only. Through `steamosctl set-cpu-scaling-governor` it sets "performance" at start and restores the old governor at quit/restart. Setting `full_cpu_speed`, on by default. Port is easy, with no conflicts. Trade-off: battery and heat.

### `1590509`: GX worker: the bridge's per-command work on a thread of its own
2026-11-28, rengar. File: `src/runtime/gfx/gx_bridge.cpp` (+182). Claimed: Deck Battle of Hoth went from 54.1 to 58.7 fps on average, and "the game thread is less busy on a PC too".

**How it works**
- `gxSetSink(commandSink)`. Each command the CP model emits is copied into a 16 MiB single-producer/single-consumer ring: an 8-byte header, `u32 len, u32 0`. A worker thread runs `onCommand`.
- The head, done and asleep atomics each sit on their own cache line. The worker spins about 1,000 pauses, then `atomic::wait`.
- These commands run on the game thread after `workerDrain()`:
  - the first command of a frame (`ensureFrame`, SDL events)
  - EFB copies (BP 0x52)
  - draw done and tokens (0x45, 0x47, 0x48)
  - commands larger than 4 MiB
- These also drain: `gpSync` (CP reads, save states), `setMenuTiling`, `vblank`'s `pollEvents`, and `bridgeSaveState`/`LoadState`/`AfterLoad`.
- Off with `R2_GX_WORKER=0`. It's also off when Aurora renders inline or the machine has fewer than 4 hardware threads.
- The frame log adds the waits on the worker.

**Red Three status**: none. Red Three's bridge is 3,258 lines against Red Two's 2,330, with 1,271 changed lines since the fork. Still, `patch --dry-run` of `1590509` on top of `fdee314` applies to Red Three's file: 11 hunks, fuzz at most 2. The work is semantic. Red Three's `onCommand` and its neighbors touch state that Red Two's don't:

1. **`efbPeekZ`** (game thread, from hw.cpp's EFB read) pushes to `s_peekPending`. The worker's `onCommand` runs `flushPeeks()` and creates `s_peekStreams`.
   - With the worker on, that's a data race, and peek requests lose their order relative to draws.
   - Draining on every peek would be expensive: issue #7 counts thousands of peeks a mission.
   - Fix: send each peek request through the ring as a pseudo-record. Use a tag in the header's spare `u32`, or a reserved `len` value. Then the worker appends it to `s_peekPending` in order. Create the streams at init, and keep the `AuroraReadbackGet` lookup on the game thread.
2. **Widened camera aspects** (`noteWidenedAspect` in `gfx/menu.cpp`, from `hle_CameraSetup`/`hle_ViewportAspect`):
   - The non-deferred path calls `AuroraSetWidenedAspects` directly from the game thread. Its own comment says that call drains Aurora's GX FIFO. With the worker writing that FIFO at the same moment, Red Three gets back the "processed a command only half written (invalid alpha comp)" corruption it already had once.
   - The bridge's `widenedAspectsInOrder()` (commit `691f386`, Aurora 0064) compares `widenedAspectsGen()` at draw time. On a lagging worker, draws issued *before* the hook would see the new list, and the "cutscene camera jumps at its start" bug returns.
   - Fix: `workerDrain()` at the top of `noteWidenedAspect`. It's rare (once per camera change), so this is cheap. Alternatively, carry the generation in the ring header.
3. **`cinematicSkip()`** is read in `onCommand` to drop draws while skipping. A lagging worker sees the flag change a few hundred commands early or late, so a few draws at the edges of a skip are dropped or kept.
   - Fix: snapshot the flag into the record header when the command is pushed, or drain where `hle_game_glre64.cpp` sets `s_skip`.
4. **Other direct Aurora calls from the game thread** need a `workerDrain()` first (or must be proven to happen only at frame boundaries, after the EFB-copy drain):
   - `setHudAnchoring` -> `AuroraSetHudAnchoring` (called from the hle code)
   - `saveCopiesReady` -> `AuroraReadbackCaptureCopies`. It also reads and writes `s_copyDests`, which the worker's `prepareTextures` changes.
   - `AuroraSetUberShaders`, `AuroraSetDisplayAspect`, `AuroraSetForcedAnisotropy`, `AuroraSetLetterboxFill`, `AuroraSetProjectedSprites` in menu.cpp/gx_bridge.cpp
   - `requestFrameDump`, `scriptedResize`
   - `touch.cpp` and `achievements.cpp` (these run inside `menuDraw` at frame end, so they're probably already drained)
5. **`toast()`** is called from `onCommand` when an F10/F11 dump ends. Check that it's thread-safe, or defer it.
6. **The experimental branch**: VR head pose and per-eye projection, and anything else that injects state into the bridge from the game thread. These need the same in-order treatment. Port to `perf`/`red3` first, and rebase the experimental branch afterward.

- Timing and visuals: the worker reads textures, palettes and indexed arrays from guest memory a little later than the game issued them. That's what the GPU did too, and the game syncs on draw done or tokens before reusing memory, which still drains.
- Red Three-specific risk: the CPU-made XFB snapshot / soft-copy paths (`s_softKeys`, the "XFB drawn as a texture" handling around gx_bridge.cpp:875) read memory that the CPU writes. Check them with worker on/off frame dumps (`R2_GX_DUMP=r<retrace>`) and a cinematic-skip test.
- The guest-visible timing of PE interrupts doesn't change, because draw done and tokens stay synchronous.
- Credit: Red Two `1590509`.

### `3a5ad46`: V-Sync, Discord, the console's clock (#49), skips that never ended (#38), better logs
2026-11-23, rengar. The parts relevant to frame pacing are in `gfx/gx_bridge.{cpp,h}`, `hw/hw.cpp`, `settings.h`, `gfx/menu.cpp`, `main.cpp`, `hle_game.cpp` and `patches/aurora/0035-log-present-mode.patch`.

**What it adds**
- `settings.vsync`, off by default, and `cfg.vsync = settings.vsync`.
- `retraceHz()`. With V-Sync on, the retrace is:
  - the display's refresh, if the fps setting is at or above it,
  - else a whole fraction of the refresh within 1 Hz of the setting (60 on a 120 Hz display gives exactly 60.00),
  - else the setting.
- `viSetRateHz(double)`.
- `presentPaced(false)` during cutscene skips.
- Patch 0035, which logs the present mode.

**Red Three status**: none. Red Three has `cfg.vsync = false` at gx_bridge.cpp:2887, and `fps` is locked to 60. Aurora's `aurora_enable_vsync` already exists in Red Three's extern.

**Port effort**: medium. The hle_game skip changes have to be redone in `hle_game_glre64.cpp`.

**Why it's a trade-off for Red Three**
- Red Two says "the game paces itself by real time", because Rogue Leader's frame delta is replaced by real time.
- Rebel Strike's GetFrameDelta (0x80009D00) uses the fixed period at 0x800A092C (1/59.94). At a 60.00 Hz retrace the game runs 0.1% fast, and music and cutscene sync drift by about 0.06 s a minute (lead 5).
- That drift goes away only together with a SetVideoRate (0x7F2071AC) hook. It's the same lever as frame rates above 60.

**Bring along**: `fee44ce`'s AI catch-up (below). Red Two added it because V-Sync waits made the music choppy. It also counters the "frame rate above refresh starves the game thread and the sound" problem that the commit fixed for >60 fps.

The other parts of this commit have no performance effect:
- The cutscene skip limit is 10 s at most. Red Three has its own skip-stall cancel.
- The console's clock starts at local time. The TBL/TBU write fix is in `cpu.cpp` `mtspr` 284/285, and Red Three still has the "approximate" TBL write and ignores TBU writes.
- Discord.

### `fee44ce`: Features from Red Two Plus (hold B to skip, documentary player, ...)
2026-11-25, rengar, co-authored by ZeDctr (taken from ZeDctr's fork Red Two Plus, github.com/ZeDctr/red_two_plus). Relevant parts are below.

**a) `events.cpp` `schedule()`**: if the new time is already due, call `raisePending()` after unlocking.
- Red Three's `schedule` (events.cpp:196) is still the fork version. Its `raisePending` sets `g_irqPending` and `signalGuest`, and `safepoint` calls `runDueEvents()`, so the code drops in unchanged.
- Gain: completions scheduled "now" (fast-loading DI at 0.05 ms, AI boundaries, EXI) no longer wait up to 0.2 ms for the timer thread. That also shortens `idleWait`s.
- Kind: **safe** (events run earlier, never later than their time).

**b) AI catch-up** (`hw.cpp` `onAi`, `aiCatchUpPending`/`aiCatchUpStep`, `threads.cpp` `safepoint`, `R2_AI_CATCHUP=0` to disable):
- Due audio blocks start at the guest's next safepoint.
- The wait for MusyX goes from 20 to 100 ms, polling every 0.05 ms instead of 0.5 ms.
- The audio clock catches up through stalls of 16 blocks instead of 4.
- Red Three's `onAi` (hw.cpp:1208) is the old version.
- Note: the 0.05 ms re-poll keeps EV_AI under the timer thread's 300 µs spin threshold while MusyX is busy. That's the same core-spinning pattern lead 7 found for the disc reader, so measure per-thread CPU time.
- Kind: **trade-off (timing)**. Audio blocks are delivered at different moments, which is guest-visible. Port it together with V-Sync, or if Sam hears gaps after hitches.

**c) `GuestFrame`** (hle_game.cpp): hooks that call game functions save and restore r0, r3-r12, f0-f13, CR, CTR and XER, and give the callee a 0x20-byte stack frame.
- Not a performance change, but relevant to crash-hunting. See "Crash and EFB-peek related" below.

**d) Not performance**: the documentary player's speed at any frame rate. Still, as a pattern it matters for frame rates above 60. Rogue Leader's documentary/teaser screen passed a fixed 1/60 s to MovieUpdate (0x7FD8300C), so above 60 fps movies ran 2.4x fast at 144. Rebel Strike's Factor 5 .movie player very likely has the same kind of fixed-1/60 caller. Add it to the >60 audit list from lead 5.

### `e4cd07c`: disc reads on their own thread (#25)
2026-11-22, rengar. Files: new `src/runtime/disc_reader.cpp`, plus `hw/hw.cpp`, `main.cpp`, `runtime.h` and `CMakeLists.txt`.
Claimed, with a simulated 340 ms drive: 35.4 -> 59.8 fps and 59 -> 0 freezes in 30 s of flight.

**Red Three status**: ported as `426e441` and reverted in `9a58c25`. Lead 7 covers the design.

**New finding**: Red Three's port did not copy Red Two's retry interval.
- Red Two (both `e4cd07c` and HEAD) re-polls a pending read with `schedule(EV_DI, tbNow() + kTbClock / 1000)`, every **1 ms**.
- Red Three's `426e441` changed that to `kTbClock / 10000`, every **0.1 ms**, so that the texture pool's thousands of 4 KiB reads wouldn't each wait a whole millisecond.
- 0.1 ms is under `timerThread`'s 300 µs sleep threshold. That's exactly what lead 7 point 4 blames for spinning a whole core and starving the reader on the 2-core test machine.
- So upstream Red Two does not have that spin problem.

**For a re-port**:
- Use the prefetch-only variant from lead 7 (safe).
- If late completion is kept, use Red Two's 1 ms, or better, a wake from the reader thread through `wakeGuest`.

Red Two hasn't changed `disc_reader.cpp` since. It has no fix for the SDK's 10 s DVD timeout either.

On Sam's PC, the baseline's "1.01 ms per frame on disc reads" is the game thread idling on the *emulated* drive's completion time, which keeps its normal pace in uncapped mode. It isn't host read cost, so a reader thread wouldn't remove it.

### `e80431a`: Freeze after Strike at the Core, ARAM, controls, sound log, Android
2026-11-25, rengar. The parts that matter here are already ported: `nopoll` (`ccd420d`) and ARAM 16 MiB (`7708f53`).

The rest:
- `gxFifoText()`: the stall report's "gpu:" line with FIFO pointers. Diagnostic only, and useful for freezes. Easy port into `gx_fifo.cpp`.
- `hle_AISrcInit`: skips the SDK's sample-rate-converter timing check. It only mattered under arm64 translation.

Neither is a performance item.

**Credit gap**: Red Three's README credits Red Two for ARAM (`e80431a`) and the three Aurora fixes. It doesn't list the `nopoll` directive (`ccd420d`, also from `e80431a`), and the `db4d14f` credit doesn't name ZeDctr/Red Two Plus, which Red Two's own commit credits as co-author.

### `c1e0e59` / `c8f15a2`: CMake `-fcf-protection` handling
2026-11-25 rengar / 2026-11-19 Dan Brooke. Only for non-x86 (arm64 Linux) builds and the order of a CMake variable. Red Three hard-codes `-fcf-protection=none` for Linux r2game and the runtime (CMakeLists.txt:154, 291), which is correct on x86. No performance effect on Windows. Port only for arm64 builds.

### `a78cb3f`: Aurora 0036: no WMI at start (#47)
2026-11-23, rengar. Windows startup: the CPU name now comes from the registry, else CPUID (~1 ms instead of ~24 ms), and there's no hang when the WMI service is stuck. Red Three still uses WMI. It's an easy Aurora patch, renumbered after 0077. Safe. Startup only.

### `2775b3d`: a session log in every case (#41)
2026-11-22, rengar.
- In Red Two, every start writes its own log file, and a captured stdout/stderr (RecompLauncher) gets a copy from a follower thread, so the game never blocks on a full pipe.
- Red Three on Windows writes straight to a captured stderr (main.cpp:881), so a slow reader could stall the game thread on `logf`.
- It also adds `diagUiFrame()`, which watches for freezes in the launcher and shader screens.
- Medium port: main.cpp diverged. Safe.

### Graphics commits with no performance effect
- `1dc6989`, `db4d14f`, `d88b057` are already ported.
- `1b86c3d` is pre-fork.
- `2a802ac` and patch 0034 (texture-pack scan per folder) affect startup only.

## Not relevant to performance

- macOS: `8864a79`, `dc70351`, `90d45ee`, `60b32ca`
- `8a06b9f` (updater)
- `c01cf15` (GAME tab, RA web login, invert Y)
- README, release and version commits: `5b35d67`, `1ee0c58`, `320ad44`, `48ae931`, `7ca3bf8`
- merges

## Crash and EFB-peek related

- **No Red Two fix since the fork touches the resource loader, the decompressor, VM paging (`vm.cpp` unchanged; `memory.cpp` only for macOS), or `threads.cpp` context switching.** The only `threads.cpp` change is the AI catch-up loop in `safepoint`. The recompiler change is `nopoll`, which is already ported and doesn't apply because Rebel Strike has no such loop (`baf8684`). Nothing here explains the guest write to 0x432C0000 in fiber 4's resource loader, or 0x8001230C.
- **Indirectly relevant, `fee44ce`'s `GuestFrame`:**
  - Red Two now wraps every hook that calls a game function. It saves and restores the volatile registers and gives the callee its own 0x20-byte stack frame, with the back chain written.
  - Red Three has hooks that call game functions without that:
    - `hle_StreamReadDone` calls `f_7F2064BC` before the stream callback `f_7F3E80A0`, in the stream/resource loader path. It saves only r3, r4, lr and sp, but it does build a 0x40 frame.
    - `pausedObject` calls `f_7F2FC4E0` with `c.lr = 0` and no new frame. It saves only r3 and lr.
    - The remaining hooks call `*_orig` and `f_7F316454`.
  - At a function-entry hook, clobbering volatiles is allowed by the ABI. A hook called mid-function, or one that goes on to the original with the clobbered r5-r12/f-registers, is not. `pausedObject` called from per-frame code, or `hle_StreamReadDone` passing on more than r3/r4, could corrupt state.
  - Worth a quick audit against the boot crash. It's not a known fix for it.
- **EFB peeks**: Red Two has no EFB peek support (reads return 0), and nothing changed there. Red Three's asynchronous `efbPeekZ` (`427f74a`) is its own. The only interaction is the GX worker, point 1 above.

## License and credit

- Red Two is MIT, "Copyright (c) 2026 fhclimited". Red Three's LICENSE is the same text, and Red Three's README says Red Two's MIT license applies unchanged. Ported code needs no extra license text beyond keeping that notice.
- The `fee44ce` parts (schedule / AI catch-up) came into Red Two from ZeDctr's Red Two Plus. Red Two ships them under its MIT license. Before porting, check that Red Two Plus itself is MIT, which is likely since it's a fork of Red Two.
- Following Sam's rule (an asterisk in the release notes and a line under "Borrowed fixes"), suggested credit lines:
  - \* Red Two (github.com/gminustwo/red_two, gminustwo and rengar-91948): float loads convert normal numbers directly, and palettes are hashed once per load, commit `fdee314`.
  - \* Red Two (github.com/gminustwo/red_two, gminustwo and rengar-91948): the graphics bridge's per-command work on a thread of its own (GX worker), commit `1590509`.
  - \* Red Two (github.com/gminustwo/red_two, gminustwo and rengar-91948), from ZeDctr's Red Two Plus (github.com/ZeDctr/red_two_plus): events already due run at the next safepoint, and audio catch-up, commit `fee44ce`.
  - \* Red Two (github.com/gminustwo/red_two, gminustwo and rengar-91948): V-Sync with the retrace following the display, commit `3a5ad46`.
  - \* Red Two (...): SteamOS full CPU speed, commit `fdee314`. Aurora: CPU name without WMI, commit `a78cb3f`. Disc reader, commit `e4cd07c`, if it's re-ported.
  - Missing today: the `nopoll` directive (`e80431a`, ported as `ccd420d`), and ZeDctr as co-author of `db4d14f`.
- Full hashes:
  - `fdee314c1e34c308af9d079db9863e79ec33c5bc`
  - `1590509a89ef5d5165d20aabc5900528d361a471`
  - `3a5ad4636770064028644748291fdc39f7881f23`
  - `fee44ce4664d84aab71cbba79cc6276be271b8a2`
  - `e4cd07ccd253c946fbcbf66181c8e5f52cc74c98`
  - fork point `354ae8bed49bfbcd252675c3e45522c8731b246a`
