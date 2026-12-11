// VR through OpenXR (SteamVR as the runtime): the headset's frame loop and its pictures.
// UNTESTED: written without a headset; nothing here has run against a runtime yet
// (docs/VR_DESIGN.md, "OpenXR"). Off unless asked for: settings.ini vr=1 or R2_VR=1.
//
// The loader (openxr_loader.dll / libopenxr_loader.so.1) is loaded at run time: no link
// dependency, and without it the game starts as always. Every failure is logged ("vr" lines) and
// leaves the normal window.
//
// Windows: D3D12 (XR_KHR_D3D12_enable) on the device and queue Dawn made (dawn::native::d3d12).
// Linux: Dawn does not hand out its VkDevice / VkPhysicalDevice, which XR_KHR_vulkan_enable2
// needs, so VR is logged as unavailable and the game runs in its window.
#pragma once
#include "head_pose.h"
#include <cstdint>
#include <vector>

namespace rt::vr::xr {

// whether VR was asked for (settings.ini vr=1, R2_VR=1; R2_VR=0 turns it off)
bool wanted();

// Before the renderer starts: loads the loader, makes the instance and finds the headset. On
// success the renderer is told which adapter and backend to use (*backend: Aurora's
// AuroraBackend). false: no VR this session (logged).
bool preInit(int* backend);
// After the renderer started: the session on its device. Falls back (logged) if anything fails.
void postInit();

// Each frame, on the game's thread, right after the frame began: runtime events, then (when the
// session runs) xrWaitFrame / xrBeginFrame / xrLocateViews. true: draw this frame with these eyes
// (seated space: the origin is the head as recentred, looking ahead).
struct Views {
    Pose pose[2];  // left, right
    Fov fov[2];
};
bool beginFrame(Views& out);

// The session runs and gave views recently (the culling and the eye frustums follow it).
bool active();
// The widest the eyes reached lately (vr::reach of both eyes, held for a moment so a quick turn
// does not show the edge): 0 when not active.
Reach cullReach();
// Culling where the head looks (on unless R2_VR_HEAD_CULL=0): the game's culling camera turned
// with the head and widened just enough for both eyes around it (vr::cullView of the latest eyes,
// with a margin for the head's speed). false: nothing to turn (no headset running, no test head).
bool headCulling();
bool cullView(CullView& out);
// The latest head (the eyes' average turn and their middle, in the seated space; rotation and
// position) and when it was seen; false when none (the HUD panel's follow).
bool latestHead(Pose& out);
// Tests without a headset (gx_bridge.cpp, R2_STEREO_TEST with R2_HEAD_TEST): the eyes drawn this
// frame, so the culling and the HUD panel follow them as they would a headset's.
void testViews(const Views& v);

// A calmer in-engine cutscene camera (docs/VR_DESIGN.md, "A calmer in-engine cutscene camera"):
// R2_VR_CUTSCENE_CAM=<mode>, unset or 0: off (the head moves the view in cinematics as in play).
// 1: during an in-engine cinematic drawn in 3D, the head's turn only (not its place); 2: during one,
// the view recentred at each of the game's camera cuts (and as the cinematic starts): the cut's camera
// looks where the head looks then, and the head's movement after it moves the view as usual.
int cutsceneCamMode();
// The game's thread, each frame before beginFrame (and the stereo test's frame): whether the frame is
// an in-engine cinematic in 3D (gx_bridge.cpp, vrLayersFrame: the last frame's) and the game camera's
// cut count (cameraCuts, hle_game_glre64.cpp).
void cutsceneFrame(bool inEngine, uint32_t cuts);
// The eyes as they are drawn this frame (beginFrame applies it before the culling and the HUD's follow
// see them; the stereo test calls it on its own eyes). Nothing changes with the mode off or outside an
// in-engine cinematic.
void cutsceneAdjust(Views& v);

// World scale: the game's units in a metre (settings.ini vr_scale, R2_VR_SCALE; else measured).
float unitsPerMetre();

// A picture per eye at the headset's size: R2_VR_EYE_RES=hmd|<W>x<H>|<scale> (off when unset: the
// game's picture follows the window and the resolution setting as before, each eye half of it).
//   hmd       each eye at the runtime's recommended size (xrEnumerateViewConfigurationViews)
//   <scale>   that size times the scale (0.25-4; 1 is hmd)
//   <W>x<H>   each eye exactly W x H pixels
// With hmd or a scale the eye's height is the recommended height (times the scale), made a whole
// multiple of the lines the game's display copy takes (450 in Rebel Strike's missions: a whole render
// scale), and its width follows the eyes' frustum (tangent span across over the span up and down),
// so its pixels are square. The game's picture (the XFB the eyes are cut from) is then both eyes side
// by side, 2W x H, whatever the window is: the render target is sized so the part of it the display
// copy takes comes out that size (eyeRenderTarget). The window shows that picture, letterboxed. On
// while a headset's session runs (or its stand-in, R2_VR_FAKE_XR) and with the stereo test
// (R2_STEREO_TEST): those two take a headset's 2688x2688 as the recommended size. The render target
// at most 8192 pixels each way and no wider than the game's widest shape (settings::kMaxAspect); the
// log gives the eye image that will be sent and its pixels' shape, and estimates the render targets'
// memory, with a warning when large. true: w x h per eye.
bool eyeResolution(uint32_t& w, uint32_t& h);
// R2_VR_EYE_RES: the render target for eyeResolution's eyes (menu.cpp: the render scale, of the frame
// buffer's 480 lines, and the display aspect; gx_bridge.cpp: the picture's shape as shown, for the
// HUD panel, the VR screen and the menu background tiles). The display copy takes copyW of its 640
// columns and `lines` of its 480 (noteDisplayCopy), so it is 2W / H * (640 / copyW) * (lines / 480)
// wide for its height (2W / H * 1.171875 in Rebel Strike's missions) and H * 480 / lines tall
// (scale H / lines; fractional for an exact <W>x<H>, as before). false: off.
bool eyeRenderTarget(float& scale, float& aspect);
// R2_VR_EYE_RES: a display copy into the XFB the VI shows (gx_bridge.cpp): its width in the frame
// buffer's columns and the VI's lines. A full-height one (400 lines or more) that differs from the
// last (front end and missions) re-derives the render target; a letterboxed one (cinematics, 304
// lines) does not - its eyes come out shorter, which is logged once. Nothing with the switch off.
void noteDisplayCopy(uint32_t copyWidth, uint32_t lines);

// The headset's refresh rate in Hz (settings.cpp gameHzSettle, R2_GAME_HZ=hmd | hmd/2): from
// XR_FB_display_refresh_rate right after the session is made (the extension is asked for only with
// those values), else the frame period xrWaitFrame gives the headset's frame thread (R2_VR_PACE),
// waiting for it at most waitMs. 0: no headset session, or no way to know it before the game starts
// (no extension and R2_VR_PACE=0: the game's thread runs the frame loop itself only once the game
// draws). With hmd / hmd/2 and R2_VR_PACE the frame thread also locks the game's retrace to the
// headset's frames (rt::viTrim): each new picture should come in the middle of the time a headset
// frame waits for one, so the cadence stays even (every refresh a new picture at hmd, every picture
// twice at hmd/2) instead of slipping as the two clocks drift; R2_VR_HZ_LOCK=0 turns that off (A/B).
double headsetRefreshHz(int waitMs);

// VR two-player stage 5 (gx_bridge.cpp's 30 s pacing line): the headset's frame loop counted since
// the start - frames (xrWaitFrame returns), with a new picture, with the last one again, without one,
// ended late (R2_VR_PACE only: fresh/again/none/late stay 0 without it), refreshes missed (two
// xrWaitFrame returns more than 1.5 periods apart) - the last frame period, and the longest time
// between two xrWaitFrame returns since the last call. Any thread; counting only.
struct Cadence {
    bool paced = false;
    uint64_t frames = 0, fresh = 0, again = 0, none = 0, late = 0, missed = 0;
    double periodMs = 0.0, maxGapMs = 0.0;
};
Cadence cadence();

// The seated position: the hotkey "VR: reset seated position" (and once by itself, when the
// session first gets the headset's focus) takes the head where it is now as the cockpit camera's
// place, facing where it faces (its yaw only: pitch and roll stay the head's). Done at the next
// frame, on the game's thread; logged.
void recenter();
// Eye height: metres added to the seated head's height (the view rises with it; the HUD panel
// and the screen stay with the seat). settings.ini vr_eye_height (cm), R2_VR_SEAT_Y (m) overrides.
float eyeHeight();

void shutdown();

// The toast in the headset (docs/VR_DESIGN.md, December 1, "The toast in the headset"): every
// gfx::toast (menu.cpp: "Frame captured", save states, hotkeys) also shows on a quad layer locked
// to the head, low in the view, for the toast's 2.5 s. On with VR; R2_VR_TOAST=0 turns it off.
// Any thread; does nothing without a headset session (or its stand-in).
void toast(const char* text);
// The font the window's toast uses (menu.cpp, once it found one): the headset's toast is drawn with it
void toastFont(const char* path);

// R2_VR_FAKE_XR=<Hz>,<running start ms>,<deg/s> (tests: tests/vr_pacing_test.cpp): the stand-in
// runtime's head turns at deg/s about +y; each xrEndFrame with the eyes' layer is noted: its display
// time (ns on the stand-in's clock), the left eye's yaw as its layer gives it (radians), and the handle
// of the picture it carries (the texture frameEncode got). Taken (and cleared) here.
struct FakeShown {
    int64_t displayTime = 0;
    double yaw = 0.0;
    uint64_t picture = 0;
};
std::vector<FakeShown> fakeShown();
// the stand-in's head yaw at a display time (radians)
double fakeHeadYaw(int64_t displayTime);

// The in-game menu in the headset (F1; the tester's "F1 should bring up the game menu in VR as
// well"): the thread that runs ImGui (menu.cpp menuDraw), each frame before Aurora's frame ends:
// whether the menu is open and its panel's part of the ImGui display (fractions of its width and
// height: u0, v0 top left, u1, v1 bottom right). While it is open with a headset's session running
// (settings.ini vr_menu=1, the default; R2_VR_MENU=0 / 1 overrides), Aurora draws the frame's ImGui
// overlay a second time, alone, into a texture of its own (Aurora patch 0149), and the headset
// shows the panel's part of it on a quad over the game: in the seated space, 1.6 m in front of the
// head as it was when the menu opened (upright, turned with the head about the vertical only),
// 1.8 m wide (R2_VR_MENU_DIST / R2_VR_MENU_SIZE / R2_VR_MENU_Y). The window is not touched: it
// shows the menu as always, once (the quad is the compositor's layer, never in the eyes' picture).
// true: the headset shows it this frame (Aurora was asked for the picture). Nothing without VR.
bool menuFrame(bool open, float u0, float v0, float u1, float v1);

// The cutscene skip indicator in the headset (docs/VR_DESIGN.md, Session 6, "The cutscene skip
// indicator in the headset"): menu.cpp's "HOLD B TO SKIP" with its fill bar and the pulsing
// "SKIPPING" also show on a quad layer locked to the head, just below the toast's, drawn like the
// window's. The game's thread, each frame menu.cpp draws: hold = cinematicHoldProgress() (0: B not
// held), skipping = cinematicSkip(). On with VR; R2_VR_SKIPBAR=0 turns it off. Does nothing without
// a headset session (or its stand-in). Since Dec 8 the headset's indicator goes as the skip starts
// and SKIPPING (at HOLD's text size) shows only after 0.5 s of skipping (it flashed large there);
// R2_VR_SKIPBAR_SKIPPING=1 shows it at once.
void skipIndicator(float hold, bool skipping);

}  // namespace rt::vr::xr
