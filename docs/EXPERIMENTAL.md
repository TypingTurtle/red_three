# Experimental features

The `experimental` branch of Red Three holds features that are not ready for the main build. Build it with
`build_experimental.bat` (Windows), which puts it in `Experimental Features\`, apart from the main build and the
Playtesting copy. It has its own user folder there, so its settings and saves don't touch the main build's.

## On the 0.3.2 line (branch `vr-on-032`)

This branch is the VR / flight stick line merged onto the 0.3.2 release candidate with the European and
Japanese releases, so VR runs with 0.3.2's graphics thread, flat calls and PGO-ready build. With VR off
(`vr=0`, no `R2_VR`) it plays as 0.3.2 does. What differs from the older experimental line:

- **Aurora patches**: the VR line's are numbered 0130-0148, after all of 0.3.2's (free look 0130, head pose
  0131, stereo 0132, VR hooks 0133, VR layers 0134, HUD panel turn 0135, eye only 0136, perf split 0137,
  stereo batch / uniform reuse / merge / perf switch 0138-0141, uniform room 0142, sight top 0143, head
  locked 0144, whole-pixel eyes 0145, effects log 0146, stereo check 0147, letterbox glows 0148). The notes
  below and `VR_DESIGN.md` still give the old numbers (0042, 0074-0094, 0120, 0121).
- **Graphics thread** (`R2_PERF_GPTHREAD`, level 3 by default on Windows): VR keeps it. The VR frame setup
  runs on the GP thread with the bridge; what it reads from the game (the cinematic, movie and HUD flags,
  the chase view's scale, the camera's cuts) is copied once a frame on the game thread in the frame's
  start job, and the game's camera hooks read the VR mode from a value the bridge publishes. At level 3
  those game-side values can be a frame ahead of the picture being drawn. `R2_PERF_GPTHREAD=0` gives the
  old single-thread order for comparison. The stereo check (`R2_STEREO_CHECK`) is a headless test: run it
  with `R2_PERF_GPTHREAD=0`.
- **Free look** (right mouse button) is off unless `R2_FREELOOK=1` (or `R2_FREELOOK_TEST`).
- **Every release**: the VR culling, the flight stick's flight model, `R2_GAME_HZ` and the camera log work
  on the European and Japanese discs too (their addresses are in `src/runtime/game_addr.h`).
- The flight stick plays as its own port (FLIGHT STICK page), beside whatever controller the CONTROLS
  page's PLAYERS rows put on that port.

## HOTAS / flight sticks

A joystick that SDL doesn't treat as a gamepad (a HOTAS like a Thrustmaster T.Flight, Logitech X56 or
Extreme 3D Pro, a VKB or Virpil stick) flies the craft. It's off until you turn it on: the launcher's (and the
in-game menu's) **FLIGHT STICK** tab, the last one.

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
- **Plays as**: the GameCube port (1-4). A controller on the same port still works alongside it (for the
  menus, say); where the stick is centered, the controller's stick wins.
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

The settings are kept in `settings.ini` (`hotas_*`, `hotas_profile` the profile in use). A `hotas.ini` from
the first version of this feature is taken over once, the first time this build starts. `R2_HOTAS_LOG=1`
logs every axis value and pressed button twice a second. `R2_HOTAS_TEST=<script>` (tests) attaches a virtual
flight stick moved by a script, `R2_HOTAS_TEST_GAMEPAD=<poll>` a virtual gamepad too (`hotas.cpp`).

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

## Online multiplayer (co-op and versus)

Two copies of Red Three play one game together: player 1 hosts, player 2 joins. It's the same as two
controllers on one console, so the co-op campaign and every versus mode work.

- Host: start with `--netplay-host` (or `Netplay - Host.bat`). It waits for player 2 on TCP port 27911. For
  play over the internet that port has to be forwarded on the host's router (or use a VPN such as Tailscale or
  ZeroTier, which needs no port forwarding).
- Join: start with `--netplay-join <host's address>` (or edit and run `Netplay - Join.bat`).

Both machines need the same Red Three build and the same disc. The host's memory card and the settings that
change how the game plays (frame rate, fast loading, the cheats) go to player 2 for the session, so player 2
doesn't need the same saves. Player 2's own saves aren't touched.

How it works: each machine sends its controller to the other every frame, and both run the game with both
controllers, a few frames late (the input delay, 4 frames by default: `R2_NETPLAY_DELAY`). The two games stay
the same because the game's clock no longer follows the PC's clock: it moves only with the game itself
(`setDeterministic` in `events.cpp`), so the same input gives the same game on both machines. Every 10 seconds
the two compare a checksum of the game's memory and the log says `DESYNC` if they ever differ.

Limits:

- With a slow connection, both games slow down to wait for the other's input rather than skip ahead.
- Save states, cheat codes and pausing in the menu aren't kept in step; don't use them during a session.

## Two players on two monitors (in progress, UNTESTED with two pads)

Each player gets a whole display of their own in two-player missions (co-op and versus), instead
of half of the split screen: player 1 the game's window, player 2 a second borderless window on
another display. Design and status: `docs/TWO_MONITOR_COOP_DESIGN.md`.

1. Two displays connected. F1 > Display > SCREEN: "Two players: two monitors" -> ON (NEXT START).
   The rows appear only when a second display is connected. Quit, start again.
2. Both displays: the front end, the ship select, the pause screen, movies - the same picture on
   both, fitted. Open F1: the menu shows on both displays.
3. A co-op or versus mission: player 1's view and HUD fill the main display, player 2's the other.
   Either player's START pauses: the pause screen on both.
4. "Swap the players' monitors", "Player 2's monitor" and "Player 2's resolution" take effect at
   the next start; "Field of view (both players)" at once.
5. Unplug the second display in a mission: the game goes on as the split screen on the main one;
   plug it back in: two monitors again at the next two-view play.
6. With VR on or the 48:9 aspect the setting is ignored (logged). settings.ini: `coop_two_monitors`,
   `coop_two_monitors_swap`, `coop_two_monitors_display`, `coop_two_monitors_fov`,
   `coop_two_monitors_res`; `R2_COOP_2M=1/0` overrides for a run.

## VR (in progress, UNTESTED with a headset)

The goal: the space missions in VR, cockpit view first, looking around with the headset while flying with a
HOTAS. Where it stands (details and the plan in [VR_DESIGN.md](VR_DESIGN.md)):

| Piece | State |
| --- | --- |
| Head pose in the renderer (look around the cockpit; the HUD stays) | done, checked in test captures |
| Both eyes in one frame, side by side | done, checked in test captures |
| Culling widened for a turned head | done: the game's culling turns with the head (only as wide as the eyes need around where you look); `R2_VR_HEAD_CULL=0` for the old symmetric widening |
| World scale (game units in a meter) | measured: 1.0 (Luke in the opening scene) |
| OpenXR / SteamVR session, pictures into the headset | written, **never run on a headset** (Windows only) |
| HUD on a panel, cutscenes and menus on a screen | done, checked in test captures; the headset's screen layer **never run** |
| In-engine cutscenes (deaths, mission end, scripted cameras) in 3D; the targeting computer following the head | done, checked in test captures (November 30); **not yet on a headset** |

### Trying it (Windows, SteamVR, e.g. a Bigscreen Beyond)

1. Get the OpenXR loader: from https://github.com/KhronosGroup/OpenXR-SDK-Source/releases take
   `openxr_loader_windows-<version>.zip` and copy `x64/bin/openxr_loader.dll` next to `red_three.exe`.
2. Start SteamVR and make it the OpenXR runtime (SteamVR settings > OpenXR > "Set SteamVR as OpenXR
   runtime"). Put the headset where it tracks.
3. In `settings.ini` set `vr=1` (or start with the environment variable `R2_VR=1`). Start the game.
4. The log (`user\logs\redthree_<date>.log`) has `vr` lines: the runtime, the headset, "OpenXR session
   made", "session state" changes, "stereo on: eyes ... mm apart", "first frame to the headset: copied".
   Any problem is logged there and the game carries on in its window. Send the log either way.
5. What to look for: the picture in the headset (each eye its own view, not both); looking left,
   right, up and down in flight over ground: the ground and sky are there where you look (no black
   areas; the log says `culling where the head looks: ... turned <a> degrees`); depth that feels right
   (a cockpit a cockpit, not a toy: otherwise try `vr_scale=0.5` and `vr_scale=2` and say which is closer);
   turning your head looks around the cockpit while the craft flies on; nothing missing at the edges when
   you turn (culling); how smooth it is (the game runs at 60, the headset at 75/90). The window shows both
   eyes side by side meanwhile.
6. The seated position: the game takes your head as the pilot's once by itself, when the headset first
   gets the game's focus (sit as you will fly, looking ahead, when you put it on). To set it again, sit
   back, look straight ahead and press the hotkey **VR: reset seated position**: Back + a click of the
   left stick, or F3 on the keyboard (remap it in Settings > Controls > HOTKEYS). The log says
   `seated position reset (hotkey): the head at x, y, z m in LOCAL (its origin ... m below the head)`.
   If the view still sits too high or too low, **Eye height** (Settings > Controls > VR, in cm; or
   `vr_eye_height=<cm>` in `settings.ini`, `R2_VR_SEAT_Y=<m>` in the .bat) raises or lowers it; the HUD
   and the cutscene screen stay where they are.

If the game crashed after a while in a mission over ground (the tester's first session: `guest read of unmapped
address` 15 minutes in), that was the terrain's row lists overflowing with the culling widened for the
headset: fixed (the log has `VR: terrain rows laid out for a view 73.8 degrees`; any `terrain view ...
OVERFLOW` line means it is not, send the log). If parts of the picture flicker or go missing, look for
`frame buffers full: ... draws dropped` in the log; starting with `R2_VR_CULL_MAX=3` (or 2.5) draws less.

If the picture turns into a flat image that lags behind your head (the tester's second session: "the
cockpit just slips into a 2D image"), the headset is not getting new pictures in time and keeps
turning its last one. Every 30 s the log now says how many frames reached the headset with a
picture, how many without one, how many were dropped, and how often the game waited long for the
renderer (`vr` lines starting `30 s:`): send those lines.

Without a headset, the same stereo can be tried on the TV: `R2_STEREO_TEST=0.063` (side by side).

### Trying two players: one in the headset, one on the monitor (UNTESTED on a headset)

In the game's co-op missions player 1 plays in the headset and player 2 on the monitor, each with their
own whole view and HUD instead of the split screen. How it works: [VR_TWO_PLAYER_DESIGN.md](VR_TWO_PLAYER_DESIGN.md).

1. With VR set up as above (`vr=1`), open F1 > Settings > Controls, VR part: **Two players: headset +
   monitor** ON. It reads `ON (NEXT START)`; quit and start the game again (or `vr_two_player=1` in
   `settings.ini`). The rows under it: **Player 2's window** (borderless or a window), **Player 2's
   display** (which monitor), **Player 2's field of view** (133%: the one-player look; applies at once),
   **Player 2's resolution**.
2. The log has `vr2p: vr_two_player=1 (the setting ...) (VR two-player stage 2)`, `the window: borderless
   on the main display` and `atlas: player 2's band <w>x<h>`.
3. Front end and ship select: the headset shows the VR screen, the monitor the game's own flat picture.
4. A co-op mission (co-op Yavin or the Asteroid Field): the headset shows player 1's view in 3D with
   player 1's HUD on its panel; the monitor shows only player 2's view, whole, with their HUD in its
   corners. Turning your head does not move the monitor's view.
5. START on either controller pauses for both (the headset's screen and the monitor show the same pause
   picture, player 1's view behind it); START again goes back to play.
6. Player 2's field of view: try 100% and 133% in F1 during play: the monitor's view changes at once.
7. Sound: both hear the same mix from the default device. Minimize the monitor's window: the headset
   keeps its picture and the sound.
8. Turn the row OFF: it reads `OFF (NEXT START)` and the session goes on in two-player mode; after a
   restart the game is one-player VR again (the monitor shows the eyes).
9. Send the log (`vr2p` lines, `vr2p: pacing` every 30 s) and say: comfort in the headset, the HUD
   panel, player 2's field of view, the monitor's smoothness, which device played the sound.

#### With a second monitor (in progress, UNTESTED on a headset)

With two displays, player 2 can have a monitor of their own while the game's window shows a copy of
player 1's left eye for people watching (the eye already drawn for the headset, copied - nothing is
drawn twice; the whole eye with black bars at the sides).

1. With two players on (above), the row **Player 2 on a second monitor** ON (NEXT START), or
   `vr_two_player_two_monitors=1` in `settings.ini`. **Player 2's display** picks the monitor (MAIN
   DISPLAY: the first one that is not the game window's).
2. The log has `vr2m: vr_two_player_two_monitors=1 (the setting) (VR + two monitors)`, `coop2m: second
   window on display ...` and `vr2m: player 2 on the second window`.
3. Front end, ship select, pause, movies: both monitors show the game's picture (as the headset's screen).
4. A co-op mission: the headset as above; the game's monitor shows player 1's left eye with the HUD
   panel; the second monitor shows player 2's whole view.
5. F1: the menu on both monitors (and in the headset).
6. Unplug the second monitor: player 2 goes on in the game's window (as without the row); plug it back:
   player 2's window again.

### Trying the HUD panel and the screen (UNTESTED on a headset)

In a mission the HUD now sits on a panel in front of you (1.5 m ahead, 1.6 m wide), the aim
reticles far ahead over what they mark, and cutscenes, movies, menus and the pause screen show flat
on a big screen (3 m ahead, 3 m wide) with black around it. The screen stays put when you turn your
head; the HUD panel follows your head lazily: it stays still while you look around a little, and
once you look more than 20 degrees away it glides back in front of you (turn **HUD follows your
head** off in Settings > Controls > VR to keep it in front of the seat instead; **HUD size** and
**HUD distance** are on the same page). Before November 29 (night) the HUD came out much too small:
the panel was shaped by the game's camera, which is widened for the headset's culling, so the HUD
filled only a squeezed strip in its middle. Fixed.
How it works: [VR_DESIGN.md](VR_DESIGN.md), "Status (November 29, 2026)".

1. Set up as in "Trying it" above, then start the game with `Testing\play_experimental_vr.bat`
   (SteamVR running, the Bigscreen Beyond on and tracking).
2. In the menus: the menu is a flat screen in front of you, the same picture in both eyes, at a
   distance (not stuck to your face, no 3D). Look around: the screen stays where it is. The log has
   `VR layers: screen (cutscene, movie or menu)` and `first frame on the VR screen (quad layer):
   copied (<w>x<h>)`.
3. Start a space mission (Guns of Dubrillion). The launch cutscene: on the screen. Once you fly
   (`VR layers: play: HUD on its panel` in the log): the cockpit in 3D, the radar, shields and
   weapon box on a panel a little in front of the cockpit - sharp, one image (not doubled), at
   one depth. Turn your head a little: the HUD stays where it is; turn further (past 20 degrees): it
   glides back in front of you. The aim reticles sit over the
   targets they mark, also when you look at them sideways.
4. Press START: after a moment (a third of a second) the pause screen is on the flat screen;
   CONTINUE goes back to the cockpit with the HUD.
5. An on-foot mission (Battlefield Hoth): the same - HUD on its panel while you play, the
   cutscenes and the pause screen on the screen.
6. Say what to change; these can be set before starting (in the .bat, `set NAME=value`):
   `R2_VR_HUD_DIST=1.0` (the panel closer; it looks smaller unless `R2_VR_HUD_SIZE` grows with it),
   `R2_VR_HUD_SIZE=1.3` (wider), `R2_VR_HUD_Y=-0.15` (lower), `R2_VR_SCREEN_DIST=4`,
   `R2_VR_SCREEN_SIZE=4`, `R2_VR_SCREEN=0` (cutscenes in 3D as before), `R2_VR_LAYERS=0` (all of this
   off: the HUD drawn over each eye as before). Things to watch for: the HUD seeming to sit behind
   the dashboard while drawn over it (try the panel closer), text too small, a switch to the
   screen at the wrong moment (or a cutscene left in 3D), a frame of the wrong kind at a switch.
7. Send the log (`vr` lines) and, if something looks wrong, an F10 capture and a photo through the
   lens if you can.

### Trying the 3D cutscenes, the targeting computer and the culling (November 30; UNTESTED on a headset)

After the tester's third session. How it works: [VR_DESIGN.md](VR_DESIGN.md), "Status (November 30, 2026)".

1. Start as before (`Testing\play_experimental_vr.bat`, SteamVR running).
2. **Deaths and in-mission cutscenes** (a death, the end of a mission, the camera moves inside a
   mission, Dubrillion's launch scene): now in 3D around you, both eyes, and you can look around in
   them; no black bars. The log says `VR layers: in-engine cutscene in 3D`. Movies, menus, briefings,
   the results and the pause screen are still on the flat screen. To have the cutscenes on the flat
   screen again: Settings > Controls > VR, **In-engine cutscenes: FLAT SCREEN**
   (`vr_cutscenes_3d=0` in `settings.ini`).
3. **Targeting computer**: hold it on in flight and look around. Its tinted view now sits in the
   same place in front of each eye and goes wherever you look, showing what is there (before: one
   rectangle across the middle of both eyes). The log says `targeting computer: drawn in each eye,
   head-locked`. If its window is too big or too small, `set R2_VR_TC_SCALE=1.5` (or 2.5) in the
   .bat; `R2_VR_TC=0` puts it back as before. Say whether a target under it gets highlighted.
4. **Culling**: look over your shoulder, far left and far right, and turn your head fast. Say
   what is still missing, and where (ships, lasers, the target markers, the ground or the clouds at the
   horizon). `R2_VR_CULL_LEAD=0` turns off the new aiming ahead of a turning head (A/B).
5. Send the log, a recording if you can, and say which moments looked wrong.

Without a headset the panel and the screen show in the side-by-side test too:
`R2_STEREO_TEST=0.063 R2_EYE_FOV=-45,45,48,-48` (each eye's frustum: the panel then has its depth).
