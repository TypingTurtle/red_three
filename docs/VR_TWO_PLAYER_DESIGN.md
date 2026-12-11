# VR two-player: player 1 in the headset, player 2 on the monitor

Design only. **No feature code exists yet, and nothing here has run.** Written on branch `vr2p-1`
(from `vr032-all-r1`: VR on 0.3.2, build 23). Build 23 does not change; this becomes a new build.
What the text calls "read" was read from the generated game code or from one frame dump (co-op
Asteroid Field, `gx_frame_8388.txt`, 21,523 draws); what it calls "expected" is an estimate.

## What it is

One PC, one game, two players. Player 1 wears the headset and sees only their own view, in stereo,
with their own HUD on the VR HUD panel. Player 2 looks at the monitor and sees only their own view:
a full flat picture with their own HUD, not half of a split screen and not a mirror of the headset.

Decided already:

- Player 1 is the headset. Head tracking and all VR comfort settings apply to player 1 only.
- Player 2's picture is the game's normal window: borderless on the main monitor at the monitor's
  shape by default, or a plain window (`R2_VR_2P_WINDOW=<W>x<H>`).
- Its own switch, off by default: `settings.ini vr_two_player=1`, or `R2_VR_2P=1` (`R2_VR_2P=0`
  overrides the setting). It does nothing unless VR is on (`vr=1` / `R2_VR=1`) or the stereo test
  (`R2_STEREO_TEST`) is running. With the switch off not one command to the renderer changes.
- First target: one of the game's own co-op missions and one versus mode, end to end. Campaign as
  co-op joins later (another branch is working on it; it uses the same split-screen path).

## 1. Routing: which draw belongs to whom

### How the game draws two players (read)

The game keeps one record per view: 16 bytes each at `0x7F837F1C` (`+4` camera, `+8` viewport
object), the count in the byte at `0x7F837F7D`. Each frame:

1. `0x7F3A8DEC` updates every view's camera before anything is drawn: `CameraUpdate`
   (`0x7F3AA460`) for view 0, then view 1. `hle_ViewportAspect` (already a hook) runs inside it
   with the camera in `r31` and the viewport object in `r3`.
2. `FrameDraw` (`0x7F3A824C`) loops over the views. For each one it may run a pre-pass with a
   second camera (`0x7F3A9044`), then sets "the current view" (`0x7F3B0488`), sets the view's
   viewport and scissor (`ViewportBegin`, `0x7F3AF140`), and draws the scene (phases 2 and 3 of
   `0x7F3AC46C`).
3. After both views it clears "the current view", sets the full-frame viewport and runs phase 4
   once: the HUD and all other 2D, for both players in one pass. The HUD panels (`hle_HudPanels`,
   `0x7F59DC2C`) loop over the players inside each panel function, so the stream holds each HUD
   element as player 1's draws and then player 2's.

In the frame dump that comes out as (the frame is 512 x 450 lines: 224 + 2 + 224):

| Draws | Viewport (frame lines) | What |
| --- | --- | --- |
| 0-14 | 4 x 4 at x 512 | view 1's small scratch pass, copied to a texture |
| 15-2768 | x 0-512, y 0-224 | view 1's pre-pass; then a 512 x 224 copy with clear, and three 128 x 56 glow passes |
| 2772-10373 | x 0-512, y 0-224 | view 1's scene |
| 10374-20747 | x 0-512, y 226-450 | the same three parts for view 2 |
| 20748 | y 224-226 | the divider line (one draw) |
| 20749-21522 | the full frame | the HUD of both players (774 draws) |

### The rule

The bridge (`gx_bridge.cpp`) gives every draw an **owner**: player 1, player 2, both, or nobody.
It tells Aurora the owner with one new command; Aurora turns the owner into a place in the render
target. The game keeps drawing a split screen and never learns otherwise.

- **Is this a two-view frame?** `hle_ViewportAspect`, when called from the camera update for a
  camera that is in the view records, writes a marker into the game's command stream (the same
  way the HUD hooks do: a BP `0x7E` write, so it is safe with the GP thread): "camera of view n,
  of N views". The markers arrive before the frame's first draw. Routing is armed only when the
  switch is on, both eyes are being drawn, the game is in play (`vrInPlay`), and the frame
  announced exactly two views. Any other frame is drawn exactly as build 23 draws it.
- **Scene draws: by viewport.** A viewport at least 400 wide and 200-240 lines tall is a view's
  half (the bridge already uses this test for versus, `tcTagsBegin`). The first such rectangle of
  the frame is player 1's, the other player 2's; the rectangle is taken after the scissor box
  offset, so the co-op ship select's way of placing the second half (box offset 226) is covered
  too. Left/right halves would work the same way; none has been seen.
- **Small passes inside a view** (the 4 x 4 scratch, the 128 x 56 glow passes, shadow and light
  maps) are not routed. They stay render-to-texture passes as they are today, and their textures
  are used by the view that follows or surrounds them.
- **Copies.** A copy whose source is one view's rectangle (the 512 x 224 copy with clear) is taken
  from that owner's place in the target, and clears only that place. For player 1 that is both
  eyes side by side, which is what stereo copies already are. Drawn back, it is drawn once over
  its owner's whole place.
- **The HUD pass (full-frame viewport): by position.** Player 1's HUD is laid out in the top half
  and player 2's in the bottom half, so the sign of a piece's vertical position decides:
  - pieces drawn through `hle_HudElementDraw`: the y of the HUD transform at `0x8009EEAC`, which
    the hook already reads; the owner goes into the bracket it already writes;
  - the HUD's 3D models (radar contents, craft figure): the off-center term of their projection
    (center y = -p3: radar +0.74 for player 1 and -0.20 for player 2 in the dump);
  - other 2D (text, messages): the draw's extent (`drawExtent` exists). Wholly in one half: that
    player's.
- **Draws for both.** A full-frame draw whose extent crosses the middle (fades, flashes, the
  damage tint if it is drawn that way) goes to both players: over each whole eye, as today, and
  over the whole window.
- **Draws for nobody.** The divider line (a viewport under 8 lines tall between the halves) is
  dropped.
- **Unknown.** A draw the rules cannot place is drawn for both and counted. The count is in the
  log every 30 s and must be 0 in the tests.

### Where each owner lands

One render target, as now, but laid out as an atlas: **the two eyes side by side on top (2W x H,
exactly build 23's VR picture), player 2's picture (the window's size) below them.** Aurora gets a
small table (`GX_AURORA_SET_VIEW_RECTS`): for each owner, the view's rectangle in the game's frame
and its place in the target. A draw for player 1 is mapped into the eyes' band and then split left
and right by the existing stereo code; a draw for player 2 is mapped into the window's place and
never split. `GX_AURORA_SET_VIEW_OWNER` names the owner of the draws that follow.

Why one target and not a second one for the window: stereo already works by squeezing viewports
into parts of one target, and every copy, peek and render-to-texture rule in Aurora's patches
assumes one frame buffer. A second target would need all of them taught about two. The price of
the atlas is some unused area beside the window's picture (about 4 megapixels with 2688-pixel eyes
and a 2560 x 1440 window: memory, not drawing time). If that turns out to hurt (MSAA memory), a
separate target is the fallback.

The picture the game "displays" is then the whole atlas. The headset code (`vr/openxr.cpp`,
`frameEncode`) takes the eyes from the top band instead of assuming they are the whole picture;
the window shows only player 2's place (a new present rectangle, next to patches 0108/0110).

## 2. Shape: projection, culling, HUD

### What the game does in a half (read from the dump)

The scene's projection in a half is p0 = 1.306, p2 = 3.732: tangents 0.766 sideways and 0.268 up
and down (30 degrees vertical; one-player flight is 40), aspect 2.857 (8:3 times the game's pixel
factor). The game culls each view for exactly that frustum, each view with its own camera.

### Player 1 (headset)

Nothing new in the picture: the eyes' frustums replace the projection (`GX_AURORA_SET_STEREO`),
as in one-player VR. Culling uses the existing VR code, but **only for player 1's camera**:
`hle_ViewportAspect` and `hle_CullingVolume` already get the camera, and today they treat every
scene camera as the headset's. In this mode they first ask "is this view 0's camera?"
(compare with the view records). For view 0: culling where the head looks, the hold within the
terrain's rows (`vrCullHold`, `vrCullRoom`) and the reach, unchanged. The camera's own tangents are
read from the camera (`+0x6C`, `+0x70`) where the code does that already; the two places that use
the flight constant 0.364 must use the camera's own value, because a half's camera is 0.268.

### Player 2 (window)

The game is told the truth about player 2's shape and builds the right projection itself:
for view 1's camera `hle_ViewportAspect` returns the window's aspect (16:9: 1.78) instead of the
half's 2.857. `CameraUpdate` then derives the tangents, the projection and the culling volume from
it, so projection and culling agree by construction. No head, no hold, no reach for this camera.

- Sideways the window needs less than the half (0.51 against 0.766 at 16:9 with the game's 30
  degrees), so nothing widens there. A window wider than about 2.8:1 would; 0.3.2's wide culling
  (`hle_ViewMapRows`, the 8x span room every view gets) already covers that.
- **Field of view.** With the game's 30 degrees a full 16:9 window looks zoomed in next to one-player
  play (40 degrees). `R2_VR_2P_FOV=<factor>` (default 1.33, to be confirmed in stage 0 against a
  one-player capture of the same craft) scales the camera's input field of view for this update:
  `hle_ViewportAspect` scales `+0x68` (cameras with `+0x60` set) or `+0x64` (the others) before
  the tangents are derived, and `hle_CullingVolume`, which runs later in the same `CameraUpdate`,
  puts the value back. Vertically the volume then opens from 0.268 to 0.364; the terrain's span
  room is sized for a tangent of 1.73 (`vrCullRoom`), far above the 0.74 this needs.
- Aurora must not widen this view a second time: its widescreen rules work on "the picture", and
  for player 2 the picture is the window's place, already at the right aspect.

### HUD

In a half the HUD pieces keep their one-player size and sit at the corners of the half (the dump's
picture: radar top right, weapon box bottom right, shield figure bottom left, in both halves). A
full picture is twice as tall, so pieces must move, not scale:

- a piece in the upper part of its half stays the same distance from the top edge;
- a piece in the lower part stays the same distance from the bottom edge (a shift of one half's
  height: about 1.0 in the frame's NDC, down for player 1, and for player 2 the upper pieces move
  up by as much);
- a piece in the middle band of its half (messages, prompts) is centered.

All pieces of one HUD element move together: the decision is made once per element (the HUD
transform's y, or the 3D model's projection center), not per draw. Sideways the existing HUD
anchoring (patches 0010, 0072, 0073; the "HUD edges" setting) does the rest for the window's
aspect. This is one function in the bridge, applied to both players; after it:

- **player 1's** pieces are a full 4:3 HUD and go where one-player VR puts them: on the HUD panel
  (1.5 m ahead by default), the HUD's 3D on the panel too, fades over each eye;
- **player 2's** pieces are drawn flat into the window's place.

Aim reticles and target markings (the pieces `hle_HudElementDraw` sends with their projected
point) are placed by that point, not by a corner. The point is in the half's own coordinates, and
each camera now has its final shape, so the point maps straight onto the owner's picture: the
sight plane for player 1 (its span taken from view 0's projection, as today), the window for
player 2. The piece keeps its shape (the existing projected-2D rule).

## 3. Presentation

- **The window is the game's existing window and swapchain.** No second surface, no extra thread.
  It already presents without vsync (`cfg.vsync = false`: the game paces itself on the emulated
  retrace; the log shows "presenting 0.1 ms/frame"), so presenting to the monitor never waits and
  cannot hold back the headset.
- **Threads stay as in build 23.** The game thread writes commands; the GP thread runs the bridge;
  Aurora's render thread ends the frame, copies the eyes for the headset (`frameEncode`) and
  presents the window; with `R2_VR_PACE=1` the headset's own frame thread calls `xrWaitFrame` and
  `xrEndFrame`. The only blocking call tied to a display's clock stays on that thread.
- **Rates.** One game, one frame: both players get the same new pictures. At the game's 59.94
  frames a second, a 90 Hz headset shows each picture for one or two refreshes and reprojects
  (as one-player VR does today); a 60 Hz monitor shows each picture once. With `R2_GAME_HZ=hmd`
  (90) the monitor gets more pictures than it can show; without vsync that means tearing.
- **Tearing.** Presenting without vsync can tear on the monitor in both cases. To check in stage 2:
  which present mode Aurora uses with vsync off. If it is "immediate", add a setting to use
  "mailbox" for this mode (newest picture at each monitor refresh, never waits). Do not turn
  vsync on: that would tie the render thread to the monitor.
- **As built (stage 5, not yet run).** Read from the code: the window presents on Aurora's render
  thread after the frame's eyes are handed to the headset, so a present never delays its own frame's
  eyes; but one that blocks holds the render thread, and with it the next frame's eyes and the game
  thread (frame slots). Aurora picks mailbox with vsync off (else immediate, else FIFO), so normally
  nothing waits. Aurora patch 0154 makes sure: a present mode that can wait (FIFO) gets a budget of
  2 presents refilled at the window display's refresh (a present that took over 2 ms empties it and
  skips one more, so the queue drains when the monitor runs a little under the rate SDL reports);
  a present without budget is skipped (the window keeps its last picture), and none is made while the
  window is minimized or hidden. A minimized window never stopped the game's frames (Aurora pauses
  only on Android/Apple or with pause-on-focus-loss, off here); the window's focus no longer mutes the
  sound in this mode (player 1 kept losing it). Moving the window to another monitor: its refresh is
  read again (SDL) and the budget follows. Both cadences (game frames and its waits, headset frames,
  new pictures, refreshes missed, window presents, skips, present times and mode) are logged every
  30 s (`vr2p: pacing`). The window starts borderless on the main display (SDL's desktop fullscreen);
  `R2_VR_2P_WINDOWED=1` (or a test size in `R2_WINDOW`) keeps a window; F11 switches as always.
- **The mirror.** In this mode the window no longer shows the eyes. SteamVR's own mirror still can.
- **Focus.** The window keeps keyboard focus for player 2's keyboard; SteamVR must not need focus
  on the PC (to check with the headset).

## 4. Cost

Numbers on record (the tester's PC, RTX 4090, 0.3.2 unless said): Triumph of the Empire's AT-ST part,
about 23,100 draws a frame, 7.2-7.6 ms of game-thread time a frame, flat, one view. Hoth 3.8 ms.
Co-op Yavin test, about 8,100 draws, 59.8 fps split. Trials of a Jedi in stereo with
`R2_PERF_STEREO=1`: 11,400 draws, 12.9 ms, 59.9 fps. The co-op Asteroid Field run of this design's
dump (a 0.3.1-based test build): 21,050 draws a frame at 34.8 fps with the game thread 100% busy.

- **Game thread.** The game already produces both views' commands in split screen; routing adds
  nothing to that. At 0.3.2's rate (about 0.32 ms per 1,000 draws) a 21,000-draw co-op frame is
  about 7 ms flat and co-op Yavin about 2.6 ms. Player 1's half is then drawn for two eyes: the
  renderer handles 1.5 times a split frame's draws (two eyes + one window), where one-player VR
  handles 2 times a one-player frame's. Going by Trials of a Jedi (stereo costs the game thread
  about its flat time again when it has to wait for Aurora), expect **4-5 ms for co-op Yavin and
  9-12 ms for the heaviest co-op frames: 60 fps holds, 90 does not in the heavy ones.** This needs
  `R2_PERF_STEREO=1`; without it stereo stops draw merging and the heavy frames will not hold 60.
- **The 0.3.1 run's 100% busy at 21,000 draws** does not fit the 0.3.2 rate (it would be 7 ms, not
  28). Stage 0 measures the same mission on this branch, flat, before anything else is believed.
- **GPU.** Pixels: two 2688 x 2688 eyes are 14.5 megapixels; the window adds 2.1 (1080p), 3.7
  (1440p) or 8.3 (4K): 14-57% more. Vertex work is 1.5 times a flat split frame. On the 4090 the
  flat game's GPU time is small (the renderer is CPU-bound), so the window should not be what
  limits the frame; the 4K case is the one to measure.
- **Memory.** The atlas with MSAA: the eyes as in build 23, plus the window's band at the eyes'
  width (the unused part included). The log's memory estimate (`eyeRenderTarget`) must include it.

Mitigations, in the order to try them:

1. `R2_PERF_STEREO=1` as the default of this mode.
2. A smaller window picture: `R2_VR_2P_RES=<scale>` (0.5-1 of the window's pixels), stretched at
   present. Cuts GPU time and atlas memory only.
3. The pre-pass and glow passes are per view already and are not split for the eyes (small passes
   never are). No pass is shared between the views in the frame studied (the dump starts
   straight in view 1), so there is nothing to share yet; if a level has a shared shadow or
   reflection pass before the views, it stays drawn once.
4. A half-rate window (`R2_VR_2P_HALF_RATE=1`): the bridge drops player 2's draws every other
   frame and the window keeps its last picture. Saves renderer and GPU time for a third of the
   draws, not the game thread's. Risky (passes that feed the next frame); only if needed.
5. The game at half the headset's rate (`R2_GAME_HZ=hmd/2`), as in one-player VR.

## 5. Menus, pause, cutscenes, sound

Out of play nothing is routed: the frame is one picture and both players see it.

| Moment | Player 1 (headset) | Player 2 (window) |
| --- | --- | --- |
| Front end, mission and versus menus | the VR screen (existing quad layer) | the same picture, flat (the picture kept for the VR screen, not the eyes' view of it) |
| Co-op ship select (two hangar halves) | the VR screen, both halves, as the game draws it | the same |
| In play | own view in stereo, own HUD on the panel | own view, own HUD |
| Pause (either player pauses; the game stops for both) | the VR screen | the same picture |
| Movies, letterboxed cutscenes | the VR screen | the same picture |
| In-engine cutscenes in 3D (`vr_cutscenes_3d`) | first version: forced to the VR screen while this mode is on | the same picture |
| The F1 menu, toasts, the skip indicator | existing headset quads | the window, as always |

- **Play to screen and back** uses the existing detection (`vrLayersFrame`: HUD pieces or scene
  draws in the last 20 frames). It counts both players' HUD pieces; that is fine, since the game
  pauses and ends for both together.
- **The pause background.** The game draws it from a copy of the last frame in play, which is now
  the atlas (eyes on top, window below). The existing rule for stereo copies ("show the left eye
  over the whole picture", `vrLeftEyeCopy`) is widened: a whole-frame copy made in a routed frame
  shows the left eye's rectangle. Both players then see player 1's view behind the pause menu.
- **As built (stage 4, not yet run):** a co-op frame is routed only when its own camera update gave
  player 2's camera the window's shape (a marker from `hle_ViewportAspect`) and its first picture
  draw is player 1's half; the VR layers follow that frame (play from its first draw, or the screen
  for a co-op frame that is not routed), not the 20-frame hysteresis. On screen frames the window
  presents the flat picture kept before the eyes' redraw (Aurora patch 0153, not 0155). The pause
  background: the whole-frame copy in the last routed frame is a copy of the eyes, which the screen
  shows as the left eye. Either player's Start is the pause at once.
- **Pause fix (vr2p-7, Aurora patch 0155, not yet run).** The pause screen is drawn anti-aliased in two
  half-picture passes; the second draws the background quad from that copy shifted up by half a picture
  (y 0..2), which the left-eye rule turned away as not filling the picture, so the lower half showed both
  eyes side by side (seen in the fades; mid-pause the crest hid most of it). With a band configured, a
  draw from a copy of a stereo frame as wide as the picture and a whole picture tall, wherever the pass
  puts it, gets the left eye too. `R2_VR_LEFT_EYE_PASS=1` tries it in one-player VR (likely the same
  fault there), `0` turns it off.
- **3D cutscenes later:** when a one-view frame is drawn in stereo, the window can show the left
  eye, cropped to the window (a mirror for those moments only). Not in the first version.
- **Sound.** The game mixes one stereo output for both players and the runtime plays it on the
  default device (`audio.cpp`); the voices are mixed before the runtime sees them, so they cannot
  be separated per player. First version: unchanged, one mix on the default device; both players
  hear both. If the headset's audio is the default device, player 2 hears nothing, so a later
  option plays the same mix on a second device ("also play on: <device>"). Per-player sound is
  out of scope.

## 6. Stages

Each stage is proven without a headset. The tools exist: `R2_STEREO_TEST=0.063,1` with
`R2_EYE_FOV=-49.2,39.5,45,-45` draws both eyes with no runtime; `R2_VR_VIEW_DUMP=1` adds
`gx_frame_<n>_vr.png` (the picture the eyes are cut from) to every frame dump, beside
`_screen.png` (what the window shows); `R2_VR_FAKE_XR=90` is a stand-in OpenXR runtime (frame
loop, pacing, call-order checks, the 30 s `vr` line); `R2_VR_EYE_RES` sizes the eyes;
`R2_INPUT2` scripts the second controller. So one dumped frame gives player 1's stereo pair and
player 2's window picture.

Test scenes (the main chat has the start scripts): **C** = co-op Asteroid Field (the heavy one) or
co-op Yavin; **V** = a versus dogfight. Each run 120 s, a frame dump at 60 s and 90 s
(`R2_GX_DUMP`), a 2560 x 1440 window unless said. Every stage also runs **C with the switch off**:
its pictures must match build 23's pixel for pixel.

| Stage | What | Files | Test and pass |
| --- | --- | --- | --- |
| 0. Count | The markers and the owner rules, logging only (`R2_VR_2P_LOG=1`). No command to the renderer changes. Each dump line gets its owner. | `hle_game_glre64.cpp` (marker in `hle_ViewportAspect`, owner bit in the HUD bracket), `gx_bridge.cpp` (classifier, 30 s line, dump notes) | C and V, flat, VR off, plus `R2_WIDE_DIAG=1`. Pass: 2 views announced every frame in play; unknown draws 0; HUD draws split about evenly; pictures identical to a run without the log. Also record: fps and game-thread busy (the baseline for section 4), each camera's tangents and `+0x60`, and the same craft's tangents in a one-player mission (for the FOV factor). |
| 1. Window alone | `R2_VR_2P=window` (test value): player 2's view fills the window, player 1's draws are dropped. Aurora's view rectangles and owner (one target, one place). Player 2's aspect, FOV factor, culling, HUD moves. | new Aurora patches 0150 (view rectangles, owner), 0151 (copies and clears by owner); `gx_bridge.cpp`; `hle_game_glre64.cpp` | C and V, VR off, 16:9 and 21:9 windows. Pass: `_screen.png` is one full picture of player 2 (their craft, their HUD at the window's corners, right shapes: the radar round); no black wedges or missing terrain at any edge during a slow 360-degree turn (`R2_INPUT2`); glows on their engines; fps within 2 of stage 0's. |
| 2. Three views | The atlas. Player 1's draws into the eyes' band in stereo, player 2's below; the window presents player 2's place; the view dump and the headset copy take the eyes' band. | Aurora 0152 (stereo only for owner 1; atlas size), 0153 (present rectangle); `gx_bridge.cpp` (`vrViewEncode`, target size); `vr/openxr.cpp` (`eyeRenderTarget`, the eyes' rectangle in `frameEncode`), `vr/layers.h` | C and V with `R2_STEREO_TEST` + `R2_EYE_FOV` + `R2_VR_EYE_RES=hmd` + `R2_PERF_STEREO=1`. Pass: `_vr.png` shows player 1's scene in both eyes with the right eye shift, nothing of player 2; `_screen.png` as in stage 1; 59+ fps in co-op Yavin; the heavy scene's fps and busy time recorded against section 4. |
| 3. Player 1's shape | Head culling, hold and reach for view 0's camera only; player 1's HUD moved to a full layout and on the panel; reticles on the sight plane; draws for both; the divider dropped. | `hle_game_glre64.cpp`, `gx_bridge.cpp` (`hud2D`, `vrHudDraw`, `vrSight2DBegin`, `fillScreen`), Aurora 0154 if the layers need the owner | As stage 2 plus `R2_HEAD_TEST=35,0,0` and `R2_HEAD_TEST=0,-25,0`. Pass: the eyes show terrain and craft to their edges with the head turned (no culled side); the panel carries player 1's whole HUD and only theirs, shifted between the eyes as in one-player VR (about 5 pixels at 256-pixel eyes); the reticle sits on its target; player 2's window unchanged by the head (same `_screen.png` content with and without the head turn, apart from game drift). |
| 4. Out of play | Arming and disarming; menus, ship select, pause (the left-eye background), movies, cutscenes forced flat; the window shows the flat picture on screen frames. | `gx_bridge.cpp` (`vrLayersFrame`, `vrPublish`), Aurora 0155 (whole-frame copies from routed frames) | Scripted: front end -> co-op mission -> pause -> resume -> mission end. Dumps in each state. Pass: every state matches the table in section 5; no frame with a half picture or with both players' HUDs in one place; `VR layers` log lines flip as in one-player VR. |
| 5. A session's frame loop | The stand-in runtime with pacing; eye copies from the atlas; rates; the window paced on its own (as built: Aurora 0154, the `vr2p: pacing` line, borderless default). | `vr/openxr.cpp`, `gx_bridge.cpp`, `menu.cpp`, Aurora 0154 | C with `R2_VR=1 R2_VR_FAKE_XR=90 R2_VR_PACE=1`, then with `R2_GAME_HZ=hmd`. Pass: the `vr` line shows 90 headset frames a second, about 60 (or 90) new pictures, 0 call-order errors, 0 wrong display times, 0 pictures with eyes not their own; game fps as in stage 3; "presenting" under 0.5 ms a frame. |
| 6. Finish | The setting and its menu row, window options (`R2_VR_2P_WINDOW`, `R2_VR_2P_RES`), the present mode, docs (`EXPERIMENTAL.md` test steps), the second audio device if wanted. Then the first headset session. | `settings.cpp`, `gfx/menu.cpp`, `audio.cpp`, docs | Switch off: identical to build 23 (pictures and command counts) in C, V and a one-player mission in VR test mode. |

**Stage 6 as built (vr2p-8, not yet run).** Settings in `settings.ini`, all on the F1 menu's VR part of
Settings > Controls (shown only with VR on):

| Setting (`settings.ini`) | Menu row | Default | Applies | Overridden by |
| --- | --- | --- | --- | --- |
| `vr_two_player` | Two players: headset + monitor | 0 (off) | next start | `R2_VR_2P=1/0` (logged when it differs) |
| `vr_two_player_windowed` | Player 2's window | 0 (borderless) | next start | `R2_VR_2P_WINDOWED=1/0`; `R2_WINDOW` (tests) |
| `vr_two_player_display` | Player 2's display | 0 (the main one; n = the n-th) | next start | (`R2_WINDOW` leaves the window where it opens) |
| `vr_two_player_fov` | Player 2's field of view | 133 (percent: the one-player look) | at once | `R2_VR_2P_FOV=<factor>` |
| `vr_two_player_res` | Player 2's resolution | 100 (percent of the window's pixels) | next start | `R2_VR_2P_RES=<0.25-1>` |
| `vr_two_player_window_hz` | (no row) | 60 (presents a second; 0 = no cap) | next start | `R2_VR_2P_WINDOW_HZ=<Hz>` (0 = no cap) |

The mode is decided once at start (`vr2pAtlas`), as VR itself is: a row changed in a session is saved and
marked NEXT START, and the session keeps running as it started, so there is never a half-armed mode. The
field of view is read at every camera update; the camera's input is written and put back within one
update from what it was, so a change between the two cannot leave it altered. Player 1 is the headset;
head tracking, eye height and the HUD panel settings are player 1's (stage 3); one sound mix for both
(stage 5 keeps it playing when the window loses focus). No second audio device, no present-mode setting
(Aurora picks mailbox, and 0154 paces a mode that can wait). `R2_SETTINGS_FILE=<path>` (tests) reads and
writes that settings file in any run, so a scripted run can turn the mode on through the file (in a scripted
run the fast disc and ubershaders stay off whatever the file holds, and no old hotas.ini is taken into it).

**Window cap 60 (vr2p-cap60, not yet run).** By default player 2's window presents at most 60 times a second
in every present mode, on any monitor (a 120 or 144 Hz one too), so the PC's work goes to the headset's own
refresh (90) and the monitor gets a steady 60. The game keeps its own 59.94 in two-player mode (`R2_GAME_HZ`
is unset by default and nothing sets it; the fps setting is fixed at 60), and at that rate every game frame
is presented, one present per frame: the cap's budget (Aurora 0154, unchanged) only runs while the game's
retrace rate is over the cap (`R2_GAME_HZ` raised, a cutscene skip), so no frame is dropped to timing
jitter. Over the cap (e.g. a game at 90) the window shows 60 of every 90 frames. The headset's frame thread is
untouched. `R2_VR_2P_WINDOW_HZ=<Hz>` (or the setting) changes the cap, 0 turns it off. The window's
windowed size in two-player mode is 16:9, about 2/3 of the display it opens on (the main one, or `vr_two_player_display`'s; `R2_WINDOW` still wins).

No stage needs `hooks.txt` to change (so no hour-long regeneration): every hook used is hooked
already. If the position rules for the HUD prove too weak in stage 0, the fallback is a hook on
the HUD's per-player object lookup, which would cost one regeneration.

### Only the headset can tell

- Whether the eyes' pictures cut from the atlas reach the headset right on D3D12 (the copy's
  rectangle; the stand-in does not copy pixels to a real swapchain).
- Comfort: judder and reprojection while the renderer also draws the window; whether 60 on 90
  still feels as it does in one-player VR.
- Player 1's HUD panel: size, distance, readability of the moved layout; reticle depth.
- World scale and the seat in the co-op craft and in versus.
- Whether SteamVR keeps the game focused while player 2 uses the keyboard, and what its mirror
  window does to the monitor.
- Sound in practice: which device is the default with the headset on, and whether one mix is
  acceptable for both.
- Real frame rates with SteamVR's compositor sharing the GPU.

## 7. Risks and open questions, most serious first

1. **Aurora's patches reason about "the frame".** Widescreen, letterbox, screen-position sprites
   (engine glows, flares), projected sprites, the exact-1 projection tests, copy scaling and peeks
   all assume one picture. With view rectangles each of them must use the owner's place as "the
   picture". This is most of the Aurora work and where wrong pictures will come from. Stage 1
   (one owner, VR off) exists to find these before stereo is added. The Aurora source is not in
   this cloud machine; the patch list above is sized from the patch comments only.
2. **Glow and occlusion peeks.** The game reads back points of each view (versus: both players'
   glows in one frame). Peeks must be mapped into the owner's place (player 1: the left eye).
   Wrong mapping shows as glows that flicker or shine through walls.
3. **Frame-to-frame effects.** Copies that are used in the next frame (the pause background, motion
   or heat effects, the versus targeting-computer tags, `tcTagsBegin`) cross the arm/disarm
   boundary. Stage 4 tests the ones known; others may exist in missions not yet seen.
4. **The HUD position rules.** Proven on one frame of one mission. Text and mission messages,
   the targeting computer's full-view overlay, on-foot and turret HUDs, and versus score displays
   have not been looked at. Stage 0's unknown count on several missions decides whether the
   fallback hook is needed.
5. **The cost baseline.** The 0.3.1 run at 21,000 draws was at 100% busy; the 0.3.2 numbers say
   that should be 7 ms. Until stage 0 measures it, the estimate in section 4 could be off by 3x
   for the heaviest co-op scenes.
6. **Player 2's field of view.** The factor 1.33 assumes every split camera is the one-player
   camera at 3/4 of its angle. Cockpit, on-foot and turret cameras may differ; stage 0 lists them.
   Writing the camera's input and restoring it inside one `CameraUpdate` is read from the code,
   not tried; if something reads the field in between, the factor goes into Aurora's projection
   and the culling opening instead.
7. **The pre-pass camera** (`0x7F3A9044`, 2,754 draws a view in the dump, copied and cleared before
   the scene). What it is for is not known (targeting computer, reflection or glow sources). It
   is drawn into the view's own rectangle, so it is routed like the scene; whether it needs the
   eyes' frustum or the game's own is open, and one-player VR must already do the right thing
   for the same pass if it exists there.
8. **Present mode and tearing** on the monitor (section 3), and atlas size limits with
   supersampled eyes (8192 pixels a side: 2 x 2688 wide is fine, a 1.6x scale is not).
9. **Save states and netplay** in this mode: not designed. Save states made in a routed frame hold
   atlas-shaped copies; first version: loading works only with the same mode and sizes, else the
   copies are dropped (as for a changed resolution).

Questions for the tester:

1. Player 2's field of view: the one-player look (wider, the default proposed) or the split
   screen's own tighter view?
2. During pause, is player 1's view behind the menu on both displays acceptable?
3. Sound: is one mix on one device enough to start with, or is "also play on a second device"
   needed for the first headset session (headset audio plus speakers)?
4. Should in-engine cutscenes stay flat for both in this mode, or is the left-eye mirror on the
   window worth building early?
5. Which versus mode first?
