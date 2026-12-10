# Flight sticks (HOTAS)

Red Three flies the craft with a HOTAS or flight stick, beside a controller. It is **off by default** and
nothing about the regular controls changes while it is off (see "With it off" below). It is experimental:
the flight model hooks (flight sim controls, the speed lever) work for every release (USA, Europe, France,
Germany, Japan: `game_addr.h` / `game_fns.h`), but were played mostly on the USA release.

A joystick that SDL doesn't treat as a gamepad (a HOTAS like a Thrustmaster T.Flight, Logitech X56 or
Extreme 3D Pro, a VKB or Virpil stick) flies the craft. It's off until you turn it on: the launcher's (and the
in-game menu's) **FLIGHT STICK** tab, the last one. The tab shows only while a flight stick is connected or
the setting is on; with the setting off it holds the **Use a flight stick** switch alone, and the rows below
appear once it is on.

- **Profile** (the top of the page): named input setups kept in the user folder (`profiles\<name>.ini`, the
  device and every setting on the page). Left / right loads another (CHANGED means the page differs from its
  last Save: save first, or the changes are lost); **Save** writes the page into it; **Save as...** types a
  new name; **Delete** asks for a second press. **Load a device's profile** (on): when a device connects, the
  profile whose device is part of its name loads (or an Automatic one for a flight stick); at the start the
  profile you last used stays if its device is there. While a flight stick is connected, a gamepad
  connecting (or waking up) never loads its profile: the Xbox controller no longer takes the stick's place
  (it still plays as a controller). A setup with unsaved changes is never replaced - the page says so instead. Two starters come the first time: **HOTAS** (the defaults) and **Xbox Controller**
  (device "Xbox", roll and pitch on the left stick, nothing else - the controller's buttons work as usual).
- **Use a flight stick**: on or off (off by default, so nothing changes without a stick).
- **Device**: Automatic takes the first joystick that isn't a gamepad; or pick one of those connected.
  Gamepads are listed too, marked "(gamepad)": pick one to set it up here (its axes are read like a stick's;
  it still works in the menus). **In use** shows the device the page reads and how many axes, buttons and
  hats it has.
- **Plays as**: PLAYER 1 (port 1, the default) or PLAYER 2 (port 2). The stick never takes a controller's
  place: that player's controller keeps its port and still works alongside it (the menus, on foot, any
  button); the stick's axes win where they are off center, its buttons and the controller's both play, and
  the throttle and the triggers give the more of the two. One flight stick at a time.
- **Axes**: pitch (the stick's forward and back, axis 1), **roll** (the stick's left and right, Auto: axis
  0), yaw (twist or pedals, Auto: the twist on a stick with 4 or more axes), throttle (Auto: axis 2) and
  optional C-stick axes. The game banks by itself as it turns, so roll and yaw both turn the craft (added
  together): a stick without a twist still turns with its side to side (unless flight sim controls are
  on, below). Each row shows its axis's value
  live. Press A / Enter on a row and move the axis all the way to assign it, or step through the numbers
  with left / right; X / Delete sets it to none. The bars below show every axis moving, named by what it
  does, and what the game gets from the stick.
- **Flight sim controls (separate roll)**: off by default (EXPERIMENTAL). On: the roll axis rolls the
  fighter on its own (the Roll speed row, 180 degrees a second at full by default, all the way round; it
  stays where you leave it) without turning; pitch turns the nose about the craft's wings and yaw (twist /
  pedals) about the craft's own up, like a rudder, so the three work together at full rate whatever the
  attitude, and pulling back while banked turns. The game's pitch limit (in atmosphere) stops only the climb,
  not a banked turn. Without a yaw axis the craft turns only by bank
  and pull. Only the fighter flown from the stick's port; walkers, speeders and on foot are unchanged; off
  in online games (the roll is not part of what netplay exchanges). How it works:
  [HOTAS_FLIGHT_MODEL.md](HOTAS_FLIGHT_MODEL.md).
- **Invert** pitch, roll, yaw and throttle; the **throttle lever**: Split (forward of the middle boosts,
  behind it brakes) or Boost only (the whole travel boosts, idle at the back); a **deadzone** (5% by default;
  the controller's own deadzone and sensitivity don't apply to the stick). In a gun turret, an AT-ST and cutscenes
  the lever sends nothing (a stick button mapped to R or L still works); elsewhere it acts as before.
- **Response** (`hotas_curve=linear|smooth|fine`, smooth by default) and **Sensitivity**
  (`hotas_sensitivity`, 50-150%, 100 by default) for pitch, roll and yaw: small moves of the stick make small
  changes, the full throw is still full (each axis to the power 1 / 1.5 / 2, times 100 / sensitivity). Kept
  in the stick's profile.
- **Turret aim** (`hotas_turret_aim=follow|stay|center`, follow by default; kept in the stick's profile): a gun
  turret aimed with the stick (its X the roll axis alone). FOLLOWS: the gun follows the stick while you hold it,
  as the game's own turret does, and keeps its aim when you let go (the spring's quick return is not followed);
  the next push moves it from there, and easing the stick back slowly brings the gun back with it. A quick
  flick back is taken like letting go; a small quick correction is followed. With a
  stick that does not read 0 at rest the gun can wander: raise the Deadzone until it does. STAYS: each push moves the gun as far as you push and it stays; easing
  back does nothing, push the other way to bring it back. CENTERS: the game's own turret, back to the center
  when you let go. The aim is kept through a pause; it starts at the center on another gun or level, after
  flying or an AT-ST, or a state load. The controller's turrets are unchanged (`turret_aim_hold`, the CONTROLS
  page).
- **Buttons**: **Hat switch is** D-PAD, C-STICK (pushed all the way, diagonals too) or NOTHING
  (`hotas_hat=dpad|cstick|none`), and each GameCube button (A, B, X, Y, Z, L, R, START, the D-pad's four, the
  C-stick's four directions, F10's frame dump) as a stick button: press A / Enter on the row, then the stick's
  button. A C-stick button pushes the C-stick all the way (over a C-stick axis). Auto: buttons 0 to 7 are A,
  B, X, Y, Z, L, R, START (on a gamepad: none, its buttons already play).

### With it off, and gamepads that are flight sticks

- Off: the stick is not opened or read; it gives the game no input, moves no menu, fires no hotkey; no
  profile loads when it connects, and the log has no lines about it. A stick that SDL takes for a gamepad is
  then an ordinary controller, as in 0.3.2 (the rules below apply only with the setting on).
- With the setting on: SDL takes some flight sticks for gamepads (its own mapping, or one from Steam or the user). One that SDL
  reports as a flight stick or a throttle, or (with the setting on) the device picked on the page when SDL
  does not know it as an Xbox, PlayStation or Switch controller, is kept
  off the players' controllers: if the automatic assignment gave it player 1's or player 2's port, that port
  gets the next free controller (or none until one connects; the log says so), and the menu and the
  hotkeys ignore it as a gamepad. With the setting on, it plays through this page's mapping only.
- The menu reads the stick (its hat and the buttons set as the D-pad, A, B, START, L, R) only with the
  setting on, and not while a row of this page listens for a button.

The settings are kept in `settings.ini` (`hotas_*`, `hotas_profile` the profile in use). A `hotas.ini` from
the experimental build's first version of this feature is taken over once (its device, axes and buttons; the setting stays off until you turn it on). `R2_HOTAS_LOG=1`
logs every axis value and pressed button twice a second, and (only with it) what the stick's player is doing
(`port N: in a gun turret (was ...)`), when the lever is muted or on again, a change of the response curve,
and each gun turret the stick aims (`R2_AIM_LOG=<n>`: the stick and the aim every n frames). `R2_HOTAS_TEST=<script>` (tests) attaches a virtual
flight stick moved by a script, `R2_HOTAS_TEST_GAMEPAD=<poll>` a virtual gamepad too (`hotas.cpp`).
Diagnostics, all off by default: `R2_FIRE_WATCH=1` and `R2_DPAD_WATCH=1` log who held A / B and what a
D-pad press did to fire (`input.cpp`); `R2_HOTKEY_KEYS_MUTE=1` keeps a keyboard hotkey's keys from also
playing the game while it fires (`hotkeys.cpp`).

### Testing it (roll, gamepads, profiles)

1. Start the launcher with the stick and the Xbox controller plugged in; open **FLIGHT STICK**. If you
   changed settings there before, the PROFILE line may say a profile was not loaded (unsaved changes): fine.
2. **Device**: pick the stick by name. Bind **Roll**, **Pitch**, **Yaw** and **Throttle**: on each row press
   A / Enter, then move that axis all the way. Watch the bars below: the right axis moves for each.
3. **Save as...**: A / Enter, type `HOTAS`, Enter (it replaces the starter of that name). The Profile row
   shows HOTAS.
4. **Device**: pick the Xbox controller (it says "(gamepad)"). Bind Roll (left stick sideways - this was what
   didn't bind before) and Pitch (left stick up / down); Yaw and Throttle: X / Delete for none. **Save as...**
   `Xbox Controller`.
5. **Profile**: left / right switches between HOTAS and Xbox Controller; the Device and axis rows change with
   it. Turn **Use a flight stick** on and fly a mission with each: the stick's side to side turns (and banks)
   the craft; with the Xbox profile the controller flies as before.
6. Close Red Three and start it again: both profiles are still in the list, and the one you used last is
   loaded. Unplug the stick and plug it back in: its profile loads (with the Xbox one in use and unchanged).
7. If something is off, send `user\logs` (the lines with `hotas` and `config`) and `user\profiles`.

### Testing flight sim controls (UNTESTED with a real stick; checked headless with a scripted stick in a B-wing)

1. **FLIGHT STICK** page: Use a flight stick ON, the HOTAS profile (roll on the stick's left / right, yaw on
   the twist), **Flight sim controls** ON. Start an X-wing mission (any with an X-wing in flight).
2. The log should say `flight sim controls on` at the start and `flight sim controls fly craft ...` once the
   craft flies.
3. Roll fully right and hold: the X-wing rolls continuously, round and round, and the nose stays on the same
   spot (no turn). Let go: it stays at that bank.
4. Level, then twist right: the nose swings right without banking. Let go: it stops.
5. Bank about 90 degrees and pull back: the nose turns across the horizon (a turn), not up. Keep pulling: it
   keeps turning, no wall. Now twist either way while pulling: the nose moves both ways at once (yaw toward
   the craft's top / bottom while banked), never locks.
5b. Pull, yaw and roll all at once, full: all three keep going. Level, pull to the top of the climb (in an
   atmospheric mission the nose stops at the game's limit, as before), then bank and pull: it turns.
6. Upside down, push and pull: it flies, and nothing snaps it back upright.
7. Check the cockpit view (does the cockpit roll with the craft?) and the chase view in a roll, and that
   aiming and the targeting computer still work while banked.
8. Turn Flight sim controls OFF: roll and yaw both turn the craft as before. With the Xbox controller and the
   flight stick off, the craft flies exactly as before.
9. Send the log either way, and say how the roll rate (the Roll speed row) feels.
