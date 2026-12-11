#include "settings.h"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_stdinc.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "mods.h"
#include "runtime.h"
#include "game.h"
#include "vr/openxr.h"
#include "gyro.h"

namespace rt::settings {
namespace {

Settings s_settings;
std::string s_path;  // empty: do not persist (automated runs)
bool s_hotasSeen = false;  // settings.ini has the HOTAS settings (else an old hotas.ini is imported)
void setHotas(const std::string& key, const std::string& value);
const char* const kHotkeyNames[HkCount] = {"save_state", "load_state", "next_slot", "previous_slot", "toggle_textures", "frame_dump", "vr_recenter"};

bool parseBool(const std::string& v) { return v == "1" || v == "true" || v == "on" || v == "yes"; }

#ifndef _WIN32
std::string dmiField(const char* name) {
    std::string s;
    if (FILE* f = fopen((std::string("/sys/devices/virtual/dmi/id/") + name).c_str(), "r")) {
        char buf[64];
        if (fgets(buf, sizeof buf, f)) s = buf;
        fclose(f);
    }
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}
#endif

// A Steam Deck. Steam sets SteamDeck=1 for what it starts (Game Mode, or a Steam shortcut in
// Desktop Mode), but not for a start from the desktop (Dolphin, a terminal): the user's first
// start was one, so it got the desktop defaults (4:3 in a window). The DMI names say it either
// way: Valve's Jupiter (LCD) and Galileo (OLED).
bool steamDeck() {
    if (const char* deck = getenv("SteamDeck"); deck && !strcmp(deck, "1")) return true;
#ifdef _WIN32
    return false;
#else
    if (dmiField("sys_vendor") != "Valve") return false;
    const std::string product = dmiField("product_name");
    return product == "Jupiter" || product == "Galileo";
#endif
}

void set(const std::string& key, const std::string& value) {
    Settings& s = s_settings;
    const int n = atoi(value.c_str());
    if (key == "launcher") s.launcher = parseBool(value);
    else if (key == "disc_path") s.discPath = value;
    else if (key == "fullscreen") s.fullscreen = parseBool(value);
    else if (key == "resolution") { if (n >= 0 && n < int(Resolution::Count)) s.resolution = Resolution(n); }
    else if (key == "msaa") s.msaa = n >= 4 ? 4 : 1;
    else if (key == "anisotropy") s.anisotropy = n >= 16 ? 16 : n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1;
    else if (key == "aspect") {
        if (n >= 0 && n <= 3) s.aspect = Aspect(n);
        else if (n == 4) s.aspect = Aspect::R21_9;  // 32:9 (retired: kMaxAspect)
        else if (n == 5) s.aspect = Aspect::Window;
        else if (n == 6) s.aspect = Aspect::R48_9;
    }
    else if (key == "fps") { for (int f : kFpsChoices) if (f == n) s.fps = n; }
    else if (key == "show_fps") s.showFps = parseBool(value);
    else if (key == "mission_timer") s.missionTimer = parseBool(value);
    else if (key == "ubershaders") s.ubershaders = parseBool(value);
    else if (key == "precompile_shaders") s.precompileShaders = parseBool(value);
    else if (key == "full_cpu_speed") s.fullCpuSpeed = parseBool(value);  // * Ported from Red Two (fdee314, MIT, Copyright (c) 2026 fhclimited)
    else if (key == "hud_edges") s.hudEdges = parseBool(value);
    else if (key == "glow_occlusion") s.glowOcclusion = parseBool(value);
    else if (key == "deck_defaults") s.deckDefaults = atoi(value.c_str());
    else if (key == "wide_culling") s.wideCulling = parseBool(value);
    else if (key == "tile_menus") s.tileMenus = parseBool(value);
    else if (key == "game_dither") s.gameDither = parseBool(value);
    else if (key == "volume") s.volume = n < 0 ? 0 : n > 100 ? 100 : n;
    else if (key == "background_audio") s.backgroundAudio = parseBool(value);
    else if (key == "check_updates") s.checkUpdates = parseBool(value);
    else if (key == "speakers") {
        for (int i = 0; i < int(Speakers::Count); i++)
            if (value == speakersName(Speakers(i))) s.speakers = Speakers(i);
    }
#if defined(R2_GAME_PAL)
    else if (key == "language") {
        for (int i = 0; i < int(Language::Count); i++)
            if (value == languageName(Language(i))) s.language = Language(i);
    }
#endif
    else if (key == "skip_logos") s.skipLogos = parseBool(value);
    else if (key == "fast_disc") s.fastDisc = parseBool(value);
    else if (key == "skip_cutscenes") s.skipCutscenes = parseBool(value);
    else if (key == "tatooine_time") {
        for (int i = 0; i < int(TatooineTime::Count); i++)
            if (value == tatooineTimeName(TatooineTime(i))) s.tatooineTime = TatooineTime(i);
    }
    else if (key == "invincible") s.invincible = parseBool(value);
    else if (key == "infinite_lives") s.infiniteLives = parseBool(value);
    else if (key == "infinite_ammo") s.infiniteAmmo = parseBool(value);
    else if (key == "perfect_stats") s.perfectStats = parseBool(value);
    else if (key == "all_craft") {}  // (removed: it did nothing in Red Three; still read so older files load silently)
    else if (key == "any_craft") s.anyCraft = parseBool(value);
    else if (key == "same_craft") s.sameCraft = parseBool(value);
    else if (key == "passcodes") s.passcodes = strtoull(value.c_str(), nullptr, 16);
    else if (key == "passcodes_set") s.passcodesSet = strtoull(value.c_str(), nullptr, 16);
    else if (key == "achievements") s.achievements = parseBool(value);
    else if (key == "ra_user") s.raUser = value;
    else if (key == "ra_token") s.raToken = value;
    else if (key == "ra_notifications") s.raNotifications = parseBool(value);
    else if (key == "ra_encore") s.raEncore = parseBool(value);
    else if (key == "custom_textures") s.customTextures = parseBool(value);
    else if (key == "prefetch_textures") s.prefetchTextures = parseBool(value);
    else if (key == "textures_folder") s.texturesFolder = value;
    else if (key == "button_prompts") {
        for (int i = 0; i < int(ButtonPrompts::Count); i++)
            if (value == buttonPromptsName(ButtonPrompts(i))) s.buttonPrompts = ButtonPrompts(i);
    } else if (key == "stick_deadzone") s.stickDeadzone = std::clamp(n, 0, 50);
    else if (key == "stick_sensitivity") s.stickSensitivity = std::clamp(n, 25, 200);
    else if (key == "cstick_deadzone") s.cStickDeadzone = std::clamp(n, 0, 50);
    else if (key == "cstick_sensitivity") s.cStickSensitivity = std::clamp(n, 25, 200);
    else if (key == "turret_aim_hold") s.turretAimHold = parseBool(value);
    else if (key == "atst_aim_vertical") s.atstAimVertical = std::clamp(n, 25, 150);
    else if (key == "player2") {
        for (int i = 0; i < int(Player2::Count); i++)
            if (value == player2Name(Player2(i))) s.player2 = Player2(i);
    }
    else if (key == "player1") {
        for (int i = 0; i < int(Player1::Count); i++)
            if (value == player1Name(Player1(i))) s.player1 = Player1(i);
    }
    else if (key == "p2_stick_deadzone") s.p2Feel.stickDeadzone = std::clamp(n, 0, 50);
    else if (key == "p2_stick_sensitivity") s.p2Feel.stickSensitivity = std::clamp(n, 25, 200);
    else if (key == "p2_cstick_deadzone") s.p2Feel.cStickDeadzone = std::clamp(n, 0, 50);
    else if (key == "p2_cstick_sensitivity") s.p2Feel.cStickSensitivity = std::clamp(n, 25, 200);
    else if (key == "p2_bumper_clicks") s.p2Feel.bumperClicks = parseBool(value);
    else if (key == "p2_stick_curve") {
        for (int i = 0; i < int(StickCurve::Count); i++)
            if (value == stickCurveName(StickCurve(i))) s.p2Feel.stickCurve = StickCurve(i);
    }
    else if (key == "p2_auto_roll" || key == "p2_auto_level") {
        for (int i = 0; i < int(P2Assist::Count); i++)
            if (value == p2AssistName(P2Assist(i))) (key == "p2_auto_roll" ? s.p2AutoRoll : s.p2AutoLevel) = P2Assist(i);
    }
    else if (key == "stick_curve") {
        for (int i = 0; i < int(StickCurve::Count); i++)
            if (value == stickCurveName(StickCurve(i))) s.stickCurve = StickCurve(i);
    }
    else if (key == "xbox_buttons")  // (before button_prompts: on = Xbox or, now, PlayStation)
        s.buttonPrompts = parseBool(value) ? ButtonPrompts::Auto : ButtonPrompts::GameCube;
    else if (key == "gyro") { if (n >= 0 && n < int(GyroMode::Count)) s.gyroMode = GyroMode(n); }
    else if (key == "gyro_button") s.gyroButton = value;
    else if (key == "bumper_clicks") s.bumperClicks = parseBool(value);
    else if (key == "gyro_speed_x") s.gyroSpeedX = std::clamp(n, kGyroSpeedMin, kGyroSpeedMax);
    else if (key == "gyro_speed_y") s.gyroSpeedY = std::clamp(n, kGyroSpeedMin, kGyroSpeedMax);
    else if (key == "gyro_invert_y") s.gyroInvertY = parseBool(value);
    else if (key == "adaptive_triggers") s.adaptiveTriggers = parseBool(value);
    else if (key == "adaptive_trigger_strength") {
        for (int i = 0; i < int(TriggerFeel::Count); i++)
            if (value == triggerFeelName(TriggerFeel(i))) s.adaptiveTriggerStrength = TriggerFeel(i);
    }
    else if (key == "state_slot") s.stateSlot = n < 1 ? 1 : n > 8 ? 8 : n;
    else if (key.rfind("hotas_", 0) == 0) setHotas(key.substr(6), value);
    else if (key == "vr") s.vr = parseBool(value);
    else if (key == "vr_scale") { const double v = atof(value.c_str()); s.vrScale = v > 0.0 && v < 1000.0 ? float(v) : 0.f; }
    else if (key == "vr_eye_height") s.vrEyeHeight = std::clamp(atoi(value.c_str()), -100, 100);
    else if (key == "vr_hud_follow") s.vrHudFollow = parseBool(value);
    else if (key == "vr_hud_size") s.vrHudSize = std::clamp(atoi(value.c_str()), 20, 1000);
    else if (key == "vr_hud_dist") s.vrHudDist = std::clamp(atoi(value.c_str()), 30, 1000);
    else if (key == "vr_cutscenes_3d") s.vrCutscenes3D = parseBool(value);
    else if (key == "vr_menu") s.vrMenu = parseBool(value);
    else if (key == "vr_two_player") s.vrTwoPlayer = parseBool(value);
    else if (key == "vr_two_player_windowed") s.vrTwoPlayerWindowed = parseBool(value);
    else if (key == "vr_two_player_display") s.vrTwoPlayerDisplay = std::clamp(atoi(value.c_str()), 0, 16);
    else if (key == "vr_two_player_fov") s.vrTwoPlayerFov = std::clamp(atoi(value.c_str()), 100, 200);
    else if (key == "vr_two_player_res") s.vrTwoPlayerRes = std::clamp(atoi(value.c_str()), 25, 100);
    else if (key == "vr_two_player_two_monitors") s.vrTwoPlayerTwoMonitors = parseBool(value);
    else if (key == "vr_two_player_window_hz") {  // (0: no cap; else 24-240)
        const int hz = atoi(value.c_str());
        s.vrTwoPlayerWindowHz = hz <= 0 ? 0 : std::clamp(hz, 24, 240);
    }
    else if (key == "coop_two_monitors") s.coopTwoMonitors = parseBool(value);
    else if (key == "coop_two_monitors_swap") s.coopTwoMonitorsSwap = parseBool(value);
    else if (key == "coop_two_monitors_display") s.coopTwoMonitorsDisplay = std::clamp(atoi(value.c_str()), 0, 16);
    else if (key == "coop_two_monitors_fov") s.coopTwoMonitorsFov = std::clamp(atoi(value.c_str()), 100, 200);
    else if (key == "coop_two_monitors_res") s.coopTwoMonitorsRes = std::clamp(atoi(value.c_str()), 25, 100);
    else if (key == "coop_partner_cross") {
        if (value == "green") s.coopPartnerCross = kPartnerCrossGreen;
        else if (value == "normal") s.coopPartnerCross = kPartnerCrossNormal;
        else if (value == "hidden") s.coopPartnerCross = kPartnerCrossHidden;
    }
    else {
        for (int a = 0; a < HkCount; a++) {
            const std::string base = std::string("hotkey_") + kHotkeyNames[a];
            if (key == base + "_pad") return void(s.hotkeyPad[a] = value);
            if (key == base + "_keys") return void(s.hotkeyKeys[a] = value);
        }
        logf("config", "unknown setting '%s'", key.c_str());
    }
}

// an axis or button number: none, auto or 0..63
int hotasNumber(const std::string& v) {
    if (v == "none" || v.empty()) return kHotasNone;
    if (v == "auto") return kHotasAuto;
    return std::clamp(atoi(v.c_str()), kHotasAuto, 63);
}

void setHotas(const std::string& key, const std::string& value) {
    Settings& s = s_settings;
    s_hotasSeen = true;
    if (key == "enabled") s.hotas = parseBool(value);
    else if (key == "device") s.hotasDevice = value;
    else if (key == "port") s.hotasPort = std::clamp(atoi(value.c_str()), 1, 4);
    else if (key == "pitch") s.hotasPitch = hotasNumber(value);
    else if (key == "roll") s.hotasRoll = hotasNumber(value);
    else if (key == "yaw") s.hotasYaw = hotasNumber(value);
    else if (key == "throttle") s.hotasThrottle = hotasNumber(value);
    else if (key == "cstick_x") s.hotasCStickX = hotasNumber(value);
    else if (key == "cstick_y") s.hotasCStickY = hotasNumber(value);
    else if (key == "invert_pitch") s.hotasInvertPitch = parseBool(value);
    else if (key == "invert_roll") s.hotasInvertRoll = parseBool(value);
    else if (key == "invert_yaw") s.hotasInvertYaw = parseBool(value);
    else if (key == "flight_sim") s.hotasFlightSim = parseBool(value);
    else if (key == "roll_rate") s.hotasRollRate = std::clamp(atoi(value.c_str()), 60, 400);
    else if (key == "pitch_rate") s.hotasPitchRate = std::clamp(atoi(value.c_str()), 50, 200);
    else if (key == "yaw_rate") s.hotasYawRate = std::clamp(atoi(value.c_str()), 50, 200);
    else if (key == "profile") s.hotasProfile = value;
    else if (key == "auto_profile") s.hotasAutoProfile = parseBool(value);
    else if (key == "invert_throttle") s.hotasInvertThrottle = parseBool(value);
    else if (key == "throttle_mode") s.hotasThrottleMode = value == "boost" ? kHotasThrottleBoost : value == "speed" ? kHotasThrottleSpeed : kHotasThrottleSplit;
    else if (key == "boost_zone") s.hotasBoostZone = std::clamp(atoi(value.c_str()), 0, 50);
    else if (key == "deadzone") s.hotasDeadzone = std::clamp(atoi(value.c_str()), 0, 50);
    else if (key == "curve") s.hotasCurve = value == "linear" ? kHotasCurveLinear : value == "fine" ? kHotasCurveFine : kHotasCurveSmooth;
    else if (key == "sensitivity") s.hotasSensitivity = std::clamp(atoi(value.c_str()), 50, 150);
    else if (key == "turret_aim") s.hotasTurretAim = value == "center" ? kHotasTurretCenter : value == "stay" ? kHotasTurretStay : kHotasTurretFollow;
    else if (key == "hat") {
        s.hotasHatCStick = value == "cstick";
        s.hotasHatDpad = value != "none" && !s.hotasHatCStick;
    }
    else {
        for (int b = 0; b < kHotasButtonCount; b++)
            if (key == std::string("button_") + hotasButtonKey(b)) return void(s.hotasButtons[b] = hotasNumber(value));
        logf("config", "unknown setting 'hotas_%s'", key.c_str());
    }
}

std::string hotasNumberText(int n) { return n == kHotasAuto ? "auto" : n < 0 ? "none" : std::to_string(n); }

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n' || s.back() == '\t')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    return s.substr(i);
}

// coop_partner_cross's saved word
const char* partnerCrossName(int v) {
    return v == kPartnerCrossNormal ? "normal" : v == kPartnerCrossHidden ? "hidden" : "green";
}

void parseLine(const std::string& line) {
    const std::string l = trim(line);
    if (l.empty() || l[0] == '#' || l[0] == ';' || l[0] == '[') return;
    const size_t eq = l.find('=');
    if (eq == std::string::npos) return;
    set(trim(l.substr(0, eq)), trim(l.substr(eq + 1)));
}

// hotas.ini (the experimental build's first HOTAS support) into the settings: the same keys
// as hotas_*, and button<n>=<GameCube button> (the first stick button for each wins; with any
// of them given, the others are unused)
bool importHotasIni() {
    const std::string dir = mods::userDir();
    if (dir.empty()) return false;
    FILE* f = fopen((dir + "hotas.ini").c_str(), "r");
    if (!f) return false;
    Settings& s = s_settings;
    s.hotas = true;  // (hotas.ini's own default)
    static const char* const kNames[kHotasButtonCount] = {"A", "B", "X", "Y", "Z", "L", "R", "START", "UP", "DOWN", "LEFT", "RIGHT", "F10", "C-UP", "C-DOWN", "C-LEFT", "C-RIGHT", "RECENTER"};
    bool buttons = false;
    int fromIni[kHotasButtonCount];
    std::fill(std::begin(fromIni), std::end(fromIni), kHotasNone);
    char buf[512];
    while (fgets(buf, sizeof buf, f)) {
        std::string l = buf;
        if (const size_t h = l.find('#'); h != std::string::npos) l.resize(h);
        const size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(l.substr(0, eq)), v = trim(l.substr(eq + 1));
        if (k.rfind("button", 0) == 0 && k.size() > 6 && isdigit(u8(k[6]))) {
            buttons = true;
            std::string u = v;
            for (char& c : u) c = char(toupper(u8(c)));
            for (int b = 0; b < kHotasButtonCount; b++)
                if (u == kNames[b] && fromIni[b] == kHotasNone) fromIni[b] = atoi(k.c_str() + 6);
        } else if (k == "throttle_mode" || k == "hat" || k == "device") {
            setHotas(k, v);
        } else if (k == "enabled" || k == "port" || k == "pitch" || k == "yaw" || k == "throttle" || k == "cstick_x" ||
                   k == "cstick_y" || k == "invert_pitch" || k == "invert_yaw" || k == "invert_throttle" || k == "deadzone") {
            setHotas(k, atoi(v.c_str()) < 0 ? std::string("none") : v);
        }
    }
    fclose(f);
    if (buttons) std::copy(std::begin(fromIni), std::end(fromIni), s.hotasButtons);
    logf("config", "HOTAS settings taken over from %shotas.ini (now in settings.ini and the menu's FLIGHT STICK page)", dir.c_str());
    return true;
}

}  // namespace

const char* hotasThrottleModeKey(int m) {
    return m == kHotasThrottleBoost ? "boost" : m == kHotasThrottleSpeed ? "speed" : "split";
}

const char* hotasTurretAimKey(int m) { return m == kHotasTurretCenter ? "center" : m == kHotasTurretStay ? "stay" : "follow"; }

const char* hotasCurveKey(int c) { return c == kHotasCurveLinear ? "linear" : c == kHotasCurveFine ? "fine" : "smooth"; }

const char* hotasButtonKey(int b) {
    static const char* const kKeys[kHotasButtonCount] = {"a", "b", "x", "y", "z", "l", "r", "start", "up", "down", "left", "right", "frame_dump", "c_up", "c_down", "c_left", "c_right", "vr_recenter"};
    return b >= 0 && b < kHotasButtonCount ? kKeys[b] : "?";
}

// the flight stick's mapping: settings.ini's hotas_* lines but hotas_enabled / _profile / _auto_profile (a profile holds these)
static std::string hotasMappingText(const Settings& s) {
    std::string out;
    char line[256];
    auto add = [&](const char* fmt, auto... a) {
        snprintf(line, sizeof line, fmt, a...);
        out += line;
    };
    out += "# part of the stick's name; empty: the first joystick that is not a gamepad\n";
    add("hotas_device=%s\n", s.hotasDevice.c_str());
    add("hotas_port=%d\n", s.hotasPort);
    add("hotas_pitch=%s\n", hotasNumberText(s.hotasPitch).c_str());
    out += "# roll: the stick's left / right; with yaw (twist / pedals) it turns the craft (the game banks by itself)\n";
    add("hotas_roll=%s\n", hotasNumberText(s.hotasRoll).c_str());
    add("hotas_yaw=%s\n", hotasNumberText(s.hotasYaw).c_str());
    add("hotas_throttle=%s\n", hotasNumberText(s.hotasThrottle).c_str());
    add("hotas_cstick_x=%s\n", hotasNumberText(s.hotasCStickX).c_str());
    add("hotas_cstick_y=%s\n", hotasNumberText(s.hotasCStickY).c_str());
    add("hotas_invert_pitch=%d\n", s.hotasInvertPitch);
    add("hotas_invert_roll=%d\n", s.hotasInvertRoll);
    add("hotas_invert_yaw=%d\n", s.hotasInvertYaw);
    add("hotas_invert_throttle=%d\n", s.hotasInvertThrottle);
    out += "# flight sim controls (separate roll): 1 roll rolls the craft without turning, yaw turns without banking (fighters; not online)\n";
    add("hotas_flight_sim=%d\n", s.hotasFlightSim);
    out += "# flight sim controls: roll speed at full roll, degrees a second (60-400)\n";
    add("hotas_roll_rate=%d\n", s.hotasRollRate);
    out += "# flight sim controls: pitch and yaw speed, percent of the game's own (50-200)\n";
    add("hotas_pitch_rate=%d\n", s.hotasPitchRate);
    add("hotas_yaw_rate=%d\n", s.hotasYawRate);
    out += "# split: forward of the middle boosts (R), behind it brakes (L); boost: the whole travel boosts;\n"
           "# speed: back is the lowest speed, forward the normal speed, the top hotas_boost_zone percent boosts\n";
    add("hotas_throttle_mode=%s\n", hotasThrottleModeKey(s.hotasThrottleMode));
    add("hotas_boost_zone=%d\n", s.hotasBoostZone);
    add("hotas_deadzone=%d\n", s.hotasDeadzone);
    out += "# pitch, roll and yaw response: linear, smooth or fine (small moves do less; full throw is full);\n"
           "# sensitivity 50-150: below 100 small moves do less still, above more\n";
    add("hotas_curve=%s\n", hotasCurveKey(s.hotasCurve));
    add("hotas_sensitivity=%d\n", s.hotasSensitivity);
    out += "# a gun turret: follow (follows the stick, keeps its aim when you let go), stay (moves by each push,\n"
           "# easing back does nothing) or center (the game's own: back to the center with the stick)\n";
    add("hotas_turret_aim=%s\n", hotasTurretAimKey(s.hotasTurretAim));
    out += "# the first hat switch: dpad, cstick or none\n";
    add("hotas_hat=%s\n", s.hotasHatCStick ? "cstick" : s.hotasHatDpad ? "dpad" : "none");
    for (int b = 0; b < kHotasButtonCount; b++)
        add("hotas_button_%s=%s\n", hotasButtonKey(b), hotasNumberText(s.hotasButtons[b]).c_str());
    return out;
}
static void writeHotasMapping(FILE* f, const Settings& s) { fputs(hotasMappingText(s).c_str(), f); }

Settings& get() { return s_settings; }

// R2_GAME_HZ as asked: N (30-240), -1 hmd, -2 hmd/2, 0 none (unset or not understood)
static int gameHzAsked() {
    static const int hz = [] {
        const char* v = getenv("R2_GAME_HZ");
        if (!v || !*v) return 0;
        if (!strcmp(v, "hmd")) return -1;
        if (!strcmp(v, "hmd/2")) return -2;
        const int n = atoi(v);
        if (n >= 30 && n <= 240) return n;
        logf("config", "R2_GAME_HZ=%s ignored (30-240, hmd or hmd/2)", v);
        return 0;
    }();
    return hz;
}

// R2_GAME_HZ=hmd | hmd/2: the rate gameHzSettle fixed (0: none), and whether it has
static std::atomic<double> s_headsetRate{0.0};
static std::atomic<bool> s_headsetRateSettled{false};

void gameHzSettle() {
    const int asked = gameHzAsked();
    if (asked >= 0 || s_headsetRateSettled.load()) return;
    const char* name = asked == -1 ? "hmd" : "hmd/2";
    // the headset's refresh: known once its session started (XR_FB_display_refresh_rate), or as soon
    // as the headset's frame thread has its first frame period (up to 5 s); 0 without a headset
    const double refresh = vr::xr::headsetRefreshHz(5000);
    double rate = refresh > 0.0 ? (asked == -2 ? refresh / 2.0 : refresh) : 0.0;
    if (rate > 0.0 && (rate < 30.0 || rate > 240.0)) {
        logf("config", "R2_GAME_HZ=%s: the headset refreshes at %.3f Hz, %.3f Hz is out of range (30-240): the game's own rate",
             name, refresh, rate);
        rate = 0.0;
    } else if (rate > 0.0) {
        logf("config", "R2_GAME_HZ=%s: the headset refreshes at %.3f Hz: the game runs at %.3f Hz (fixed for this session)", name,
             refresh, rate);
    } else {
        logf("config", "R2_GAME_HZ=%s: no headset refresh known (no headset session, or it could not be read): the game's own rate",
             name);
    }
    s_headsetRate = rate;
    s_headsetRateSettled = true;
}

int gameHz() {
    const int asked = gameHzAsked();
    if (asked >= 0) return asked;
    return s_headsetRateSettled.load() ? int(std::lround(s_headsetRate.load())) : 0;
}

double gameRate() {
    const int asked = gameHzAsked();
    if (asked >= 0) return double(asked);
    return s_headsetRateSettled.load() ? s_headsetRate.load() : 0.0;
}

int playFps() { return gameHz() ? gameHz() : s_settings.fps; }
double playRate() { return gameHz() ? gameRate() : double(s_settings.fps); }

void load() {
    const bool automated = envFlag("R2_BACKGROUND") || envFlag("R2_HEADLESS") || getenv("R2_INPUT");
    if (automated) {
        s_settings.fastDisc = false;     // input scripts are timed for the drive's speed
        s_settings.ubershaders = false;  // (their tests and shader cache were made without)
    }
    if (const std::string note = mods::userDirNote(); !note.empty()) logf("config", "%s", note.c_str());
    if (!automated) {
        if (const std::string dir = mods::userDir(); !dir.empty()) s_path = dir + "settings.ini";
    }
    // R2_SETTINGS_FILE=<path> (tests): this settings file is read, and written by a change, in any
    // run - automated runs too, which otherwise neither read nor write one - so a scripted run can
    // prove a setting through the file itself
    const char* testFile = getenv("R2_SETTINGS_FILE");
    if (testFile && !*testFile) testFile = nullptr;
    if (testFile) {
        s_path = testFile;
        logf("config", "R2_SETTINGS_FILE: the settings file is %s", testFile);
    }
    if (!s_path.empty()) {
        if (FILE* f = fopen(s_path.c_str(), "r")) {
            char buf[4096];  // (textures_folder holds a path)
            while (fgets(buf, sizeof buf, f)) parseLine(buf);
            fclose(f);
            logf("config", "settings from %s", s_path.c_str());
        } else if (steamDeck()) {
            // the first start on a Steam Deck: fullscreen, the picture as wide as its 16:10
            // screen, and texture packs read from the SSD when used rather than all prefetched:
            // the Deck's 16 GB are shared with the GPU, which keeps up to 4 GB of replacement
            // textures itself, and prefetching the user's 6 GB pack made the process hold ~7 GiB
            // more (on the PC) - most of the memory Steam and the system leave. DDS packs load on
            // Aurora's workers in time anyway (on the PC one load pending in 526 Hoth samples).
            s_settings.fullscreen = true;
            s_settings.aspect = Aspect::Window;
            s_settings.prefetchTextures = false;
            s_settings.ubershaders = false;  // (a faster start: they take long to compile there)
            s_settings.glowOcclusion = false;  // (the depth readback is slow there: issue #7)
            s_settings.deckDefaults = 1;
            logf("config", "first start on a Steam Deck: fullscreen, aspect of the screen, no texture prefetch, no ubershaders");
        } else {
#ifdef __ANDROID__
            // the first start on Android: the picture as wide as the screen (match window: up to
            // 52:9), rendered at 960 lines rather than the screen's own (a phone's GPU)
            s_settings.fullscreen = true;
            s_settings.aspect = Aspect::Window;
            s_settings.resolution = Resolution::X2;
            s_settings.ubershaders = false;
            logf("config", "first start on Android: aspect of the screen, 960p");
#endif
        }
    }
    // R2_SETTINGS_FILE in a scripted run: the file cannot undo what scripted runs need (input
    // scripts are timed without the fast disc; their shader caches were made without ubershaders),
    // whatever it holds. R2_SET, below, still sets them when a test asks.
    if (testFile && automated) {
        s_settings.fastDisc = false;
        s_settings.ubershaders = false;
    }
    // a Steam Deck with settings from before Dec 3: glows not hidden behind objects, once (issue #7:
    // ~23 fps with the depth readback, ~35 without). Turned back on by the player, it stays on.
    if (steamDeck() && s_settings.deckDefaults < 1 && !s_path.empty()) {
        s_settings.deckDefaults = 1;
        if (s_settings.glowOcclusion) {
            s_settings.glowOcclusion = false;
            logf("config", "Steam Deck: \"Hide glows behind objects\" turned off once (faster on the Deck; the Display page turns it back on)");
        }
        save();
    }
    // HOTAS (experimental): the settings once lived in hotas.ini (written when a stick was first
    // seen); without them in settings.ini that file's are taken over, once
    // (not into an R2_SETTINGS_FILE test file: hotas.ini is the user folder's, and taking it over
    // would turn the stick on in a test run that was meant to differ from a scripted run by its file only)
    if (!s_path.empty() && !testFile && !s_hotasSeen && importHotasIni()) save();
    // R2_SET="fps=120;aspect=1": overrides, e.g. for test runs
    if (const char* o = getenv("R2_SET")) {
        std::string all = o;
        size_t start = 0;
        while (start <= all.size()) {
            const size_t end = all.find(';', start);
            parseLine(all.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    logf("config", "settings: %s", summary().c_str());
}

// every setting on one line, for the session log
std::string summary() {
    const Settings& s = s_settings;
    char b[4096];
    snprintf(b, sizeof b,
             "disc_path=%s launcher=%d check_updates=%d fullscreen=%d resolution=%s msaa=%d anisotropy=%d aspect=%s fps=%d ubershaders=%d precompile_shaders=%d full_cpu_speed=%d hud_edges=%d glow_occlusion=%d tile_menus=%d game_dither=%d "
             "show_fps=%d volume=%d background_audio=%d speakers=%s skip_logos=%d skip_cutscenes=%d tatooine_time=%s fast_disc=%d invincible=%d "
             "infinite_lives=%d infinite_ammo=%d perfect_stats=%d any_craft=%d same_craft=%d custom_textures=%d prefetch_textures=%d "
             "textures_folder=%s button_prompts=%s stick_deadzone=%d stick_sensitivity=%d stick_curve=%s cstick_deadzone=%d cstick_sensitivity=%d turret_aim_hold=%d atst_aim_vertical=%d bumper_clicks=%d state_slot=%d achievements=%d ra_user=%s ra_notifications=%d ra_encore=%d passcodes=%llX/%llX",
             s.discPath.empty() ? "-" : s.discPath.c_str(), s.launcher, s.checkUpdates, s.fullscreen, resolutionName(s.resolution), s.msaa, s.anisotropy, aspectName(s.aspect), s.fps, s.ubershaders, s.precompileShaders, s.fullCpuSpeed, s.hudEdges, s.glowOcclusion,
             s.tileMenus, s.gameDither, s.showFps, s.volume, s.backgroundAudio, speakersName(s.speakers), s.skipLogos, s.skipCutscenes, tatooineTimeName(s.tatooineTime),
             s.fastDisc, s.invincible, s.infiniteLives, s.infiniteAmmo, s.perfectStats, s.anyCraft, s.sameCraft, s.customTextures,
             s.prefetchTextures, s.texturesFolder.empty() ? "-" : s.texturesFolder.c_str(), buttonPromptsName(s.buttonPrompts), s.stickDeadzone, s.stickSensitivity, stickCurveName(s.stickCurve), s.cStickDeadzone, s.cStickSensitivity, s.turretAimHold, s.atstAimVertical, s.bumperClicks,
             s.stateSlot, s.achievements, s.raUser.empty() ? "-" : s.raUser.c_str(),
             s.raNotifications, s.raEncore, (unsigned long long)s.passcodes, (unsigned long long)s.passcodesSet);
    std::string out = b;
    if (gyro::enabled()) {  // (gyro aiming is hidden unless R2_GYRO=1: gyro.h)
        char g[160];
        snprintf(g, sizeof g, " gyro=%s gyro_button=%s gyro_speed=%d/%d gyro_invert_y=%d", gyroModeName(s.gyroMode),
                 s.gyroButton.c_str(), s.gyroSpeedX, s.gyroSpeedY, s.gyroInvertY);
        out += g;
    }
    {
        char pl[192];
        snprintf(pl, sizeof pl, " player1=%s p2_feel=%d/%d/%d/%d/%s/%d adaptive_triggers=%d/%s", player1Name(s.player1),
                 s.p2Feel.stickDeadzone, s.p2Feel.stickSensitivity, s.p2Feel.cStickDeadzone, s.p2Feel.cStickSensitivity,
                 stickCurveName(s.p2Feel.stickCurve), s.p2Feel.bumperClicks, s.adaptiveTriggers,
                 triggerFeelName(s.adaptiveTriggerStrength));
        out += pl;
    }
#if defined(R2_GAME_PAL)
    out += " language=";
    out += languageName(s.language);
#endif
    out += " vr=" + std::to_string(s.vr);
    if (s.vrScale > 0.f) out += " vr_scale=" + std::to_string(s.vrScale);
    if (s.vrEyeHeight) out += " vr_eye_height=" + std::to_string(s.vrEyeHeight);
    if (s.vr) {
        out += " vr_hud_follow=" + std::to_string(s.vrHudFollow);
        out += " vr_hud_size=" + std::to_string(s.vrHudSize);
        out += " vr_hud_dist=" + std::to_string(s.vrHudDist);
        out += " vr_cutscenes_3d=" + std::to_string(s.vrCutscenes3D);
        out += " vr_menu=" + std::to_string(s.vrMenu);
        out += " vr_two_player=" + std::to_string(s.vrTwoPlayer);
        if (s.vrTwoPlayer) {
            out += " vr_two_player_windowed=" + std::to_string(s.vrTwoPlayerWindowed);
            out += " vr_two_player_display=" + std::to_string(s.vrTwoPlayerDisplay);
            out += " vr_two_player_fov=" + std::to_string(s.vrTwoPlayerFov);
            out += " vr_two_player_res=" + std::to_string(s.vrTwoPlayerRes);
            out += " vr_two_player_window_hz=" + std::to_string(s.vrTwoPlayerWindowHz);
            out += " vr_two_player_two_monitors=" + std::to_string(s.vrTwoPlayerTwoMonitors);
        }
    }
    out += " mission_timer=" + std::to_string(s.missionTimer);
    out += " coop_two_monitors=" + std::to_string(s.coopTwoMonitors);
    if (s.coopTwoMonitors) {
        out += " coop_two_monitors_swap=" + std::to_string(s.coopTwoMonitorsSwap);
        out += " coop_two_monitors_display=" + std::to_string(s.coopTwoMonitorsDisplay);
        out += " coop_two_monitors_fov=" + std::to_string(s.coopTwoMonitorsFov);
        out += " coop_two_monitors_res=" + std::to_string(s.coopTwoMonitorsRes);
    }
    out += std::string(" coop_partner_cross=") + partnerCrossName(s.coopPartnerCross);
    out += " hotas=" + std::to_string(s.hotas);
    if (s.hotas) {
        char h[512];
        snprintf(h, sizeof h, " hotas_device=%s hotas_port=%d hotas_axes=%s/%s/%s/%s/%s/%s hotas_invert=%d%d%d%d hotas_flight_sim=%d hotas_throttle_mode=%s hotas_boost_zone=%d hotas_deadzone=%d hotas_curve=%s/%d hotas_hat=%d hotas_buttons=",
                 s.hotasDevice.empty() ? "-" : s.hotasDevice.c_str(), s.hotasPort, hotasNumberText(s.hotasPitch).c_str(),
                 hotasNumberText(s.hotasRoll).c_str(), hotasNumberText(s.hotasYaw).c_str(), hotasNumberText(s.hotasThrottle).c_str(), hotasNumberText(s.hotasCStickX).c_str(),
                 hotasNumberText(s.hotasCStickY).c_str(), s.hotasInvertPitch, s.hotasInvertRoll, s.hotasInvertYaw,
                 s.hotasInvertThrottle, s.hotasFlightSim, hotasThrottleModeKey(s.hotasThrottleMode), s.hotasBoostZone, s.hotasDeadzone, hotasCurveKey(s.hotasCurve), s.hotasSensitivity, s.hotasHatCStick ? 2 : int(s.hotasHatDpad));
        out += h;
        for (int i = 0; i < kHotasButtonCount; i++) out += (i ? "," : "") + hotasNumberText(s.hotasButtons[i]);
        out += std::string(" hotas_turret_aim=") + hotasTurretAimKey(s.hotasTurretAim);
    }
    return out;
}

static int s_ownGameDither = -1;  // this machine's game_dither while a session uses the host's (-1: none)
void setSessionGameDither(bool host) {
    if (s_ownGameDither < 0) s_ownGameDither = s_settings.gameDither ? 1 : 0;
    s_settings.gameDither = host;
}

void save() {
    logf("config", "settings changed: %s", summary().c_str());
    if (s_path.empty()) return;
    const Settings& s = s_settings;
    FILE* f = fopen(s_path.c_str(), "w");
    if (!f) {
        logf("config", "cannot write %s", s_path.c_str());
        return;
    }
    fprintf(f, "# Red Two settings (also editable in game: F1 or the controller's Back/Select button)\n");
    fprintf(f, "# your %s disc image (chosen in the launcher); empty: one next to %s, else it asks\n", game::kGame.title, game::kGame.app);
    fprintf(f, "disc_path=%s\n", s.discPath.c_str());
    fprintf(f, "# the launcher (these settings before the game starts); 0: straight into the game\n");
    fprintf(f, "launcher=%d\n", s.launcher);
    fprintf(f, "fullscreen=%d\n", s.fullscreen);
    fprintf(f, "# 0 window size, 1 480p, 2 960p, 3 1440p, 4 2160p (4K)\n");
    fprintf(f, "resolution=%d\n", int(s.resolution));
    fprintf(f, "# multisample anti-aliasing: 1 off, 4 (4x); from the next start\n");
    fprintf(f, "msaa=%d\n", s.msaa);
    fprintf(f, "# anisotropic filtering forced on: 1 off (the game's own), 2, 4, 8, 16\n");
    fprintf(f, "anisotropy=%d\n", s.anisotropy);
    fprintf(f, "# 0 4:3, 1 16:9, 2 16:10, 3 21:9, 5 match the window (at most 52:9), 6 48:9 (three screens)\n");
    fprintf(f, "aspect=%d\n", s.aspect == Aspect::Window ? 5 : s.aspect == Aspect::R48_9 ? 6 : int(s.aspect));
    fprintf(f, "fps=%d\n", s.fps);
    fprintf(f, "show_fps=%d\n", s.showFps);
    fprintf(f, "# a small timer in the top-left corner during a mission: the game's own mission clock (1 on)\n");
    fprintf(f, "mission_timer=%d\n", s.missionTimer);
    fprintf(f, "# a generic shader draws objects whose own shader is still compiling (no pop-in)\n");
    fprintf(f, "ubershaders=%d\n", s.ubershaders);
    fprintf(f, "# every shader this PC has seen compiled before the game starts (0: start at once, shaders compile in play)\n");
    fprintf(f, "precompile_shaders=%d\n", s.precompileShaders);
    fprintf(f, "# SteamOS: the CPU at full speed while the game runs (the governor \"performance\")\n");
    fprintf(f, "full_cpu_speed=%d\n", s.fullCpuSpeed);
    fprintf(f, "hud_edges=%d\n", s.hudEdges);
    fprintf(f, "wide_culling=%d\n", s.wideCulling);
    fprintf(f, "# engine glows hide behind ships and walls (reads the screen's depth back: slow on the Steam Deck and some AMD cards)\n");
    fprintf(f, "glow_occlusion=%d\n", s.glowOcclusion);
    fprintf(f, "# Steam Deck defaults applied (1: glow_occlusion turned off once; turning it on again stays on)\n");
    fprintf(f, "deck_defaults=%d\n", s.deckDefaults);
    fprintf(f, "tile_menus=%d\n", s.tileMenus);
    fprintf(f, "# the game's own dither pattern (made for 640x480: a grid at higher resolutions)\n");
    fprintf(f, "game_dither=%d\n", s_ownGameDither >= 0 ? s_ownGameDither : int(s.gameDither));  // (not the host's)
    fprintf(f, "# master volume 0..100\n");
    fprintf(f, "volume=%d\n", s.volume);
    fprintf(f, "background_audio=%d\n", s.backgroundAudio);
    fprintf(f, "# ask GitHub for a newer release at start (the menu offers to install it)\n");
    fprintf(f, "check_updates=%d\n", s.checkUpdates);
    fprintf(f, "# auto (the system's speaker setup), stereo (Pro Logic II matrix-encoded), 5.1 or 7.1\n");
    fprintf(f, "speakers=%s\n", speakersName(s.speakers));
#if defined(R2_GAME_PAL)
    fprintf(f, "# the game's language: english, french, german, spanish or italian (voices stay the disc's)\n");
    fprintf(f, "language=%s\n", languageName(s.language));
#endif
    fprintf(f, "skip_logos=%d\n", s.skipLogos);
    fprintf(f, "skip_cutscenes=%d\n", s.skipCutscenes);
    fprintf(f, "# Tatooine Training's time of day: clock (the PC's clock, as the GameCube's), morning, day, evening, night\n");
    fprintf(f, "tatooine_time=%s\n", tatooineTimeName(s.tatooineTime));
    fprintf(f, "# disc reads at SSD speed rather than the GameCube drive's 3 MB/s (shorter loading)\n");
    fprintf(f, "fast_disc=%d\n", s.fastDisc);
    fprintf(f, "invincible=%d\n", s.invincible);
    fprintf(f, "infinite_lives=%d\n", s.infiniteLives);
    fprintf(f, "infinite_ammo=%d\n", s.infiniteAmmo);
    fprintf(f, "perfect_stats=%d\n", s.perfectStats);
    fprintf(f, "# experimental: every craft the hangar has a bay for can be flown in any mission with a craft choice\n");
    fprintf(f, "any_craft=%d\n", s.anyCraft);
    fprintf(f, "# experimental: in a co-op hangar both players may choose the same craft\n");
    fprintf(f, "same_craft=%d\n", s.sameCraft);
    fprintf(f, "# the game's passcode cheats (bit n: cheat n, hexadecimal), put into its save when it loads; set: the bits decided here\n");
    fprintf(f, "passcodes=%llX\n", (unsigned long long)s.passcodes);
    fprintf(f, "passcodes_set=%llX\n", (unsigned long long)s.passcodesSet);
    fprintf(f, "# texture packs in the textures folder next to this file (Dolphin's format)\n");
    fprintf(f, "custom_textures=%d\n", s.customTextures);
    fprintf(f, "# texture packs loaded into memory before the game starts (up to half the RAM)\n");
    fprintf(f, "prefetch_textures=%d\n", s.prefetchTextures);
    fprintf(f, "# another folder whose texture packs load too (the folder holding %s, or %s itself); empty: none\n", game::kGame.id, game::kGame.id);
    fprintf(f, "textures_folder=%s\n", s.texturesFolder.c_str());
    fprintf(f, "# on-screen button prompts: auto (PlayStation symbols for a PlayStation controller, else Xbox), xbox, playstation, gamecube\n");
    fprintf(f, "button_prompts=%s\n", buttonPromptsName(s.buttonPrompts));
    fprintf(f, "# controller sticks: a round deadzone in %% of the travel (0-50, both sticks), the control stick's sensitivity in %% (25-200)\n");
    fprintf(f, "stick_deadzone=%d\n", s.stickDeadzone);
    fprintf(f, "stick_sensitivity=%d\n", s.stickSensitivity);
    fprintf(f, "# the C-stick (the controller's right stick): deadzone 0..50, sensitivity 25..200\n");
    fprintf(f, "cstick_deadzone=%d\n", s.cStickDeadzone);
    fprintf(f, "cstick_sensitivity=%d\n", s.cStickSensitivity);
    fprintf(f, "# how turning follows the control stick: smooth, linear or gamecube (the game's own curve)\n");
    fprintf(f, "stick_curve=%s\n", stickCurveName(s.stickCurve));
    fprintf(f, "# gun turrets and the AT-AT: the aim stays where it is left (1) or springs back with the stick (0, the game's own)\n");
    fprintf(f, "turret_aim_hold=%d\n", s.turretAimHold);
    fprintf(f, "# the AT-ST's vertical aim speed (cockpit and chase view) in %% of the game's own (25-150)\n");
    fprintf(f, "atst_aim_vertical=%d\n", s.atstAimVertical);
    fprintf(f, "# player 2 (port 2): off, controller (the next free one) or keyboard (port 1 is then the controller alone)\n");
    fprintf(f, "player2=%s\n", player2Name(s.player2));
    fprintf(f, "# player 1 (port 1): auto (the controller in use, and the keyboard unless player 2 has it), controller, keyboard\n");
    fprintf(f, "player1=%s\n", player1Name(s.player1));
    fprintf(f, "# player 2's sticks and trigger clicks (as stick_deadzone ... bumper_clicks, which are player 1's)\n");
    fprintf(f, "p2_stick_deadzone=%d\n", s.p2Feel.stickDeadzone);
    fprintf(f, "p2_stick_sensitivity=%d\n", s.p2Feel.stickSensitivity);
    fprintf(f, "p2_cstick_deadzone=%d\n", s.p2Feel.cStickDeadzone);
    fprintf(f, "p2_cstick_sensitivity=%d\n", s.p2Feel.cStickSensitivity);
    fprintf(f, "p2_stick_curve=%s\n", stickCurveName(s.p2Feel.stickCurve));
    fprintf(f, "p2_bumper_clicks=%d\n", s.p2Feel.bumperClicks);
    fprintf(f, "# player 2's auto roll and auto level in two-player play: same (as the game's Settings page, which player 1 uses), on, off\n");
    fprintf(f, "p2_auto_roll=%s\n", p2AssistName(s.p2AutoRoll));
    fprintf(f, "p2_auto_level=%s\n", p2AssistName(s.p2AutoLevel));
    fprintf(f, "# the triggers' clicks (full boost / brake) on LB / RB, the triggers analog only, Z on the right stick click\n");
    fprintf(f, "bumper_clicks=%d\n", s.bumperClicks);
    if (gyro::enabled()) {  // (gyro aiming is hidden unless R2_GYRO=1: gyro.h; the keys are still read)
        fprintf(f, "# gyro aiming in flight: 0 off, 1 always, 2 while the button is held, 3 the button toggles it, 4 off while held\n");
        fprintf(f, "gyro=%d\n", int(s.gyroMode));
        fprintf(f, "# SDL gamepad button name: misc3 / misc4 the Steam Deck's left / right stick touch, paddle1-4 R4 L4 R5 L5\n");
        fprintf(f, "gyro_button=%s\n", s.gyroButton.c_str());
        fprintf(f, "# percent (%d-%d): turning (left / right) and pitch (up / down)\n", kGyroSpeedMin, kGyroSpeedMax);
        fprintf(f, "gyro_speed_x=%d\n", s.gyroSpeedX);
        fprintf(f, "gyro_speed_y=%d\n", s.gyroSpeedY);
        fprintf(f, "gyro_invert_y=%d\n", s.gyroInvertY);
    }
    fprintf(f, "# a DualSense's adaptive triggers in flight (only ever sent to a DualSense): 1 on, 0 off; strength low, medium, high\n");
    fprintf(f, "adaptive_triggers=%d\n", s.adaptiveTriggers);
    fprintf(f, "adaptive_trigger_strength=%s\n", triggerFeelName(s.adaptiveTriggerStrength));
    fprintf(f, "# RetroAchievements (softcore): the account and its login token (not the password)\n");
    fprintf(f, "achievements=%d\n", s.achievements);
    fprintf(f, "ra_user=%s\n", s.raUser.c_str());
    fprintf(f, "ra_token=%s\n", s.raToken.c_str());
    fprintf(f, "ra_notifications=%d\n", s.raNotifications);
    fprintf(f, "ra_encore=%d\n", s.raEncore);
    fprintf(f, "# VR through OpenXR / SteamVR (experimental, untested): 1 on (from the next start); vr_scale the game's units a metre (0: measured, 1.0); vr_eye_height cm added to the seated view's height; vr_hud_follow 1: the HUD follows the head (0: fixed to the seat), vr_hud_size / vr_hud_dist its width and distance in cm; vr_cutscenes_3d 1: in-engine cutscenes in 3D around you (0: on the flat screen); vr_menu 1: the F1 menu also in the headset\n");
    fprintf(f, "vr=%d\n", s.vr);
    fprintf(f, "vr_scale=%g\n", double(s.vrScale));
    fprintf(f, "vr_eye_height=%d\n", s.vrEyeHeight);
    fprintf(f, "vr_hud_follow=%d\n", s.vrHudFollow);
    fprintf(f, "vr_hud_size=%d\n", s.vrHudSize);
    fprintf(f, "vr_hud_dist=%d\n", s.vrHudDist);
    fprintf(f, "vr_cutscenes_3d=%d\n", s.vrCutscenes3D);
    fprintf(f, "vr_menu=%d\n", s.vrMenu);
    fprintf(f, "# VR two-player (experimental): 1 = in co-op missions player 1 in the headset, player 2 on the monitor (from the next start; needs vr=1); "
               "vr_two_player_windowed 1: player 2's window a plain window (0: borderless); vr_two_player_display the display it starts on (0: the main one, n: the n-th); "
               "vr_two_player_fov player 2's field of view in percent of the split screen's (133: the one-player look); vr_two_player_res player 2's picture in percent of the window's pixels; "
               "vr_two_player_window_hz the most presents a second for player 2's window (60; 0: no cap); "
               "vr_two_player_two_monitors 1: with a second display player 2 plays there and the game's window shows a copy of player 1's left eye\n");
    fprintf(f, "vr_two_player=%d\n", s.vrTwoPlayer);
    fprintf(f, "vr_two_player_windowed=%d\n", s.vrTwoPlayerWindowed);
    fprintf(f, "vr_two_player_display=%d\n", s.vrTwoPlayerDisplay);
    fprintf(f, "vr_two_player_fov=%d\n", s.vrTwoPlayerFov);
    fprintf(f, "vr_two_player_res=%d\n", s.vrTwoPlayerRes);
    fprintf(f, "vr_two_player_window_hz=%d\n", s.vrTwoPlayerWindowHz);
    fprintf(f, "vr_two_player_two_monitors=%d\n", s.vrTwoPlayerTwoMonitors);
    fprintf(f, "# Co-op on two monitors (experimental): 1 = in two-player missions each player on a display of their own (from the next start; needs a second display; not with VR or 48:9); "
               "coop_two_monitors_swap 1: player 1 on the second display, player 2 on the main one; coop_two_monitors_display player 2's display (0: the first that is not the game window's, n: the n-th); "
               "coop_two_monitors_fov both players' field of view in percent of the split screen's (133: the one-player look); coop_two_monitors_res player 2's picture in percent of their display's pixels\n");
    fprintf(f, "coop_two_monitors=%d\n", s.coopTwoMonitors);
    fprintf(f, "coop_two_monitors_swap=%d\n", s.coopTwoMonitorsSwap);
    fprintf(f, "coop_two_monitors_display=%d\n", s.coopTwoMonitorsDisplay);
    fprintf(f, "coop_two_monitors_fov=%d\n", s.coopTwoMonitorsFov);
    fprintf(f, "coop_two_monitors_res=%d\n", s.coopTwoMonitorsRes);
    fprintf(f, "# Co-op: the partner's command cross (wingman D-pad) in your picture: green (tinted green), normal (as the game draws it), hidden\n");
    fprintf(f, "coop_partner_cross=%s\n", partnerCrossName(s.coopPartnerCross));
    fprintf(f, "# HOTAS / flight stick (experimental): axes and buttons as SDL numbers them (from 0); none, or auto (from the stick's layout)\n");
    fprintf(f, "hotas_enabled=%d\n", s.hotas);
    fprintf(f, "# the input profile last loaded or saved (profiles\\<name>.ini); auto: a device connecting loads its profile\n");
    fprintf(f, "hotas_profile=%s\n", s.hotasProfile.c_str());
    fprintf(f, "hotas_auto_profile=%d\n", s.hotasAutoProfile);
    writeHotasMapping(f, s);
    fprintf(f, "# save states: the slot (1-8) and the hotkeys, buttons or keys held together (SDL names, \" + \" between)\n");
    fprintf(f, "state_slot=%d\n", s.stateSlot);
    for (int a = 0; a < HkCount; a++) {
        fprintf(f, "hotkey_%s_pad=%s\n", kHotkeyNames[a], s.hotkeyPad[a].c_str());
        fprintf(f, "hotkey_%s_keys=%s\n", kHotkeyNames[a], s.hotkeyKeys[a].c_str());
    }
    fclose(f);
}

const char* hotkeyDefault(int action, bool pad) {
    static const Settings d;
    if (action < 0 || action >= HkCount) return "";
    return pad ? d.hotkeyPad[action].c_str() : d.hotkeyKeys[action].c_str();
}

const char* resolutionName(Resolution r) {
    switch (r) {
    case Resolution::Window: return "Window size";
    case Resolution::X1: return "480p (native)";
    case Resolution::X2: return "960p (2x)";
    case Resolution::X3: return "1440p (3x)";
    case Resolution::X4K: return "2160p (4K)";
    default: return "?";
    }
}

const char* aspectName(Aspect a) {
    switch (a) {
    case Aspect::R4_3: return "4:3 (original)";
    case Aspect::R16_9: return "16:9 widescreen";
    case Aspect::R16_10: return "16:10";
    case Aspect::R21_9: return "21:9 ultrawide";
    case Aspect::Window: return "Match window";
    case Aspect::R48_9: return "48:9";
    default: return "?";
    }
}

const char* buttonPromptsName(ButtonPrompts p) {
    switch (p) {
    case ButtonPrompts::Xbox: return "xbox";
    case ButtonPrompts::PlayStation: return "playstation";
    case ButtonPrompts::GameCube: return "gamecube";
    default: return "auto";
    }
}

const char* player2Name(Player2 p) {
    switch (p) {
    case Player2::Controller: return "controller";
    case Player2::Keyboard: return "keyboard";
    default: return "off";
    }
}

const char* player1Name(Player1 p) {
    switch (p) {
    case Player1::Controller: return "controller";
    case Player1::Keyboard: return "keyboard";
    default: return "auto";
    }
}

const char* p2AssistName(P2Assist a) {
    switch (a) {
    case P2Assist::On: return "on";
    case P2Assist::Off: return "off";
    default: return "same";
    }
}

PadFeel padFeel(int port) {
    const Settings& s = get();
    if (port == 1) return s.p2Feel;
    PadFeel f;
    f.stickDeadzone = s.stickDeadzone;
    f.cStickDeadzone = s.cStickDeadzone;
    f.stickSensitivity = s.stickSensitivity;
    f.cStickSensitivity = s.cStickSensitivity;
    f.stickCurve = s.stickCurve;
    f.bumperClicks = s.bumperClicks;
    return f;
}

Player2 player2Effective() {
    const Settings& s = get();
    return s.player2 == Player2::Keyboard && s.player1 == Player1::Keyboard ? Player2::Controller : s.player2;
}

const char* stickCurveName(StickCurve c) {
    switch (c) {
    case StickCurve::Linear: return "linear";
    case StickCurve::GameCube: return "gamecube";
    default: return "smooth";
    }
}

#if defined(R2_GAME_PAL)
const char* languageName(Language l) {
    switch (l) {
    case Language::German: return "german";
    case Language::French: return "french";
    case Language::Spanish: return "spanish";
    case Language::Italian: return "italian";
    default: return "english";
    }
}
#endif

const char* speakersName(Speakers s) {
    switch (s) {
    case Speakers::Stereo: return "stereo";
    case Speakers::Surround51: return "5.1";
    case Speakers::Surround71: return "7.1";
    case Speakers::Folded: return "folded";
    default: return "auto";
    }
}

const char* tatooineTimeName(TatooineTime t) {
    switch (t) {
    case TatooineTime::Morning: return "morning";
    case TatooineTime::Day: return "day";
    case TatooineTime::Evening: return "evening";
    case TatooineTime::Night: return "night";
    default: return "clock";
    }
}

const char* triggerFeelName(TriggerFeel f) {
    switch (f) {
    case TriggerFeel::Low: return "low";
    case TriggerFeel::High: return "high";
    default: return "medium";
    }
}

const char* gyroModeName(GyroMode m) {
    switch (m) {
    case GyroMode::Off: return "Off";
    case GyroMode::Always: return "Always on";
    case GyroMode::Held: return "While held";
    case GyroMode::Toggle: return "Button toggles";
    case GyroMode::Paused: return "Off while held";
    default: return "?";
    }
}

float resolutionScale(Resolution r) {
    switch (r) {
    case Resolution::X1: return 1.f;
    case Resolution::X2: return 2.f;
    case Resolution::X3: return 3.f;
    case Resolution::X4K: return 4.5f;  // 480 * 4.5 = 2160 lines
    default: return 0.f;
    }
}

// (co-op on two monitors, stage 4: settings.h followWindowAspect)
static std::atomic<bool> s_followWindowAspect{false};
void followWindowAspect() { s_followWindowAspect.store(true, std::memory_order_relaxed); }
Aspect aspectInUse() {
    return s_followWindowAspect.load(std::memory_order_relaxed) && s_settings.aspect != Aspect::R48_9 ? Aspect::Window : s_settings.aspect;
}

float maxAspect() {
    static const float forced = [] {
        const char* e = getenv("R2_MAX_ASPECT");
        const float a = e ? float(atof(e)) : 0.f;
        if (!(a >= 4.f / 3.f && a <= 6.f)) return 0.f;
        logf("config", "R2_MAX_ASPECT: renders up to %.4f (test only; %.4f otherwise)", a, kMaxAspect);
        return a;
    }();
    if (forced > 0.f) return forced;
    // Past 21:9: the three-screen choice (48:9) and "Match window" (up to 52:9, a wider window gets
    // bars at the sides; R2_MATCH_WINDOW_21X9=1: 21:9 as before). The fixed choices are 21:9 at most.
    static const bool matchWindow21x9 = [] {
        const bool on = envFlag("R2_MATCH_WINDOW_21X9");
        if (on) logf("config", "R2_MATCH_WINDOW_21X9: match window renders up to 21:9 (%.4f otherwise)", kMatchWindowMaxAspect);
        return on;
    }();
    if (s_settings.aspect == Aspect::R48_9) return 48.f / 9.f;
    if (aspectInUse() == Aspect::Window && !matchWindow21x9) return kMatchWindowMaxAspect;  // (two monitors: aspectInUse)
    return kMaxAspect;
}

float aspectValue(Aspect a) {
    // R2_ASPECT=<w/h> (automated runs): any display shape, e.g. 1.896 for a 4096x2160 screen.
    // Headless runs have no window to match, so without it they cover only the fixed choices.
    // Up to 6:1 for the 48:9 tests (5.333, with R2_MAX_ASPECT: what is rendered stays within it).
    static const float forced = [] {
        const char* e = getenv("R2_ASPECT");
        const float v = e ? float(atof(e)) : 0.f;
        return v >= 1.f && v <= 6.f ? v : 0.f;
    }();
    if (forced > 0.f) return forced;
    switch (a) {
    case Aspect::R16_9: return 16.f / 9.f;
    case Aspect::R16_10: return 16.f / 10.f;
    case Aspect::R21_9: return 64.f / 27.f;  // 2560x1080 / 3440x1440 class panels
    case Aspect::R48_9: return 48.f / 9.f;   // three 16:9 screens side by side (5760x1080)
    case Aspect::Window: return -1.f;
    default: return 4.f / 3.f;  // the game's own aspect, pillarboxed in a wider window
    }
}

// --- flight stick input profiles (user/profiles/<name>.ini) -------------------------------
namespace {
namespace fs = std::filesystem;
fs::path u8p(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string fromPath(const fs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}
FILE* openPath(const fs::path& p, bool write) {
#ifdef _WIN32
    return _wfopen(p.c_str(), write ? L"wb" : L"rb");
#else
    return fopen(p.c_str(), write ? "wb" : "rb");
#endif
}
fs::path profilesDir() {
    if (s_path.empty()) return {};
    return u8p(s_path).parent_path() / "profiles";
}
fs::path profilePath(const std::string& name) { return profilesDir() / u8p(name + ".ini"); }

// the mapping's settings (what a profile holds) from one Settings into another
void copyHotasMapping(Settings& d, const Settings& from) {
    d.hotasDevice = from.hotasDevice;
    d.hotasPort = from.hotasPort;
    d.hotasPitch = from.hotasPitch;
    d.hotasRoll = from.hotasRoll;
    d.hotasYaw = from.hotasYaw;
    d.hotasThrottle = from.hotasThrottle;
    d.hotasCStickX = from.hotasCStickX;
    d.hotasCStickY = from.hotasCStickY;
    d.hotasInvertPitch = from.hotasInvertPitch;
    d.hotasInvertRoll = from.hotasInvertRoll;
    d.hotasInvertYaw = from.hotasInvertYaw;
    d.hotasInvertThrottle = from.hotasInvertThrottle;
    d.hotasFlightSim = from.hotasFlightSim;
    d.hotasRollRate = from.hotasRollRate;
    d.hotasPitchRate = from.hotasPitchRate;
    d.hotasYawRate = from.hotasYawRate;
    d.hotasThrottleMode = from.hotasThrottleMode;
    d.hotasBoostZone = from.hotasBoostZone;
    d.hotasDeadzone = from.hotasDeadzone;
    d.hotasCurve = from.hotasCurve;
    d.hotasSensitivity = from.hotasSensitivity;
    d.hotasTurretAim = from.hotasTurretAim;
    d.hotasHatDpad = from.hotasHatDpad;
    d.hotasHatCStick = from.hotasHatCStick;
    std::copy(std::begin(from.hotasButtons), std::end(from.hotasButtons), d.hotasButtons);
}

bool writeProfile(const std::string& name, const Settings& s) {
    std::error_code ec;
    fs::create_directories(profilesDir(), ec);
    FILE* f = openPath(profilePath(name), true);
    if (!f) {
        logf("config", "cannot write the flight stick profile '%s'", name.c_str());
        return false;
    }
    fprintf(f, "# Red Three flight stick input profile '%s' (the FLIGHT STICK page); the keys as in settings.ini\n", name.c_str());
    writeHotasMapping(f, s);
    fclose(f);
    return true;
}

// a profile's mapping into the settings (the rest kept); false: no such file
bool readProfile(const std::string& name) {
    FILE* f = openPath(profilePath(name), false);
    if (!f) return false;
    Settings& s = s_settings;
    const bool enabled = s.hotas, autoProfile = s.hotasAutoProfile;
    const std::string current = s.hotasProfile;
    copyHotasMapping(s, Settings{});  // (a key the file lacks: its default)
    char buf[1024];
    while (fgets(buf, sizeof buf, f)) {
        const std::string l = trim(buf);
        if (l.rfind("hotas_", 0) == 0) parseLine(l);
    }
    fclose(f);
    s.hotas = enabled;  // (not a profile's: kept)
    s.hotasAutoProfile = autoProfile;
    s.hotasProfile = current;
    return true;
}

// the mapping as the current profile has it (hotasProfileModified)
std::string s_profileText, s_profileTextFor = "\x01";  // (not looked at yet)
void noteProfileText(const std::string& name) {
    s_profileTextFor = name;
    s_profileText = hotasMappingText(s_settings);
}

// the starters, once (the folder does not exist yet: deleting them all keeps them deleted)
void makeStarterProfiles() {
    static bool done = false;
    if (done) return;
    done = true;
    std::error_code ec;
    const fs::path dir = profilesDir();
    if (dir.empty() || fs::exists(dir, ec)) return;
    Settings stick;  // Automatic: the first stick that is not a gamepad, its layout's autos
    stick.hotasThrottleMode = kHotasThrottleSpeed;  // (a real lever: the speed lever, boost at the top)
    writeProfile("HOTAS", stick);
    Settings pad;
    pad.hotasDevice = "Xbox";  // (part of the name: Xbox One S / Series / 360 Controller)
    pad.hotasRoll = 0;         // the left stick's X
    pad.hotasPitch = 1;        // its Y
    pad.hotasYaw = kHotasNone;
    pad.hotasThrottle = kHotasNone;
    pad.hotasHatDpad = false;  // (the controller's own buttons and D-pad play as usual)
    pad.hotasHatCStick = false;
    std::fill(std::begin(pad.hotasButtons), std::end(pad.hotasButtons), kHotasNone);
    writeProfile("Xbox Controller", pad);
    logf("config", "flight stick profiles: made the starters (HOTAS, Xbox Controller) in %s", fromPath(dir).c_str());
}
}  // namespace

bool hotasProfilesAvailable() { return !s_path.empty(); }

std::string hotasProfileFileName(const std::string& typed) {
    std::string n;
    for (char c : typed) {
        if (u8(c) < 0x20 || strchr("<>:\"/\\|?*", c)) continue;
        n += c;
    }
    n = trim(n);
    while (!n.empty() && (n.back() == '.' || n.back() == ' ')) n.pop_back();
    if (n.size() > 48) n.resize(48);
    return n;
}

std::vector<HotasProfile> hotasProfiles() {
    std::vector<HotasProfile> out;
    if (s_path.empty()) return out;
    makeStarterProfiles();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(profilesDir(), ec)) {
        if (!e.is_regular_file(ec) || e.path().extension() != ".ini") continue;
        HotasProfile p;
        p.name = fromPath(e.path().stem());
        if (FILE* f = openPath(e.path(), false)) {
            char buf[1024];
            while (fgets(buf, sizeof buf, f))
                if (!strncmp(buf, "hotas_device=", 13)) p.device = trim(buf + 13);
            fclose(f);
        }
        out.push_back(p);
    }
    std::sort(out.begin(), out.end(), [](const HotasProfile& a, const HotasProfile& b) {
        std::string x = a.name, y = b.name;
        std::transform(x.begin(), x.end(), x.begin(), ::tolower);
        std::transform(y.begin(), y.end(), y.begin(), ::tolower);
        return x < y;
    });
    return out;
}

bool hotasProfileSave(const std::string& name) {
    if (s_path.empty() || name.empty()) return false;
    if (!writeProfile(name, s_settings)) return false;
    s_settings.hotasProfile = name;
    noteProfileText(name);
    logf("config", "flight stick profile '%s' saved (device %s)", name.c_str(),
         s_settings.hotasDevice.empty() ? "automatic" : s_settings.hotasDevice.c_str());
    return true;
}

bool hotasProfileLoad(const std::string& name) {
    if (s_path.empty()) return false;
    if (!readProfile(name)) {
        logf("config", "no flight stick profile '%s'", name.c_str());
        return false;
    }
    Settings& s = s_settings;
    s.hotasProfile = name;
    noteProfileText(name);
    logf("config", "flight stick profile '%s' loaded (device %s)", name.c_str(), s.hotasDevice.empty() ? "automatic" : s.hotasDevice.c_str());
    return true;
}

bool hotasProfileModified() {
    if (s_settings.hotasProfile != s_profileTextFor) {  // (the first look, or a profile deleted)
        s_profileTextFor = s_settings.hotasProfile;
        if (s_profileTextFor.empty()) {
            s_profileText = hotasMappingText(Settings{});
        } else {
            const Settings keep = s_settings;
            s_profileText = readProfile(s_profileTextFor) ? hotasMappingText(s_settings) : std::string();
            s_settings = keep;
        }
    }
    return hotasMappingText(s_settings) != s_profileText;
}

bool hotasProfileDelete(const std::string& name) {
    if (s_path.empty() || name.empty()) return false;
    std::error_code ec;
    const bool ok = fs::remove(profilePath(name), ec);
    if (ok && s_settings.hotasProfile == name) s_settings.hotasProfile.clear();
    logf("config", "flight stick profile '%s' %s", name.c_str(), ok ? "deleted" : "could not be deleted");
    return ok;
}

}  // namespace rt::settings
