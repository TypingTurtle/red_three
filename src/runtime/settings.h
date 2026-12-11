// Player settings: settings.ini in the user folder (mods::userDir), edited in the in-game menu (F1 or the
// controller's Back/Select button, see gfx/menu.cpp). Automated runs (R2_BACKGROUND,
// R2_HEADLESS, R2_INPUT) neither read nor write the file; R2_SET="key=value;..." overrides
// any setting for them (and for the player's own runs).
#pragma once
#include <string>
#include <vector>

#include "game_addr.h"  // R2_GAME_PAL: the European discs

namespace rt::settings {

enum class Resolution : int { Window = 0, X1, X2, X3, X4K, Count };  // internal (EFB) resolution
// settings.ini keeps the numbers of the old list: 0 4:3, 1 16:9, 2 16:10, 3 21:9, 4 (was 32:9:
// now 21:9), 5 match the window, 6 48:9 (three screens side by side)
enum class Aspect : int { R4_3 = 0, R16_9, R16_10, R21_9, Window, R48_9, Count };
// The choices the menu offers: all of them, 48:9 included (Rebel Strike's memory holds at that
// width: the 48:9 tests)
inline constexpr int kAspectChoices = int(Aspect::Count);
// gyro aiming (gyro.cpp): when the controller's gyro steers. Held / Paused / Toggle use gyroButton.
enum class GyroMode : int { Off = 0, Always, Held, Toggle, Paused, Count };

// The widest aspect rendered (21:9) for the fixed choices; a wider window gets bars at the sides.
// Wider views make the game's cameras cull for more of the world and it keeps more in its virtual
// memory, which ARAM backs (Rogue Leader's 1536 4 KiB slots: its Battle of Hoth intro at 32:9
// stopped with "FATAL VM ERROR: Out of ARAM memory"; Rebel Strike has 2816 and held at 48:9).
inline constexpr float kMaxAspect = 64.f / 27.f;
// "Match window" follows the window up to 52:9 (5.78: three 16:9 screens with bezel correction,
// one NVIDIA Surround / AMD Eyefinity display such as 5820x1080, issue #19); a wider window gets a
// 52:9 frame with bars at the sides. It never spans separate displays (only the 48:9 choice does).
// R2_MATCH_WINDOW_21X9=1: the 21:9 limit as before.
inline constexpr float kMatchWindowMaxAspect = 52.f / 9.f;
// The widest aspect rendered: kMaxAspect, 48:9 while that is the chosen aspect (three screens),
// kMatchWindowMaxAspect for "Match window", or R2_MAX_ASPECT=<w/h> (tests, 4:3 to 6:1: e.g. 5.34
// for three 16:9 screens side by side), which overrides them all.
float maxAspect();

// The game's button prompts (gfx/button_icons.cpp): Auto shows PlayStation symbols while port 1's
// controller is a PlayStation one and Xbox buttons otherwise; Xbox / PlayStation always those;
// GameCube the game's own. settings.ini: button_prompts=auto|xbox|playstation|gamecube (the
// older xbox_buttons=1/0 reads as auto / gamecube).
enum class ButtonPrompts : int { Auto = 0, Xbox, PlayStation, GameCube, Count };

// How the craft's turn and pitch rate follow the control stick (input.cpp mainStickToGame):
// Smooth grows with the deflection to the power 1.5, Linear in proportion, GameCube is the game's
// own curve (half rate up to 80% of the stick, then three times as steep). settings.ini:
// stick_curve=smooth|linear|gamecube
enum class StickCurve : int { Smooth = 0, Linear, GameCube, Count };

// Sound output (audio.cpp): Auto follows the default device's channels (the system's speaker
// setup); 5.1 / 7.1 play the game's Pro Logic II surround on speakers of their own, stereo plays
// it matrix-encoded (a receiver's Pro Logic II decoder unfolds it), folded stereo plays the rear
// in phase on the front pair (TV speakers and headphones: no decoder). Auto on a stereo device is
// folded. settings.ini: speakers=auto|stereo|5.1|7.1|folded
// Player 2 (port 2, multiplayer): off, the next free controller, or the keyboard (which then
// leaves port 1, so port 1 is the controller alone)
enum class Player2 : int { Off = 0, Controller, Keyboard, Count };
// Player 1 (port 1): automatic (the controller in use, and the keyboard unless player 2 has it),
// a controller alone, or the keyboard alone (then player 2's "next controller" can be the first
// one). Only one player has the keyboard: player 1 on Keyboard makes player 2's Keyboard read as
// Controller (input.cpp applyPlayers). settings.ini: player1=auto|controller|keyboard
enum class Player1 : int { Auto = 0, Controller, Keyboard, Count };
// One player's stick feel and trigger clicks (the CONTROLS page edits one player at a time):
// player 1's are Settings' stickDeadzone ... bumperClicks (their settings.ini keys as before),
// player 2's Settings::p2Feel (p2_ keys). padFeel(port) gives a port's.
struct PadFeel {
    int stickDeadzone = 15, cStickDeadzone = 15;  // 0..50
    int stickSensitivity = 100, cStickSensitivity = 100;  // 25..200
    StickCurve stickCurve = StickCurve::Smooth;
    bool bumperClicks = false;
};
// Player 2's own auto roll / auto level in two-player play (hle_game_glre64.cpp coopAssist): the
// game keeps both per craft, but fills both craft from its one Settings page. Same: player 2's
// craft gets what the game's page says (as before); On / Off: player 2's own, whatever the page
// says (player 1 keeps the page's). settings.ini: p2_auto_roll / p2_auto_level = same|on|off
enum class P2Assist : int { Same = 0, On, Off, Count };
// The DualSense adaptive triggers' strength (Settings::adaptiveTriggerStrength)
enum class TriggerFeel : int { Low = 0, Medium, High, Count };
enum class Speakers : int { Auto = 0, Stereo, Surround51, Surround71, Folded, Count };
// The European discs' language (R2_GAME_PAL builds: Europe, France, Germany): the console's SRAM
// language byte (0x12), which the game reads once at boot (OSGetLanguage) for its text. The values
// are the SDK's (0 English, 1 German, 2 French, 3 Spanish, 4 Italian). The voices are the disc's:
// English and French on the European and French discs, English and German on the German one.
// settings.ini: language=english|german|french|spanish|italian
enum class Language : int { English = 0, German, French, Spanish, Italian, Count };

// Tatooine Training's time of day (hle_game_glre64.cpp timeOfDayFrame). The game picks one of four
// lighting sets from the console's clock (0x7F326940: 6-9 morning, 10-15 day, 16-19 evening,
// 20-5 night); Clock leaves that to the game's own check, the others force that set for the level
// alone (the game's other clock checks still follow the clock). The values after Clock are the
// game's own numbers + 1. settings.ini: tatooine_time=clock|morning|day|evening|night
enum class TatooineTime : int { Clock = 0, Morning, Day, Evening, Night, Count };
// Forcing it writes the game's small-data slot r13 - sdaTimeOfDay, read from the USA code
// (0x7F326940). Europe and Japan are assumed to keep the offset (docs/REGIONS.md: no small-data
// offset moved) but it was not checked in their code (no regional data map here), so there the
// setting does nothing and its row is hidden; the clock itself (cpu.cpp) works in every release.
inline constexpr bool kTatooineTimeVerified = game::detail::sameId(R2_GAME_ADDR_RELEASE, "GLRE64");
// any_craft and same_craft (hle_game_glre64.cpp anyCraftFrame, sameCraftFrame) were read from the USA code only: the hangar levels'
// numbers, the mission numbers of the fixed-craft hangars and the craft numbers the hangar builders
// use. Europe and Japan are expected to match but were not checked, so there the setting does
// nothing and its row is hidden.
inline constexpr bool kAnyCraftVerified = game::detail::sameId(R2_GAME_ADDR_RELEASE, "GLRE64");
// mission_timer (hle_game_glre64.cpp missionTimerFrame): the stats records and their mission clock
// at +0x28 were read from the USA code only (no European or Japanese generated code to check them
// against), so there the setting does nothing and its row is hidden - no guessed clock on screen.
inline constexpr bool kMissionTimerVerified = game::detail::sameId(R2_GAME_ADDR_RELEASE, "GLRE64");
// coop_partner_cross (Settings::coopPartnerCross)
inline constexpr int kPartnerCrossGreen = 0, kPartnerCrossNormal = 1, kPartnerCrossHidden = 2;
// HOTAS (experimental): the GameCube buttons a flight stick's buttons can be (Settings::hotasButtons)
inline constexpr int kHotasNone = -1, kHotasAuto = -2;
enum HotasButton : int { HbA = 0, HbB, HbX, HbY, HbZ, HbL, HbR, HbStart, HbUp, HbDown, HbLeft, HbRight,
                         HbFrameDump,  // not a GameCube button: the F10 frame dump (hotkeys.cpp)
                         HbCUp, HbCDown, HbCLeft, HbCRight,  // the C-stick pushed all the way, from stick buttons
                         HbVrRecenter,  // not a GameCube button: VR's reset seated position (hotkeys.cpp)
                         kHotasButtonCount };
const char* hotasButtonKey(int b);  // its name in settings.ini (hotas_button_<key>)
// the throttle lever's modes (Settings::hotasThrottleMode; settings.ini hotas_throttle_mode=split|boost|speed)
enum HotasThrottleMode : int { kHotasThrottleSplit = 0, kHotasThrottleBoost, kHotasThrottleSpeed, kHotasThrottleModes };
const char* hotasThrottleModeKey(int m);
// the flight stick's response (hotas_curve): how its pitch, roll and yaw axes follow the hand
// (hotas.cpp shapeAxis: |v| ^ exponent, full throw always full). Linear: as read; smooth: small
// moves do less (^1.5, the controller's own "smooth"); fine: less still (^2).
enum HotasCurve : int { kHotasCurveLinear = 0, kHotasCurveSmooth, kHotasCurveFine, kHotasCurves };
const char* hotasCurveKey(int c);
// a gun turret aimed with the flight stick (hotas_turret_aim; hle_game_glre64.cpp hle_TurretAim,
// stick_hold.h): center (the game's own: the gun follows the stick and goes back with it), follow
// (follows the stick while held, keeps its aim when the stick springs back) or stay (moves by how far
// the stick is pushed out, stays when it comes back)
enum HotasTurretAim : int { kHotasTurretCenter = 0, kHotasTurretFollow, kHotasTurretStay, kHotasTurretAims };
const char* hotasTurretAimKey(int m);

struct Settings {
    // start: the launcher (the settings menu before the game boots, gfx/menu.cpp) or straight
    // into the game. On until the player turns it off; --launcher / R2_LAUNCHER=1 show it anyway.
    bool launcher = true;
    // At start, ask GitHub whether a newer release is out (update.cpp); the menu offers it.
    bool checkUpdates = true;
    // The game disc image chosen in the launcher (its disc page): used at every start unless
    // --disc gives another; empty or unusable: found next to the program, else asked for.
    std::string discPath;
    // display
    bool fullscreen = false;
    Resolution resolution = Resolution::Window;
    Aspect aspect = Aspect::R4_3;
    bool hudEdges = true;  // widescreen: the flight HUD at the screen edges
    bool wideCulling = true;  // widescreen (Rebel Strike): the game's own camera widened, so it culls for the wide view
    bool tileMenus = true;  // widescreen: menu backgrounds continue into the sides
    // Engine glows and lights hidden behind ships and walls: the game reads the screen's depth back
    // (EFB peeks). On by default (decision); turning it off is the performance suggestion for the Steam Deck
    // and some AMD cards, where the readback costs a lot (issue #7). Off, those glows show through what
    // is in front of them.
    bool glowOcclusion = true;
    // The Steam Deck defaults applied once (settings.cpp load): 1 = glow_occlusion off there (playtest, Dec 3:
    // the depth readback held a Deck at ~23 fps in issue #7, 35 without). The player can turn it back on.
    int deckDefaults = 0;
    // The game's own dither: a screen-space texture added to the sky dome, sized for 640x480; above
    // that it shows as a dot grid or coarse checker (issues #19, #28; hle_DitherStage). Off: the
    // game's strength-0 path. Every release's hooks.txt has the DitherStage hook.
    bool gameDither = false;
    int fps = 60;  // 60, 90, 120 or 144: the emulated retrace rate
    bool showFps = false;
    // A small timer in the top-left corner during a mission: the game's own mission clock (the
    // results screen's completion time; hle_game.cpp missionTimerFrame, drawn by menu.cpp). Off by default.
    bool missionTimer = false;
    // Multisample anti-aliasing: 1 (off) or 4 samples (WebGPU allows no other count); Aurora sets
    // it up when it starts, so a change applies from the next start
    int msaa = 1;
    // Anisotropic filtering forced on mipmapped, filtered textures: 1 (off: the game's own), 2, 4,
    // 8 or 16 (Aurora patch 0030; applies at once)
    int anisotropy = 1;
    // While a shader compiles, a generic one (Aurora's ubershader) draws the object instead of it
    // being skipped (Dolphin's hybrid ubershaders). Without it a shader never seen before on this
    // PC skips its objects for a few frames: flicker all through a first playthrough (issue #7).
    // On by default (since 1.2): its pipelines take ~20 s to compile once (8 workers here), then
    // load from the cache in under a second. Off on a Steam Deck's first start (slower to compile
    // there) and in automated runs (their shader cache stays as it was).
    bool ubershaders = true;
    // Every shader in the cache compiled before the game starts ("PREPARING SHADERS",
    // gx_bridge.cpp precompileShaders). Off: the game starts at once and they compile while it
    // runs (objects whose shader is not ready yet are skipped for a few frames: pop-in).
    bool precompileShaders = true;
    // SteamOS: the CPU governor "performance" while the game runs, the one found at start again
    // when it quits (cpu_speed.cpp; a Steam Deck otherwise held the cores at 2.4 GHz). * Ported from
    // Red Two (fdee314, MIT, Copyright (c) 2026 fhclimited). On by default, as in Red Two (playtest, Dec 1);
    // the menu row says it costs battery. Does nothing off SteamOS.
    bool fullCpuSpeed = true;
    // audio
    int volume = 100;            // master volume, 0..100 (output gain (volume/100)^2)
    bool backgroundAudio = true;  // keep playing while the window is in the background
    Speakers speakers = Speakers::Auto;
    // game
    bool skipLogos = false;      // boot straight past the legal screen, intro and logos
    bool skipCutscenes = false;  // B (or Start) skips the opening crawl and in-game cutscenes
    TatooineTime tatooineTime = TatooineTime::Clock;  // Tatooine Training's time of day
#if defined(R2_GAME_PAL)
    // The game's language (the European discs; hw.cpp sramInit): from the next start
#if defined(R2_GAME_GLRD64)
    Language language = Language::German;  // (the German disc: German text and voices)
#elif defined(R2_GAME_GLRF64)
    Language language = Language::French;  // (the French disc)
#else
    Language language = Language::English;
#endif
#endif
    // Disc reads at 200 MB/s instead of the drive's 3 MB/s (Dolphin's "Speed up Disc Transfer
    // Rate"): the hangar + Battle of Hoth load read ~50 MiB, ~16 s of it waiting on the drive.
    // Automated runs default to the drive's speed (their input scripts are timed for it).
    bool fastDisc = true;
    // cheats
    bool invincible = false;
    bool infiniteLives = false;
    bool infiniteAmmo = false;  // secondary weapons: torpedoes, bombs, missiles
    bool perfectStats = false;  // mission results: 0:01, every enemy, 100%, nothing lost (hle_game.cpp)
    // Experimental: every craft the hangar has a bay for can be flown, in any mission whose hangar
    // lets the player choose (hle_game_glre64.cpp hangarFrame). Off: the game's own lists.
    bool anyCraft = false;
    // Experimental: in a co-op hangar both players may choose the same craft (hle_game_glre64.cpp
    // sameCraftFrame). Off: the game's own rule (a craft one player has taken is closed to the other).
    bool sameCraft = false;
    // RetroAchievements (achievements.cpp): softcore only. The account's name and its login token
    // (from logging in with the password in the menu, or Dolphin's RetroAchievements.ini); the
    // password itself is never stored.
    bool achievements = false;
    std::string raUser, raToken;
    bool raNotifications = true;  // pop-ups for unlocks, leaderboards, the game's progress
    bool raEncore = false;        // achievements already unlocked can trigger (and pop up) again
    // mods
    bool customTextures = true;  // texture packs in the textures folder (Dolphin's format; mods.cpp)
    bool prefetchTextures = true;  // the packs loaded into memory up front (Dolphin's prefetch)
    // A folder anywhere (picked in the MODS page's folder browser) whose texture packs load too,
    // besides Red Two's own textures folder: e.g. a pack unpacked in ~/Downloads. Empty: none.
    std::string texturesFolder;
    // controls
    Player2 player2 = Player2::Controller;  // a second controller plays player 2 as soon as it is connected
    Player1 player1 = Player1::Auto;
    PadFeel p2Feel;  // player 2's sticks and trigger clicks (player 1's are the fields below)
    P2Assist p2AutoRoll = P2Assist::Same, p2AutoLevel = P2Assist::Same;  // player 2's flight assists (above)
    ButtonPrompts buttonPrompts = ButtonPrompts::Auto;  // the game's on-screen button prompts (gfx/button_icons.cpp)
    // Controller sticks (input.cpp shapeStick): a round deadzone in % of the stick's travel that
    // the output rescales from (both sticks), and the control stick's sensitivity in % (output =
    // input x sensitivity, clamped: above 100 full deflection comes sooner, below it never does)
    int stickDeadzone = 15;      // 0..50 (the control stick; the C-stick has its own)
    int cStickDeadzone = 15;     // 0..50
    int cStickSensitivity = 100;  // 25..200
    // The triggers' clicks (full boost / full brake) on LB / RB, the triggers analog only, Z from
    // RB to the right stick click (input.cpp placeClicks: the controllers' bindings)
    bool bumperClicks = false;
    int stickSensitivity = 100;  // 25..200
    StickCurve stickCurve = StickCurve::Smooth;
    // Rebel Strike's aiming (hle_game_glre64.cpp). turretAimHold: on the gun turrets and the AT-AT,
    // which point their aim where the stick is and spring back when it is let go, the aim instead
    // stays where it was left. atstAimVertical: the AT-ST's vertical aim speed in percent of the
    // game's own (25..150). Off / 100: the game's own controls.
    bool turretAimHold = false;
    int atstAimVertical = 100;
    // Gyro aiming (gyro.cpp; hidden unless R2_GYRO=1, see gyro.h): turning and tilting the controller (the Steam Deck itself, a
    // DualSense, a Switch Pro Controller) steers the craft in flight, on top of the stick. The
    // button is an SDL gamepad button name (misc3 is the Deck's left stick touch; "touch" a finger
    // on a touchpad); on a controller without it the gyro uses the first of misc3, touch and
    // leftstick it has. Sensitivities are percent (100: the craft turns as far as the controller).
    GyroMode gyroMode = GyroMode::Off;
    std::string gyroButton = "misc3";
    int gyroSpeedX = 100, gyroSpeedY = 100;
    bool gyroInvertY = false;
    // DualSense adaptive triggers (ds5_triggers.cpp): a PS5 DualSense's (or DualSense Edge's) L2 / R2
    // resist in flight where the GameCube trigger clicks, the throttle lightly over its travel, and a
    // trigger that fires shakes while firing; neutral elsewhere. Only ever sent to a DualSense (none on
    // Android). Both players' controllers. settings.ini: adaptive_triggers=1|0,
    // adaptive_trigger_strength=low|medium|high
    bool adaptiveTriggers = false;
    TriggerFeel adaptiveTriggerStrength = TriggerFeel::Medium;
    // VR (experimental build, vr/openxr.cpp; UNTESTED): the game in a headset through OpenXR
    // (SteamVR), from the next start; R2_VR=1/0 overrides. vrScale: the game's units in a metre
    // for the eyes' separation (0: the measured default, vr::kUnitsPerMetre; R2_VR_SCALE overrides).
    bool vr = false;
    float vrScale = 0.f;
    // VR eye height (cm): raises (or, below 0, lowers) the view from the seated position the
    // headset was recentered at; the HUD panel and the screen stay with the seat (R2_VR_SEAT_Y,
    // in meters, overrides)
    int vrEyeHeight = 0;
    // VR HUD panel (vr/layers.h): it follows the head lazily (true) or stays fixed to the seat; its
    // width and its distance from the head (cm). R2_VR_HUD_FOLLOW / _SIZE / _DIST override.
    bool vrHudFollow = true;
    int vrHudSize = 160;
    int vrHudDist = 150;
    // VR: the game's in-engine cutscenes (letterboxed scenes, deaths, scripted cameras in a mission)
    // drawn in 3D around the player (true) or on the flat screen like the movies (false).
    // R2_VR_CUTSCENES=3d|flat overrides.
    bool vrCutscenes3D = true;
    // VR: the in-game menu (F1) also in the headset, on a quad in front of the head (vr/openxr.h
    // menuFrame). R2_VR_MENU=0/1 overrides.
    bool vrMenu = true;
    // VR two-player (docs/VR_TWO_PLAYER_DESIGN.md): in the game's co-op missions player 1 plays in the
    // headset and player 2 on the monitor, each with their own full view. Off by default; it does
    // nothing without VR. Read once at start (gfx/gx_bridge.cpp vr2pAtlas): a change takes effect at
    // the next start, so a session never runs half of it. R2_VR_2P=1/0 overrides (logged).
    // vrTwoPlayerWindowed: player 2's window is a plain window (false: borderless on its display;
    // R2_VR_2P_WINDOWED=1 overrides). vrTwoPlayerDisplay: the display it starts on (0: the main one;
    // n: the n-th display as the system lists them). Both from the next start.
    // vrTwoPlayerFov: player 2's field of view in percent of the split screen's own (133: the
    // one-player look; 100: the split screen's tighter view), applied at once; R2_VR_2P_FOV (a
    // factor) overrides. vrTwoPlayerRes: player 2's picture in percent of the window's pixels
    // (25-100, stretched to the window), from the next start; R2_VR_2P_RES (0.25-1) overrides.
    // vrTwoPlayerWindowHz: player 2's window presents at most this many times a second (60: a
    // monitor of 120 Hz or more still gets 60, so the PC's work goes to the headset's 90; 0: no
    // cap, the window presents every game frame). R2_VR_2P_WINDOW_HZ overrides. No menu row.
    bool vrTwoPlayer = false;
    bool vrTwoPlayerWindowed = false;
    int vrTwoPlayerDisplay = 0;
    int vrTwoPlayerFov = 133;
    int vrTwoPlayerRes = 100;
    int vrTwoPlayerWindowHz = 60;
    // vrTwoPlayerTwoMonitors (VR + two monitors; experimental, off by default): with VR two-player on
    // and a second display, player 2 gets a borderless window of their own on that display (the one
    // vrTwoPlayerDisplay names, else the first that is not the game window's) and the game's window
    // shows a copy of player 1's left eye for people watching. With one display: VR two-player as
    // without it (player 2 in the game's window). Next start; R2_VR_2M=1/0 overrides (logged).
    bool vrTwoPlayerTwoMonitors = false;
    // Co-op on two monitors (docs/TWO_MONITOR_COOP_DESIGN.md; experimental, off by default): in
    // two-player missions (co-op and versus) each player gets a whole display of their own - player 1
    // the game's window, player 2 a second borderless window on another display. Read once at start
    // (gfx/gx_bridge.cpp coop2mMode): a change takes effect at the next start. R2_COOP_2M=1/0
    // overrides (logged). Ignored (logged) with VR or the three-screen (48:9) aspect; with one
    // display the game plays its split screen. coopTwoMonitorsSwap: player 1 (the game's window,
    // with the F1 menu) on the second display and player 2 on the main one (next start;
    // R2_COOP_2M_SWAP=1/0). coopTwoMonitorsDisplay: player 2's display (0: the first that is not the
    // game window's; n: the n-th display as the system lists them; next start; R2_COOP_2M_DISPLAY).
    // coopTwoMonitorsFov: both players' field of view in percent of the split screen's own (133:
    // the one-player look), applied at once; R2_COOP_2M_FOV (a factor) overrides.
    // coopTwoMonitorsRes: player 2's picture in percent of their display's pixels (25-100,
    // stretched to the display), next start; R2_COOP_2M_RES (0.25-1) overrides.
    bool coopTwoMonitors = false;
    bool coopTwoMonitorsSwap = false;
    int coopTwoMonitorsDisplay = 0;
    int coopTwoMonitorsFov = 133;
    int coopTwoMonitorsRes = 100;
    // Co-op: the partner's command cross (the wingman D-pad) where it shows in the other player's
    // picture (two monitors, VR two-player, the split screen's other half): kPartnerCrossGreen tinted
    // green (the default), kPartnerCrossNormal as the game draws it, kPartnerCrossHidden not drawn
    // there. Each player's own cross in their own picture is never changed. Applies at once
    // (gfx/gx_bridge.cpp, the command cross). Saved as coop_partner_cross=green / normal / hidden.
    int coopPartnerCross = 0;
    // HOTAS / flight stick (experimental build, hotas.cpp; the menu's FLIGHT STICK page): a joystick
    // that is not a gamepad flies with its axes mapped one by one. Off by default. Axis and button
    // numbers are SDL's (from 0); kHotasNone: unused, kHotasAuto: chosen from the stick's layout
    // when it is found (roll: the stick's left / right, axis 0; yaw: the twist on a stick with 4+
    // axes; throttle: axis 2; buttons 0-7: A B X Y Z L R START). The game banks by itself as it
    // turns, so roll and yaw both feed the main stick's left / right (summed, clamped): a stick
    // without a twist still turns with its side to side (unless hotasFlightSim, below).
    bool hotas = false;
    std::string hotasDevice;  // part of the stick's name; empty: the first joystick that is not a gamepad
    int hotasPort = 1;        // the GameCube port it plays as (1-4)
    int hotasPitch = 1, hotasRoll = kHotasAuto, hotasYaw = kHotasAuto, hotasThrottle = kHotasAuto, hotasCStickX = kHotasNone,
        hotasCStickY = kHotasNone;
    bool hotasInvertPitch = false, hotasInvertRoll = false, hotasInvertYaw = false, hotasInvertThrottle = false;
    // "Flight sim controls (separate roll)" (off by default): only yaw feeds the main stick's X and the
    // roll axis rolls the fighter on its own, without turning (hotas.h flightSimRoll,
    // hle_game_glre64.cpp; docs/HOTAS_FLIGHT_MODEL.md). Not in online games.
    bool hotasFlightSim = false;
    int hotasRollRate = 180;  // flight sim controls: degrees a second at full roll (60-400)
    int hotasPitchRate = 130; // flight sim controls: pitch speed, percent of the game's own (50-200)
    int hotasYawRate = 80;    // flight sim controls: yaw speed, percent of the game's own (50-200)
    // the throttle lever: kHotasThrottleSplit forward of the middle boosts (R), behind it brakes (L);
    // kHotasThrottleBoost the whole travel boosts; kHotasThrottleSpeed "speed lever": back is the
    // fighter's lowest speed (full brake), forward its normal speed, smooth in between, and the top
    // hotasBoostZone percent boosts (hotas.h speedLever, hle_game_glre64.cpp; docs/HOTAS_FLIGHT_MODEL.md)
    int hotasThrottleMode = kHotasThrottleSplit;
    int hotasBoostZone = 10;          // speed lever: the top of the travel that boosts, percent (0-50)
    int hotasDeadzone = 5;            // percent of each axis's travel around its center (0-50)
    // fine control (playtest, December 8: "a little less sensitive ... minor adjustments"): the
    // response of pitch, roll and yaw (HotasCurve) and how much small moves do, percent (50-150:
    // below 100 finer, above livelier; the full throw always reaches full)
    int hotasCurve = kHotasCurveSmooth;
    int hotasSensitivity = 100;
    // a gun turret aimed with the stick (playtest, December 9: let go of the stick and the gun must
    // stay where it was left): HotasTurretAim, follow by default
    int hotasTurretAim = kHotasTurretFollow;
    bool hotasHatDpad = true;         // the first hat switch is the D-pad
    bool hotasHatCStick = false;      // the first hat switch is the C-stick instead (hotas_hat=cstick; wins over hotasHatDpad)
    int hotasButtons[kHotasButtonCount] = {kHotasAuto, kHotasAuto, kHotasAuto, kHotasAuto, kHotasAuto, kHotasAuto,
                                           kHotasAuto, kHotasAuto, kHotasNone, kHotasNone, kHotasNone, kHotasNone, kHotasNone,
                                           kHotasNone, kHotasNone, kHotasNone, kHotasNone, kHotasNone};
    // input profiles (user/profiles/<name>.ini: the device and every hotas_* setting above but
    // hotas_enabled): the one last loaded or saved, and whether a device connecting loads the
    // profile saved for it
    std::string hotasProfile;
    bool hotasAutoProfile = true;
    // save states (savestate.cpp): the slot the hotkeys use, and the hotkeys (hotkeys.cpp), each a
    // combination held together: controller buttons by SDL name, keys by SDL key name, " + "
    // between them; empty = none
    int stateSlot = 1;
    // (frame dump: Back + a click of the right stick, a pair play never presses together; F10 on
    // the keyboard is built in)
    // (VR: reset seated position: Back + a click of the left stick, F3)
    std::string hotkeyPad[7] = {"back + rightshoulder", "back + leftshoulder", "back + dpright", "back + dpleft", "back + dpup",
                                "back + rightstick", "back + leftstick"};
    std::string hotkeyKeys[7] = {"F5", "F8", "F7", "F6", "F9", "", "F3"};
    // The game's passcode cheats as Red Three last knew them (bit n: cheat n), so the launcher can
    // show and switch them before the game has loaded its save: passcodesSet marks the bits this
    // record decides, passcodes their state. Applied when the game loads its save (unlocks::).
    unsigned long long passcodes = 0, passcodesSet = 0;
};
// hotkey actions (the index into hotkeyPad / hotkeyKeys)
// (HkToggleTextures: texture packs hidden / shown at once, mods.cpp toggleTexturesShown)
// (HkVrRecenter: the headset's seated position, vr/openxr.cpp recenter)
enum HotkeyAction : int { HkSaveState = 0, HkLoadState, HkNextSlot, HkPrevSlot, HkToggleTextures, HkFrameDump, HkVrRecenter, HkCount };
const char* hotkeyDefault(int action, bool pad);

Settings& get();
// R2_GAME_HZ=<N> (Rebel Strike only, test switch, off by default; issue #17): the rate the game is
// told its video runs at (SetVideoRate, hle_game_glre64.cpp), 30-240; 60 means NTSC's 59.94.
// 0 when unset, out of range, or in Rogue Leader.
// R2_GAME_HZ=hmd | hmd/2 (VR): the headset's refresh, or half of it (vr/openxr.cpp: from
// XR_FB_display_refresh_rate, else the frame period the headset's frame thread sees), fixed once at
// start by gameHzSettle; 0 until then and when no refresh is known (no headset: the game's own 60).
// Rounded here (37.5 Hz -> 38): gameRate() is the exact rate.
int gameHz();
// The exact rate the game is told (gameHz's, unrounded: hmd/2 on a 75 Hz headset is 37.5); 0 as gameHz
double gameRate();
// R2_GAME_HZ=hmd | hmd/2: fixes the game's rate from the headset's refresh, waiting at most 5 s
// for it while the headset's frame thread is still measuring it. Once, after the renderer and the
// headset's session start (gx_bridge.cpp), and again (no-op by then) at SetVideoRate. Nothing for
// other values.
void gameHzSettle();
// The retrace rate for play (viSetRate): R2_GAME_HZ when set, so the host's retrace and the game's
// own rate agree; else the fps setting
int playFps();
// playFps unrounded (gameRate when R2_GAME_HZ is set; viSetRate takes it)
double playRate();
void load();  // once at startup, before anything reads the settings
void save();  // after a change in the menu (no-op for automated runs)
// Netplay, the joining machine: the host's game_dither for this session (the menu shows it and
// cannot change it). save() keeps writing this machine's own value, so the host's does not stay.
void setSessionGameDither(bool host);
std::string summary();  // every setting on one line (the session log)

// Flight stick input profiles (the FLIGHT STICK page): user/profiles/<name>.ini. None for
// automated runs (nothing is saved). The first listing makes two starters when the folder does not
// exist yet: "HOTAS" (the defaults) and "Xbox Controller" (the gamepad's left stick).
struct HotasProfile {
    std::string name, device;  // device: as hotas_device ("": the first stick that is not a gamepad)
};
std::vector<HotasProfile> hotasProfiles();  // by name
bool hotasProfileSave(const std::string& name);    // the current settings; becomes hotasProfile
bool hotasProfileLoad(const std::string& name);    // into the settings (and hotasProfile); save() after
bool hotasProfileDelete(const std::string& name);
// the mapping differs from the current profile's file (no profile: from the defaults)
bool hotasProfileModified();
std::string hotasProfileFileName(const std::string& typed);  // usable as a profile name ("": not)
bool hotasProfilesAvailable();  // a user folder to keep them in

const char* resolutionName(Resolution r);
// Co-op on two monitors (stage 4, gfx/coop2m_window.cpp beforeAurora): for this session player 1's
// picture takes its display's shape - the aspect setting reads as "Match window" wherever the picture
// is made (a fixed choice only: 48:9 never runs with the mode), without the setting being changed or
// saved. Called once, before the window opens. aspectInUse(): the aspect the picture is made at (the
// setting, unless that was called).
void followWindowAspect();
Aspect aspectInUse();
const char* aspectName(Aspect a);
const char* buttonPromptsName(ButtonPrompts p);  // as settings.ini writes it
const char* gyroModeName(GyroMode m);
const char* triggerFeelName(TriggerFeel f);  // as settings.ini writes it
const char* speakersName(Speakers s);  // as settings.ini writes it
const char* stickCurveName(StickCurve c);
const char* tatooineTimeName(TatooineTime t);  // as settings.ini writes it
const char* player2Name(Player2 p);  // as settings.ini writes it
const char* player1Name(Player1 p);  // as settings.ini writes it
const char* p2AssistName(P2Assist a);  // as settings.ini writes it
// a GameCube port's stick feel and trigger clicks (0-based; port 2 is player 2's, the others player 1's)
PadFeel padFeel(int port);
// the Player 2 option in effect (Keyboard reads as Controller while player 1 has the keyboard)
Player2 player2Effective();
#if defined(R2_GAME_PAL)
const char* languageName(Language l);  // as settings.ini writes it
#endif
inline constexpr int kGyroSpeedMin = 10, kGyroSpeedMax = 400;
float resolutionScale(Resolution r);  // Aurora frame buffer scale; 0 = the window's own size
float aspectValue(Aspect a);          // width / height (4:3 = the game's own); -1 = the window's
// Rebel Strike runs its game logic per frame in places (above 60 those levels run too fast and
// break), so it stays at 60 until that is fixed: a saved fps= of another rate is ignored.
inline constexpr int kFpsChoices[] = {60};

}  // namespace rt::settings
