# Debugging Red Three (Rebel Strike)

Notes for finding the cause of a bug: where the evidence is, how to read it, and the game
structures that keep coming up. The agents in `.claude/agents/` point here.

## Headless runs

- `tools/headless/run.sh <name> <wall seconds> [ENV=...]` runs the Linux build with the software
  GPU; `tools/headless/mission.sh <name> <secs> <dantooine|destrillion|dubrillion> [ENV=...]` goes
  from boot straight into a mission. Log: `$R2_GAME/runs/<name>.log`; frame dumps and other files
  in `runs/<name>.user/logs/`.
- Automated runs ignore `settings.ini`: they play at 4:3 with default settings. Override with
  `R2_SET="aspect=1;wide_culling=0"` and the like.
- Log timestamps are wall-clock seconds and stretch when the machine is busy; `R2_INPUT` times are
  retraces (59.94 Hz), so the same input lands at different log times from run to run. Allow for
  that when timing frame dumps (`R2_GX_DUMP=t<emulated seconds>;...,1`).
- Each run needs about 3 GB of RAM. Run builds and headless runs one at a time
  (`flock /tmp/red3-heavy.lock <command>`) on a small machine.
- Memory cards: `user2` has the first three missions; `user3` is a copy of Sam's card (most
  missions; the mission select opens on the last one played, and early presses there are dropped
  while it loads).
- Useful switches: `R2_DETERMINISTIC=1`, `R2_DVD_LOG=1` (every disc read and its file),
  `R2_AUDIO_DUMP=<wav>` with `R2_NO_AUDIO=0`, `R2_WATCH=<addr>[,len]` with `R2_WATCH_BT=<n>`
  (who stores there), `R2_GX_LOG=1`, `R2_FINISH_NOW=1` (draw-done interrupts at once, the old
  timing), `R2_NO_HOLD_SKIP=1`, `R2_SKIP_DIAG=1` (a cutscene's pause events as they change),
  `R2_SKIP_STALL_TEST=1` (every held-B skip stalls: tests the 3 s safety net).
- Frame dumps: `gx_frame_<n>.png` is the game's picture as rendered, `_screen.png` the same
  stretched as the screen shows it, `_efb<i>.png` each whole EFB read back, `.txt` every command.

## Sam's PC

- Logs: `Testing\Playtesting\user\logs` (`redthree_<date>_<time>.log`; `freeze_<t>.txt` written
  10 s into a freeze: events, PI, GP FIFO, PE and guest threads). The first line has the build
  time; Sam's build uses pre-generated code from `Testing\gen_rs` (R2_GEN_FROM).
- A change to `config/GLRE64/hooks.txt` changes the generated code: regenerate here and copy the
  changed files into `Testing\gen_rs` in the same delivery.

## Minidumps

Sam's dumps (`Testing\Delete\*.DMP`) are 6-7 GB. Extract on the PC, stage only the pieces:
memory list stream (type 9) regions at host 0x20080000000 (guest MEM1, 32 MB view, the first
24 MB real), 0x200C0000000 (its mirror), 0x200E0000000 (locked cache), 0x21000000000 (fiber
stacks); the exe image at 0x140000000-0x14A000000 holds the runtime's state.

Game virtual memory (0x7E000000-0x7FFFFFFF) is paged through the hashed page table: SDR1 has been
0x000D0000 (HTAB at MEM1 0xD0000, 64 KB) with VSID 0 for that segment. A PTE's word 0 is
V | VSID | H | API; the page index is API << 10 | (PTEG index ^ VSID), and word 1 holds the frame.

## Game structures

- GP fence queue at 0x7E0001E8 (a small-data global; r13 itself is 0x800A88A0 in play): read index byte +0, write
  index +1, 128 entries of 24 bytes from +4 (FIFO position, callback, sequence, flag, arg2, arg),
  breakpoint-active byte +0xC04, sequence +0xC08. Registration 0x80008E7C writes a draw done,
  flushes and records the FIFO position; the draw-done callback 0x80008D1C runs the oldest entry
  and moves the GP breakpoint to the next. A lost draw-done interrupt leaves an entry unreleased
  and the GP stopped at its breakpoint: the soft freeze signature.
- The SDK's PE handlers acknowledge with a read-modify-write of PE_CTRL (token 0x7F637E??,
  finish 0x7F637F30): each also acknowledges the other interrupt if it is up (hw.cpp keeps only
  one up at a time).
- Camera: CameraUpdate 0x7F3AA460 (aspect +0x90, horizontal / vertical tangents +0x6C / +0x70),
  culling volume 0x7F3AA824, ViewportAspect 0x7F3AF42C.
- HUD: pieces are drawn by HudElementDraw 0x7F59E2D4 with the 2D transform 0x7F59E200 sets at
  0x8009EEAC (x, y NDC, pixel scales 1/320 and 1/225 in play); vertices are mostly transformed on
  the CPU (identity matrices in the dump). TargetingHud 0x7F5B4298 draws the aim reticles at
  points projected with the scene's camera (the AT-ST's: 32x48 I8, from 0x7F5B52A8).
- Movies: `.vid` files (header "VID1"; VIDH at +0x2C: width, height, frame count at +0x3E),
  streamed by the async loader thread (0x7F205520). A movie is drawn as one textured quad.

## Generated code

`gen/code_*.cpp` holds every function as `void f_XXXXXXXX(Ctx& c)`, each instruction after a
`// ADDR: HEX` comment; hooked functions keep their body as `f_XXXXXXXX_orig`. To find the
function holding an address, grep its comment and take the last `^void f_` above it.
- Loops that sleep (hooks.txt `nopoll`, from Red Two's freeze after Strike at the Core): Red Two's
  game waits for its frames in flight with interrupts on, `OSSleepThread; if (frames > 0) goto`,
  and an interrupt taken at the back-edge woke nobody. Rebel Strike has no such loop (checked
  November 26): OSSleepThread (0x800269E8) is called only by the SDK - OSSendMessage,
  OSReceiveMessage, OSJamMessage, OSLockMutex, 0x80025860, 0x8002A20C, 0x8002A2DC, 0x8002C5E4,
  0x800374F0 - each with interrupts off around its loop, so no loop needs listing.
- Indirectly called functions (callbacks) can be hooked without regenerating: `replaceFn` in
  `hleInit` (hle_game_glre64.cpp) swaps the table entry (the loader's read callback 0x7F3E80A0).
