# HOTAS: the flight model ("flight sim controls")

Goal: an opt-in mode where a flight stick's roll axis rolls the craft on its own and pitch acts about the
craft's own axes (turning = bank + pull), with yaw on the twist / pedals not banking the craft. AI and other
players unchanged. **Status: implemented for the fighters (November 29), off by default; checked headless
with a scripted stick in a B-wing (Raid at Bakura); untested with a real stick and in an X-wing.** Second round
the same day, from the first playtest flights: yaw is now about the craft's own up (a rudder), and the pitch limit no
longer stops a banked pull (see "The wall and the yaw lock"). What was found, how the setting works, and how
it was checked.

## The input path (GLRE64)

| What | Where | Notes |
|---|---|---|
| SDK `PADClamp` | `0x8002DA3C` | ClampRegion at `0x80043CC8` (`1E B4 0F 48 28 0F 3B 1F`: triggers 30..180, stick dead 15 / max 72 / diagonal 40, C-stick 15 / 59 / 31) - the same numbers as Rogue Leader |
| Pad read + clamp, once per frame | `0x7F20192C` (also `0x7F201C14`, picked by r13-0x6C1C) via `0x7F201FC4` | `PADRead` (`0x8002E6C8`) into `PADStatus[4]` at **`0x7F812B98`**, then `PADClamp` |
| Per-port pad record | **`0x7F812BC8 + 36 * port`** (`GetPadRecord` = `0x7F202000`) | +0 stick X (stickX / 72), +4 stick Y (**-stickY** / 72: up is negative), +8 / +C C-stick (/ 59, Y negated), +10 / +14 triggers L / R ((v-30)/140), +18 held buttons (bits 0x10000-0x800000 add stick / C-stick directions past a threshold), +1C pressed this frame, +20 / +21 connected flags |
| `GetPadAxis(port, out, n)` | `0x7F202014` | n: 0 stick X, 1 stick Y, 2 C X, 3 C Y, 4 trigger L, 5 trigger R |
| Player input objects | **`0x7F843BCC + 0x530 * player`** (`0x7F4180D0`), 2 players | updated by `0x7F4179D4` (called from `0x7F4B5E98` for players 0 and 1, then the rumble `0x7F412D58`) |
| Player input layout | | +0 port; +8..+18 the five axes as `GetPadAxis` gives them; +0x50 a smoothed copy; +0x68.. the axes with per-axis inversion; +0x80..+0x94 the values the game objects read (in flight: +0x80 stick X, right +1; +0x84 stick Y, up +1); +0x138 / +0x13C which axis is "control 0" (vertical) / "control 1" (horizontal); +0x2A0[n] / +0x2EC[n] / +0x338[n] flags picking the raw (+8), inverted (+0x68) or final (+0x80) array for control n; +0x1DC / +0x204 buttons |
| Axis getters | `0x7F2DE0A4` (+0x68[i]), `0x7F2DE0D0` (+0x80[i]), flags `0x7F2DE0FC` / `0x7F2DE10C` / `0x7F2DE11C` | called by the craft code with the index from +0x138 / +0x13C |
| Game object -> its input | object +0x524 (getter `0x7F43139C`, vtable slot 0x168) | null for AI craft |

## The fighters' flight step (found)

The player's craft in Raid at Bakura (B-wing, heap object `0x7E366B48` in that run) is a C++ object with its
vtable at +0x68C (entries of 8 bytes: this-adjust at the slot, function at slot+4). Four vtables share the
flight functions below - `0x7F770188`, `0x7F772DF0`, `0x7F7766F8` (the B-wing's), `0x7F777840`; base class
`0x7F76F110` - so they are taken to be the player-flown fighter classes (the X-wing among them: not checked).
AI fighters do not run `0x7F43F5EC` (only the player's craft called it in a traced run).

| What | Where | Notes |
|---|---|---|
| Per-frame update | `0x7F4390CC` (from `0x7F44E3C0`) | calls, in order: `0x7F443D70` (zeroes the rates via `0x7F4324D0`), slot 0x810 (rates), ..., slot 0x640 -> `0x7F443A4C` (physics) |
| **Stick -> turn rates** | **`0x7F43F5EC`** (slot 0x810) | reads control 1 (stick X) and control 0 (stick Y) from the input object, shapes them (`0x7F3F1690`, `0x7F3F145C` curves; constants at `0x7F771040`..) and writes the turn rates, **degrees a second**, to **+0x3FC pitch, +0x400 yaw, +0x404 roll**. Full right on the B-wing: yaw -57.3, roll = a gain times (bank target - bank), the target about 38-40 degrees for a full turn. Stick released: all three 0 - **nothing levels the craft**: it keeps its bank until the stick moves again. |
| Physics | `0x7F443A4C` (slot 0x640) | copies the orientation quaternion +0x2CC into the working one +0x2DC (slot 0x2A8 / 0x2B8), collisions (`0x7F430470`), then slot 0x630, then `SetOrientation` |
| **Rotation step** | **`0x7F441AB4`** (slot 0x630) | step +0x3F0 = rates +0x3FC + knocks +0x6A4 (zeroed under flags); slot 0x618 limits it; step *= dt (+0x3F0 is then degrees this frame); rotates +0x2DC: **roll** about the craft's nose (q * dq), **pitch** about its right axis (q * dq; or the world's, dq * q, in a mode picked by `0x7F2A24B0(input, 0xF)`), **yaw** about the world's up (dq * q, axis `0x7F814E30` = 0, 1, 0; with +0x6D0 set, as in the B-wing, slot 0x980 fills the axis: measured the world's up all the same) - axis-angle `0x7F209D14`, multiply `0x7F20A064`. The quaternions are x y z w, the rotation from the craft's axes to the world's (the matrix rows are its columns). Also reads stick X again (0x7F441F00..) to clear +0x6D8. |
| **Limits** | **`0x7F440FE4`** (slot 0x618) | zeroes a step that is tiny (< `0x7F7711C8`), and the roll step when the bank would pass the craft's limits (handling data, slot 0x178: +0x4C / +0x50, **-38.4 / +38.4 degrees** on the B-wing; -40 / +40 in the November 29 state; the bank from slot 0x2C8 +8). The **whole pitch step** is zeroed once the Euler pitch (slot 0x2C8 +0: minus the nose's elevation, so negative is nose up) is at a limit (+0x40 / +0x44) and the step points further out; no limit check for yaw. The B-wing in Raid at Bakura (space) has **-360 / +360**: no pitch limit at all, it loops. Skipped entirely while flags +0x2BC & 0x20000 (or 0x30000) are set. So the game never banks past about 40 degrees. |
| `SetOrientation` | `0x7F42E5E4` (slot 0x350) | if the quaternion changed: stores +0x2CC, normalizes, builds the matrix (rows right, up, forward at **+0x310 / +0x31C / +0x328, position +0x334**; a copy at +0x354), Euler angles at +0x3E4.., updates the scene node. A frame with no turn leaves it untouched. |

Scripted-stick measurements (B-wing, heading 22.5 at the start, R2_PEEK on the craft): full right on the pad
for 4 s - yaw -57.3 deg/s, bank to 39 degrees and held after release, heading 22.5 -> 156; full up 3.3 s
while banked 39 - local pitch: heading, pitch and bank all change (a loop around the banked wing), and the
attitude stays after release.

## How flight sim controls work (`hotas_flight_sim`, off by default)

No hook in `config/GLRE64/hooks.txt` and no regenerated code: both functions are only ever called through
the vtables, so `hleInit` (hle_game_glre64.cpp) replaces them in the function table with `replaceFn`, the
same way as `hle_StreamReadDone`.

- hotas.cpp: with the setting on (and the flight stick on and in use, no netplay session), the main stick's
  X carries **only the yaw axis**; the roll axis (after invert and deadzone) goes to `hotas::flightSimRoll`
  (atomics, read on the game thread).
- `hle_FighterRates` (replaces `0x7F43F5EC`): for the craft whose input object (+0x524) is the stick's port
  (+0 of the input object), while the game's function runs, the input object's stick X / Y (arrays +8, +0x50,
  +0x68, +0x80, [0] and [1]) hold each axis as the pad would give it with the other one centered: the SDK's
  PADClamp keeps the main stick in an octagon, so a part-way pull with part-way yaw came out weaker on both
  (at full deflection the game's rates are full either way: measured). Put back afterwards. Then the roll
  rate +0x404 is overwritten with roll * the Roll speed setting (`hotas_roll_rate`, 180 deg/s by default).
  The game's yaw (+0x400, from the yaw axis) and pitch (+0x3FC) keep the game's own curves and rates; its
  automatic bank is gone because +0x404 is replaced.
- `hle_FighterLimits` (replaces `0x7F440FE4`): for that craft, the roll step +0x3F8 and the pitch step +0x3F0
  are kept across the game's limiter (it would zero them at the bank and pitch limits), and the yaw step
  +0x3F4 is taken out (to 0) for `hle_FighterRotate`.
- `hle_FighterRotate` (replaces `0x7F441AB4`): runs the game's rotation step (roll and pitch about the craft's
  own axes; no yaw now), then turns the craft about **its own up** by the yaw step * dt (a rudder; the same
  rate and sense as the game's yaw when level), then applies the **soft pitch limit**: if this frame took the
  nose's elevation past the craft's pitch limit, and further out than it was, the craft is turned back to the
  limit about the world's horizontal axis across the nose. Heading and bank keep what the rest of the step
  did, so a banked pull at the limit goes on turning. (With limits of +-360, as in space, it never acts.)
- Everything else (AI, player 2, the pad, the setting off) runs the game's code untouched.

Consequences: roll stays where it is left (the game has no auto-level); pitch, yaw and roll are each about the
craft's own axes (right, up, nose) and act together at full rate; bank + pull turns; past vertical it loops
where the craft's limits allow (space). In netplay the setting does nothing.

Test switches (`R2_FS_*`, hle_game_glre64.cpp): `R2_FS_LOG=<n>` logs the rates, the limiter's numbers and the
frame's rotation (axis in the world's and the craft's terms) every n frames; `R2_FS_PITCH=game` the game's
pitch limiter (as before), `=free` none; `R2_FS_YAW=world` the game's yaw about the world's up;
`R2_FS_AXES=pad` the clamped stick; `R2_FS_TEST_PITCH_LIMIT=<deg>` the craft's pitch limits as +-deg (to test
the limit in space).

## The wall and the yaw lock (November 29, the first playtest flights)

The playtester (VelocityOne Flightstick, Jedi starfighter in space): "sometimes when I am turning and pulling up the
controls feel like they hit a wall and it stops moving", then "I tried yawing while pitching the nose up and it
refused to move, locking up". Two causes, both measured headless (B-wing, Raid at Bakura, scripted stick,
`R2_FS_LOG`):

1. **Yaw about the world's up.** The game turns the yaw step about the world's up after roll and pitch about
   the craft's own axes. With the bank free, at 90 degrees of bank the world's up *is* the craft's pitch axis:
   pitch alone 48 deg/s about the craft's right, yaw alone 71.7 deg/s about the world's up = the craft's
   right; full pull with full yaw, either way: **23.7 deg/s** about that one axis (they fight; the game's yaw
   axis evidently flips sides with the yaw's direction here, not looked into). At any bank the two mix, and
   pulling while yawing all but locks up. Fixed by the rudder:
   with it, at 90 degrees of bank, pull + yaw = 74.8 deg/s about an axis 0.64 right / 0.77 up (48 pitch and
   57.3 yaw: each at full rate), pull + opposite yaw 86.3 (48 and 71.7), and roll + pull + yaw together
   200 deg/s (180 roll, 46 pitch, 73 yaw).
2. **The pitch limiter.** It zeroes the whole pitch step once the Euler pitch is at the limit. The fighter
   never banked past 40 degrees there, so a pitch step was mostly a climb. With the bank free, a pull at 90
   degrees of bank is a flat turn, yet a nose already at the limit stops it dead. The B-wing in space has no
   pitch limit (+-360), so this is the wall in atmospheric missions (and in any craft whose handling data has
   one: not checked for the Jedi starfighter). Measured with a 60 degree limit (`R2_FS_TEST_PITCH_LIMIT=60`):
   before, full pull level stops at 60 degrees nose up, roll to 90 degrees, full pull 6 s: **the attitude does
   not change at all**; now the level pull stops at 60.0 just the same (the soft limit takes 0.8 degrees a
   frame back), and the banked pull turns the whole 6 s (heading round 360, nose between -59 and +60).
   Kept as a soft limit, not removed: in space there is none anyway, and in atmosphere the game's camera and
   ground following were made for its limits (not checked past them).

Yaw rate note: the B-wing's full yaw is 71.7 deg/s, at times 57.3 (the game's own rate function, with the
pad as well as with the stick; not looked into).

## Verified (headless, scripted virtual stick, Raid at Bakura from a playtest card, B-wing)

State: `/tmp/inv-roll-run/states2/GLRE64_slot1.r2s` (in flight, 125 s after boot; only loads into the build
that made it). Inputs `300-354:a0=1;450-570:a3=1;600-654:a0=-1` (roll right 0.9 s, yaw right 2 s, roll left
0.9 s), the craft's matrix read every 2 frames:

| | roll right 0.9 s | yaw right 2 s | roll left 0.9 s |
|---|---|---|---|
| flight sim OFF (stick on) | heading 22.5 -> -26.6, bank 23 | heading -26.6 -> -137.9, bank 37 | heading -> -77.4, bank -6 |
| flight sim ON | **heading 22.5 (unchanged)**, bank 0 -> 90 | **heading 22.5 -> 161.9, bank 90 (unchanged)** | heading 161.9 (unchanged), bank 90 -> 0 |

A 6 s full roll turned the bank through 300 degrees with the heading fixed at 22.5; pulling back at -60 degrees
of bank turned the heading 22.5 -> 63.6 with pitch +21 (bank + pull = turn). Default unchanged: the pad
(SRIGHT, SUP, SLEFT; flight stick off) gives the same rates and orientation in 341 samples with this build as
with the build before the change. Evidence: `/tmp/inv-roll-out/` (before_after_roll_yaw.png,
flight_sim_full_roll.png, menu_flight_sim_row.png, pad_default_*.txt).

Headless test note: a headless run never starts SDL's joystick subsystem, so `R2_HOTAS_TEST`'s virtual stick
never moved in game (only in the launcher, under Xvfb); hotas.cpp now starts it for the test stick.

## Not done / to check on the test PC

- The X-wing (and A-wing / Y-wing): same functions if they are one of the four classes; not run here (the playtester's
  card offers only the B-wing in Raid at Bakura; the other missions on its select screen were not X-wing
  flights that could be reached).
- The cockpit view in a roll; aiming and the targeting computer while banked past 38 degrees; the roll rate
  (the Roll speed setting); upside-down flight near the ground (Yavin, Dantooine).
- The soft pitch limit in a real atmospheric mission (checked only with a test limit in space: the headless
  boot of Guns of Dubrillion with the user2 card did not reach a flight); the Jedi starfighter's limits.
- The camera in a roll past the game's 40 degrees: the playtester says the craft seems to rotate about a point rather
  than itself (next item).
