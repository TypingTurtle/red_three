# VR: groundwork and plan

Target: a Bigscreen Beyond on SteamVR 1.0 lighthouses, through **OpenXR** with SteamVR as the
runtime. Status: groundwork on the `vr-foundation` branch. **Nothing here has run on a headset.**

## What exists

| Piece | Where | Tested how |
| --- | --- | --- |
| Free look: the scene's 3D draws turned by a yaw and pitch (mouse) | Aurora patch 0042, `freeLookFrame` | by hand, earlier |
| Head pose in the renderer: a full turn (with roll) and position, per eye, with the eye's own frustum | branch `vr-head-pose-unverified`: Aurora patch 0052 (`GX_AURORA_SET_HEAD_POSE`) and the test hooks below | **not verified**: the renderer part compiled on Linux, the game was never run with it (the build did not finish in the session that wrote it) |
| The pose math: OpenXR pose + world scale + eye offset -> the renderer's matrix; field of view -> tangents | `src/runtime/vr/head_pose.h` | `tests/vr_head_pose_test.cpp` (unit test) |
| An eye's frustum as the six GX projection values (`gxPerspective`), both eyes from one pose (`stereoFromHead`) | `src/runtime/vr/head_pose.h` | unit test: the frustum's edges land on the picture's edges, Rebel Strike's own depth terms come back |

How the head drives the cockpit camera: the game sets up its camera as always; the renderer then
applies one more transform to view-space positions of the scene's draws (perspective, centered, not
a render-to-texture pass) - the inverse of the eye's pose relative to the seated head. OpenXR's
axes and GX's view space agree (x right, y up, -z ahead), so a pose in a seated reference space is
used as it comes: looking around looks around the cockpit while the craft flies on, leaning moves
the eye inside it. HUD and menus (orthographic) are not moved.

Test hooks (no headset needed; on `vr-head-pose-unverified` until a run confirms them - the first
check is a picture with and without `R2_HEAD_TEST=20,0,0,0,0,0`: the scene should move left):

```
R2_HEAD_TEST=<yaw>,<pitch>,<roll>,<x>,<y>,<z>   degrees; meters (x right, y up, z back)
R2_EYE_TEST=l|r                                 that eye's offset: half of R2_VR_IPD (default 0.063 m)
R2_EYE_FOV=<left>,<right>,<up>,<down>           the eye's frustum in degrees (left and down negative)
R2_VR_SCALE=<units>                             the game's units in a meter (default 1)
```

## Not done, and not tested

1. **Scale is not calibrated.** `R2_VR_SCALE` is a guess until a known length is measured in the
   game's units (an A-wing is 9.6 m long: its model's length in view space gives the number).
   Wrong scale shows as a cockpit that feels like a toy or a hangar, and as wrong eye separation.
2. **Stereo is one eye at a time.** (An eye's off-center frustum fits GX's own projection
   values, so the bridge can send it where it already rewrites projections - `sendProjection` -
   without a renderer change; only the head's turn and position need Aurora patch 0052.) The renderer can draw either eye's view; it cannot yet draw
   both in a frame. Two ways, in order of preference:
   - *Aurora replays the frame for the second eye*: the frame's draws are recorded before they
     are executed (`lib/gfx/recording.cpp`); the scene draws' projection uniforms are built twice
     and the passes run into two targets. One game frame, two pictures, no change to game timing.
   - *The bridge sends the frame's command stream twice* with the other eye's pose: simpler, but
     render-to-texture passes and copies would run twice and must be made idempotent.
3. **No OpenXR session.** Needed: the loader (FetchContent of OpenXR-SDK), an instance and
   session with the graphics binding of the device Dawn created (Vulkan or D3D12 handles from
   `dawn::native`), swapchain images wrapped as WebGPU textures, the frame loop
   (`xrWaitFrame`/`xrBeginFrame`/`xrLocateViews`/`xrEndFrame`) driving the pose and frustum of
   each eye through `GX_AURORA_SET_HEAD_POSE`. The game runs at 60 Hz; the headset at 75/90: the
   compositor's reprojection covers the difference at first.
4. **Culling.** Measured from captures (the projection the game loads, 16:9): flight has a
   vertical field of view of 40 degrees (p2 = 2.747, near 0.15, far 5000), the AT-ST cockpit 55
   degrees (p2 = 1.921, far 1800). A headset shows about 90 degrees or more vertically, so the
   game draws well under half of what an eye sees even before the head turns. The game culls for its own field of view (`hle_game_glre64.cpp`, ViewportAspect).
   A headset's is wider, and a turned head looks where the game drew nothing: the culling volume
   must be opened for VR (the wide-culling hook is the place) or objects vanish at the edges.
5. **HUD, menus, cutscenes** need a place in the headset: a quad in front of the seat for 2D, the
   letterboxed cutscenes on a screen. Not designed yet.
6. **Chase camera** (the tester's idea): the same pose transform applies - the head then looks around
   from the chase point, like a camera drone behind the craft. It works with no extra code, but
   leaning moves the viewpoint at the craft's scale, so the scale for chase view probably wants
   to be larger (a "model on a table" feel) - a second scale setting once stereo runs.
7. Comfort (the horizon when the craft rolls, cockpit-locked against world-locked) is untested
   and is a design choice.


## Status (November 25, 2026)

- Head pose in the renderer (Aurora patch 0060): verified headless. `R2_HEAD_TEST=25,0,0,0,0,0`
  turns the 3D view 25 degrees; the HUD stays. What the game culled to its own view is missing
  past the old edge, so a headset needs the game's culling widened with the head.
- Both eyes in one frame (Aurora patch 0061, `GX_AURORA_SET_STEREO`): every draw into the scene's
  viewport goes in twice, into the left and right half of the game's picture, the 3D ones through
  each eye's pose and frustum. `R2_STEREO_TEST=<ipd m>[,<units a meter>[,<yaw>]]` turns it on for
  a test, `R2_EYE_FOV=<l>,<r>,<u>,<d>` gives each eye a frustum. Verified headless in Guns of
  Dubrillion: two views side by side with parallax, the HUD in each.
- Copies of the scene: a copy the game takes of the picture holds both eyes side by side, so a 2D
  draw that samples an EFB copy is drawn once over the whole picture (each half lands on its eye)
  instead of split. Verified on the craft-select hangar (doubled before, one view per eye after).
  The cutscene letterbox (copy, blur, stretch to 304 lines) is fine in stereo too: Dubrillion's
  launch cutscene shows one picture per eye (a one-pixel dark seam between them). Still to check:
  the lens flare.
- The gap past the old edge when the head turns is the game's culling after all. Widening only
  the camera update's aspect (one of the two callers) did little; `R2_VR_CULL=<factor>` widens
  both callers' aspects (as wide culling does for widescreen). Dubrillion, head yaw 35 degrees,
  eye frustum -40,40,30,-30: factor 1.8 narrows the gap, 3 fills it but for a sliver at the far
  horizon. A headset will want the factor from its frustum and how far the head may turn; the
  cost is the extra objects drawn.
- The game's units per meter are still a guess (`R2_VR_SCALE`, default 1); measure a known object
  (an X-wing's length) from a frame capture before tuning the eye distance.
- Not started: OpenXR (needs the headset): one swapchain image per eye, or the side-by-side
  target split, submitted with the eyes' poses from xrLocateViews.


## Status (November 28, 2026): OpenXR, world scale, culling

**Nothing in this section has run on a headset.** It builds on Linux; the Windows (D3D12) code
was type-checked with clang against MinGW-w64's headers and Dawn's `D3D12Backend.h`, never
compiled with MSVC nor run. Test steps for the tester: [EXPERIMENTAL.md](EXPERIMENTAL.md), "Trying it".

### OpenXR (`src/runtime/vr/openxr.cpp`, Aurora patch 0076)

- On with `vr=1` in settings.ini or `R2_VR=1` (`R2_VR=0` forces it off). Off by default.
- The loader is loaded at run time (`openxr_loader.dll`, `libopenxr_loader.so.1`): no link
  dependency, and the game starts as always without it. Headers: the official ones*, in
  `extern/openxr`.
- Before the renderer starts: instance with `XR_KHR_D3D12_enable`, the headset
  (`xrGetSystem`, head-mounted), `xrGetD3D12GraphicsRequirementsKHR`. Its adapter LUID goes to
  Aurora (`aurora::vr::hooks()`), which asks Dawn for that adapter
  (`dawn::native::d3d::RequestAdapterOptionsLUID`) on D3D12, with the features
  `SharedTextureMemoryD3D12Resource` and `SharedFenceDXGISharedHandle`.
- After: the session on Dawn's own `ID3D12Device` and `ID3D12CommandQueue`
  (`dawn::native::d3d12::GetD3D12Device` / `GetD3D12CommandQueue`: Dawn exposes both), the
  `LOCAL` (seated) reference space.
- Each frame, game thread (`gx_bridge.cpp` `vrFrame`, right after the frame begins): events,
  `xrWaitFrame`, `xrBeginFrame`, `xrLocateViews`; both eyes' poses and frustums go to
  `GX_AURORA_SET_STEREO` in place of `R2_STEREO_TEST` / `R2_EYE_FOV`. The headset's IPD comes
  with the eye poses; meters become game units by the world scale.
- Render thread (Aurora's end-of-frame hook): each half of the presented picture (the XFB: left
  eye left, checked in a stereo capture) is copied by Dawn into a staging texture of our own (a
  D3D12 resource imported as shared texture memory); after Dawn's submit, a D3D12 command list
  on Dawn's queue copies it into the eye's swapchain image (`RENDER_TARGET` -> `COPY_DEST` and
  back, as OpenXR wants); `xrEndFrame` with one projection layer carrying the poses the frame
  was drawn with (the compositor reprojects the rest). Swapchains are the picture's half size,
  sRGB format when offered (the picture's bytes are gamma-encoded).
- Why a copy path and not the swapchain images in Dawn directly: SteamVR's D3D12 images are
  typeless resources and must stay in `RENDER_TARGET` between frames; Dawn's shared texture
  memory needs a typed format and owns the states. The extra copy is small.
- Linux: Dawn exposes the `VkInstance` but not the `VkPhysicalDevice` / `VkDevice` /
  queue that `XR_KHR_vulkan_enable2` needs: logged, the game runs in its window.
- Pacing: the game thread waits (at most 100 ms) for the previous headset frame to end before
  `xrWaitFrame`; the game stays at its 60 Hz and the headset's compositor reprojects to 75/90.
- Every failure logs a `vr` line and leaves the normal window; a lost session switches the
  stereo off again.

### World scale

Measured from the opening scene (`R2_GX_DUMP=t30`, frame 1073, Luke dancing alone): the draws'
positions (s16, 14 fraction bits) through their position matrices into view space. Luke's
soles are at y = -1.29 and the top of his head at y = 0.47 at a depth of about 3.8: **1.76 game
units**. Mark Hamill is 1.75 m, so **one game unit is about one meter** (1.0, `vr::kUnitsPerMetre`).
The flight camera's near plane of 0.15 (15 cm) fits. Not yet cross-checked on a craft (an
X-wing is 12.5 m); a craft modelled at another scale than the people would show as a cockpit
that feels too small or too big: `vr_scale=<units a meter>` (settings.ini) or `R2_VR_SCALE`
overrides.

### Culling

With a session running, `vr::reach` takes both eyes' frustums as the headset reports them
(turned with the head) and gives the largest sideways and up/down tangent the game's culling
must cover; held for a second after a turn so its edge does not pop. The game's camera aspects
(both ViewportAspect callers) widen by that over the flight camera's horizontal tangent (aspect x
0.364), capped at 4 (`R2_VR_CULL_MAX`; a factor of 3 closed the gap at a 35-degree turn in the
stereo tests), and the culling volume opens vertically for a head looking up or down (scene
cameras only). `R2_VR_CULL=<factor>` still forces a factor (tests without a headset).

### Still to do

- HUD on a panel in front of the seat and cutscenes on a screen (step 4 of the plan): done
  November 29, below.
- A run on the headset, and then: comfort, the frame pacing, a chase-camera scale.


## Status (November 29, 2026): the HUD on a panel, cutscenes and menus on a screen

**The OpenXR part of this has not run on a headset.** The layers in the eyes were checked headless
(the stereo preview, `R2_STEREO_TEST`); the screen's quad layer for the headset was type-checked
for Windows (clang, MinGW-w64 headers, Dawn's `D3D12Backend.h`), never compiled with MSVC nor run.
Test steps for the tester: [EXPERIMENTAL.md](EXPERIMENTAL.md), "Trying the HUD panel and the screen".
Everything here is on only while both eyes are drawn (a headset's session, or `R2_STEREO_TEST`);
with VR off nothing of it is sent to the renderer.

### Three places for the game's 2D

All three are fixed to the seat (the seated space, `LOCAL` in OpenXR): turning the head looks
away from them, as from the cockpit. Each eye sees them through its own pose and frustum, so they
have the parallax of their distance (Aurora patch 0078, `GX_AURORA_SET_VR_LAYERS`):

| Layer | What goes there | Where (default) |
| --- | --- | --- |
| HUD panel | the HUD: what `hle_HudPanels` and `hle_HudElementDraw` bracket (Aurora's HUD 2D, 0072/0073), the HUD's own 3D (the radar's contents, the figure: perspective draws inside `hle_HudPanels`), and the game's other laid-out 2D ("not HUD" 2D, 0077: text) | 1.5 m ahead, 1 m wide, the picture's shape |
| sight plane | 2D the game places where its camera puts a point: the aim reticles (`hle_HudElementDraw`'s projected 2D), screen-position sprites (engine glows), projected sprites, screen-space 2D (the flight reticle, the targeting computer's markings) | 60 m ahead, spanning the game's own field of view |
| the eye | 2D covering the whole picture (fades, flashes, the damage tint) stays over the whole eye; 2D that samples a copy of the scene is drawn once over both eyes, as before | - |

The sight plane spans exactly the game's own field of view (taken from the scene's projection,
widescreen included), so a reticle lands on the direction of what it marks, from the center of
the head; at 60 m the difference between the eyes is under a pixel. On the panel the HUD keeps
its 4:3 layout (and its widescreen layout and HUD edges) at the panel's size.

How it is drawn: the draw's clip space (x and y over w: -1..1 across the game's picture) is laid
onto the layer's rectangle in the seated head's view space, then taken through the eye's pose and
frustum - one 4x4 matrix in place of the draw's projection (`vr_layer_projection`, shader_info.cpp).
The draw's own depth is kept (scaled by the layer's distance: at a pixel all draws on a layer get
the same factor, so their order stays). Blending, textures and the game's draw order are
untouched, which is why the HUD is drawn into each eye rather than into a texture of its own: the
HUD's additive glows, its blended panels and its pieces that read the frame would each need their
alpha reworked to come out right on a transparent layer.

### The screen: cutscenes, movies, menus, the pause screen

When the game is not in play, nothing is drawn twice: the game draws its normal picture, and at the
end of the frame (Aurora's `gfx/vr_screen.cpp`) that picture - the XFB as the game composed it - is
kept aside and the XFB is redrawn as each eye sees a flat screen showing it (3 m ahead, 3 m wide,
black around it). The screen has the picture's shape as the window shows it - the aspect
setting's, or the window's with "match the window" (sent with the layers) - not the XFB's own
size (a letterboxed cinematic's XFB is 304 lines, which the presentation stretches). The window and the stereo preview show that; a headset gets
the kept picture as an `XrCompositionLayerQuad` instead (below).

The pause screen draws its frozen background from a copy of the last frame in play, which was
drawn for two eyes side by side: shown as it is, the screen had two half-width pictures behind the
menu. A copy made while the frame was drawn for two eyes is marked (`CopyTextureRef::stereo`), and
on the screen a draw that fills the picture from such a copy shows only its left eye, over the
whole picture (`vrLeftEyeCopy`: x' = 2x + 1 in its projection).

In play: the HUD panels' flag is set (`hudEdgesFrame`: off in the front end, whose menus draw
pieces through the same function) and the HUD's pieces were drawn within the last 20 frames (they
stop when the game pauses, while the flag stays set), and no cinematic is shown (letterboxed, a
movie, a real-time cutscene: the hold-to-skip's own tests). Anything else is the screen. From play
to the screen takes 20 frames without HUD pieces (a death, a moment in the targeting computer
does not flip it); back to play is at once.

### OpenXR (untested)

- Play frames: one projection layer, as before; the HUD and reticles are already in the eye
  images at their depths (the compositor's reprojection moves them with the rest).
- Screen frames: no projection layer; one `XrCompositionLayerQuad` in the `LOCAL` space at
  (0, `R2_VR_SCREEN_Y`, -`R2_VR_SCREEN_DIST`), `R2_VR_SCREEN_SIZE` wide, the picture's shape,
  both eyes, from a third swapchain the size of the game's picture (the copy path of the eyes:
  Dawn copies into a staging texture of ours, D3D12 copies that into the swapchain image). The
  compositor samples it once, so the screen is sharper than a screen drawn into the eye images.
- Seat-locked was picked over head-locked for both: the HUD stays in front of the cockpit and the
  reticles over their targets when the head turns; a head-locked HUD would follow the head into
  the corners of the view.
- The HUD as a quad layer of its own (sharper text) is not done: it needs the HUD drawn into a
  texture of its own (see above).

### Twice the uniforms

Stereo draws most draws twice, each with its own uniforms, and Guns of Dubrillion's asteroid
field (~8,000 draws a frame) filled Aurora's 48 MiB uniform buffer: the frame's last ~800 draws
were dropped - the player's craft and the whole HUD (`frame buffers full` in the log). With VR
asked for (`vr=1`, `R2_VR=1`) or `R2_STEREO_TEST`, the uniform buffer is 96 MiB
(`aurora::vr::hooks().largeFrames`, fixed at start; about 290 MB more memory with the staging
copies). Otherwise it stays 48 MiB.

A HUD piece drawn from a small render-to-texture copy (the radar's background) is drawn in each
eye on the panel; before, a 2D draw sampling any copy was drawn once over both eyes (right for a
copy of the scene, which holds both eyes, but not for the radar's own texture).

### Settings (environment, read once; `vr/layers.h`)

```
R2_VR_HUD_DIST=<m>      the HUD panel's distance (1.5)        R2_VR_HUD_SIZE=<m>     its width (1.0)
R2_VR_HUD_Y=<m>         the panel's height, up from the eyes (0)
R2_VR_SIGHT_DIST=<m>    the sight plane's distance (60)
R2_VR_SCREEN_DIST=<m>   the screen's distance (3.0)           R2_VR_SCREEN_SIZE=<m>  its width (3.0)
R2_VR_SCREEN_Y=<m>      the screen's height (0)
R2_VR_SCREEN=0          never the screen (cutscenes and menus in stereo, as before); 1 always
R2_VR_LAYERS=0          none of it: the 2D over each whole eye as before (A/B)
R2_VR_LAYER_NEAR=1      nothing on a layer is cut by the near plane when the eye does not face it squarely
                        (Aurora 0150: the turret reticle drawn as half a ring; off unless set)
R2_VR_VIEW_DUMP=1       (tests) with each frame dump, the picture the headset's eye images are cut
                        from (gx_frame_<n>_vr.png): with the screen, only this one shows it
```

### Checked headless

Linux build, software GPU, 16:9, the tester's memory card, `R2_STEREO_TEST=0.063,1
R2_EYE_FOV=-45,45,48,-48 R2_VR_VIEW_DUMP=1` (each eye 256 pixels wide in these captures, so a
tangent of 1 is 128 pixels: the panel at 1.5 m should be 0.063 / 1.5 x 128 = 5.4 pixels apart
between the eyes, the screen at 3 m 2.7, the sight plane at 60 m 0.1):

| Where | Result |
| --- | --- |
| Guns of Dubrillion, flying (from a save state, the same frame both ways) | HUD on the panel in each eye, shifted -5.3 and -5.2 pixels between the eyes (radar ring, D-pad: crossed, in front); with `R2_VR_LAYERS=0` the same pieces sit at the eye's corners with 0.0 pixels (the old way: at screen depth). Aim bracket on the sight plane: no measurable shift. The scene stays in stereo. The engine glows now sit on the engines (with the eye's frustum they had landed below the craft) |
| Battlefield Hoth on foot (an indoor part, the tester's card) | HUD on the panel, -5.7 and -5.0 pixels; scene in stereo |
| Dubrillion's launch cutscene (letterboxed) | the game's picture on the screen, the same in both eyes, its edges 2 pixels apart (crossed) |
| the pause screen (START in flight and on foot), the front end (its hangar cinematic) | on the screen; `VR layers: screen` 20 frames after the HUD stops. The pause screen's background shows one eye's view (before the left-eye fix: both eyes side by side behind the menu) |
| VR off | frames of the unmodified experimental build and this one compared pixel for pixel: identical (13 of 13 pictures: the launch cutscene, two frames in flight, the pause screen - each the picture, its EFB and its screen-shaped copy; Guns of Dubrillion from boot with the tester's card, 16:9) |

Before the uniform buffer was doubled, the asteroid field dropped the HUD and the player's craft
in stereo (`frame buffers full`); the same frame now draws everything.

### Not done, known limits

- The HUD panel sits at 1.5 m while the cockpit's dashboard is closer: drawn over it, the HUD can
  look as if it were behind the dashboard yet in front of it (a depth conflict). Try
  `R2_VR_HUD_DIST=0.8`; the panel's size scales with it in the view only if `R2_VR_HUD_SIZE`
  does too.
- HUD 3D drawn into a small viewport (not stereo: under 400 pixels wide) stays where it was;
  none was seen in the flight and on-foot checks.
- Rogue Leader (GSWE64): no play detection; its 2D all goes on the sight plane and there is no
  screen.

## Status (November 29, 2026, evening): the tester's first headset session

SteamVR 2.18, Bigscreen headset on lighthouses, ~15 minutes of Guns of Dubrillion (the log of
16:13:02). It ran: the session started, both eyes and the screen layer reached the headset. The tester:
"the cockpit view rendered far too low", "lots of graphical errors, but it did run", and it
crashed 15 minutes in. This section: the seat (the first), the crash (below).

### The seat: recentering, eye height

The game's camera is the seated head: the eyes are placed by their poses in a space whose origin
is the head where the player sits, looking ahead (`viewFromHead`, 1 game unit a meter). That
space was OpenXR's `LOCAL` as the runtime has it, and SteamVR's `LOCAL` is its "seated zero pose",
which need not be at the head at all: unless it was reset in SteamVR it is often at the room's
floor, or wherever it was last set. The eyes then sat as far from the game's camera as the head
was from that origin - a head 1.2 m above it sees the cockpit 1.2 m below - and the HUD panel and
the screen, fixed to `LOCAL`, sat as low. (The first log has no head position in it, so how far
off it was is not known; the new log line below gives it.) A yaw between `LOCAL` and the way the
player faces also widened the culling for a head looking straight ahead (the reach is measured
from the seat's ahead).

So the seat is now our own (`vr/openxr.cpp`, "the seat"): a reference space made from `LOCAL`
with its origin at the head - its position and its turn about the vertical (yaw), not its pitch
or roll (`seatOf`, `vr/head_pose.h`, unit-tested) - lowered by the eye height. The eyes, the HUD
panel and the screen's quad layer all use it (each frame carries the space its views were located
in, so a recentering mid-frame does not mix two). It is set:

- once by itself, when the session first gets the headset's focus (`XR_SESSION_STATE_FOCUSED`);
- on the hotkey **VR: reset seated position** (Settings > Controls > HOTKEYS, remappable like the
  others; default Back + left stick click, F3), at the next frame.

The head is located with `xrLocateSpace` of a `VIEW` space in `LOCAL`; while it is not tracked the
recentering waits for it. Logged:
`seated position set (the session got the headset's focus): the head at x, y, z m in LOCAL (its
origin d m below the head), facing a degrees; eye height +0 cm` - the first real numbers of where
SteamVR's `LOCAL` is.

**Eye height** (Settings > Controls > VR, shown when VR is asked for; `vr_eye_height=<cm>`,
-100..100; `R2_VR_SEAT_Y=<m>` overrides): the seat's origin moves down by it, so the eyes sit that
much above the game's camera; the HUD panel and the screen stay with the seat. A change applies
at once (the seated space is made again).

Not done: the recentering of SteamVR's own (its dashboard's "reset seated position") moves
`LOCAL` itself; ours is on top of it, so either works, but after SteamVR's the seat moves with
`LOCAL` until the hotkey sets it again. Untested on a headset: all of this (type-checked for
Windows, the math unit-tested).

### The crash 15 minutes in: the terrain's span arrays

The log ends with `FATAL: guest read of unmapped address 116B9224` at 0x7F35E1A8's callee
(guest stack 7F35E1A8 < 7F35F85C < 7F3A8724 ...), after 5,300 `widened camera aspect` lines up to
5.69 (the game's 1.422 times the cap of 4). The faulting read is `lfs f12,4(r30)` in 0x7F35E308,
the first cell record of a cell type (r8 = 1) whose records pointer came out as garbage: the type
index (the low 5 bits of a byte from the tile map) pointed past the terrain's type tables, so the
byte was read from outside the map. The cell walk (0x7F35DEF0, called for each terrain view by
0x7F35F804) walks the rows its view's span array holds - and that array overflows with the
headset's culling:

- TerrainSetup (0x7F35CCE4; the "tmap" terrain at r13-0x6B0C, its 596-byte views at r13-0x6B10)
  lays out one block: the views, then per view its span array (4 bytes a grid row) and its
  visible-cell bit sets, then the terrain's other tables. The rows' room (view +0xCC) comes from
  TerrainRows (0x7F20C4CC): the footprint of a view 62.5 degrees to each side (the constant at
  0x7F687CA8, tangent 1.921) out to the view distance D: max(D sqrt(1 + T^2), 2 T D) / cell + 2.
- Every frame TerrainSpans (0x7F35D950) writes one (left, right) pair per grid row the view's real
  footprint covers (+0xC8 = rows - 1), with no bound: the same as Rogue Leader's terrain span
  array (hle_game_gswe64.cpp).
- The display's widening fits (16:9: a tangent of about 0.7 sideways). The headset's does not:
  sideways up to 4 x 1.422 x 0.364 = 2.07 and up and down 4 x 0.364 = 1.46; a turned, tilted
  head's far corners then reach up to 2 sqrt(2.07^2 + 1.46^2) D = 5.1 D across, against the room's
  3.84 D. The pairs run on into the bit sets and the next view's spans.

Fix (`terrainRoom`, hle_game_glre64.cpp; no hook change): with VR asked for (or the VR culling
tests), the constant becomes the widest footprint the culling can reach before a mission lays its
terrain out - sideways the cap (`R2_VR_CULL_MAX`, or `R2_VR_CULL` if larger) x 1.9 x 0.364, up and
down 4 x 0.364, 10% more: a tangent of 3.44 (73.8 degrees) at the default cap, 1.8x the rows (a few
KB a mission). The same function sizes the two other terrain kinds' rows (0x7F3582FC,
0x7F3619EC), which get the room too. Off without VR (nothing changes for the window);
on the line merged onto 0.3.2 (whose span tables are already 8x) it is opt-in: `R2_VR_TERRAIN_ROOM=1`
turns it on (re-check `headCullNow`'s 0.9 x tan clamp in the headset). A mission already laid out (a save state from before) keeps
its old room. The log says `VR: terrain rows laid out for a view 73.8 degrees to each side`, and
`terrain spans: view i covers n of its m rows` each time the most grows, `OVERFLOW` if a view ever
writes past its room. The cull cap is left at 4.

Found from the code (the faulting function's registers in the log, the generated code); a
headless run in a tile map mission with the headset's widening (`R2_VR_REACH_TEST=5.67,5.67`) was
queued but had not run when this was written.

### The "graphical errors"

Not described yet, but the log shows one big cause: `frame buffers full: ... draws dropped`, up to
21,000 draws a frame in Guns of Dubrillion's second part (10,000-14,000 draws a frame, the uniform
buffer at its 96 MiB): with both eyes and the culling widened 2.4-4x sideways and 3.3-4x up and
down, whole parts of the scene were dropped from frames. The seat should help (a yaw between
SteamVR's LOCAL and the player also widened the culling looking straight ahead); a lower
`R2_VR_CULL_MAX` (2.5, 3) trades edges for draws.

### Deaths stay in 3D

The tester: the death scenes switched to the flat screen. Play was told from the HUD's pieces (drawn
within the last 20 frames), and a death - the camera watching the craft go down - draws no HUD.
Now play also holds while the frame draws the scene in 3D (8 or more perspective draws into a
full-size viewport, not the HUD's own 3D; `vrHudDraw`, gx_bridge.cpp): the pause screen draws only
a flat copy of the last frame and its menu, so it still goes to the screen, and so do the front
end (the HUD's panels off) and the cinematics (letterboxed, movies, real-time cutscenes: as
before). With no HUD drawn the panel simply has nothing on it. The log's `VR layers` lines now
give the frames since the last 3D scene and its draw count.

\* The OpenXR headers are copied unchanged from the Khronos OpenXR SDK
(https://github.com/KhronosGroup/OpenXR-SDK), Apache-2.0.

## Status (November 29, 2026, night): the tester's second headset session

The log of 18:02:43 (built before the seat and terrain fixes above), seven F10 pictures. The tester: "Tried
to show view looking left and view looking right. Probably need to cull based on where the headset
looks instead of the normal way to do it. Tried to show the HUD, which is too small, and also
probably needs to be centered on the head in follow. The cockpit just slips into a 2D image after
it tries to render for a bit." In his pictures looking sideways over Yavin's jungle (3259, 3323)
the ground and sky end in large black areas: where the game's own camera culled.

### "The cockpit slips into a 2D image"

Not the VR screen: in that log the layers stayed in play the whole time the cockpit was flown (88 to
190 s; the switches to the screen were the launch and mid-mission cinematics, and at 370.9 s the
pause right after the controller reconnected, which is the screen as it should be). The play
detection added since (a frame drawing the scene in 3D stays in play, `vrHudDraw`) holds for the
cockpit too: its frames draw hundreds of full-size perspective draws, the test needs 8.

What the log does show is the load: from the start of flight 10,000-12,500 draws a frame (the culling
widened 4x sideways and up to 4x up and down for a turned head), 19-23 frames a second, the game
thread 100% busy. A headset given no new picture in time keeps showing its last one, turned with the
head by the compositor's reprojection: a flat picture that lags the head, which is most likely the
"2D image". The fix is fewer draws (culling where the head looks, below). So the next log can tell,
every 30 s the `vr` lines now count the frames that reached the headset with a picture, without one,
dropped (the game began the next before the renderer finished it), and the waits for the renderer
past 100 ms.

### The HUD panel follows the head, and is bigger

The tester: the HUD is too small (1 m wide at 1.5 m: 37 degrees) "and also probably needs to be centered on
the head in follow". Now (`vr/layers.h`, `vrLayersFrame` in gx_bridge.cpp, Aurora patch 0079):

- **Follow** (the default): the panel is placed in front of the head and stays where it is while the
  head looks around within 20 degrees of it; once the head looks further away, it eases back in
  front of it (a time constant of a quarter second; it stops within 2 degrees), yaw and pitch (pitch
  held within 60 degrees). It turns to face the head, so it is never seen at a slant. When play
  starts (after a cutscene or the pause screen) it is put in front of the head at once.
  (`vr::LazyFollow`, head_pose.h, unit-tested.) **Fixed to the seat**: as before.
- **The real reason it was small**: the panel took its shape from the game's camera (the scene's
  field of view, `vrGameTanX` / `vrGameTanY`), and with a headset that camera is widened for the
  culling - 3 to 4 times sideways in the tester's log (`widened camera aspect` 4.4-5.7 against the
  display's 1.42). The HUD is laid out over the picture as shown, so it covered a quarter to a third
  of the panel's width and was squeezed flat as well: a strip about 30 cm wide in a 1 m panel. The
  panel now has the shape of the picture as shown (the aspect setting's, or the window's: the value
  the screen already used). Headless, Hoth on foot, before: the radar, the figure and the ammo
  squeezed into a thin line across the middle of the panel; after: the HUD's layout at its shape.
- **Bigger** as well: 1.6 m wide at 1.5 m by default (56 degrees, against 37).
- Settings > Controls > VR: **HUD follows your head** (on), **HUD size** (50-400 cm wide, 160),
  **HUD distance** (50-500 cm, 150); `vr_hud_follow`, `vr_hud_size`, `vr_hud_dist` in settings.ini.
  The environment still overrides: `R2_VR_HUD_FOLLOW=0|1`, `R2_VR_HUD_SIZE=<m>`,
  `R2_VR_HUD_DIST=<m>`, and `R2_VR_HUD_DEADZONE=<degrees>` (20).
- The reticles, engine glows and other projected 2D stay on the sight plane (60 m ahead, the
  game's own field of view): they sit over what they mark, wherever the head looks.

How: `GX_AURORA_SET_VR_LAYERS` carries the panel's yaw and pitch (two more floats); the panel's
rectangle in `vr_layer_projection` is laid along its turned axes instead of the seat's. The log says
`HUD panel follows the head (head a, b degrees; panel c, d)` and `HUD panel settled` (the first 40
times).

### Culling where the head looks

The tester: "Probably need to cull based on where the headset looks instead of the normal way to do it."
The culling so far widened the game's volume symmetrically about the seat's ahead, as far as the
eyes reached from there (`vr::reach`), capped at 4x: a head turned 60 degrees reaches past the cap,
so the ground ended in black where it looked (his 3259 and 3323), while everything on the other side
was drawn for nothing.

**What it does now** (`hle_CullingVolume`, hle_game_glre64.cpp; `vr::cullView`, head_pose.h): the
game's culling camera turns with the head. The camera update (0x7F3AA460) keeps a copy of the
camera for the culling (+0x1B4, the 3x4 turn and place, copied from +0x184 unless the culling is
held, +0x3F4); the culling volume (0x7F3AA824) builds its corners and planes from that copy into
+0x2C8 on, and those are what the object culling and the terrain (TerrainSpans, through
0x7F35FA50 with camera+0x2C8) test against. For the call to the culling volume alone, the copy is
turned by the head (relative to the seat) and put back right after; the volume is made just wide
enough for both eyes around that direction (the camera's tangents, +0x6C / +0x70, opened for the
call and put back).

- Aimed at the middle of what the eyes see together, not at the head's ahead: a headset's
  frustums reach further down than up (the tester's: 38 up, 50 down), and the game's volume is
  symmetric, so aiming it 6 degrees lower keeps it narrower.
- A margin for the head's movement: the culling runs a frame or two before the eyes the frame is
  drawn with are known; 3 degrees plus how far the head turns in 50 ms, at most 15 degrees more.
- Held within the room the terrain's span arrays were laid out for (the TerrainRows angle above:
  62.5 degrees for a mission laid out without VR, 73.8 with it): a 60-degree turn in one frame
  asked for a volume so wide that the spans ran past their arrays (from a save state, whose room
  is the game's: Aurora's `fifo::write_data: buffer size overflow`). Logged as `volume held to`.
- Only in play: a cutscene, menu or pause on the VR screen is the game's own picture, culled for
  the game's own camera (and widened as before).
- `R2_VR_HEAD_CULL=0`: the symmetric widening as before (A/B). The terrain room is now also made
  for `R2_STEREO_TEST` runs.

**Why not turn the game's whole camera with the head**, which would also build its view, LOD and
sky for the gaze: the game's camera matrices are read all over (+0x1E4, the view, in well over a hundred places;
the culling copy's view +0x214 by the material setup's texture projections, shadows and light maps
among them), aiming, the HUD's projected markers and most likely lens flares and the sound listener go by it, and
the renderer would then have to take the head's turn back out of every 3D draw and the sight
plane. Turning only what the culling reads changes nothing the game draws or aims with; the only
thing that follows the head is what gets culled. (The level of detail goes by distance, and the
sky is not culled away in these tests.)

**Checked headless** (Battlefield Hoth on foot - a mission over terrain - from a save state, the
stereo test with frustums -48..48 sideways, 40 up, 50 down, the head turned at 4 s; the same frames
both ways; pictures in `/tmp/inv-vr3-out/`):

| Head | Culling where the head looks | Symmetric (before) |
| --- | --- | --- |
| ahead | 8,914 draws | 9,131 draws |
| 60 degrees right | 8,339 draws (frame 549); the snowfield and hills fill the right eye's edge | 9,622 draws; the ground ends in a pale gap where the head looks, past the 4x cap |
| 60 degrees left, 35 up | 7,171 draws (25% fewer); the hillside and the snowfield fill the view | 9,622 draws; the ground missing from the left half of the view, the hill cut off |

The log: `culling where the head looks: camera 7E005508 turned 60 degrees right, 5 down; volume
1.34 x 1.11`. On foot the count does not fall much: most of Hoth's draws are near the player
whichever way the head looks. In flight (the tester's 10-12.5k draws over Yavin, the culling widened 3-4x
both ways) the volume is now about 1.9x the game's own sideways and 3x up and down instead of 4x by
4x, around the gaze. Aiming is untouched by construction (the game's camera is not changed; the
reticles in the pictures sit where they did). Not tested: in flight, and on a headset.

## Status (November 30, 2026): the tester's third headset session

The log of 23:14:17 (the build of 22:39), a 7.5-minute recording. The tester: "Seat and height worked
better, F3 worked to reset. The death scene was still in 2D. The culling was better, but still needs
to be improved. The HUD looks better. The targeting computer should also follow the head POV so you
can scan with it." Later: the culling "looked the worst if I looked over my shoulder far left or far
right, missing items at that point." **None of the changes below has run on a headset**; they were
checked headless (the stereo test, Guns of Dubrillion) and the Windows code type-checked.

### In-engine cutscenes in 3D

**Cause.** Every death camera and scripted camera in a mission is a letterboxed cinematic: the VI
scans out 304 lines (`VI scans out 304 lines` in the log, 2,000-5,000 draws a frame). The play
detection sent any cinematic shown (`cinematicShown`: letterboxed, a movie, a real-time cutscene) to
the flat screen, so the deaths went flat even though they are drawn in 3D like play. The tester's frame 74
(on foot in the hangar, the HUD's figure and radar still drawn) is one of these too: 3.3 s of a
304-line picture right after the HUD's pieces (2306.0-2309.3 s in the log), not the targeting
computer's own drawing.

**Now** (`vrLayersFrame`, gx_bridge.cpp; `movieShown`, hle_game_glre64.cpp): a cinematic in a mission
(the HUD's panels on) that draws the scene in 3D (8 or more full-size perspective draws, in this
frame or within the last two) stays in the eyes - stereo, turned with the head, culled where the head
looks - with the setting **In-engine cutscenes: 3D** (the default). The letterbox is the VI showing
fewer lines; the eye images are cut from the picture the game drew (512 x 264 stretched to 304
lines), so there are no bars in them: the eyes' frustums fill the picture as in play. Still on the
screen: movies (pre-rendered: their frames are one textured quad, `movie playing` in the log), the
front end (the HUD's panels off: its hangar and the opening scene), briefings and results, the pause
screen. The log says `VR layers: in-engine cutscene in 3D (HUD panel as in play)` and, as a cutscene
starts, `culling where the head looks (in-engine cutscene): ...`.

Settings > Controls > VR: **In-engine cutscenes: 3D / FLAT SCREEN** (`vr_cutscenes_3d=1|0` in
settings.ini; `R2_VR_CUTSCENES=3d|flat` overrides).

Checked headless (Guns of Dubrillion from boot, head turned 60 degrees right and 10 up before the
launch cutscene): `VR layers: in-engine cutscene in 3D`, the culling turned with the head during it
(`culling where the head looks (in-engine cutscene): camera 7E005508 turned 60 degrees right, 5
up`), the cutscene's picture in each eye with parallax, no bars (gx_frame_3263_vr.png). The deaths
themselves were not reproduced headless; they are the same 304-line cinematics in the log.

### The targeting computer follows the head

**Cause.** The targeting computer's view is one 2D quad (`paletteFrameCopyDraw`): its texture
coordinates are its own screen positions (s = (x + 1) / 2, t = (1 - y) / 2), and it reads the frame's
alpha copy through two palettes (the tint, the targets' highlight). In stereo that copy holds both
eyes side by side, and a 2D draw sampling a copy was drawn once over the whole picture, so the
tinted rectangle sat across the middle of the two eyes: the right side of the left eye's view, the
left side of the right eye's (Dubrillion's gunship headless, gx_frame_429: draw #8759, x -0.30..0.33,
y -0.85..0.85, three texture coordinates from TEX0 through texture matrices 0078 / 0084 and the
identity). It did not go to the flat screen (the log of the tester's first targeting computer use, 277 s,
stays in play).

**Now** (`vrTargetingDraw`, gx_bridge.cpp; Aurora patch 0081, `GX_AURORA_SET_VR_EYE_ONLY`): the quad
is drawn once for each eye, into that eye alone, as 2D over the eye: **head-locked**, the same
rectangle of each eye's view wherever the head looks. Its texture coordinates are moved onto that
eye's half of the copy, so it shows that eye's own scene, tinted, its targets highlighted: scanning
with it works by looking around. The game projects the rectangle's corners with its own camera, which
VR widens for the culling (2.07 times sideways in the gunship), so the rectangle is widened back by as
much and covers the share of the view it has on the TV (`R2_VR_TC_SCALE=<k>` sets the factor,
`R2_VR_TC=0` draws it as before). How: for eye e and widening k, s' = 0.5 k s + 0.5 e + 0.25 (1 - k),
through texture matrices of ours (slots 7-9, the coordinates' matrix indices pointed at them, all put
back after the draw), each the game's matrix (with the highlight's shift) or the identity times that
map; the projection's x scaled by k. The targeting computer's markings and brackets stay on the sight
plane, over what they mark. The log says `targeting computer: drawn in each eye, head-locked (3
texture coordinates onto the eye's half of the copy; widened 2.07x)`.

Checked headless (Dubrillion's gunship, Y held, head turned 30 degrees right and 10 down): the tinted
rectangle in the same place in each eye, each showing its own eye's cockpit continuing under it
(before: one rectangle straddling the two eyes). Not checked: the on-foot binoculars (the same quad;
in VR their zoom is lost anyway, the eyes' frustums replace the game's field of view) and a target
highlighted under the tint.

### Culling

What remained, from the log and the tester's words:

- **Over the shoulder (90-150 degrees).** Reproduced headless in Dubrillion (the stereo test's head
  turned 90 and 150 degrees right) and compared with a reference that culls next to nothing
  (`R2_VR_CULL_ALL=<units>`, tests: the volume's apex moved that far back along the turned view, its
  sides opened to 56 degrees: 10,000 draws against 4,000-5,400): the platform, the craft, the
  structures, the reticles are all there either way; the only difference is a strip of the distant
  cloud layer at the horizon (about 4,000 of 170,000 pixels). The turn itself works at any angle (a
  full rotation of the culling copy; the terrain's rows have room for any direction, the footprint's
  size does not change with the turn). Moving the volume's far distance (+0x98) changed nothing, so
  that strip is not a far-plane cut; it is most likely large flat pieces whose centers fall outside
  the volume's sides near the camera. Not fixed; the reference knob stays for the next look. What
  the headless test cannot show: a head turned fast, a frame late (below), and the game's own target
  markers, which it draws only for targets in its own camera's view.
- **Pop-in when turning fast.** The game culls in its camera update, before the frame's first draw
  - before that frame's eyes are located: the culling works from the eyes of the frame before, one
  game frame old (28 ms at the tester's 35 frames a second). The volume is now aimed ahead, where the head
  will be (`vr/openxr.cpp`, `noteCull`): the head's turn over the last frame, smoothed, times the time
  to the next (at most 20 degrees), and widened by 3 degrees plus half that lead (a turn that starts
  or stops), at most 15; after a fast turn the margin shrinks back over a quarter second.
  `R2_VR_CULL_LEAD=<frames>` (1) scales the lead, 0 goes back to the symmetric margin. Unit-tested
  (`scaledTurn`); the log's culling line gives `degrees ahead of the head, margin`.
- **Too wide in the cockpits and on foot.** The camera's aspect was widened by the eyes' width over
  the flight camera's vertical tangent (0.364), but cockpits are taller (Dubrillion's gunship 0.52):
  their volume came out 1.4 times wider than the eyes need (the log's `the camera's own 0.87` then
  wider). The widening now uses the camera's own tangent, and the culling volume is set to exactly the
  eyes' width (narrower too). Headless at 90 degrees: 5,398 draws against 5,411.
- **The draw counts.** 12-13k draws a frame on the Death Star (19 fps, the game thread 100% busy)
  are both eyes (stereo draws each 3D draw twice) of a volume about 108 by 96 degrees around the gaze
  against the game's 70 by 40: inherent to the headset's field of view; the culling is not wider than
  the eyes' frustums plus the margin. Left as is.
- The log: `widened camera aspect` was logged each time the aspect changed (28,000 lines in this
  log); now at most 4 a second, with how many were left out.

### Files, settings

`gfx/gx_bridge.cpp` (`vrLayersFrame`, `vrTargetingDraw`), `hle_game_glre64.cpp` (`movieShown`, the
culling's width and log, `R2_VR_CULL_ALL`), `vr/openxr.cpp` (`noteCull`), `vr/head_pose.h`
(`scaledTurn`, `turnAngle`), `vr/layers.h`, `settings.*`, `gfx/menu.cpp` (the setting; the aspect
log), Aurora patch 0081 (`GX_AURORA_SET_VR_EYE_ONLY`). New: `vr_cutscenes_3d`,
`R2_VR_CUTSCENES`, `R2_VR_TC`, `R2_VR_TC_SCALE`, `R2_VR_CULL_LEAD`, `R2_VR_CULL_ALL` (tests).

## Status (November 30, 2026, night): the tester's fourth headset session

The log of 19:55:24 (the experimental build of 01:37, 84def63), 55 minutes: the hangar, Attack on
the Executor, Fondor (a TIE), the Imperial Academy heist (the AT-ST), a Y-wing over Yavin, on foot.
48 F10 pictures (10 more were lost: 0-byte files, his disk filled). Xbox pad and Turtle Beach
VelocityOne flight stick plugged in, `R2_VR=1`. **None of the changes below has run on a headset**;
each was checked headless (stereo test, Guns of Dubrillion from the tester's card) as said.

### Triage

| # | The tester / the pictures | Evidence | Cause | Done |
| --- | --- | --- | --- | --- |
| 1 | Hangar: the picture squeezes inward when looking to the side, corrects a second or two after looking back | F10s of 787 and 827 s; `widened camera aspect` 6.9 at 787 s (the game's 1.42), 2.2-2.8 with the head straight | **Proven.** On the VR screen (front end, menus, pause) the headset shows the game's own picture, drawn with the game's projection; `hle_ViewportAspect` still widened its aspect for the eyes' reach (held a second after a turn). Headless (hangar, head 60 degrees right): aspect up to 8.4, the room squeezed | The camera keeps the game's aspect on the VR screen (commit "VR screen: ..."); headless the hangar picture is the game's own, 5,300-5,700 draws a frame against 9,300-9,550 |
| 2 | Engines (glows) floating above their ships | F10 of 1014 s, an in-engine (letterboxed) cutscene in 3D; in play (1042, 1044 s) the Mon Cal's glows sit on its nozzles | **Likely**: in a letterboxed frame the sight plane's span is taken from the scene's projection after Aurora's letterbox fill opened it up and down (`vrGameTanY` is read after `apply_widescreen_scale`), while the glows are placed in the game's own terms - glows pushed away from the middle vertically. Not reproduced | Next: a stereo dump of a letterboxed in-engine cutscene with glows; compare `vrGameTanY` with the game's tangent |
| 3 | Shaking when looking far left | F10s of 1042/1044 s (head 71 degrees left) | **Unknown.** Candidate: the widened camera aspect changes every frame while the head moves (25-45 changes a second in the log), so the game's projection - and what it places by it on the sight plane (glows, markers) - moves a little each frame | Next: the tester says what shook (the scene, the HUD panel, glows); a steadier widening (steps with hysteresis) is the candidate fix |
| 4 | Over the shoulder: glows still drawn, the ships gone; Star Destroyers vanish over the right shoulder | F10s of 1051/1061 s; the culling line: camera turned 71 and 77 degrees left, volume 1.40 x 1.10 as designed | **Likely**: a second culling stage. The turned culling volume works (terrain, Hoth headless), yet big ships go while their glows stay: something culls their models with the camera's own view and tangents (+0x1E4, +0x6C/+0x70, restored after the volume call). Candidates from the generated code (read +0x6C, +0x70 and the view +0x1E4): 0x7F2A5794, 0x7F2A6100, 0x7F308474, 0x7F34C7CC, 0x7F367ACC, 0x7F36DEC4, 0x7F5053F4, 0x7F56CA30, 0x7F5B07F4, 0x7F64DF30. The glows' own visibility is the EFB peek, read at the flat camera's screen point in the side-by-side picture (not where the eye drew it) | Next: the tester's test with `R2_VR_CULL_ALL=200` (below): ships back = the volume; still gone = the second stage; then find it in the code |
| 5 | Looking up: culled areas, seeing through the Star Destroyer | F10 lost (1076 or 1113 s); culling line at 1112 s: turned 10 left, 44 up | **Likely**: as 4 - the game's own vertical tangent (about 27 degrees) is put back after the volume call | As 4 |
| 6 | Mission select: the preview clip pauses every couple of seconds | F10 lost (1157 s); 1120-1150 s: 44.6 fps, game thread 83-100% busy, 18 audio gaps, `widened camera aspect` 2.7-4.0 on the menus | **Likely**: the menu's 3D drawn widened for the headset (as 1): thousands of extra draws a frame, the clip starved | Covered by the fix for 1 (40% fewer draws in the hangar headless). Untested on a headset |
| 7 | Targeting computer split in two | F10s of 1311/1323 s: one rectangle in each eye at the same place of the eye's picture | **Proven.** His eyes' frustums are off-center and mirrored (left eye -49.2..39.5 degrees, right the reverse): the picture's middle is 9.5 degrees left of ahead in the left eye and 9.5 right in the right: two rectangles 19 degrees apart | Placed by direction in each eye (commit "VR: the targeting computer straight ahead ..."); headless with mirrored frustums: one rectangle per eye, each at the eye's straight ahead (x' = 1.427 x +0.169 left, -0.169 right), lined up with the computer's outline |
| 7b | Targeting computer across the middle of the two eyes (Y-wing) | F10 of 2861 s: one orange rectangle straddling both eyes | **Unknown** which test of `vrTargetingDraw` refused this one (the Y-wing's view) | It now logs why (`targeting computer view NOT drawn per eye (...)`) |
| 8 | Targeting computer seen through walls | F10s lost (1382, 1475 s) | **Unknown.** Candidates: the computer's markings and brackets are 2D on the sight plane, drawn over everything (as in the window, but in VR the walls are all around); or the game's X-ray highlight in the head-locked view | Next: an F10 of it |
| 9 | Guns firing on their own, from a flight on to the end of the run, whatever he touched | Pictures from 1907 s (the AT-ST); `hotkey` lines: frame dump bound to Space (748 s), then Left Shift (940 s); the Xbox pad dropped at 1795 s; no input lines after 92 s | **Proven (part):** Space is the keyboard's A (fire) and Left Shift its B on port 1, and a keyboard hotkey did not mute the game's buttons as a controller's does: every F10 fired or pressed B. **Unknown:** what held fire for good (a stuck key, a stick button - A is the stick's button 17 - or else) | Keyboard hotkeys mute the game until their keys are up; a fire watch logs who holds A or B past 5 s (commit "Input: ...") |
| 10 | Pause screen: the crest twice in each eye, the second stretched below | F10 of 2765 s; reproduced headless (Dubrillion, START) | **Proven.** The crest is a 3D model of 66 draws: the frame counted as the scene in 3D (8 were enough), so the pause stayed in stereo; it is drawn in two passes, and the eyes' frustums drop the second pass's shift | 200 draws needed (commit "VR: the pause screen ..."); headless: `VR layers: screen` 20 frames after START, one crest on the screen. Any other two-pass frame in stereo would still double (none seen in play) |
| 11 | Reticle not always fully drawn in the chase (trail) view | No picture | **Unknown.** Headless, Dubrillion's chase view (Z held, stereo): the reticle whole in both eyes. Candidates: the head-directed culling (if the chase reticle is a 3D model), the near plane, or a draw that `vr_layer` puts on the panel instead of the sight plane | Next: an F10 with the reticle cut, or `R2_VR_LAYERS=0` / `R2_VR_HEAD_CULL=0` A/B |
| - | Frame rate | `perf` lines: 18-26 fps in flight at 7,000-12,600 draws a frame; 54 fps in the hangar at 14,000 draws a frame (widened as in 1) | Both eyes and the headset's field of view, as before | The hangar part by the fix for 1 |

### Changed

- `hotkeys.cpp`: a keyboard combination that fires mutes the game's buttons until all its keys are up
  (`R2_HOTKEY_KEYS_PLAY=1`: as before). `input.cpp`: the fire watch (`port 1: A held for 5 s (fire
  watch): Aurora's controller/keyboard ..., flight stick ..., keys down: ...`, then every 60 s and at
  the release; `R2_FIRE_WATCH=1` turns it on, off by default). `hotas.cpp`: `heldFor` (which stick buttons hold a game button).
- `gfx/gx_bridge.cpp` `vrTargetingDraw`: the view placed by direction in each eye (`R2_VR_TC_PLACE=0`:
  as before); the eyes' frustums kept as sent (`s_vrEyeTan`); a refused view logs why. Stereo test:
  `R2_EYE_FOV_MIRROR=1` mirrors the right eye's frustum, as a headset's.
- `hle_game_glre64.cpp` `hle_ViewportAspect` / `hle_CullingVolume`: no widening for the headset on the
  VR screen (`gfx::vrOnScreen`; `R2_VR_SCREEN_WIDEN=1`: as before). Logged once: `on the VR screen:
  the camera keeps the game's own aspect`.
- `gfx/gx_bridge.cpp` `vrLayersFrame`: the scene in 3D needs 200 perspective draws (`R2_VR_SCENE_DRAWS`).

No hook or symbol changed; no Aurora change. VR off: frames of the experimental build and this one
compared pixel for pixel, identical (13 of 13 pictures: two front-end frames, two in flight, each the
picture, its EFB copies and its screen-shaped copy; Guns of Dubrillion from boot, the tester's card).

### Checked headless

Stereo test with the tester's frustums mirrored (`R2_STEREO_TEST=0.063,1 R2_EYE_FOV=-49.2,39.5,38.4,-50.3
R2_EYE_FOV_MIRROR=1 R2_VR_VIEW_DUMP=1`), Guns of Dubrillion from a save state of the same build:

| What | Before | After |
| --- | --- | --- |
| Targeting computer (Y held) | the rectangle at the same place of each eye's picture (with real, mirrored frustums: 19 degrees apart) | each eye's at that eye's straight ahead, the size of the computer's outline; the log gives the maps |
| Pause (START) | stayed in play; the crest twice in each eye (the tester's picture reproduced) | `VR layers: screen` 20 frames later (`3D scene 20 frames ago (66 draws)`); one crest on the screen |
| Hangar, head 60 degrees right (`R2_HEAD_TEST=60,0,0`, from boot) | aspect widened to 5.7-8.4, the room squeezed; 9,300-9,550 draws a frame | the game's own picture; 5,300-5,700 draws a frame |
| Chase view (Z held) | reticle whole | reticle whole (the cut reticle not reproduced) |

### Test steps for the tester (headset)

1. As before (`play_experimental_vr.bat`), Settings > Controls > HOTKEYS: if the frame dump is on Space
   or Left Shift, it no longer fires or presses B; it still dumps.
2. Hangar: look far left and right: the picture on the screen keeps its shape. The mission select's
   preview clip: does it still pause?
3. A fighter: hold the targeting computer (Y) and look around: one rectangle, straight ahead of your
   head, the scene under it; in a Y-wing too (if it still straddles the eyes, the log says why:
   `targeting computer view NOT drawn per eye`).
4. START in a mission: the pause screen on the flat screen, one crest.
5. If the guns fire on their own again: keep playing 10 s without touching anything, then send the log
   (with `set R2_FIRE_WATCH=1` in the .bat, `fire watch` lines name who holds the button).
6. Big ships over the shoulder / looking up: once as is, once with `set R2_VR_CULL_ALL=200` in the .bat
   (tests only: culls next to nothing within 200 units). If the Star Destroyers come back with it, the
   culling volume is at fault; if not, a second culling stage is. F10 both.
7. Chase view: an F10 when the reticle is cut; say what shook when looking far left (scene, HUD,
   engine glows).

## Status (December 1, 2026): the 54 fps ceiling and the culling margin

From the tester's fourth session log (19:55:24; RTX 4090, SteamVR, Bigscreen headset on lighthouses).
**Nothing here has run on a headset.** The pacing was run headless against a stand-in runtime
(below); the D3D12 path type-checked for Windows (clang, MinGW-w64 headers, Dawn's
`D3D12Backend.h`), never compiled with MSVC nor run.

### The 54 fps ceiling

**What the log shows.** Wherever the game thread had time to spare it sat at 53.8-54.1 fps, never
60: 640-1000 s (the hangar, Attack on the Executor; 75-98% busy), 1180-1210 s, 2500-2700 s,
2800-2830 s (547 draws a frame, 58% busy). Every 30 s the headset got exactly as many frames as the
game made. The same PC with VR off (November 27 and 28): 59.9 at 31-66% busy. Earlier VR sessions:
54.0-54.4 as well (the first at 179 draws a frame, 56% busy). So the ceiling comes with the headset,
not with the load.

**Why (proven from the code; the exact 54 likely).** With VR on, the game's thread runs the
headset's frame loop itself at the frame's first draw (`beginFrame`): it waits for the render thread
to end the previous frame (`s_frameCv`, up to 100 ms), then calls `xrWaitFrame`, which blocks until
the headset's next refresh slot. The game keeps its own 59.94 Hz too (its flip, 0x80009EA8, waits
while two frames wait to be shown). Each frame waits on two clocks in a row, and time in `xrWaitFrame`
counts as busy in the `perf` line. 54 = 3/5 of 90: three game frames for every five refreshes (frame
times of 2, 2 and 1 refreshes - 22.2, 22.2, 11.1 ms - which fits the log's 25-35 frames over 25 ms per
30 s: almost none). The headless model below reproduces the mechanism: 60 while a frame's work fits
between two refresh slots, 45 (two slots every frame) when it does not; 54 is the mix of the two as
the work per frame varies around that edge. The exact pattern depends on when SteamVR's
`xrWaitFrame` returns; the new `vr` line measures it.

**The new `vr` line** (every 30 s; timing only, safe to ship; commit "VR: the 30 s vr line ..."):

```
30 s: 1351 frames to the headset with a picture, 0 without one (nothing copied), 0 dropped (...), 0 waits for
the renderer past 100 ms; game thread per frame (1351 frames): waiting for the previous frame's end avg 1.11 ms,
max 4.3 (4 over 2 ms), in xrWaitFrame avg 10.86 ms, max 11.9 (1351 over 2 ms); headset frame period 11.11 ms (90.0 Hz)
```
(headless, the stand-in runtime at 90 Hz, the old ordering: 45 fps.) `waiting for the previous frame's
end`: the game thread waiting for the render thread's `xrEndFrame`. `in xrWaitFrame`: blocked by the
headset's clock. `headset frame period`: `XrFrameState.predictedDisplayPeriod`. "over 2 ms": how many
game frames waited that long. A large `xrWaitFrame` average with most frames over 2 ms confirms the
ceiling on the tester's PC.

**The fix, behind a switch: `R2_VR_PACE=1`** (off by default until tried; `vr/openxr.cpp`,
`paceThread`). The headset's frame loop moves to a thread of its own:

- The frame thread: `xrWaitFrame` (it alone blocks on the headset), `xrBeginFrame`, the seat and eye
  height (`seatFrame`), `xrLocateViews` for this frame's display time plus how much later a picture
  started now is shown (learned: one refresh at first, then an eighth of the error per new picture),
  published.
- The game's thread, at the frame's first draw: takes the newest eyes, queues the frame's packet for
  the render thread. **No OpenXR call and no wait.** Culling and the HUD follow those eyes as before.
- The render thread copies the eye images (or the VR screen) as before, then hands the picture (its
  poses, its space) to the frame thread instead of calling `xrEndFrame`.
- The frame thread calls `xrEndFrame` as soon as a new picture comes, or about 1 ms before the next
  slot with the last picture again (its own poses: the compositor turns it to the head, as for any
  late frame). Each `xrBeginFrame` has its `xrEndFrame` on the same thread before the next
  `xrWaitFrame`; the display time is always the frame's own predicted one.
- The VR screen (quad layer: cutscenes, menus, pause) is a picture like any other, resubmitted the
  same way.
- `s_xrCallMutex`: the render thread holds it from its first `xrAcquireSwapchainImage` until the
  picture is handed over (and while making or destroying swapchains); the frame thread holds it around
  `xrEndFrame`. So `xrEndFrame` never sees an image released without its poses, and a picture whose
  swapchains were remade is not shown again (`s_swapGen`). With pacing off nobody takes it.
- Seated spaces retired by a recentering are destroyed a second later, once neither the newest eyes
  nor the last picture use them (the old path keeps its frame-sequence rule).
- Windows: the frame thread runs above normal priority.

At 60 fps on a 90 Hz headset two of every three refreshes show a new picture and one the last again:
head turns stay smooth (reprojection); something moving across the view may judder slightly, as in
any game not rendering at the headset's rate.

**Is the wait for the previous frame's end needed?** On the old path yes: it keeps each
`xrBeginFrame` after the previous `xrEndFrame` (otherwise the begin discards the frame the render
thread is still copying: `dropped` in the log). When the renderer keeps up it costs little (headless:
about 1 ms a frame); the new line shows its cost on the tester's PC. With `R2_VR_PACE` there is no such wait.

**The default path is unchanged**: same calls in the same order; the only additions are the clock
reads for the line above and a mutex nobody takes.

**Checked headless.**

- `tests/vr_pacing_test.cpp`: the real `openxr.cpp` object against the stand-in runtime at 90 Hz, a
  stand-in game kept to 59.94 Hz by a flip like the game's (two frames may wait), 3 ms of logic and 7 ms
  of draws a frame, a render thread taking 4 ms: **old ordering 45.0 fps, `R2_VR_PACE=1` 60.0**; 0
  call-order errors, 0 wrong display times, 0 discarded either way; with pacing 90.0 headset frames a
  second (1,796 new pictures and 897 shown again in 30 s). With less work (2+5 ms) both give 60.
- The game (Linux, software GPU, boot to the mission select, 75 s each) with `R2_VR_FAKE_XR=90`, with
  and without `R2_VR_PACE=1`: 0 call-order errors, 0 discarded frames, 0 wrong display times; with
  pacing the frame thread ended 82-87 frames a second (the 2-core test machine busy with the software
  GPU; 1-5 ended late per 30 s) while the game made 19-38; no hang, no crash.

**The stand-in runtime** (tests: `R2_VR_FAKE_XR=<Hz>[,<running start ms>]`, default running start
2 ms; any build): `xrWaitFrame` blocks to the next running start not yet handed out and predicts the
refresh after it; `xrBeginFrame` / `xrEndFrame` check OpenXR's ordering rules and the display time,
and count discarded frames; views are the tester's frustums, straight ahead. Its counts end the 30 s `vr`
line. It replaces the OpenXR loader entirely.

### The culling margin

**Measured headless** (stereo test with the tester's frustums mirrored: `R2_STEREO_TEST=0.063,1
R2_EYE_FOV=-49.2,39.5,38.4,-50.3 R2_EYE_FOV_MIRROR=1`; Guns of Dubrillion in flight from a save state,
deterministic, so every run sees the same scene at the same time). Draws a frame, means over the
windows (head ahead 1.2-2.95 s; turning 1 s from 3 s; held after the turn 4.5-9.5 s):

| Setting | Ahead | Turning 120°/s | Held at 120° | Turning 240°/s | Held at 240° |
| --- | --- | --- | --- | --- | --- |
| (a) flat (VR off), same windows | 8,319 | 8,223 | 8,159 | 8,223 | 8,159 |
| (b) VR as is (lead 1, margin 3°) | 9,155 | 7,515 | 4,666 | 5,875 | 4,198 |
| (c) VR no lead (`R2_VR_CULL_LEAD=0`) | 9,163 | 7,854 | 4,666 | 6,250 | 4,216 |
| (d) VR exact fit to the two eyes (`LEAD=0 MARGIN=0 SLACK=0`) | 9,008 | 7,261 | 4,568 | 5,507 | 4,124 |
| margin 1° (`R2_VR_CULL_MARGIN=1`) | 9,070 | 7,387 | 4,616 | 5,764 | 4,133 |
| half the lead (`LEAD=0.5 SLACK=0.67`) | 9,155 | - | - | 5,799 | 4,197 |
| reference, culls next to nothing (`R2_VR_CULL_ALL=200`) | 9,855 | 8,829 | 6,574 | 7,558 | 6,884 |

(e) Head held 60° right from the start (1.2-9.5 s): flat 8,203, VR as is 7,780, exact fit 7,463.
Held at 120°: the table's "held" column.

**What it means.** The margin is a small part of the VR draw count: head still, as is against the exact
two-eye fit is 9,155 against 9,008 (1.6%); turning, 3.5% (120°/s) to 6.7% (240°/s). The wider two-eye
view itself costs 8% over flat here (9,008 against 8,319), and even culling next to nothing costs only
8% more than as is with the head ahead. So the culling volume is not what puts the tester's flights at
10,000-14,500 draws: that is what is in view where he looks (Dubrillion ahead is 9,000; turned 120° it
is 4,600), and the game thread's 100% at 18-40 fps needs a profile of a VR frame, not a narrower
volume.

**Pop-in** (headset pictures 1, 3, 9, 18, 30 and 48 frames into the turn, compared with the reference;
pixels differing in the outer 15% of each eye on the side the head turns toward, both eyes summed):

| Setting | 240°/s | 120°/s |
| --- | --- | --- |
| as is | 1, 33, 0, 1, 0, 0 | 0, 0, 0, 0, 1, 0 |
| no lead | 1, 68, 121, 53, 57, 66 | 0, 55, 50, 86, 68, 144 |
| margin 1° | 55, 163, 62, 99, 67, 67 | 7, 34, 40, 1,854, 104, 59 |
| margin 1°, slack 0.5 | 55, 160, 1,707, 28, 88, 106 | - |
| half the lead | 1, 133, 1,707, 75, 72, 113 | - |
| exact fit | 87, 295, 296, 241, 135, 223 | 13, 49, 93, 132, 116, 94 |

(The middle of the view and the trailing edge differ from the reference in every setting, as is
included - the radar, and the reference's own extra draws - so the leading edge is the measure.)
Every trimmed setting shows pop-in at the leading edge; the current setting is the tightest tried that
does not. **No new default**: the margin stays as it was. The switches stay for tuning
(`R2_VR_CULL_MARGIN=<degrees>`, `R2_VR_CULL_SLACK=<k>`, beside `R2_VR_CULL_LEAD`).

`tests/vr_cull_cover_test.cpp` (geometry only, no game) agrees on the trend and shows why trimming is
fragile: as is, the volume covers the eyes during a steady turn by 4.8-13.8° but the first frames of
a turn are past it by 1-9° in every setting (no prediction before the turn is seen); half the lead
keeps 2.3-2.9° of cover with a volume 7-40% smaller in the model, yet in the game it popped in 9
frames into a 240°/s turn (the lead is smoothed, so it is short while the turn builds up).

Also changed for the tests: the stereo test's head speed is now measured on the emulated clock (a
headless frame takes 100 ms or more on the host, so the lead never came into play in the earlier
headless turn tests; `R2_VR_TEST_CLOCK=host`: as before); `R2_HEAD_TEST_RATE=<deg/s>` and
`R2_HEAD_TEST_FOR=<s>` turn the stereo test's head steadily; `R2_DRAWS_LOG=<from>,<to>` logs each
frame's draw count.

### Files, settings

`vr/openxr.cpp` (`beginFrame`'s timing, `paceThread`, `beginFramePaced`, `pictureDone`,
`submitFrame`, namespace `fake`, `cullMarginBase`, `cullSlack`, `testViews`), `gfx/gx_bridge.cpp`
(stereo test, draws log). New tests: `tests/vr_pacing_test.cpp`, `tests/vr_cull_cover_test.cpp`
(build lines in each file). New switches: `R2_VR_PACE`, `R2_VR_FAKE_XR`, `R2_VR_CULL_MARGIN`,
`R2_VR_CULL_SLACK`, `R2_VR_TEST_CLOCK`, `R2_HEAD_TEST_RATE`, `R2_HEAD_TEST_FOR`, `R2_DRAWS_LOG`
(all but `R2_VR_PACE` tests or tuning). No hook, symbol, `runtime.h` or Aurora change.

### Test steps for the tester (headset)

1. Play as usual (`play_experimental_vr.bat`) for 5 minutes or so, including a stretch at the
   hangar or anywhere that used to sit at 54. In the log, read the `vr` lines (`30 s: ... game thread
   per frame ...`): note `in xrWaitFrame avg` and `over 2 ms`, `waiting for the previous frame's end`,
   and `headset frame period` (90 or 75 Hz); and the `perf` lines' fps.
2. Add `set R2_VR_PACE=1` to the .bat and play the same stretch. Read:
   - `R2_VR_PACE: the headset's frames on a thread of their own` near the start;
   - `perf` lines: fps should reach 60 where it sat at 54;
   - `30 s (R2_VR_PACE): ... headset frames (90.0 Hz ...): N with a new picture, M with the last one
     again ...; ... frames ended late; eyes located ... ms past the frame's display time, new pictures
     shown ... ms from their eyes' time`: headset frames should match the refresh rate; "ended late"
     near 0; "new pictures shown" near 0 ms after a few seconds.
   - Look for `xrEndFrame failed`, `xrBeginFrame` or `xrWaitFrame` errors.
3. With `R2_VR_PACE=1`: turn your head quickly in flight - does anything lag, swim or jitter more than
   before? Open a cutscene and the pause screen (the VR screen), recenter, change the eye height: all
   as before? Quit to the desktop: does it close cleanly?
4. Send both logs. If 2 is good, `R2_VR_PACE` can become the default.

## Status (December 1, 2026, later): the toast in the headset

**Untested on a headset.** Checked headless (below); the D3D12 path type-checked for Windows (clang,
MinGW-w64 headers, Dawn's `D3D12Backend.h`), never compiled with MSVC nor run.

**What.** Every toast (`gfx::toast`, menu.cpp: "Frame captured: gx_frame_N.txt" from F10 or the
flight stick's frame-dump button, save states, hotkeys) now also shows in the headset, not only in
the desktop window: full text, drawn like the window's toast (dark blue panel, cut corners, gold
edge and text), for the same 2.5 s with the same half-second fade. It is locked to the head (a quad
layer in OpenXR's `VIEW` space), 1.5 m away, 17.5° below straight ahead, 0.075 m high (the text about
1.2° tall), as wide as its text up to 0.6 m (a longer text is drawn smaller). It shows over the eyes'
projection layer in play and over the VR screen's quad in cutscenes and menus; the other layers are
unchanged.

**How** (`vr/openxr.cpp`, `vr/toast_image.h`): `toast()` keeps the newest text (any thread). The
render thread draws it on the CPU (1024x128 RGBA, about 2 ms) only when the text changes, and makes
its bytes again at each of 8 fade steps (premultiplied in linear light for the sRGB swapchain). It goes
from an upload buffer into a small swapchain of its own (made at the first toast) by a
`CopyTextureRegion` on the eyes' D3D12 copy list, `RENDER_TARGET` -> `COPY_DEST` and back as for the
eyes; that image is acquired and released under `s_xrCallMutex` like the eyes', so with `R2_VR_PACE=1`
the frame thread's `xrEndFrame` never sees it half-copied. `submitFrame` adds the quad (blend:
source alpha) while the last copied toast is younger than 2.5 s, also when the frame thread resubmits
an old picture. The toast's swapchain does not count in `s_swapGen`. A failure to make it is logged and
only turns the toast off.

**Switch:** on with VR; `R2_VR_TOAST=0` turns the headset's toast off (the window's stays).

**Font:** the window's own (menu.cpp passes the path it loaded: Bahnschrift on Windows, the shipped
condensed DejaVu or the system's on Linux). Without one (ImGui's built-in font) a gold bar shows in
place of the text. Drawn with stb_truetype* (Dear ImGui's copy, `imstb_truetype.h`, compiled static
into openxr.cpp). No font or glyph data added.

\* stb_truetype by Sean Barrett: public domain or MIT (dual-licensed), as shipped in Dear ImGui (MIT).

**Checked headless.**

- `tests/vr_pacing_test.cpp` (now with toasts at 5, 10, 11 (replacing), 16 (on the VR screen) and 26
  s): with and without `R2_VR_PACE=1`, the quad is layer 2 of 2 in every frame with a toast, over the
  projection layer in play and over the screen's quad on the VR screen, 0.60 x 0.075 m, 1.50 m away,
  17.5° down, facing the eyes square on; shown 2.48-2.51 s (3.5 s for the replaced one); 0 call-order
  errors, 0 wrong display times, 0 discarded; 45.0 / 60.0 fps as before (PASS). `R2_VR_TOAST=0`: 0
  frames with the toast.
- `tests/vr_toast_image_test.cpp`: the drawn toasts composited as a compositor would (over dark and
  light backgrounds, full and half faded, short, long, no font), looked at as a PNG.

### Test steps for the tester (headset)

1. Play as usual; in flight press F10 (or the flight stick's frame-dump button). A gold "Frame
   captured: gx_frame_N.txt" panel should appear low in the view, follow your head, and fade after
   about 2.5 s. Is it readable, and is it too big, too small, too low, or in the way?
2. Do the same on the pause screen or in a cutscene (the VR screen), and save a state (its toast).
3. In the log: `toast swapchain: 1024x128, ...` and `first toast in the headset: copied`; look for
   `xrCreateSwapchain (the toast)`, `xrAcquireSwapchainImage (the toast)` or `xrEndFrame failed`.
4. Once with `set R2_VR_PACE=1` too. `set R2_VR_TOAST=0` turns it off if it gets in the way.

## Status (December 1, 2026, evening): the game thread's frame in stereo (`R2_PERF_STEREO`)

**Not the default yet.** On the tester's PC (below) the three changes take Trials of a Jedi in stereo from
39.6 to 59.9 fps with no crash, but the headless proof that they change no pixel covers only some of
the scenes asked for (below), so they stay behind a switch.

### The cause

`R2_PERF_SPLIT=<frames>` (Aurora patch 0083; measurement only) splits the game thread's frame and
counts Aurora's per-draw work. The tester's PC (Windows, RTX 4090), Trials of a Jedi, stereo test
`R2_STEREO_TEST=0.063 R2_EYE_FOV=-49.2,39.5,45,-45`, about 11,400 GX draws a frame, 60 fps cap:

| | fps | game thread busy | of it waiting in Aurora's FIFO drain | draws recorded | draws merged |
| --- | --- | --- | --- | --- | --- |
| old path | 39.6 | 27.8 ms | 14.5 ms | 21,583 | 746 |
| `R2_PERF_STEREO_BATCH=1 R2_PERF_STEREO_UNIFORM=1 R2_PERF_STEREO_MERGE=1` | 59.9 | 12.9 ms | - | 2,599 | 10,171 |

Half the game thread's frame was spent waiting for Aurora's FIFO worker. Stereo split each GX draw
into two (one per eye), and the worker built each eye's whole uniform block; it forced a uniform
change after every split draw, so the next draw never took Aurora's "unchanged" path and draws
stopped merging (746 merged of 21,583, where flat play merges most of them); and the render worker
encoded 3 viewport and 3 scissor commands around each pair.

### The three changes (Aurora patches 0084-0087), each behind its own switch

- `R2_PERF_STEREO_BATCH=1` (0084): in a run of consecutive stereo draws the left eye's draws go to
  the pass as they come and the right eye's wait in a side list that joins the pass when the run ends
  (any other command, a viewport or scissor the game changes, an EFB copy, a pass ending). The eyes'
  halves are disjoint, so each eye's draws keep their order; about 4 viewport/scissor commands a run
  instead of 6 a draw.
- `R2_PERF_STEREO_UNIFORM=1` (0085): the right eye's uniform block is the left eye's with only the
  eye's projection and the fog's range center made again.
- `R2_PERF_STEREO_MERGE=1` (0086, needs BATCH): a perspective draw split for both eyes with nothing
  changed since the previous one takes the unchanged path and merges into the previous pair in both
  eyes. Orthographic draws (the HUD, projected 2D such as the lock-on reticle), one-eye draws
  (`GX_AURORA_SET_VR_EYE_ONLY`), fill-screen draws and draws not split (EFB copies drawn back, small
  render-to-texture passes) force the uniform change after a stereo draw as before.
- `R2_PERF_STEREO=1` (0087) turns on all three; each one's own switch (0 or 1) overrides it, for
  bisecting. Off by default. None of them touches a draw that is not split for both eyes, so nothing
  changes outside VR and the stereo test.

Headless (software GPU) the same moment of Guns of Dubrillion in stereo: 16,892 draws recorded, 173
merged, 50,804 viewport/scissor commands for 30 frames with the old path; 5,543 recorded, 5,863
merged, 88 viewport/scissor with `R2_PERF_STEREO=1`; the game thread's frame 423 -> 218 ms.

### The proof (headless, same saved moment)

Save states made by this build (the tester's cards), each loaded 1 s into a run with the stereo test as
The tester's frustums (`R2_STEREO_TEST=0.063,1 R2_EYE_FOV=-49.2,39.5,45,-45 R2_VR_VIEW_DUMP=1`, 16:9,
`R2_DETERMINISTIC=1`), once with `R2_PERF_STEREO=0` and once with `=1`, frames dumped 1-8.5 s after the
load (`R2_GX_DUMP=t...`); every picture of each dump compared pixel for pixel (the picture, the EFB,
the screen-shaped copy, and the headset's view `_vr.png` with both eyes):

| Scene | Result |
| --- | --- |
| Guns of Dubrillion, the AT-ST on the gun platform (HUD on the panel, radar, the green lock-on reticle on the target), two saved moments, two frames each (2.5 and 3.5 s after the load) | **identical** (16 of 16 pictures). The same moment again 1, 1.5 and 2 s after the load while other runs shared the machine: 2 s identical; at 1.5 s the game had drifted between the runs (the clouds elsewhere); at 1 s the new-path run showed no HUD yet (radar, figures, reticle) where the old one did - drift or the switches, this method cannot tell |
| The pause screen over it (VR screen) | **identical** (10 of 10) |
| The mission select (front end, VR screen) | **identical** (8 of 8) |
| Relics of Geonosis' launch cutscene (in-engine, letterboxed; on the VR screen) | **identical** (8 of 8), and the game's GX commands of both frames identical too |
| Relics of Geonosis in the X-wing's cockpit (HUD) | **not provable this way**: two runs with the old path differ as much as old against new (15,000-18,000 pixels): the game itself takes another course from the same state (its GX commands differ from the first frames) |
| Trials of a Jedi on foot (no lock-on reticle shows in the saved moments) | **not provable this way**: two old-path runs differ by 33,781 pixels (a streamed piece not yet loaded in one); old against new: 28 and 7 pixels (max 20 of 255, both eyes, a horizon edge) at 2.5 s, 2 pixels (max 1, right eye) at 1.5 s, while 1.0 and 2.0 s diverged as the two old-path runs did; the game's commands differ between the runs |
| Battlefield Hoth on foot | **not provable this way**: the game's commands differ between the runs; old against new at 1 s: 44 pixels, later frames diverge entirely |

So where the game drew the same frame both ways, the pictures are the same; the lock-on reticle on foot
was not in any saved moment, and the flight and on-foot scenes could not be made to repeat exactly
(the game's timing-dependent loading and texture invalidations differ between headless runs, more so
with other runs sharing the machine). A frame-exact proof there needs one process to record a frame's
GX commands once and render them twice (switches off, then on); not built.

### Test steps for the tester (headset)

`Testing\play_experimental_vr_fast.bat` sets the three switches and `R2_VR_PACE=1`; `set
R2_PERF_STEREO=1` alone does the same as the three. Compare with `play_experimental_vr.bat` (old path).

1. Trials of a Jedi on foot: walk toward an enemy until the green lock-on reticle (four small arrows)
   shows. Is it there in both eyes with the fast .bat? Then the same with the old one. Also load a
   save state in play: does the HUD come back as soon as with the old .bat (headless, one new-path
   run showed it a moment later)?
2. A flight mission in the cockpit (Guns of Dubrillion or Relics of Geonosis): the HUD panel, the radar,
   the aim reticle, engine glows and fog: anything missing, flickering or different between the eyes?
3. An in-engine cutscene and the pause screen (the VR screen): as before?
4. The log's `perf` lines: fps with and without the switches in the same places.
5. If something is missing only with the fast .bat, bisect: `set R2_PERF_STEREO_MERGE=0`, then
   `R2_PERF_STEREO_UNIFORM=0`, then `R2_PERF_STEREO_BATCH=0`, and say which one brings it back
   (F10 frames of both are welcome). If all is right, `R2_PERF_STEREO` can become the default in VR.

## Status (December 1, 2026, evening): the tester's fifth session

Two logs of December 1 (the experimental build of 12:50): 12:57:21 (29 minutes: the hangar, a fighter
mission over a gas giant's clouds, a Y-wing over a city on the water, an asteroid field by a red
planet; 30 F10 pairs, `s1_t<s>_f<frame>`) and 13:30:21 (12 minutes: Deception at Destrillion; 19 F10
pairs, `t<s>_f<frame>`). VelocityOne flight stick on port 1; the Xbox controller off in the first log
until 1476 s, on from the start in the second. **None of the changes below has run on a headset.**

### Triage

| # | The tester / the pictures | Evidence | Cause | Done / next |
| --- | --- | --- | --- | --- |
| 1 | Deception at Destrillion: a straight vertical line between the two eyes | Second log's F10s (t614, t655, ...). The side-by-side pictures (scaled to 1600 wide) show no line of their own at the eyes' boundary | **Unknown.** Candidate from the code: his picture is 2185 wide (1440p, match window), so each eye's viewport is 1092.5 pixels; Aurora's scissors give column 1092 to both eyes' draws, and the headset copy gives the right eye columns 1092-2183 (the last column unused). A one-pixel column at the right eye's inner edge could carry the other eye's draws. Also candidates: the rain / sky 2D of that mission. **The pictures do show straight vertical lines of the game's own**: Destrillion's lightning (t552, t626, t672, t680: thin straight bolts and columns in the sky, in both eyes with the parallax of something far away - world objects, as on the display), and in t552 a bolt at the right eye's outer edge that the left eye does not show (only the right eye sees that far right: expected) | Next: the tester says whether the line is in one eye or both and whether it moves with the head; an odd-width picture (any window) A/B against an even one |
| 2 | F10 looking straight up: culled areas, see-through | First log: s1_t303, t373, t431, t488, t563 (the sky dome as wedges meeting overhead, black between them); culling lines 35-41 degrees up | **Likely** the second culling stage of session 4 (#4, #5): the head-turned volume is as designed in the log, yet sky and ship pieces go | Not fixed. Next: `R2_VR_CULL_ALL=200` A/B (still not tried), then the candidates listed in session 4 |
| 3 | Straight ahead: bad rendering | s1_t268, t314, t348, t496, t568: the cloud sky split by a hard vertical seam in the middle of each eye, the two sides with different streaks | **Unknown.** The same sky dome as 2: neighboring pieces drawn differently (culled or a different level of detail by the game's own camera are candidates) | Next: the tester sends the `gx_frame_12218.txt` / `gx_frame_14058.txt` that F10 wrote beside the pictures (the logs folder): the sky's draws can then be compared |
| 4 | Targeting computer: the box is a good size now, its outline still drawn at the old size, not around the box | s1_t547, t563: the tinted box and the dark outline overlap only partly, the outline lower and offset | **Proven from the pictures**: the box is head-locked, the outline is the cockpit's own 3D frame (seat-locked). In s1_t547 (head pitched up) and s1_t563 (head turned right) the tinted box sits on the same pixels of each eye (in the 1600-wide pictures x 233-725 / 905-1400, y 148-408 in both), while the outline moves with the cockpit (in t563 rolled and cut off with the canopy edge, in perspective); its parallax between the eyes is about twice the box's (the box ~125 px apart = at infinity as placed; the outline's right edge ~270 px = a few tens of cm away: cockpit geometry, not the sight plane at 60 m). They meet only with the head straight ahead | Not a code fix yet: a choice for the tester. (a) as is (the box scans with the head, the frame stays in the cockpit); (b) the box placed inside the frame (seat-locked by direction: no scanning with the head, his session-3 request undone); (c) the frame hidden in VR (its draws to be found in a headless dump, Y held). `R2_VR_TC_PLACE=0` / `R2_VR_TC=0` remain the older placements |
| 5 | Reticle cut off at the front (earlier: partly drawn in the chase view) | Second log t185 (two F10s): the aim reticle cut exactly along the cliff edge in front of it, in both eyes | **Likely**: depth. The sight plane keeps a draw's own depth; what stands nearer than that depth from the eye (the craft's nose, a cliff) hides the reticle | Test switch `R2_VR_SIGHT_TOP=1` (Aurora patch 0089): the aim reticles (projected HUD 2D) and screen-space 2D on the sight plane drawn in front of everything; engine glows and other sprites keep their depth. Off by default |
| 6 | After a D-pad wingman command he couldn't shoot for about a second | Logs: `hotkey` modifier lines; no hotkey fired near any D-pad use; `fire watch` lines only for A held 5 s or more | **Hotkeys: disproven.** The D-pad is a hotkey modifier only while port 1's binding set has no controller (first log until 1476 s: `dpright dpleft dpup` listed), and modifiers are read from SDL gamepads only (`heldPad`), which the flight stick is not: nothing held them. In the second log (the Xbox controller on port 1) the modifiers were Back, LB and the stick clicks. **Flight stick: no delay in its code** (`hotas.cpp read`: buttons and hat read every poll). Left: the game itself, or unknown | A D-pad watch (`input.cpp dpadWatch`): for 2 s after each D-pad press in play, whether A was held (stick, controller), muted by a hotkey, and reached the game; `R2_DPAD_WATCH=1` turns it on (off by default) |
| 7 | A cutscene showed a black screen in the headset | First log 1152-1195 s, an in-engine cutscene in 3D in the asteroid field: `frame buffers full` every frame, up to 22,273 draws dropped, the uniforms at their 96 MiB | **Likely** (the drops are proven; the black picture not reproduced) | Uniform buffer 4x (192 MiB) with VR (Aurora patch 0088, `largeFramesScale`); `R2_VR_UNIFORMS=1-4` (2: as before). If the log still says `frame buffers full`, the frame needs more than that |
| 8 | Reticle on a battle droid drawn wrong (two F10s) | t185_f6364 and t185_f6368 (184.7 and 185.0 s) | **Likely as 5**: in both, the aim reticle is cut along the cliff edge; the target's own marker sits on the sight plane as designed | As 5; if it is something else, the tester says what is wrong in those two |
| 9 | Sky a little fuzzy | Every picture; log: `recommended 2688x2688 per eye (the game sends half its picture per eye instead)`; eyes 1092x1350 | **Likely**: each eye is half of a 2185x1350 picture stretched over the headset's 2688x2688 (about 2.5x sideways, 2x up); anisotropy 2 | Not a code change. Try resolution 4K (more lines) and anisotropy 16; a picture per eye at the headset's size is future work |
| 10 | Stutter | `perf`: 17-25 fps at 10,000-15,000 draws a frame, the game thread 100% busy (both logs); 54 fps wherever there was time to spare; `R2_VR_PACE` not used | **Proven** (the load, and the 54 ceiling of the December 1 section) | `R2_VR_PACE=1` for the 54; the draw load needs a profile of a VR frame |
| 11 | (17:11 session, notes relayed; log and pictures not here) "Reticle not properly displaying in the cockpit, occluded as I look in other places" | His words only | **Likely as 5** (depth: cockpit struts and the canopy frame come between the eye and the reticle's depth as the head turns); second candidate the head-directed culling, if that reticle is a 3D model | Headset A/B: `R2_VR_SIGHT_TOP=1`; if still hidden, `R2_VR_HEAD_CULL=0` |
| 12 | (17:11) "Rendering looking up in the cockpit"; looking straight up "you can see where the view bends around" | His words; the first log's overhead F10s (s1_t303: the sky dome in wedges meeting at one point overhead, some black, some pale) | **Likely as 2**: pieces of the sky dome missing (black) or drawn differently around the point straight overhead, where the head-turned culling volume and the game's own culling meet | As 2: `R2_VR_CULL_ALL=200` A/B decides between the volume and a second stage |
| 13 | (17:11) Rendering at odd angles to the side and over the left shoulder; culling on the water | His words | **Likely** the second culling stage of session 4 (#4): big pieces culled by the game's own camera while the volume is turned | As 2 (`R2_VR_CULL_ALL=200`) |
| 14 | (17:11) TIEs not highlighted by the targeting computer (twice) | His words | **Unknown.** The highlight is the game's alpha tags in the frame copy, read through the eye's half (`vrTargetingDraw`); candidates: the tags not drawn for targets outside the game's (seat) view while the box shows the head's view, or the copy's 2 px highlight shift | Next: an F10 with Y held on a TIE, flat and in the headset; `R2_VR_TC=0` A/B |
| 15 | (17:11) Turning on the targeting computer changes the cockpit's lights | His F10s off/on (not here) | **Unknown**; possibly the game's own (the computer mode changes the scene's lighting/fog on the display too) | Next: the same F10 pair flat (no VR); if the display does not change, compare the two `gx_frame_*.txt` |
| 16 | (17:11) In-engine cinematics: the camera "super wonky" in the headset | His words | **Likely by design so far**: in-engine cutscenes stay in 3D (session 3), the head's rotation and position added to the game's moving, cutting camera | Now: Settings > Controls > VR > **In-engine cutscenes: FLAT SCREEN** (`R2_VR_CUTSCENES=flat`) puts them on the screen. Future work (not done): head rotation only during cinematics, or a seated recenter as one starts |
| 17 | (17:11) Weird screen effects in one scene | His words | **Unknown** | Next: which scene, and an F10 |
| 18 | (17:11) General jerkiness (R2_VR_PACE on; the PC compiling at the time) | - | Owned by another agent (pacing judder) | - |
| - | Session 4 leftovers: big ships culled over the shoulder / overhead; engine glows above ships in letterboxed cutscenes; shaking looking far left; targeting computer through walls | No new F10s of these | As in session 4 | As in session 4 |

### Changed

- `input.cpp` (+ `hotas.cpp`/`.h` `gameButtons`): the D-pad watch. One line per D-pad press, the first 40:
  `port 1: D-pad up (the stick's hat): the next 2 s, N polls: A held on the flight stick n, on Aurora's
  controller n; a hotkey muted the game n; A reached the game n; held but not in the game n (longest x ms)`.
  A held but not in the game = the runtime dropped it; reached the game all along = the game held its fire.
  Log only; `R2_DPAD_WATCH=1` turns it on (off by default).
- `gfx/gx_bridge.cpp` + Aurora patch 0088 (`vr_hooks.hpp largeFramesScale`, `frame.cpp
  uniform_buffer_size`): with VR asked for or the stereo test, the uniform buffer is 4x 48 MiB (was 2x).
  Each of the five staging buffers holds the uniforms with the other per-frame buffers: 192 + 35 MiB
  (+24 with a texture upload buffer) stays under WebGPU's default 256 MiB buffer limit. About 1 GB more
  memory than before (the staging copies). Logged: `uniform buffer: 4 x 48 MiB a frame`.
  `R2_VR_UNIFORMS=2` is the old size.
- Aurora patch 0089 (`command_processor.cpp`, `shader_info.cpp vr_layer_projection`): `R2_VR_SIGHT_TOP=1`
  (test, off by default), as in 5 above.

VR off: none of it applies (the uniform size, the sight plane and its switch only exist with stereo; the
D-pad watch only logs). No `runtime.h` or hook change.

### Test steps for the tester (headset)

1. Play as usual. In the log near the start: `uniform buffer: 4 x 48 MiB a frame`. Play the asteroid
   field cutscene again (the one that went black): is the picture there? Search the log for `frame
   buffers full`.
2. Give a wingman command with the D-pad, then fire at once; do it a few times, with the stick's hat and
   with the Xbox controller's D-pad. Send the log: the `D-pad` lines say whether fire reached the game.
3. Fly where the reticle was cut (Destrillion's cliffs, the cockpit nose, the chase view) once as is and
   once with `set R2_VR_SIGHT_TOP=1` in the .bat. Is the reticle whole with it? (The targeting computer's
   markings will show through walls with it: that is expected for this test.)
4. Destrillion's vertical line: is it in one eye or both? Does it move when you turn your head? Does it
   change after resizing the window (an odd against an even width)?
5. Looking straight up and over the shoulder: once with `set R2_VR_CULL_ALL=200` (tests only). If the sky
   and the big ships come back with it, the culling volume is at fault; if not, a second culling stage.
6. Targeting computer: hold Y with your head straight, then look up and down: the outline (the cockpit's
   frame) stays put while the box follows your head - expected with this build. Which do you want: (a) as
   is, (b) the box fixed inside the frame (no scanning with the head), or (c) the frame hidden in VR?
7. Sky: try the resolution setting at 4K and anisotropy at 16 once.
8. Send the `gx_frame_*.txt` files F10 wrote for the pictures of items 1 and 3 (the logs folder), and the
   two logs.
9. Is Destrillion's "vertical line" the lightning (thin straight bolts in the sky, at a distance)? If it is,
   it is the game's own.
10. Cockpit reticle hidden as you look around (item 11): as step 3 (`R2_VR_SIGHT_TOP=1`); if still hidden,
    once with `set R2_VR_HEAD_CULL=0`.
11. Cinematics (item 16): Settings > Controls > VR > In-engine cutscenes: FLAT SCREEN once. Better or worse
    than the wonky 3D camera?
12. Targeting computer (items 14, 15): with Y held on a TIE, one F10 in the headset and one with VR off
    (the same spot); and one F10 pair with Y off/on with VR off, to see whether the cockpit's lights change
    on the display too. Send the `gx_frame_*.txt` files with them.
13. Item 17 (weird screen effects): which mission and moment, with an F10 if it comes back.
14. Accidental F10s: the throttle's end stop presses button 9; move the F10 binding off it on the FLIGHT
    STICK page if that is where it is.

### Checked headless (December 1, evening)

The binary of the build directory was relinked by another job at 17:30 from other Aurora sources; it was
rebuilt from this branch at 17:42 (md5 de38c4f1...) and every run below the flat one used that binary.

- **Flat play identical.** A save state made by this branch (boot to Guns of Dubrillion, flat, the same
  inputs and save point as inv-vr6's) loaded flat with `R2_SET=aspect=1 R2_DRAWS_LOG=0,1000`: 1,481 frames,
  each frame's draw count identical to the inv-vr6 build's run of its own state (0 of 1,481 differ).
- **Stereo test from boot** (the tester's frustums mirrored, `R2_STEREO_TEST=0.063,1 R2_EYE_FOV=-49.2,39.5,38.4,-50.3
  R2_EYE_FOV_MIRROR=1`; states do not cross builds, so from boot, 720 s): `uniform buffer: 4 x 48 MiB a frame`
  logged; the launch cinematic as `in-engine cutscene in 3D`, then play with the HUD on its panel and the
  culling turned with the head; 9,000-9,300 draws a frame in flight (the December 1 table: 9,155); no
  `frame buffers full`, no crash. It did not get as far as the scripted D-pad presses (3.3 fps on the test
  machine), and `R2_VR_SIGHT_TOP=1` was not run headless.
- **The D-pad watch** cannot be exercised headless: it watches the devices (Aurora's controller and the
  flight stick), and `R2_INPUT`'s scripted presses are added after that (a flat boot to Dubrillion with
  scripted D-pad presses logged no `D-pad` line, as expected). It only logs.
- **Merged with inv-heavy's `R2_PERF_STEREO` (its Aurora patch 0087)**: this section's patches renumbered
  0088 (uniform room) and 0089 (sight top); they apply on top of 0087 without change; built at 18:59, and the stereo test from boot reached play (the launch cinematic in 3D, then the HUD on its panel, `uniform buffer: 4 x 48 MiB a frame`) without a crash.


## Status (December 1, 2026, night): `R2_VR_PACE=1` judders when the head moves

The tester's first headset run with `R2_VR_PACE=1` (log 17:11:41; SteamVR, 90 Hz): 60 fps and 90 headset frames
a second as designed (1797 new pictures and 903 shown again per 30 s, 0 ended late), but "whenever I move
my head, it's jerky, really jerky".

**Cause (proven headless; matches the symptom).** With pacing the game's thread no longer waits for the
previous frame's end, and Aurora ends a frame on its render thread (two frames in flight) while the game's
thread has already begun the next one and queued that frame's eyes. `onFrameEncode` took the *newest*
packet (`s_pending.back()`), as the old path may (there it is always the frame's own): so most pictures
went to the headset with the next frame's poses, 16.7 ms of head motion away from the poses they were
drawn with. The compositor turns each picture from the pose it is told to the head's: told the wrong pose,
it moves the world by the head's motion over one game frame (2 degrees at 120 degrees a second), more or
less from frame to frame as the race goes - judder exactly when the head moves, none when it is still. The
stand-in test reproduced it: render thread at 12 ms a frame, head turning at 120 degrees a second: 2048 of
2049 headset frames with a pose not their picture's, the world off by 2.0 degrees on average, 4.0 at most.
(The log's "new pictures shown +0.0 ms from their eyes' time" was measured against those wrong eyes too.)

**Fix (`R2_VR_PACE` only).** Each packet carries the Aurora frame it was begun in
(`aurora::gfx::current_frame()`); the render thread counts the frames it ends (`frameEncode` runs once for
each `aurora_end_frame`, from the first; the hooks are set before Aurora starts) and takes the packet of
the frame it ends (`takePacketPaced`). A frame without one (no eyes yet, loading loops without `vrFrame`)
gives no new picture; the last one stays. Should the count ever drift from Aurora's (not expected), it
follows the game's and says so. The default path takes the newest packet as before. New 30 s line:
`30 s (R2_VR_PACE): render thread: N frames ended with the eyes they were drawn with, N without eyes of
their own (no new picture), N recounts (should be 0)`.

**Checked headless** (`tests/vr_pacing_test.cpp`, now with the stand-in's head turning:
`R2_VR_FAKE_XR=90,2,<deg/s>`, test default 120; the test checks every eyes' layer against the pose its
picture was drawn with and how far from its eyes' time each new picture is shown): 3+7 ms game work, 4 or
12 ms render: 0 layers with a wrong pose, world error 0.000 degrees on every headset frame, new pictures
shown at most 22-28 ms from their eyes' time (the compositor's turn makes up for that; it can, now the
pose is right), 60.0 fps, 0 call-order errors. The default path: 0 wrong, 0 ms. D3D12 path type-checked
(MinGW-w64 headers), not compiled with MSVC.

**The menus at 15 / 30 Hz with no pictures (first 150 s).** Not explained by the pacing code: a frame
gets no picture only when the runtime says `shouldRender` false (or the eyes are not tracked), and SteamVR
then slows an app's frame loop. Likely SteamVR had not made the session visible yet (headset not on, or
its dashboard / loading screen up); without pacing the game itself would have run at that rate there.
The log's `session state` lines (4 = visible, 5 = focused) and their times will tell.

### Headset check for the tester (`R2_VR_PACE=1`)

1. Turn the head slowly, then quickly, looking at the cockpit and at the horizon: smooth? (Things moving
   in the world can still judder a little at 60 fps on 90 Hz; the head's own motion should not.)
2. In the log: the new `render thread` line should read about 1800 frames with their eyes per 30 s and
   `0 recounts`.
3. In the menus before play: do the `session state` lines reach 4 / 5 only when the pictures start?

## Session 6 (December 2, 2026): the targeting computer's frame and highlight

**Nothing below has been built or run** (the release agents had the machine; no build, no headless
run). The code was checked by reading only: Aurora's patch series applies on its base with 0092 on
top, together with fix-skyline's 0090, fix-scatter's 0091 and inv-vrfx's 0093.

### The frame around the view (session 5 #4)

**Cause (proven from dumps).** The frame (the bezel around the view and the arm that holds it) is
the game's own 3D model. It is the last thing drawn in the frame, right after the view's quad: in the
X-wing (Relics of Geonosis, headless gx_frame_1571) draws #9684-9748, 65 draws, all through one
position matrix in the camera's space (no world rotation, origin 0.3 units ahead: x -0.17, y 0.03,
z -0.24), with the game's depth test on. The same 65 draws, through such a matrix, follow the view in
The tester's Destrillion dumps (gx_frame_57822/58628/59632: origin x -0.23, z -0.24, scaled 1.4 sideways at
16:9) and in a versus half (Walker Rampage, gx_frame_14158). In VR they went through the head's pose
like the cockpit (seat-locked) while the view was head-locked.

**Now** (`vrTcFrameDraw`, gx_bridge.cpp; Aurora patch 0092, `GX_AURORA_SET_VR_HEAD_LOCKED`): those
draws are drawn in each eye through the eye's frustum without the head's turn or the eye's offset.
The view is placed by direction (session 4), so a 3D draw seen that way lands by the same map: the
frame sits around the view in both eyes as it does on the display, whichever way the head turns,
with the game's own mesh, lighting, swing-in animation and depth test. Both are at infinity (no
parallax). Taken: the perspective draws after the view in the same frame and viewport, without
per-vertex matrices, whose matrix origin is within 1.5 units of the camera. 2D draws in between (the
reticle) are left alone, and the first other perspective draw ends the run. This only happens when
the view is placed by direction at the game's size (not with `R2_VR_TC_PLACE=0` or `R2_VR_TC_SCALE`).
`R2_VR_TC_FRAME=0`: as before; `R2_VR_TC_FRAME=2`: both (tests).
Log: `targeting computer frame: the game's model around the view drawn head-locked in each eye (...)`
and `targeting computer frame: N draws head-locked; ended by a draw ...` (N should be 65 in the X-wing).

An uncommitted draft before this one took only the draws inside a band around the view. In the
dump that band would have split the arm: some of its pieces would follow the head and the rest stay
with the seat. That draft was replaced.

### TIEs not highlighted (session 5 #14)

**Cause: unknown; one candidate ruled out.**
- **The 2 px highlight shift: ruled out (by reading).** The quad reads the copy three times: shifted
  +2 px and -2 px through palette BF0 (the light rim), and unshifted through BE0 (the fill). A
  target's color (green, purple, tan in gx_frame_1571) is the unshifted fill. In VR the shift
  becomes about half as many pixels of the eye's half of the copy (the eye's map scales s by 0.5 a),
  which thins the rim but cannot remove the fill.
- **The game's tags.** In gx_frame_1571 (flat) the tagged targets are drawn in a pass of their own
  near the start of the frame (draws #91-130: quads at the targets' places, the game's distant-craft
  sprites, with constant alpha `BP 42` = 0x120 / 0x140 / 0x160). The scene comes after, untagged.
  Which targets go into that pass is the game's choice. If it keeps only targets in its own (seat)
  camera's view, a TIE the head looks at outside that view is drawn (the culling turns with the head)
  but untagged: no fill. Not proven: no VR dump with the targeting computer open exists.
- **What settles it:** an F10 in the headset with Y held on a TIE that is not highlighted, and its
  `gx_frame_<n>.txt`. If the TIE's draws carry no `BP 42` tag, the game left it out (the next step
  is to find where the game builds that list, then test the seat's view against the head's view, as
  for the culling). If they carry a tag, the loss is in our copy or sampling.

### Test steps for the tester (headset)

1. `play_experimental_vr.bat` as usual (no new switch needed).
2. A fighter mission (Fondor, or any with TIEs). Hold Y with your head straight: the frame (bezel and
   arm) is around the box as on the TV. Keep Y held and look up, down, left, right: the frame
   should stay around the box (both move with your head), with no second frame left behind in the
   cockpit. Let go of Y and press it again: the frame swings in with the box as on the TV.
3. Check whether the frame sits exactly around the box in both eyes (not offset, not doubled), and
   whether cockpit struts cut through it when you turn your head.
4. If something looks wrong, run once with `set R2_VR_TC_FRAME=0` in the .bat (old behavior) and
   once with `set R2_VR_TC_FRAME=2` (both frames: the old one in the cockpit and the new one on the
   box), and press F10 in each.
5. TIE highlight (session 5 #14): with Y held, press F10 once with a TIE in the box and your head
   straight ahead, and once with your head turned 45-60 degrees so that a TIE is in the box,
   ideally one that is NOT highlighted. Optionally one with VR off at the same spot. Send the
   pictures, the `gx_frame_<n>.txt` files F10 writes next to them, and the log (look for
   `targeting computer frame:` lines).

## Session 6 (headset test steps)

### The line between the eyes, the targeting computer's lights, screen effects (inv-vrfx; session 5 items 1, 15, 17)

**Item 1 (Destrillion: a straight vertical line between the two eyes). Cause: unknown.** What the code
showed: each eye was half of the scene's viewport, `width * 0.5`. The tester's picture is 2185 wide and the
scene's viewport 2184.8 (the log: `its 2184.8x1350 copy`), so each eye was 1092.4 pixels: the left eye
over [0, 1092.4), the right over [1092.4, 2184.8), the left eye's scissor `ceil` 1093 wide (to column
1092), while the headset gets columns [0, 1092) and [1092, 2184) (`openxr.cpp onFrameEncode`, width / 2
rounded down). Column 1092, the right eye's first (inner) column in the headset, was inside the left
eye's scissor, and the right eye's picture began 0.4 pixels into it. Whether the left eye's draws reached
that column depends on how the GPU clips at a viewport edge that is not on a pixel boundary (exact
clipping: they do not). His pictures argue against this as the cause: the side-by-side pictures show no
line of their own at the boundary (column profiles across it in all 20 of the second log's F10s: a clean
step from one eye's edge to the other's, no band), and the last column of every picture is dark (not
drawn), which suggests the right eye's draws stopped at column 2184 and so were clipped at the pixel
grid. Changed anyway (it removes a real one-pixel overlap and the half-pixel shift): Aurora patch 0093,
each eye a whole number of pixels, [0, w) and [w, 2w) with w = width / 2 rounded down (as the headset
copy), each eye's scissor clamped into its eye. An even width is split as before (the same viewports and
scissors, except that a scissor can no longer spill a column into the other eye). The far right column
of an odd-width picture is no longer drawn (the headset never got it). Not ruled out: a glow or blur
pass reading a reduced copy of the side-by-side picture over the whole picture (it lands on itself, but
bilinear filtering at the middle mixes the two eyes' edges over about one texel of the copy: a soft
band at each eye's inner edge), the mission's lightning (straight bolts in the sky, in both eyes,
expected) and anything only in the headset's compositor.

**Item 15 (turning on the targeting computer changes the cockpit's lights). Cause: unknown.** Nothing in
our targeting computer code touches lighting: `vrTargetingDraw` changes texture matrices 7-9, the matrix
indices and the projection for its own quad and puts all of them back after it; `targetingOutlineBegin`
and `tcTagsBegin` (versus only: a split-screen half) change konst colors for one draw. The game itself
redraws the cockpit differently in the targeting computer's mode (flat headless runs of the asteroid
field, `/home/claude/game/tcb/st2`, `st3`: with Y held the cockpit is drawn with its screen frame and
dashboard, without it no cockpit at all in that view), so a change of the cockpit's look with Y is
probably the game's. Settles it: the F10 pair below, flat and in VR.

**Item 17 (weird screen effects in one scene). Cause: unknown** (no scene named). Gaps in the stereo
path that would look wrong in the headset, from the code:

1. 2D drawn from a copy of the scene that does **not** cover the whole picture: drawn once at the
   game's place in the side-by-side picture, so it straddles the two eyes or sits in one (as the
   targeting computer did before session 3; it is now drawn per eye, other such effects are not).
2. 3D draws reading a copy of the scene (refraction, heat haze, water): each eye reads the copy where
   the game's camera puts the point, across the side-by-side copy (both eyes, squeezed).
3. Big 2D pieces that do not cover the picture on their own (a flash, a fade or a vignette drawn in
   strips): the VR layers put them on the HUD panel or the sight plane instead of over the eye.
4. 2D from a copy that does cover the picture (glows, blurs) lands on itself, but bilinear filtering
   of a reduced copy mixes the eyes' inner edges (a band about one texel of the copy wide).
5. EFB peeks (the glow occlusion tests, setting "Hide glows behind objects", off in his logs) read the
   side-by-side picture at the game's screen point: the wrong eye and place. Not a cause with the
   setting off.
6. Render-to-texture passes in small viewports (under 400 wide) stay mono, from the game's camera
   (no head pose): effects built from them (reflections, the radar) do not follow the head.

To find which: Aurora patch 0094 logs 1-3 (`VR effects:` lines, the first 16 distinct ones, with their
place on the screen and the copy's size; `R2_VR_FX_LOG=0` turns it off). Log only; it changes no
picture.

VR off: neither patch applies (both only act with stereo on).

**Headset test steps (untested: not built or run when written).**

1. The line (item 1): play Deception at Destrillion with the build from inv-vrfx. Is the line still
   there? Close one eye, then the other: which eye has it, and is it at that eye's inner edge (toward
   the nose)? Does it move when you turn your head? If it is still there, set the window (or the
   resolution setting) to an even width, e.g. 2560x1440, and say whether it changes; the log's `eyes
   WxH` line gives the width per eye.
2. The cockpit's lights (item 15): in the same spot of the same mission, cockpit view, head still: F10,
   then F10 while holding Y; once flat (`play.bat`, VR off) and once in VR. Send the four pictures and
   their `gx_frame_<n>.txt` files (logs folder) and say what "the lights" are (the lit panels, the whole
   cockpit's brightness, the sky or fog).
3. Screen effects (item 17): replay the scene where they showed; F10 while they show; say whether they
   differ between the eyes (close one at a time). Send the log: the `VR effects:` lines say which kind
   of draw it is.
4. Nothing else should change: the HUD, the targeting computer's box and the scene in each eye as
   before.

## Session 6 (December 2, 2026)

### The cutscene skip indicator in the headset

**Untested on a headset.** Checked headless (below); the D3D12 path type-checked for Windows (clang,
MinGW-w64 headers, Dawn's `D3D12Backend.h`), never compiled with MSVC nor run.

**What.** The cutscene skip indicator (menu.cpp) drew only in the desktop window (the ImGui overlay),
so in the headset nothing showed while B was held. Now it also shows in the headset, drawn like the
window's (the same text, gold with a faint amber glow, no panel):

- while B is held: "HOLD B TO SKIP" with its track (faint gold) and its amber fill, in 1/32 steps;
- while a cutscene is skipped: "SKIPPING", pulsing (0.6 to 1.0 brightness, as the window's), with an
  amber slider running across its track every 1.25 s.

It is locked to the head (a quad layer in OpenXR's `VIEW` space) like the toast: 1.5 m away, 0.075 m
high (the same pixels per meter as the toast), 21° below straight ahead, as wide as its text (0.29 m for
both with Bahnschrift's stand-in, the condensed DejaVu). The toast sits at 17.5° and spans about 16.1° to 18.9°; the skip
indicator spans about 19.6° to 22.4°, so with both showing (a capture or a save state during a skip)
they stack without overlapping, the toast above. Over the eyes' projection layer and over the VR
screen's quad (cutscenes) alike.

**How** (`vr/skipbar_image.h`, `vr/openxr.cpp`): menu.cpp calls `vr::xr::skipIndicator(hold, skipping)`
each frame it draws (two atomics and a time; nothing without a headset session). The render thread
turns them into a step (`skipbar::stateOf`: the fill in 1/32ths, the slider in 1/32ths of its run and
the pulse in 8 levels on one 25.6 Hz tick), and draws and copies a picture only when the step changes:
at most 32 pictures for a whole hold, about 26 a second while skipping, none in between. The text and
its glow are drawn once per text (`skipbar::Painter` keeps them); a step only blends them with the
bars. The picture goes into a swapchain of its own by the toast's path (the toast's swapchain code is
now `CpuQuad`, shared by both: upload buffer, `CopyTextureRegion` on the eyes' copy list, acquired and
released under `s_xrCallMutex`), made the first time the indicator shows. `submitFrame` adds its quad
(last, over the toast's) while the game says one shows; if the game's thread stops saying so for half
a second, it goes. A failure to make its swapchain is logged and only turns the indicator off.

**Switch:** on with VR; `R2_VR_SKIPBAR=0` turns the headset's skip indicator off (the window's stays).
VR off: `skipIndicator` returns at once; the window draws exactly as before.

**Dec 8: SKIPPING waits half a second, at HOLD's size** (the tester's playtest of build 23, Ralltiir:
"whenever you skip the cutscene, right after the skip goes off, the word SKIPPING briefly flashes large").
Most skips of an in-engine cutscene end within 0.1-0.2 s (his log), so SKIPPING showed for a few headset
frames and was gone. It was also drawn at the window's 34 px text where HOLD B TO SKIP has 22 px, in the
same 0.075 m quad, so its letters were half again as tall: a flash. A skip can also take 3 s (refused:
no progress, `kStallSeconds`) or up to 180 s (a movie, a long wait). Now the headset's indicator goes
the moment the skip starts and SKIPPING shows only once the skip has lasted 0.5 s (the game's thread
stores the skip's start time in `skipIndicator`; `skipFed`, on the render and pace threads, reads it),
drawn at HOLD's 22 px. Short skips show nothing; long ones still show SKIPPING. The log says
`skip indicator in the headset: hidden as the skip starts`. The window keeps its SKIPPING.
`R2_VR_SKIPBAR_SKIPPING=1` shows SKIPPING at once (at the new size).

**Font:** the toast's (the window's own; without one, the bars alone show).

**Checked headless.**

- `tests/vr_toast_image_test.cpp` (extended): the indicator drawn as the render thread does and
  composited as a compositor would, over dark and light backgrounds: HOLD at 1/32, 16/32 and full,
  SKIPPING dim with its slider at the left and bright at 20/32, HOLD without a font; looked at as a
  PNG (it matches the window's look). Checks (PASS): no premultiplied color above its alpha, nothing
  outside the part the quad shows; a 1 s hold at 90 Hz makes 32 pictures (full at step 32), 2 s of
  SKIPPING 52; the fill is 14 / 237 / 474 pixels at steps 1 / 16 / 32; a state drawn again after
  another gives the same bytes as drawn afresh; nothing for no state. A first draw (the text and its
  glow) takes about 5 ms, each later step about 0.35 ms.
- `tests/vr_pacing_test.cpp` (now also B held 3-4 s, skipping 4-7 s, and on the VR screen held 15-16 s,
  skipping 16-18 s, with toasts at 5 and 16 s): with and without `R2_VR_PACE=1`, the indicator's quad is
  the last layer in every frame with it (layer 2 of 2, or 3 of 3 under the toast), over the projection
  layer in play and over the screen's quad on the VR screen, 0.289 x 0.075 m, 19.6° to 22.4° down;
  0 frames misplaced, 0 overlapping the toast (the toast's frames: 0 misplaced); it went when the game
  stopped saying so (3.99 s and 3.00 s shown); 0 call-order errors, 0 wrong display times, 0 discarded;
  45.0 / 60.0 fps as before (PASS). `R2_VR_SKIPBAR=0`: no indicator drawn or shown.
- `openxr.cpp` and `menu.cpp` compiled for Linux; `openxr.cpp` type-checked for Windows (D3D12 path)
  at each commit. The game was not linked, and not run headless with VR off: VR off only adds the
  `skipIndicator` call, which returns at once without a session.

### Test steps for the tester (headset): the skip indicator

1. Start a mission with an in-engine cutscene (e.g. the launch cinematic) in the headset. Hold B:
   "HOLD B TO SKIP" with a bar filling left to right should show low in the view (below where the toast
   shows), follow your head, and fill in about 1 s. Let go before it fills: it should vanish at once.
2. Hold B until it fills: the cutscene skips and the indicator vanishes at once; "SKIPPING" (as tall as
   HOLD's text) shows only if the skip takes over half a second (`R2_VR_SKIPBAR_SKIPPING=1`: at once).
3. Do both once with the cutscene on the VR screen (Settings > Controls > VR > In-engine cutscenes:
   FLAT SCREEN) and once in 3D.
4. While "HOLD B TO SKIP" shows, press F10 (a frame capture's toast): the toast should show just above the
   indicator, not over it.
5. Is it readable? Too big, too small, too low, or too close to the toast? Does it look like the
   window's (gold text, amber bar)?
6. In the log: `skip indicator swapchain: 1024x128, ...`, `skip indicator in the headset: "HOLD B TO
   SKIP" step 1 drawn ...` and `first skip indicator in the headset: copied`; look for
   `xrCreateSwapchain (the skip indicator)`, `xrAcquireSwapchainImage (the skip indicator)` or
   `xrEndFrame failed`. The toast's lines should be as before.
7. Once with `set R2_VR_PACE=1` too. `set R2_VR_SKIPBAR=0`: the headset shows no skip indicator (the
   window still does).
8. With VR off: holding B and skipping look as before in the window.

### Dec 3 (TIE targeting computer, pause)

The tester's headset session of Dec 3 (log `redthree_2026-12-03_01-22-26.log`, 01:22-01:41). **Nothing below
has been built or run**; each changed file was compiled with `-fsyntax-only` against Aurora with the
patch series through 0094.

**The captures.** The log has three frame dumps, all from the flight stick's F10 button, all in the
third mission (a Y-wing, chase view): gx_frame_54140 (923 s), 57361 (981 s) and 60297 (1031 s). None
shows the pause screen, the TIE Hunter's cockpit or a targeting computer. The missions: the TIE Hunter
at Fondor (51-116 s; `res_TieHunter_ply_su`, `cut_w05`), then a second craft (407-873 s; the frame
around the targeting computer worked there at 410 s), then the Y-wing (875-1048 s).

**F10 presses that did not register.** The three dumps are all the presses that reached the game. What
the code did with others: the flight stick's button is taken by `hotkeys::tick` once a retrace (hotkeys
work in play, in the pause screen and in menus alike, and the modifiers' muting does not stop it); a
press was dropped without a line while the F1 menu was open (only at 1097 s) or a hotkey was being set,
and any F10 while a dump was still being written (about 0.15 s) returned without a line. A keyboard F10
while the game's window does not have the keyboard's focus (in a headset, often another window has it)
never reaches the game. Nothing in the log says which happened to the pause screen's F10. Now the first
two cases are logged (`flight stick: frame dump pressed while hotkeys are off (...)`, `F10: pressed
while frame N is still being dumped`).

**1. The TIE Hunter's targeting computer followed the head. Cause: likely.** `vrTargetingDraw` took
every view of the targeting computer (the palette quad reading the frame copy) as the player's and drew
it head-locked. In the TIE Hunter it was drawn from 75.1 s on in every frame logged (75.1-75.2 s, 86.4 s,
103.8 s): a view shown that long fits the tester's "always on in the cockpit" (Y held for 28 s does not). Not
proven: no dump of it. **Now:** the view is the player's only while player 1's pad, as the game reads it
(after the flight stick's and the controller's mappings), holds Y, and for 6 frames after
(`R2_VR_TC_Y_HOLD=<frames>`, for a view the game still draws after Y is let go). Then it is head-locked
as before. Otherwise it is the cockpit's display, fixed to the cockpit as on the TV: each corner of the
game's quad (its extent in the game's view, read from the draw) goes on its line from the seated head
at `R2_VR_TC_SEAT_DIST` meters (0.5), through each eye's view (the head's turn and position, the eye's
offset, as sent to Aurora) and frustum. The quad stays a rectangle (no roll or keystone when the head
tilts) and still shows each eye's own scene behind it, tinted. A corner behind the eye: not drawn.
Its frame model (if any) stays with the cockpit too. `R2_VR_TC_MODE=old`: always head-locked (as
before); `R2_VR_TC_MODE=seat`: always fixed to the cockpit (tests). Log: `targeting computer:
R2_VR_TC_MODE=...`, then a line at each change, `targeting computer: the cockpit's display: fixed to
the cockpit (Y not held; its quad x ... y ...)` or `the player's: head-locked (Y held; ...)`.
Assumed: the game's targeting computer button is Y and it is held (as the earlier test steps); a game
setting that moves it to another button would leave it fixed to the cockpit (`R2_VR_TC_MODE=old`).
Not known: what Y does in the TIE Hunter (a bigger view, or the same one); the on-foot binoculars
(same quad: fixed to the view's place unless Y is their button).

**2. "The TIE was missing the targeting computer build" (the frame). Cause: likely, not proven.** All
three `targeting computer frame:` lines of the TIE Hunter say `0 draws head-locked; ended by a draw away
from the camera` (75.3 s, 86.4 s) or `in another viewport` (103.8 s): the first 3D draw after its view
was not a model near the camera. Either the TIE Hunter has no swing-in frame (its housing is part of the
cockpit, drawn before the view: consistent with item 1, a display that is always there), or its model is
further than 1.5 units. In the second mission the X-wing-style frame was found (origin x -0.68, z -0.21).
With item 1 the always-on display now sits in its housing in the cockpit, so nothing is missing around
it. If Y in the TIE brings a separate frame, the log now says how far the draw that ended the run was
(`its matrix's origin N units away ...; no frame model right after the view`, up to 8 lines) and
`R2_VR_TC_FRAME_DIST=<units>` (1.5) lets it take a farther one. Without a frame model the head-locked
view shows without one (as on Dec 3).

**3. The pause screen wrong for a moment. Cause: likely (the log fits; no picture).** Play ended 20
frames after the HUD's pieces and the scene stopped, so the pause screen's first 20 frames were drawn
for two eyes: its background, a 2D copy of the stereo frame that does not fill the picture (the
two-pass pause screen), drawn once across both eyes, and its crest. Log: `VR effects: 2D from a copy of
the stereo scene (512x450) not filling the picture, drawn once across both eyes: x -1.00..1.00 y
0.00..2.00` at 98.70 s, `VR layers: screen (...) 3D scene 20 frames ago (66 draws)` at 99.02 s; the same
switch after 20 frames at 110.3 s and 116.1 s. **Now** (`vrLayersFrame`): Start pressed in the last 30
frames and a frame with no HUD pieces and under 200 scene draws (HUD panels on, no cinematic) is the
pause screen: the screen from the next frame. Its first frame is still drawn as play (the layers are
chosen at the start of a frame from the one before). Log: `VR layers: the pause screen at once (...)`.
`R2_VR_PAUSE_AT_ONCE=0`: after 20 frames, as before.

**the tester's direction (Dec 3, 01:56): Y in such a craft brings up the head-following view; a border
for it.** Not known (no capture with Y held in the TIE Hunter) whether the game draws a view of its
own on Y there or keeps the cockpit's display. Both are handled: the cockpit's display is known by
its place (the quad last drawn with Y not held; the game's camera is the seat, so it does not move in
the game's view). With Y held, a quad at that place while another quad was drawn in the same frame or
the 2 before stays fixed to the cockpit and the other is head-locked; a quad alone is head-locked
(the cockpit's display itself, moved to the head while Y is held). Log: `targeting computer: the
cockpit's display beside the player's view: fixed to the cockpit` for the first case.

The border: the X-wing's frame (65 draws) can not be replayed in another craft or mission. Its draws
read their vertices from the level's arrays and their textures and palettes from guest memory that
another mission overwrites; keeping them, in memory or in a file, means copying every array, texture
and palette with about 20 registers a draw into a form Aurora can take from the host, and none of it
could be tried here. So the border is our own, the same in every craft and session: a beveled band
around the view (gunmetal, lighter at the inner edge; 6% of the view's width, the same angle at the
top and bottom), drawn into each eye with the view's map, so it is head-locked with it, over
everything, with no depth or alpha writes (the alpha holds the targets' tags). It shows after 10
head-locked frames in a row with no frame model of the game's after the view; an X-wing's model
stops it the frame it shows. Log: `targeting computer: no frame model after the view for N frames:
our border drawn around it`. `R2_VR_TC_BORDER=0`: none (none with `R2_VR_TC_FRAME=0` either).

#### Test steps for the tester (headset)

1. `play_experimental_vr.bat` as usual. The TIE Hunter (Fondor), cockpit view, Y not held: the
   targeting computer's display should sit in its place in the cockpit, as on the TV, and stay there
   when you look around (not follow your head). Lean forward and sideways: does it stay in its
   housing, or swim in front of / behind it? If it floats, try `set R2_VR_TC_SEAT_DIST=0.3` and
   `=0.8` (meters) and say which sits right.
2. Still in the TIE Hunter, hold Y: the head-following targeting computer should show while Y is held
   and go back to the cockpit's display when you let go. After a moment (a sixth of a second) a gray
   border should be around it, following your head with it. Is the cockpit's own display still in
   its place while Y is held, or gone (then the game draws one view)? Does the border look right
   (width, color), or is it too thick, too thin, misplaced in one eye? Press F10 once with Y held
   and once without, head straight, and once without Y with the head turned 45 degrees.
   `set R2_VR_TC_BORDER=0`: no border.
3. An X-wing (or the second mission's craft): hold Y. As in session 6: the view and its frame (bezel
   and arm) follow the head, with no gray border (at most one frame of it, after the TIE); let go:
   both go. While letting go, does any of it jump to the cockpit for
   a moment before it goes? (If so, try `set R2_VR_TC_Y_HOLD=20`.)
4. Pause (Start) in flight, several times, cockpit and chase view: the pause screen should go straight
   to the flat screen, with at most one odd frame. Press F10 right as it opens.
5. On foot with binoculars (if a mission has them): do they behave? Note which button opens them.
6. If anything is wrong: once with `set R2_VR_TC_MODE=old` (the old head-locked view always) and once
   with `set R2_VR_PAUSE_AT_ONCE=0`, with F10s.
7. Send the log and the F10s. In the log: `targeting computer: R2_VR_TC_MODE=`, `targeting computer:
   the cockpit's display` / `the player's`, `targeting computer frame:` (with the distance now),
   `VR layers: the pause screen at once`, and any `frame dump pressed while hotkeys are off` or
   `F10: pressed while frame`.

### Dec 3 overnight (no headset): unit tests, review, two fixes (branch `vr-s6-fixes`)

**Unit tests, run on Linux** (`openxr.cpp` compiled alone against Aurora with the patches through
0094 and linked with each test; the game itself was not built):
- `tests/vr_head_pose_test.cpp`: all passed.
- `tests/vr_toast_image_test.cpp` (DejaVu Sans): PASS, 0 bad pixels; the skip indicator 0.309 x 0.075 m.
- `tests/vr_pacing_test.cpp`: PASS, 45.0 fps on the game's thread, 59.9 with `R2_VR_PACE`; poses
  right; toast and skip indicator 0 misplaced, 0 overlapping, 0 call-order errors.
- `tests/vr_cull_cover_test.cpp` no longer linked (it lacked a stand-in for
  `aurora::gfx::current_frame`, which `openxr.cpp` calls since `R2_VR_PACE`): fixed, runs (it measures;
  it has no pass/fail).

**Read for bugs** (session 6: the cockpit-fixed targeting computer, the border, the pause at once,
Y held with an always-on display, the flight stick page's click, the F10 lines, Aurora 0093). The
cockpit-fixed math checks out against `viewFromHead` (row-major, p' = R^T (p - e)) and
`gxPerspective` (the eye's NDC is (2 tan - (r + l)) / (r - l)); the border's state is all put back
from the shadows (the bridge's own writes do not change them). Two bugs, fixed:
1. **The border around the cockpit's display too.** With Y held in a craft whose cockpit shows the
   view all the time, if the game draws the cockpit's display after the head-locked view in the same
   frame, the head-locked view's frame run is still open then (2D draws do not end it), and the border
   was drawn a second time around the cockpit's display, in its housing. Now only around a
   head-locked view.
2. **The border off the view by the scissor box offset.** The border's projection was sent with a raw
   XF write; the view's own draw goes through `sendProjection`, which moves 2D by the box offset (a few
   pixels in some passes). Now the border goes through `sendProjection` too.

Not changed, noted for the headset: a craft's first frame of the targeting computer after a craft
without a frame model can show the border for one frame (the count of frames without a model carries
over); the on-foot binoculars are fixed to the view's place unless Y opens them (as said above);
when the cockpit's display is drawn before the game's own Y view in the first frame of Y, that one
frame has it head-locked.

#### Headset steps for these (add to the Dec 3 steps above)

1. TIE Hunter, hold Y, head straight, then turned 45 degrees: one gray border only, around the view
   that follows your head. The cockpit's display (if it stays in the cockpit while Y is held) has no
   gray border in its housing. F10 with Y held, both head positions.
2. Same, look closely at the border's inner edge against the view in each eye: no gap or overlap of a
   pixel or two on any side (left eye and right eye alike).
3. TIE Hunter, then an X-wing (or the second mission's craft) with Y: at most one frame of the gray
   border, then the X-wing's own frame.
4. Log lines: as in the Dec 3 steps; nothing new.

## The camera log (`R2_VR_CAM_LOG`, branch `vr-cam-log`; nothing in the game changes)

Why: the game's fixed on-foot camera angles look odd in the headset, and a first-person conversion
is not wanted; the plan is to redo most of them for VR. That needs each camera the game cuts to,
mission by mission. `R2_VR_CAM_LOG=1` (off by default) logs them; `=2` logs every camera (flight,
cinematics, menus) for comparison. Only read at each retrace (`camLogFrame`, hle_game_glre64.cpp).

Where the game keeps them (generated code): the frame's camera update `0x7F3A8DEC` runs
`CameraUpdate` (`0x7F3AA460`) on each viewport's camera (count: the byte at `0x7F837F7D`; 16-byte
records from `0x7F837F1C`, +4 the camera, +8 the viewport). The camera: +0x00 position, +0x18
forward, +0x30 left, +0x48 up (the camera-to-world matrix at +0x184 is built from them, the view at
+0x1E4 is its inverse), +0x60 which field of view is given (horizontal +0x64 or vertical +0x68, the
game's units), the tangents +0x6C / +0x70 (after the aspect +0x90, which wide screens and the
headset widen), near +0x94, far +0x98. The player: `rd32(r13 - 0x790C) + 9960 x player`. +4 is
the craft the player controls (as the HUD reads it), position +0x334 as in the fighters; on foot it
gave nothing (a Hoth run: no player on all 51 on-foot lines). +0xC is the player's body, which the
enemies' aim and chase code (0x7F4CC878, 0x7F4D4F14, 0x7F4D9220) and the ground route finder
(0x7F4E6A60) read for every player: position +0x84, rotation the 3x3 at +0x60, class +0xC0. The line
gives the body's position and, when there is one, the craft and its +0x334.

The level: the game's level number at `0x7F66C9F0` (the newest of 8 levels played; `0x7F3229C4`
returns it; the level start `0x7F31A1C4` shifts the others and puts the mission select's choice,
r13 - 0x7CA4, there; the hangar's mission table in BuildHangar `0x7F334490` uses the same numbers,
0x20 Raid on Bespin), with the name the level's real-time cutscenes carry ("B_06_Executor" from
"B_06_Executor.01c00") once one has played in it. A cutscene left from the level before (the front
end's "frontend.05c00", which the Hoth run printed as the level) is not taken. `level: now N` and
`level: N, cutscene X seen` lines mark the changes.

A `vrcam` line at each cut (a jump or a turn far beyond the camera's own smoothed movement), a new
camera, a field-of-view change, a change of context (on foot / flying a fighter / in-engine
cinematic / movie / not in a mission), and while a camera follows the player at most once a second
when it moved 10 units or turned 45 degrees since its last line; at most 8 lines a second. Each
line: why, the level (its number and, once seen, its cutscenes' name), the guest
time and retrace, the view, the camera's address and cut number, position, forward (heading,
pitch), up, field of view (vertical and horizontal, the tangents, the game's own values), near and
far, and the player's body, position, distance, how far ahead and how far off the view's axis
(then the craft, if any).

Not found: the game's own camera mode (which controller placed the camera). The camera's address
and the context stand in for it; finding the writers of camera +0x00 / +0x18 is the next step.

## The chase view's world scale (`R2_VR_CHASE_SCALE`, branch `vr-chase-scale`)

Plan item 6 ("a second scale setting once stereo runs"): in the chase (third-person) view the head
looks around from the chase point at the cockpit's scale, the craft life size a few metres ahead.
`R2_VR_CHASE_SCALE=<factor>` multiplies the world scale (`vr_scale` / `R2_VR_SCALE`, 1 unit a metre)
by the factor while the chase view is on: the eyes, their separation and the head's movement grow
by it in game units, so the craft and the world look that much smaller (a model on a table at 5-10).
Unset or 0: off, one scale everywhere as before. The HUD panel, the sight plane and the screen keep
their sizes in metres (their distances go through the same scale).

Telling the chase view from the cockpit view: the game keeps no view flag that was found. The
player's fighter is known (the fighters' rate step, `hle_FighterRates`, ran for it within the last
10 retraces) and so is player 1's camera (the first viewport's, `0x7F837F1C` +4: +0x00 position,
+0x18 forward). The fighter's origin (+0x334) is at or behind the eye in the cockpit view (the
cockpit sits ahead of the craft's middle) and well ahead of the camera in the chase view:
`vr::ChaseDetect` (head_pose.h, unit-tested) calls it the chase view after 5 retraces in a row more
than `R2_VR_CHASE_AHEAD` units ahead (3), and the cockpit after 5 at or under it; never in a
cinematic or on foot, and walkers and other craft that do not run the fighters' rate step keep the
one scale. The log: `chase view on (the fighter's origin N units ahead of the camera): world scale xF`.

## A calmer in-engine cutscene camera (`R2_VR_CUTSCENE_CAM`, branch `vr-cutscene-cam`)

Session 5 item 16: the in-engine cinematics' camera is "super wonky" in the headset - the head's
turn and place are added to the game's moving, cutting camera (by design so far, since session 3).
`R2_VR_CUTSCENE_CAM=<mode>`, unset or 0: as before. Only during an in-engine cinematic drawn in 3D
(the frame before was one: `vrLayersFrame`'s "in-engine cutscene in 3D"); play, movies and the flat
screen are untouched.

- `1`: the head's turn only. The eyes keep their turn and their separation, not the head's place
  (`vr::rotationOnly`): leaning and moving about do not move the view, so a cut never lands the
  eyes somewhere odd relative to the shot.
- `2`: recentred at each camera cut (and as the cinematic starts): the seat of the head at the cut
  (`seatOf`: its place and its turn about the vertical) becomes the origin (`vr::recentred`), so the
  new shot's camera looks where the head looks then; the head's movement after the cut moves the
  view as usual. Pitch and roll stay the head's.

The cut (`cameraCuts`, hle_game_glre64.cpp): player 1's camera (the first viewport record at
`0x7F837F1C`, +4; +0x00 position, +0x18 forward) read when the renderer starts a frame (after the
frame's camera update, before its draws), so the first frame of a new shot is the first one
recentred. A cut is another camera, or a jump or turn far beyond the camera's own recent pace
(`vr::CutDetector`: more than 2 units and 6 times the smoothed step, or 25 degrees and 6 times the
smoothed turn; the first movement of a shot only sets its pace). Unit-tested, with the eye math.

How (`vr/openxr.cpp`, `cutsceneAdjust`): the eyes are changed in `beginFrame` before the culling
(`noteReach`) and the HUD panel's follow see them, so what is culled, followed and drawn agree; the
stereo test (`R2_STEREO_TEST`) does the same to its eyes. The layer submitted to the headset keeps
the real poses: in mode 2 that places the game's camera at the cut's seat in the room (a rigid
placement, so the compositor's reprojection stays right); in mode 1 the view stays with the head's
place by design. Log: `in-engine cinematic: view recentred (a camera cut, cut N) ...` (mode 2),
`in-engine cinematic: the view follows the head's turn only` (mode 1), `camera cut N in a
cinematic (camera ...)`.

## Dec 7 session (branch `vr032-cull`): culling, the aim reticle's shape

From the tester's log of 18:20 (the `red_three_vr2` build) and six F10s.

- **Culling hold on this line.** With `R2_VR_TERRAIN_ROOM` opt-in, `headCullNow` held the eyes'
  volume (1.43 x 1.12 in the log, hypot 1.8) to 0.9 x tan 62.5 = 1.73 every frame. The hold now
  follows the rows the views really got (`vrCullRoom`: 0.3.2's 8x read back from view +0xCC); no
  terrain, no hold. That is the VR default; the angle's widening (`R2_VR_TERRAIN_ROOM=1`) stays
  opt-in and no longer stacks with the 8x (the span scale shrinks by the angle's widening). Every
  pair written for the volume (turned, or the reach for a camera that does not turn) is held within
  that room; `R2_VR_CULL_FAR` is ignored where the rows have no room for it. VR off: the hook writes
  nothing more than before. The tester's build had terrain room on, so this is not what blacked out
  37158.
- **Cameras that cannot turn.** A culling copy held (+0x3F4), rebuilt after the volume (+0x3F8,
  0x7F3AAB90) or not fresh was not turned, yet narrowed to the eyes' width around the game's
  camera. Those now get the eyes' reach from straight ahead, both ways, within the room.
- **Still unknown (35800, 37158, 26143).** 35800 (AT-ST, head 32 left): the dump has next to no
  geometry below about 20 degrees under the game camera's axis in any direction - the floor under
  the walker is not drawn although the turned volume reaches 55 degrees down: a second culling
  stage with the game's own vertical tangent is the lead. 37158 / 26143 (in-engine cutscenes, head
  57 right 50 up in 37158): under the horizon nothing past about 600 units; the sky dome (one draw,
  1764 vertices, ~35,000 units) ends above it. F10 now writes the head, eyes and `vrCullNote`;
  A/B switches: `R2_VR_CULL_KEEP_TAN=1` (a second stage reading the tangents), `R2_VR_CULL_FAR=2`
  (ground beyond the culling distance), `R2_VR_CULL_ALL=200` (the volume itself).
- **Aim reticle too wide** (14602, 23201): the sight plane spans the widened camera (aspect 3.56)
  while the reticle is laid out for the picture (1.33): 2.7x too wide. Scaled back about its point
  (`vrSight2DBegin`; `R2_VR_SIGHT_2D=0`: as before). Engine glows and projected sprites on the sight
  plane are laid out the same way and likely as wide (not changed).
- **TIE green box** (48817): the targeting computer fixed to the cockpit, 0.33 x 0.60 of the game's
  NDC through the widened tangents (25 x 17 degrees). Not changed: whether the game projects that
  quad or lays it out in 2D decides which shape is right; a flat F10 with the same view settles it.
- **Sky line**: visible in 14602 and 23201 (a straight line across the sky at the same height in
  both eyes) and 26143. Not changed; candidate: the cloud ceiling fades by the game camera's depth
  (KNOWN_ISSUES, Aurora 0090) while each eye clips at its own far plane.
- The log also has one frame with 25,516 draws dropped at 665 s (indices 5.18 of 5.24 MB): the
  index buffer is not scaled for stereo as the uniforms are.

## Dec 8 session (branch `fix-vr-turret-1`): the gun turrets on foot (Relics of Geonosis)

From the tester's log of 17:48 (build 23) and his F10s on the turrets (pictures 67919 to 84650; the
only frame dump on a turret is 123773, head 81 degrees right).

- **Aim reticle drawn as half a ring** ("you can only see the green on the half side of it", "reticle
  broken looking down / up"). The reticle is one piece of TargetingHud (the `7E5C5231` bracket), 2D on
  the near plane (orthographic 1 0 1 0 -0.001 -1, vertex z 0), on the sight plane. A layer's depth
  was the draw's own times the distance of the layer's *center* along the eye's forward axis, while w
  is each point's own distance (`vr_layer_projection`): z / w = 0.9999 dist / w, past the near plane
  and clipped wherever the point is nearer than the center. The sight plane is square to the seat,
  so with the head turned that is one half of it, cut along a line through its center - and a
  turret's reticle sits at the center. In all seven pictures the half that shows is the one this
  predicts from where the reticle sits in the eye (right of the eye's axis: the left half; below it:
  the top half; 83867, left of and above it: the bottom right). Aurora patch 0150,
  `R2_VR_LAYER_NEAR=1`: for a draw on a layer the vertex shader lowers clip z to 0.9999 w
  (`depth_range.z`, 0 for every other draw), so near-plane 2D lies a hair inside the near plane all
  over the layer and nothing on a layer is cut by the near plane. Every depth below that is
  exactly what it was: 2D that carries a depth of its own on the sight plane (engine glows, the
  markings on targets, the flight reticle) is hidden by the scene and ordered as before. (A first
  version changed the layer's depth row for every orthographic draw; that would have moved those
  depths, past the far plane on the near half.) Off unless set: not built or run yet, and to be
  judged on a flight state's glows, markings and reticle as well as on the turret.
  `R2_VR_SIGHT_TOP=1` avoids the cut too (constant z / w) but puts the reticle in front of
  everything. Likely also behind the earlier "reticle occluded as I look in other places" (Dec 1,
  item 11); a reticle off the plane's center is cut only when the line through the center crosses
  it.
- **Gray slabs high in the sky** ("a gray line at the top of the screen", 80738, 86520). The level's
  cloud sheets: 16 quads of 800 to 2,300 units at 760 to 940 above the ground, blend 0054AD, drawn
  after the sky dome (123773: draws #2474-#2489), each with its own alpha in TEV register 0 (0, 105
  and 255 in that frame) and the depth fade of Aurora 0090 (clear only past about 1,350 units of the
  game camera's depth). Below about 30 degrees of elevation they are the soft haze the flat game
  shows; above it they are opaque rectangles the flat camera (20 degrees up from its axis) never
  reaches. Not changed.
- **A shadow without its caster** (84650, 123773). In 123773 three shadows are drawn on the ground 7
  to 13 units away, 75 to 110 degrees right of the game's camera (draws #3068-#3072: terrain cells
  drawn again with a projected texture, depth equal, a texture matrix each), and no model within 25
  units of the camera: the gun (ahead of the game's camera, outside the turned culling volume and
  the eyes) and whatever casts them. Not settled which objects they belong to. Not changed.
