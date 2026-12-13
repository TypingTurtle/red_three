# Co-op on two monitors: each player a full screen of their own

Design only. **No feature code exists yet, and nothing here has run.** Written on branch `coop2m-1`
(from `vr2p-cap60`, the VR two-player line). What the text calls "read" was read from this tree, from
the Aurora source as build 23 patches it (377ed36 + `patches/aurora` up to 0150) and from the headers
of patches 0151-0155; "measured" comes from the VR two-player PC runs on record; "expected" is an
estimate. Nothing below has been compiled.

## What it is

One PC, one game, two players, two monitors, no headset. In a two-player mission player 1 sees only
their own view, full screen with their own HUD, on the main display; player 2 the same on the second
display. Nobody plays in half of a split screen.

Decided already:

- Player 1 on the main display, player 2 on the second, with a setting to swap them.
- Experimental build only, behind its own setting, off by default. With the setting off not one
  command to the renderer changes.
- The game keeps its own 59.94 frames a second. Neither display may hold back the other.

The reference PC: display 1 is a TV, 4096 x 2160 at 119.88 Hz (the main one); display 2 is
3840 x 2160 at 60 Hz. Two shapes (1.896 and 1.778) and two refresh rates, so the design cannot
assume the displays are alike.

## The recommendation in short

1. **One render target with two bands** (the VR two-player atlas with stereo off): player 1's
   picture is the game's normal picture at the main window's size, player 2's is a band under it at
   the second window's size.
2. **A second OS window with its own surface and swap chain**, borderless on the second display,
   presented through Aurora's existing present targets. Not one window stretched over both displays.
3. **Nobody's display paces the game.** The game keeps pacing itself on the emulated retrace; both
   windows present without vsync (mailbox), and the present budget of patch 0154 is widened from
   "the window" to "each window" for the cases where a present could wait.

How sure: the one-target half is the VR two-player mode minus stereo, and most of it has run on the
PC (stages 0-4); **about 85%** that it works as designed with small fixes. The second window is new
to Red Three: Aurora has the API and already tells its own window's events from other windows', but
Red Three has never used a second present target; **about 70%** that it works without a redesign.
That is the biggest unknown and stage 0 exists only to retire it (section 7). The fallback, one
window over both displays, is designed below so the picture work is not lost if the second surface
fails.

## 1. From one game frame to two displays

### What exists (read)

- The game draws both players every frame as a split screen and never learns otherwise. The bridge
  (`gx_bridge.cpp`) gives every draw an owner (player 1, player 2, both, nobody: `viewOwner`,
  VR two-player stage 0; measured: 0 unknown draws in the co-op runs).
- `R2_VR_2P=window` (stage 1; measured: 59.4 fps, routed 1588 of 1782 frames, pictures right after
  two fixes): the bridge maps player 2's half onto the whole frame (viewport, scissor, copy
  sources, peeks), gives player 2's camera the window's shape and a one-player field of view, and
  moves their HUD to a full layout. Player 1's draws are dropped. No Aurora change.
- The atlas (stages 2-4, Aurora 0151-0153): `AuroraSetViewBand(w, h)` adds a band of rows under the
  picture; `GX_AURORA_SET_VIEW_OWNER` sends owner 2's draws, copies, clears and peeks into it;
  `get_render_target_size()` still answers "the picture", so every one of Aurora's widescreen,
  sprite, copy and peek rules is untouched. Each display copy copies the band into a texture of its
  own, and the window presents that texture. Player 1's draws go to the picture, where the stereo
  code splits them for the eyes.
- **The band does not depend on stereo** (read, patch 0151): owner 0 or 1 is "the picture, as
  always"; the stereo split is a separate test (`g_gxState.stereo && ...`). The dependence on VR
  is in the bridge: `vr2pAtlas()` asks for VR or the stereo test, and routing asks for "both eyes
  drawn" and the VR layers.

### Render target: one with two bands (recommended) or two targets

| | One target, picture + band | Two targets (a second EFB) |
| --- | --- | --- |
| Aurora work | none new for drawing: 0151 as it is | every place that owns "the frame buffer" learns about two: the recorder's passes, resolves, copies, peeks, snapshots, MSAA attachments (11 call sites of `get_render_target_size` alone) |
| Player 1's picture | the game's normal picture: the main window's size and the aspect setting, exactly as one-player play | the same |
| Player 2's picture | the band: the second window's pixels (times a resolution setting) | its own target |
| Different sizes and shapes | each band has its own size; the target is max(width) x (sum of heights) | free |
| Limits | 8192 pixels a side: 4096 x (2160 + 2160) fits; two 8K displays would not without the resolution setting | none |
| Memory | 0.55 megapixels unused beside a 3840 band under a 4096 picture | none wasted |
| Risk | low: it is what stages 2-4 run | high: the reason stage 2 chose the band |

One target. The reasons are stage 2's and nothing here changes them.

In this mode the routing is the atlas's with the VR conditions taken out:

- player 1's scene and HUD draws: owner 1, into the picture, their half sent as the whole frame
  (`vr2pVpFrameBegin`, `vr2pScissorBottom`, `vr2pCopySource`: all exist, used for the eyes today);
- player 2's: owner 2, into the band, with stage 1's shaping;
- "both" and unknown draws (fades, flashes): drawn twice, picture then band;
- the divider: dropped; small passes: the atlas's rule (owner 2 inside player 2's half or phase).

### Window: a second OS window (recommended) or one window over both displays

**What Aurora supports today (read).** `aurora::gfx::create_present_target({surface, size, vsync})`
registers any `wgpu::Surface` as a present target; `aurora::webgpu::create_window_surface(instance,
SDL_Window*)` makes a surface for an SDL window; `present_to(id)` snapshots the current pass and
resamples it, aspect-fitted, to that target once a frame; every target's present runs on the render
worker at the frame's end, one after the other (`frame.cpp`, `packet.presents`), each with its own
present mode chosen from its own `vsync` flag (off: mailbox, else immediate, else FIFO). The
window code already asks `targets_primary_window(event)` before it treats a resize, focus change,
minimize or close as its own. So a second window is something upstream Aurora was built to allow.
What is missing for us:

1. The `wgpu::Instance` is not public (`webgpu::g_instance` is internal), so the runtime cannot
   call `create_window_surface` itself.
2. `present_to` presents the *whole current pass*; we need the band's texture (which 0152 already
   makes) at the second window, and the picture, not the band, at the main window.
3. Patch 0154's pacing (budget, hidden, counts) is for the primary target only.

**The patch (0156, expected about 150-200 lines):**

- `aurora::vr::...` is the wrong home; a small `aurora::coop` block in `vr_hooks.hpp`, or
  `AuroraCreateWindowTarget(SDL_Window*, vsync)` / `AuroraDestroyWindowTarget` / `resize` in
  `present_target.cpp`: makes the surface inside Aurora and returns the target's id.
- `set_band_target(id)`: while set, each display copy records a present of the band's texture to
  that target (no resample: it was drawn at the window's size), and **the primary target presents
  the XFB as without a band** (0152's "the window shows the band" is switched off). On a frame
  that drew nothing into the band the second target gets the picture instead, aspect-fitted
  (`record_present`'s own viewport: black bars where the shapes differ).
- 0154's pacing state per target instead of one: budget at that target's display refresh, hidden
  flag, counts, `take_present_stats(id)`.

**The runtime side (new, `gx_bridge.cpp` / `menu.cpp`, main thread):** make the second SDL window
after Aurora is up (borderless, at the second display's bounds, `SDL_WINDOW_NOT_FOCUSABLE` so a
click on it does not take the keyboard from the game, on top while the game has the focus as the
three-screen window is), follow its size and display changes, destroy the target before the window,
close both when either is closed.

**The other way: one borderless window over both displays.** The game has the pieces: the
three-screen mode (`WinMode::Spanned`, `spanBounds`) makes a borderless window over displays in a
row, and 0152 already changes what the window's blit shows. It would need `spanBounds` for two
displays in any arrangement and a patch that blits two sources into two rectangles of one surface.

| | Second window, own swap chain | One window over both displays |
| --- | --- | --- |
| Aurora patch | target helper, band to target, pacing per target (about 150-200 lines) | two blits in one present (about 100 lines) |
| New kind of thing | a second swap chain: never used by Red Three | none: one surface, as today |
| Each display's own refresh | yes: each swap chain belongs to one display; each borderless window can get the system's direct presentation (lowest delay, variable refresh if the display has it) | no: a window over two displays is always put together by the desktop compositor: about one refresh more delay, no variable refresh; with 119.88 Hz beside 60 Hz the compositor's pacing is the part I am least sure of |
| Different sizes / arrangement | any: each window is its display's rectangle | the bounding rectangle: dead area when heights or positions differ; a surface up to 8192 wide (4096 + 3840 = 7936 fits, barely; two 5K displays do not) |
| A display unplugged | the other window is not touched | the one window is resized and moved by the system; both pictures change size mid-play |
| Swap | swap the two windows' displays | swap the two rectangles |
| Other programs | each window minimizes or hides alone | one window |
| Risk | medium: swap chain, focus and taskbar behavior of two borderless windows | low to build, medium in the result (compositor delay, mixed refresh) |

Second window. It is the only one that gives each display its own refresh and shape cleanly, and
Aurora's present targets were made for it. The single window stays the fallback: it reuses the same
band, routing, shapes and HUD, so only stage 0 and stage 3 would be redone.

### Refresh rates and pacing

- **The game:** 59.94 frames a second on its own emulated retrace (`cfg.vsync = false`; the fps
  setting is fixed at 60; read). Nothing in this mode changes it.
- **Presents never wait in the normal case:** with vsync off Aurora picks mailbox on D3D12 and
  Vulkan ("newest picture at the next refresh, the call returns at once"). Both windows get one
  present per game frame, back to back on the render worker (the second window's, then the main
  one's with the F1 menu).
- **The 119.88 Hz TV** shows each game frame for exactly two refreshes. **The 60 Hz display** shows
  each frame once; if its real rate is 60.00 and not 59.94 one frame is shown twice about every
  17 seconds, as in one-display play today.
- **When a present could wait** (a surface that only offers FIFO, or the vsync test): each target
  gets 0154's budget at its own display's refresh: a present without budget is skipped, that
  window keeps its last picture, and the other window and the game go on. A present that took over
  2 ms empties that target's budget. This is the "neither stalls the other" guarantee. The budget
  (0154) has run on the PC for the main window (VR two-player stage 5 and the cap-60 runs passed);
  it has never paced a second window, so stage 0 is its first test per target (patch 0156).
- A minimized or hidden window gets no presents (0154's hidden flag, per target).
- The 60-a-second cap of `vr2p-cap60` is kept per window (it only bites if the game's rate is
  raised above 60 by a test value).

## 2. Each player's camera and HUD

Both players get what stage 1 gives player 2 today; for player 1 most of it exists from the VR
mode's stage 3, where their HUD is rebuilt to a full layout before it goes on the VR panel.

| Piece | Player 2 (band) | Player 1 (picture) |
| --- | --- | --- |
| Half sent as a whole frame (viewport, scissor, copy source, peeks) | exists (stage 1) | exists (stage 2, used for the eyes) |
| Camera shape: aspect of the player's own place, so projection and culling agree | exists: `vr2pWindowShape` matches the bottom half, uses the band's aspect | **new:** the same function for the top half (viewport top under 16 lines), using the picture's aspect (the main window's shape within the aspect setting); in VR the eyes' frustums did this job |
| Field of view (the split's 30 degrees to the one-player 40: factor 1.33, set and put back inside one camera update) | exists | the same code once the top half is matched; one setting for both players |
| Pre-pass camera of the view | exists (same half test) | follows from the top-half match |
| Culling | by construction from the shaped camera | the same; none of the VR head, hold or reach code runs (VR is off) |
| HUD pass pieces moved to a full layout (upper pieces stay, lower pieces move down one half, middle centered, side elements never centered, halo builds not moved) | exists: `vr2pHudMove(2)` | exists: `vr2pHudMove(1)` (stage 3) |
| Sideways HUD anchoring | Aurora's widescreen factor is the band's for owner 2 (0151) | the picture's, as one-player play |
| Aim reticle and target markings in the HUD pass | exists: moved by y + 1 | the move y - 1 exists; **new:** applied through the plain projection, not `vrSight2DBegin` (the sight plane is VR's) |
| 2D drawn in the view phase (score, flight reticle) | exists: `vr2pViewHalf2D` | exists: `vr2pViewHalf2D(..., 1)` |
| Fades and flashes | drawn in both places | the same |

New code for player 1 is therefore small: the top-half branch of `vr2pWindowShape`, the flat
reticle move, and a mode test that lets the atlas route without eyes or VR layers. A test value
that shows **player 1 alone** (`R2_COOP_2M=p1`, the mirror of `R2_VR_2P=window`) proves all of it
with no Aurora patch and no second monitor (stage 1).

Distances and detail are the one-player game's (`hle_PixelsPerTangent`, `hle_DistanceFadeInit`,
`hle_ViewCount`; `R2_COOP_2M_DETAIL=0` gives the split screen's back). The targeting computer's
picture keeps every row of the frame (Aurora 0161), and scissors inside a half are stretched with it
(`coop2mPartScissor`: the aim reticle in the visor). Its frame has the one-player shape
(`hle_TargetingSetup`).

Known limit carried over from stage 1, now for both players: glows blur about twice as tall (the blur's source copy is the whole frame squeezed into the
game's half-size copy). It can be looked at after the mode works.

## 3. Out of play

Only a frame of two-view play is routed. Every other frame is one picture, and both displays show
it: the main window as always, the second window the same picture fitted to its shape (thin black
bars when the displays' shapes differ: a 1.896 picture on a 16:9 display loses about 6% of the
height).

| Moment | Display 1 (player 1) | Display 2 (player 2) |
| --- | --- | --- |
| Front end, mission and versus menus | the menu | the same picture |
| Ship select (two hangar halves) | both halves, as the game draws it | the same |
| In play (co-op, versus) | player 1's view and HUD | player 2's view and HUD |
| Pause (either player's Start, at once) | the pause menu over player 1's last view | the same picture |
| In-engine cutscenes, movies, loading | the picture | the same picture |
| Mission end, results | the picture | the same picture |
| The F1 menu, toasts, the skip indicator | here (they follow the main window) | not shown |

- **Arming and disarming** reuse stage 4's per-frame decision: a frame is routed only when its own
  camera update shaped the cameras (the marker from `hle_ViewportAspect`) and its first picture
  draw is player 1's half; a frame without camera updates (pause) keeps the shape flag so the first
  frame after a pause is routed at once. The VR layers' part of that code is not used.
- **The pause background** is the game's copy of the last routed frame's picture: player 1's
  view, flat. No left-eye rule is involved, so the pause fault fixed by 0155 cannot happen here.
- **Known limits carried over, to be fixed in stage 4 for this mode:** one or two frames of the
  game's own split screen on both displays at the start of play; and the fallback to the split
  screen while player 1's half draws under 200 scene draws (player 1 dead or looking at nothing),
  which in this mode would flash a split screen on both displays. The stage 4 rule (first picture
  draw is player 1's half) is the right test here; the 200-draw latch should not decide in this
  mode.
- Giving each display its own hangar in the ship select is possible later (the halves are routed
  the same way) and is not in the first version.
- **Sound:** one mix on the default device, unchanged. The game's sound must not mute when the
  second window is clicked (it cannot take the focus) or minimized.
- **Keyboard and pads:** the main window keeps the keyboard. Pads are read as today.

## 4. Settings and edge cases

| `settings.ini` | Menu row (Experimental; Settings > Display) | Default | Applies | Test override |
| --- | --- | --- | --- | --- |
| `coop_two_monitors` | Two players: two monitors | 0 (off) | next start | `R2_COOP_2M=1/0` (`=p1`, `=p2`: one player alone in the window, tests) |
| `coop_two_monitors_swap` | Swap the players' monitors | 0 | next start (as built: it moves both windows and remakes the picture and the band, which has not run mid-session) | `R2_COOP_2M_SWAP=1/0` |
| `coop_two_monitors_display` | Player 2's monitor | 0 (automatic: the first display that is not the game window's; n = the n-th) | next start | `R2_COOP_2M_DISPLAY=n` |
| `coop_two_monitors_fov` | Field of view (both players) | 133 (percent: the one-player look) | at once | `R2_COOP_2M_FOV=<factor>` |
| `coop_two_monitors_res` | Player 2's resolution | 100 (percent of that window's pixels) | next start | `R2_COOP_2M_RES=<0.25-1>` |

- **Decided once at start**, as VR and VR two-player are, so a session is never half-armed. A row
  changed in a session is saved and marked NEXT START.
- **Swap** exchanges the two windows' displays, not the players' pictures: with swap on the game's
  main window (player 1, and with it the F1 menu) opens on the second display and player 2's
  window on the main one. No routing changes, and each picture still takes the shape of the display
  it is shown on.
- **In the mode the main window starts borderless** on its display (as VR two-player's window
  does); F11 still switches it. The second window is always borderless on its display, except a
  test value (`R2_COOP_2M_WINDOW2=<W>x<H>`: a plain second window, so a PC with one monitor can run
  the whole mode).
- **One monitor at start:** the mode stays off for the session, one log line, the menu row says
  "needs two monitors". The game plays its normal split screen.
- **A display unplugged in a session** (SDL's display-removed event, or the second window's display
  no longer being a different one): routing stops from the next camera update (the shape flag, as
  at a pause), the band's target is destroyed and the second window hidden; the game goes on as
  split screen on the display that is left. Plugged back in: the window and target are made again
  and routing resumes at the next two-view frame. The band stays allocated in between.
- **VR:** mutually exclusive. With VR on (`vr=1` / `R2_VR=1`) or the stereo test, this setting is
  ignored with one log line; the headset mode has its own setting (`vr_two_player`). One function
  decides the session's mode (off, VR atlas, two monitors, the two test values) so no path can see
  two of them on.
- **Three screens (the 48:9 aspect and its spanning window):** mutually exclusive. With the aspect
  at 48:9 the two-monitor setting is ignored, logged, and its menu row says why. Every other
  aspect choice applies to player 1's picture as it does in one-player play ("Match window" gives
  1.896 on the reference TV); player 2's band always has its window's shape.
- **Netplay:** the mode is off in a netplay session. **Save states** made in routed play hold
  band-shaped copies, as in the VR mode: they load in the same mode and sizes; otherwise the copies
  are dropped as for a changed resolution.
- **Regions, `hooks.txt`:** no new guest address (the view records are in all three columns) and no
  new hook, so no regeneration.

## 5. Cost

Against today's split screen on the main display:

| | Split screen today | Two monitors | Why |
| --- | --- | --- | --- |
| Game thread | same commands | same commands | the game still draws a split screen; routing adds nothing |
| Draws the renderer handles | 1.0x | 1.0x plus what the wider views add | no stereo (the VR mode is 1.5x) |
| Field of view | 0.766 x 0.268 (tangents) per half | about 0.69-0.74 x 0.364 at factor 1.33 | each view covers about 1.2-1.3 times the solid angle, so expect up to that many more draws; at factor 1.00 it covers less than a half does |
| Pixels drawn | 8.8 megapixels (4096 x 2160) | 17.1 (8.8 + 8.3) | each player gets a whole display |
| Render target memory | the picture | + about 440 MiB at MSAA 4x, about 100 MiB without (4096 x 2160 more rows at the rates the VR notes logged: 52 and 12 bytes a pixel) | the band; it stays allocated out of play |
| Presents | one | two: one more blit of 8.3 megapixels and one more present call | measured today: about 0.1 ms a frame for the one |

Numbers on record (the reference PC, RTX 4090): about 0.32 ms of game-thread time per 1,000 draws
on 0.3.2; co-op Yavin about 8,100 draws a frame at 59.8 fps split; the heaviest co-op scene
(Asteroid Field) about 21,000 draws, so about 7 ms of a 16.7 ms frame; player 2 alone at one-player
shape in a 2560 x 1440 window: 59.4 fps (stage 1). The flat game is CPU-bound and its GPU time
small, so twice the pixels should fit on that card. **Expected: 60 fps holds in every co-op scene
on the reference PC.** Not measured: 17 megapixels with MSAA 4x in the heavy scene; stage 2
measures it before a second display is involved.

If it does not hold on some PC, in this order: player 2's resolution setting (the band shrinks,
the window stretches it); the field of view at 100%; a lower internal resolution for player 1
(the existing setting); MSAA down.

## 6. Stages

Each stage is proven on the PC by logs, picture dumps and frame rates. Stages 0 and 1 do not depend
on each other and can be built side by side. Exact pass criteria: the stage list in the notes.

| Stage | What | Reuse | New | Proof |
| --- | --- | --- | --- | --- |
| 0. Second window (the risk first) | A second borderless window on display 2 with its own present target, showing a copy of the game's picture (`R2_COOP_2M_MIRROR=1`, a test). No co-op code. | Aurora's present targets and `present_to`; 0154's budget and counts | Aurora 0156 part 1 (window target helper, pacing per target); the window's life in the runtime | On both monitors, one-player and co-op split: same fps as without; one present per game frame on each display, none slow; the vsync test with and without the budget; focus, minimize, close |
| 1. Player 1 alone | `R2_COOP_2M=p1`: player 1's view fills the window, player 2's draws dropped | stage 1's mapping, `vr2pHudMove(1)`, `vr2pViewHalf2D(1)`, field of view code | top-half camera shape; flat reticle move | Headless dumps at 16:9, 1.896 and 21:9: one full picture of player 1, HUD at the corners, reticle on the aim; turn test; fps |
| 2. Both in one frame | `R2_COOP_2M=1` with a test band size, one window: picture = player 1, band = player 2 | 0151, 0152's band copy, the atlas routing, band dumps | the mode gate without eyes or layers; each camera shaped from its own place | Headless: two pictures of one moment, each a full view of one player at its own size (4096 x 2160 and 3840 x 2160); fps and busy time in the heavy scene; switch off identical |
| 3. Two real displays | Stage 0's window shows the band; the main window the picture | stages 0 and 2 | 0156 part 2 (band to target; primary keeps the XFB) | On both monitors: each display its player; pacing lines for both targets; 59.9 fps |
| 4. Out of play | Menus, ship select, pause, cutscenes, movies, mission end; play start and player 1's death without a split-screen flash | stage 4's frame decision, pause at once from either pad | the second window's fitted flat picture; the routing rule without the 200-draw latch | Scripted run through every state with dumps of both displays; bursts at each switch |
| 5. Settings and edges | The five settings, swap, display choice, one monitor, unplug, VR and 48:9 exclusions, docs | the settings and menu pattern of `vr_two_player`, `R2_SETTINGS_FILE` | the rows; display events | Settings-file runs; swap on screen; faked one-monitor and unplug runs; switch off identical |

Stage 2 is the first that shows the feature (both full pictures from one frame) and needs no second
monitor; stage 3 is the first that can be played.

As built (stages 2 and 3, not yet run): `R2_COOP_2M=1` routes as the atlas with stereo off (owner 1
is the picture as always); both cameras are shaped, player 1's for the main window's picture and
player 2's for the band. The "band to the second window, the main window keeps the picture" part
that the table calls 0156 part 2 is a separate patch, `0157-coop2m-band-to-second-window.patch`
(`aurora::coop::set_band_away`), so a tree that already has 0156 applied takes it on top. The band
goes to stage 0's mirror target in a frame that drew it; any other frame still mirrors the picture,
fitted. Test values: `R2_COOP_2M_BAND=WxH` (a band without a second window), `R2_COOP_2M_SHOW=2`
(the one window shows the band), `R2_COOP_2M_RES`. Dumps: `gx_frame_<n>_p1.png`, `_p2.png` (with a
second window `_p2.png` is the band as presented there and `_band.png` the band as drawn).

As built (stages 4 and 5, branch `coop2m-4`, Aurora patch `0158-coop2m-out-of-play-menu.patch`; not yet run):

- **The stage 3 run's defects.** (a) The main window: `applyDisplaySettings` made it the settings'
  windowed 4:3 window again after Aurora had opened it borderless; it now stays borderless (the
  same hold as VR two-player's window: until F11 or the Fullscreen row). Player 1's picture takes its
  display's shape for the session (the aspect setting reads as "Match window" wherever the picture
  is made, `settings::aspectInUse`; the setting itself is neither changed nor saved). (b) Out of play
  the second window gets the picture fitted at the shape of the main window's own viewport for it
  (0158), and every change of what it shows is logged by Aurora, with the shape. (c) `_p1.png` is cut
  to the picture's columns. Player 2's band is never wider than player 1's picture any more: a
  narrower picture (swap onto a smaller display, F11's window) shrinks it evenly to the picture's
  width, and the second window scales it up - the layout of the stage 3 run (a 2176-wide picture
  over a 3840 band) is the one that went wrong.
- **Out of play (stage 4):** both displays show the same picture, fitted (menus, ship select, pause
  from either pad, cutscenes, movies, results). The F1 menu is drawn on both displays while the
  second window is there and shown (0158: the menu's ImGui data drawn again into the second
  window's present, scaled evenly to the main window's shape and centered). In two-view play the
  200-scene-draw test only decides the way in; a player down (fewer draws in a half) keeps the
  frames routed as long as two views are announced and player 2's half is the bottom one. Versus
  arms as co-op does (two views; nothing asks for the co-op flag). Known limit kept: one or two
  frames of the game's split screen at the start of play (the cameras are shaped from the frame
  after the first split frame).
- **Settings (stage 5):** the five rows on Display > SCREEN, shown only when the PC has a second
  display (or the session runs the mode); `R2_COOP_2M*` set for a run decides instead of the rows,
  logged when it differs. With one display at start the mode rests (the game's split screen, the
  window as the settings make it, no band allocated); a display unplugged in a session ends the
  second window and the band's shape (no camera shaped from the next camera update: split screen on
  the main window); a display plugged in makes the window again and the next two-view play is
  routed. Tests: `R2_COOP_2M_FAKE_DISPLAYS=1` (one display), `R2_COOP_2M_TEST_UNPLUG=<a>,<b>`
  (retraces). VR and 48:9 stay exclusive (logged); nothing built depends on stereo being off, so a
  later "player 1 in the headset, a copy of one eye on monitor 1, player 2 on monitor 2" needs only
  `coop2mMode`'s refusal lifted and the mirror's picture taken from the eye.

## 7. Risks and unknowns, most serious first

1. **The second swap chain in practice.** Read, not run: Aurora's API for it, and that presents of
   all targets run back to back on one thread. Unknown: whether Dawn's D3D12 backend holds two
   borderless swap chains on displays of 119.88 and 60 Hz without one present waiting on the other
   display; what Windows does with two borderless windows of one program (the taskbar coming
   forward over the window that lacks the focus, focus changes, Alt+Tab); whether a window that
   cannot take the focus can still be borderless full screen. **Checked first: stage 0**, a mirror
   of the ordinary game on the second display, on screen, before any co-op code depends on it. Its
   log gives the answer in one run: fps equal to a run without the window, present times of both
   targets under 2 ms, one present per frame each. If it fails and the budget cannot save it, the
   single window over both displays replaces stages 0 and 3 and nothing else.
2. **The present budget per window is unproven.** 0154 has run on the PC, but only for the main
   window; here it is the guarantee that a display cannot stall the other. Stage 0's vsync runs
   (with the budget, and without as the control) are its first test with two windows.
3. **Hidden VR assumptions in the atlas code.** The bridge's atlas paths were written with eyes and
   VR layers present (`s_vrStereo`, the layers' mode, the sight plane, scene tangents taken "from
   the eyes' draws"). Each needs a flat answer. Stages 1 and 2 are headless so these show up in
   dumps before a display is involved.
4. **Frames at the edges of play** (start, pause, player 1's death, cutscene start): a wrong frame
   is now a split screen or a stretched picture on two displays. Stage 4's bursts.
5. **The HUD rules** are proven on few missions (co-op Asteroid Field and Yavin). Versus, on-foot
   and turret HUDs, mission messages and the targeting computer are untested, as in the VR mode.
   The unknown-draw count in the 30 s log line stays the alarm.
6. **Memory and GPU on smaller PCs:** two 4K pictures with MSAA 4x is close to 0.9 GiB of render
   target. Fine on the reference PC; the resolution setting is the answer elsewhere.
7. **Displays coming and going**, and per-display scaling (the windows' sizes must be read in
   pixels, each from its own window).
8. **Out-of-play picture on the second display** is fitted, not redrawn for its shape: thin bars.
   Accepted for the first version.
9. **Carried over:** lower model detail a little sooner, taller glow blur, one sound mix for both.

Questions for the tester:

1. During pause and menus both displays show the same picture, with player 1's view behind the
   pause menu. Acceptable?
2. The F1 menu and toasts appear only on player 1's display. Acceptable?
3. Should versus use the mode too (it would end screen peeking), or co-op only?
4. One field of view setting for both players, or one each?
