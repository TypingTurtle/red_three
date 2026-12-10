# Known issues

Problems that are understood but not properly fixed yet. Once Issues are enabled on GitHub, these move there.

## Other releases (Europe, France, Germany, Japan): new in 0.3.2

- **Saves stay with their release.** Each release keeps its own memory card file (`GLRP64_A.raw`,
  `GWXJ13_A.raw`, ...). A USA save does not carry over, and a card file copied across (renamed or
  retagged) is reported by the game as corrupt.
- **Language (European discs):** set it in Red Three's settings (Gameplay > Language); it takes effect
  at the next start, as on a console. The game's own subtitle language option is separate, so the
  menus and the subtitles can end up in different languages.
- **Japan: button prompts on the craft-select screen** show GameCube buttons with Xbox and
  PlayStation controllers until that screen's texture is added to the prompt list.

## Yavin base: Luke sometimes drawn black in a doorway

On foot in the Yavin base, Luke can turn solid black when he stands right at the edge of a room, in a
doorway. His light comes only from the room's lightmap, and at the door edge he reads its very last
row, which is dark. This release fixes two causes that left wider dark bands in the lightmaps (Aurora
patches 0095 and 0104; `R2_NO_RTT_STRIPS=1` and `R2_RTT_STRIPS_AS_2D=1` turn them off). Dolphin draws
him lit at that spot, so the dark row is Red Three's; a fix is being worked on. A step further into the
room he's lit.

## The picture jumps when a cinematic switches letterbox

When a cinematic switches between the letterboxed and the full-height picture, the picture jumps
(rescales) for a moment. A hold that hides the short full-height blip is in this release but off by
default (`R2_MODE_HOLD=15` turns it on); it needs more testing.

## Versus at 21:9: the targeting computer's corners are chipped

Seen in versus at 21:9 (Y-wing): the left corners (top and bottom) of the targeting computer's frame
are cut off. Being looked at; may be fixed in a later release.

## Y-wing bomb sight: a stutter in its picture

With the whole wide view on, the bomb sight's picture fills its frame, also when banked hard (fixed in
this release; `R2_NO_WIDE_PICTURE_SS=1` brings back the old layout). The bomb picture still stutters
(only the picture, not the game). Cause found (December 2026, 8-frame captures): the game's own bomb
camera sits about 325 units ahead of the ship and that lead jumps by up to 1 unit a frame (once 11),
while the ship moves evenly; Red Three shows the camera exactly. Dolphin shows no stutter, so the
cause is in Red Three; a fix is being worked on. To capture it: fly level with the stutter visible, start with `R2_F10_FRAMES=8`, press F10
once, and send the log and the `gx_frame_*` files.

## Hangar shadows flicker with the exact box offset / viewport placement

The hangar's shadows (co-op and single-player ship select, and the X-wing's shadow as it flies out of
the Yavin hangar: Dolphin draws it steadily until it fades as the ship leaves the ground) flicker when drawing areas are placed exactly where the GameCube puts them. The water's ripple map needs that exact placement, so for now Red Three uses it for the ripple map only and the old placement everywhere else (commit 343ddb3).

### Background

The game sets the scissor box offset field to 171. The SDK writes it as `(offset + 342) >> 1`, so that means no offset. Dolphin places viewports at `xOrig - wd - 2 * field`, which agrees.

Red Three's bridge (`src/runtime/gfx/gx_bridge.cpp`) used to read the field as `2 * field - 340`, which gives an offset of 2. Aurora reads viewport origins with a bias of 340 instead of 342. The bridge made up for the 2 pixels by shifting the projection inside a viewport that sat 2 pixels lower and to the right. Geometry landed in the right place, but the first two rows and columns of every viewport were clipped and never drawn.

- **Water:** the ripple map is drawn every frame into a 256x256 viewport at the EFB's corner, copied to IA8 and tiled across the water. The undrawn rows and columns showed as a line along every tile edge. The exact placement fixes it.
- **Hangar shadows:** with the exact placement everywhere, they flicker and show as blocky dark squares on the floor, at 1x, 3x and "Window size". With the old placement they're fine.

### What's known

Comparing F10 captures from the two modes, the bridge sends Aurora identical scissors and equivalent viewports and projections. The only difference is which edge pixels get drawn.

The shadow silhouettes are drawn into 96x96 and 224x224 viewports at the EFB's corner, with a scissor one pixel inside (343-436 for 96x96). They're copied twice (clear off, then clear on), plus a 96x96 pass at EFB x=512. With the old placement, the silhouettes have a 2-pixel empty border at the top and left; with the exact placement, 1 pixel. My guess is that something downstream needs the wider border, such as how the shadow textures are reduced or sampled near their edges. Not confirmed.

### To reproduce

- `R2_BOXBIAS=342` places every viewport exactly (`run_exact_offset.bat` on the test PC).
- Go to the hangar or ship select and watch the floor shadows.
- F10 dumps include `SENT` lines showing what the bridge passes to Aurora.

### Fix

Find what in Aurora or the bridge depends on the old placement for the shadow passes, then use the exact placement everywhere and remove `rippleMapViewport()` and the `legacyBoxBias()` path.

## Short pauses at cuts into cutscenes and at the hangar launch

**Idle skip (November 2026, needs a test on a real PC):** most of a pause was the game idling - waiting for retraces across its video mode switch and for disc and ARAM completions. While the VI is off or no frame has come for 40 ms, an idle wait for an event at most 50 ms away now jumps the guest clock to it (`idleSkip` in events.cpp, part of Fast loading; `R2_NO_IDLE_SKIP=1` turns it off). The stall reports say how much was skipped. It can't be measured in the cloud (its software renderer is too slow).

The picture holds for about 0.13–0.15 s when a mission cuts to a cutscene (Relics of Geonosis: the ships arriving, the transport leaving) and for a few frames at the hangar launch. It's noticeable at 60 fps.

### What's known

- The game does this itself: it stops drawing while it loads the cutscene's data and sets it up, switches video modes (VI off, then 304-line letterbox: two retraces), and pages code and data in from ARAM. A GameCube pauses (or shows black) here too, for longer.
- Red Three made it much longer; fixed in November 2026: the timer thread slept ~0.5 ms after every event, so each of the game's ~640 back-to-back 4 KiB disc reads took that long (mission load 2.3 s → 0.4 s, the cut 0.5 s → 0.15 s); fast loading's disc command overhead is 0.05 ms; frames the game draws while the VI is off are shown; with widescreen, the one frame drawn for the old XFB height at a cut is skipped.
- Tested and ruled out: keeping cutscenes letterboxed in widescreen (`R2_NO_LETTERBOX_FILL=1`), near-instant disc reads (`R2_DVD_OVERHEAD=5`: removes the small hitch at the hangar launch, ~18 ms off the cut).
- `R2_STALL_MS=<ms>` with `R2_STALL_DETAIL=1` reports short hitches with every function's share; `R2_COPY_LOG=1` shows the frames around a cut.

### Fix ideas

Have the game load the next cutscene in the background while it keeps playing (prefetch its resources ahead of the trigger), or come back with fresh ideas once more of the game is understood.

## One-off crash on the title screen (unconfirmed)

Log 23:41:25 (play.bat, 16:9, the build with Aurora patch 0041): the game's own code read address 4 at 0x80006800 (called from 0x80007A18, a per-frame walk over an engine list; 0x800078E8 < 0x7F3B73F8) while buttons were being pressed on the title screen. The next launch of the same build was fine. If it comes back, take patches 0039-0041 out one at a time.

## Water lines at fractional widescreen scales (fixed)

Lines along every water tile's edge at 16:9 "Window size" (none at 4:3 or 1440p): the ripple map was drawn and copied at a fractional horizontal scale (6.67 at 5x). Patch 0041 draws scratch render-to-texture passes at one scale on both axes. Confirmed fixed.

## Wide culling (issue #1): water looks off

`R2_WIDE_CULLING=1` widens the game's own camera so objects at the sides of 21:9 and 16:9 screens are no longer culled. It plays through Geonosis without crashing now (the crash was a texgen count of 9, clamped in `patches/aurora/0037`), and the edges look right. But the water looks wrong with it on and fine with it off, so it stays off by default.

### What's known

- The water is drawn with 2 indirect stages and 6 texgens: a ripple map (256x256, drawn every frame at the EFB corner) and most likely a copy of the screen for refraction.
- With wide culling, the camera's projection reaches Aurora already widened (aspect 2.528 at 21:9) and Aurora leaves it alone. Without it, Aurora widens the 4:3 projection itself. If one of the water's texgens maps positions to the screen copy with a matrix built from the camera, the two cases sample the copy differently.
- An F10 dump over water with wide culling on: `gx_frame_3157.txt` (first level, 21:9).

- Screenshot (21:9, first level): the river is almost black, with faint diagonal lines where the water's tiles meet.
- The dump shows no separate reflection camera: the frame draws the ripple map (256x256), a 32x32 and a 48x48 pass, an 8x8 pass at EFB x 514 (most likely the sun-visibility test the game reads back with EFB peeks), then the scene. The water's texgens use world-space matrices (0x84, 0xA8) and post matrices 0x584 / 0x5D8, not a screen projection, so the screen-copy idea above looks less likely.
- Edges cull again while the game turns the player around at a map boundary. That camera probably doesn't go through the camera update (0x7F3AA460) the HLE widens; MTXPerspective's third caller (0x7F59EB10) is a candidate.

- Crash (log 23:20:46, 21:9): 1.6 s after the first widened frames, on a loading frame, fiber 4 read an unmapped address (5C06CA09) at 0x7F3E5FB0 (inside 0x7F203E28, a reader called from 0x7F3E6AAC). The earlier runs with the texgen clamp didn't crash. Likely the same overflow that makes the texgen count 9: some per-frame list sized for the 4:3 view takes more entries than it holds and corrupts memory. The clamp hides the symptom in the renderer, not the overflow. GXSetNumTexGens (0x7F63772C) callers with computed counts: 0x7F2F2FBC (r26 = 4 or 5), 0x7F3B5474 (`lbz r3,7(r28)`); the 9 seen so far came through display lists called from main.dol (0x8000902C) and the 0x7F395998 / 0x7F399520 path.

Found and fixed (November 2026), from a headless run in the cloud from a save state, with R2_WATCH on the texgen counter: it isn't a list. The game's texgen allocator (0x7F3B55FC) has no limit, and with the wider camera some draws get a 9th texgen (more projected shadows or light layers on them, through 0x7F3D2250 and the layer loop 0x7F3C74A0). The SDK's GXSetTexCoordGen2 (0x7F6374AC) then indexed its 8-entry matrix-index jump table with 8 and jumped into whatever followed it. `hle GXSetTexCoordGen2` now drops a texcoord past 7 (logged as "GXSetTexCoordGen2 for texcoord 8 ... dropped"), and Aurora clamps the count (patch 0037). Runs from the save state and through the attract mode at 21:9 with wide culling no longer crash.

### Next

Check the water and the map-edge turn-around with wide culling on, then consider turning it on by default. Compare with wide culling off at the same spot (is the water dark there too?). Get a real picture of it (F10 only dumps GX commands), compare the water's texgen matrices with and without wide culling, and see which texgen reads the screen copy.

### Stutter comes first

Decision after the Geonosis run: the cutscene and hangar stutter above matters more than the culling. Widescreen isn't worth much if the game doesn't feel smooth.

## Guns of Dubrillion, reported 2026-11-24 (16:9, 2160p, build of 17:56)

Captures (text and picture) are in `Playtesting\user\logs`; the numbers are the `gx_frame_<n>` files.

| Issue | Captures | What they show | Next step |
| --- | --- | --- | --- |
| Sky: a hard horizontal line, a flat band below the clouds (FIXED on fix-skyline, Aurora 0090; confirm on the test PC) | 80376 (flight), 104881, 110006 (intro cutscene), 129638 (AT-ST cockpit), 41837 | Cause: the cloud ceiling (a 21x21 grid of quads drawn after the sky dome, blend 0054AD) fades out with eye depth through texcoord 1: an STQ texgen from position whose post matrix (XF 0x5D8) has a zero q row, so q = 0, and s = -0.0003 z - 0.82 (flight) or -0.0045 z - 6.06 (Ralltiir, Dubrillion) into a 256x4 I8 ramp (0-255; alpha times 1 - ramp). The console does not divide by q = 0: s and t are halved and clamped to [-1, 1] (Dolphin: 'Rogue Squadron 3 (Hoth sky)'), so the fade runs from s = 0 to the projection's far plane (s / 2 = 0.99 there in Dubrillion). Aurora divided by 0: s jumped from -inf to +inf where it crosses 0 and the ceiling vanished beyond that depth in a straight line (the line in all five captures; the sky dome and band below it were the 'flat band'). Not depth: the earlier depth-at-the-seam lead was wrong. | Fixed by Aurora 0090 (specialized and uber shaders): halved and clamped per pixel for projected texgens. Dolphin clamps per vertex; that left a second hard line at the far plane (the ceiling's cells are ~2400 units against a ~450 unit fade), so it is per pixel here. Switches (tests): R2_TEXGEN_Q0=0 the old division, =v Dolphin's per-vertex clamp. Checked headless in Guns of Dubrillion's launch cutscene at 4:3 and 1.896 (keep/skyline/results). Untested: Deception's Y-wing section and Ralltiir (not reachable headless here); a Dolphin or GameCube picture of the same spot would confirm the fade. |
| Cutscene: scenery missing at the picture's edge | 104245 (black wedge, bottom left), 104521 | Letterboxed frames keep the game's own 4:3 culling volume while the picture is opened to 16:9. | The wide-culling hook (`hle_game_glre64.cpp`) for letterboxed frames. |
| Missile lock indicator away from its target; AT-ST crosshair moves between cockpit and chase view | 112901, 129638 | 2D sprites that follow a 3D point are placed by the HUD rules (kept 4:3, anchored) instead of over the widened picture. Same family as the on-foot target indicator and the targeting computer highlights. | Identify these draws and give them the screen-space rule (`screenSpace2D`). |
| Shadows too dark (hangar floor black): not reproduced in 0.3.2 | 156639; headless Dec 4 (Relics of Geonosis craft select, frame 3236), Yavin hangar frame 5098 | The frame opens with orthographic passes into the 224x224 area at the EFB's corner (shadow maps, one per shadow caster: 17 in the craft-select hangar), each copied twice: a Z8 depth copy without clearing, then a half-size R4 (red channel) copy that clears to black. The floor patch uses both: alpha = (depth copy < 1 ? lit alpha : 0) x R4 squared, with lit alpha from material alpha 0x6E and one light, so a single layer darkens the floor by at most about 43% times the light's angle. The copy path matches the hardware (no luma conversion, quantization, gamma or clear-colour difference). In the Dec 4 run the floor shadows under the X-wing and Luke are of normal strength, not black. Probably fixed by later placement patches (0051 onward) or particular to the scene in 156639. Still open: the X-wing's engine intakes show blocky dark squares in the same frame (likely the low-resolution shadow map falling on the ship). | If the black floor comes back: note the mission and spot and press F10. For the blocky intakes: compare the same craft-select view in Dolphin. |

Requests from the same session:

- **Turrets and the AT-AT: aim that stays put.** The game reads the stick as a position that springs back, so the aim returns when the stick does. An option (launcher) to hold the aim needs the stick integrated into a held position while in those sections, and so a way to tell those sections from flight, where the stick must stay as it is. Not started: the section has to be found in the game's state first (or a button toggles it as a first version).
- **AT-ST cockpit: vertical aim a little less sensitive.** A per-section scale on the stick's y; needs the same knowledge of the section.

**Save states and textures (seen November 25, headless):** after loading a state saved in Guns of Dubrillion's gameplay, one building on the walkway (the round tower beside it) draws with a garbage texture (rainbow noise) for at least 10 s; the rest of the scene is right. Most likely a texture the renderer replay ("renderer state replayed") doesn't restore, so the game's draw samples stale memory. Not looked into yet; it doesn't happen without a load.
