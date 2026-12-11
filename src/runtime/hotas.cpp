// HOTAS / flight stick support (experimental build): see hotas.h. Settings: settings.h hotas*,
// set on the menu's FLIGHT STICK page (gfx/menu.cpp).
// R2_HOTAS_LOG=1 logs every axis and the pressed buttons twice a second (to find the numbers).
// R2_HOTAS_TEST_GAMEPAD=<poll> (with R2_HOTAS_TEST): a virtual gamepad too, "Xbox Test Controller",
// connected at that poll (1: at the start), its axes moved by g<n>=<-1..1> in the script.
// R2_HOTAS_TEST=<script> (tests): an SDL virtual flight stick (5 axes, 12 buttons, a hat) - the
// same path as a real one - moved by the script: "<from>-<to>:a<n>=<-1..1>,b<n>,h<up|down|left|right>;..."
// in polls (retraces; the menu's own reads in the launcher), e.g. "60-200:a1=-1,b0;300-400:a0=0.5".
#include "hotas.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_joystick.h>
#include <dolphin/pad.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "netplay.h"
#include "runtime.h"
#include "settings.h"

namespace rt::hotas {
namespace {

using settings::kHotasAuto;
using settings::kHotasButtonCount;
using settings::kHotasNone;

std::atomic<int> s_frameDumpPresses{0};  // the stick's frame dump button presses not yet taken
std::atomic<int> s_recenterPresses{0};   // the stick's VR recenter button presses not yet taken
constexpr u16 kButtonBits[kHotasButtonCount] = {PAD_BUTTON_A,     PAD_BUTTON_B,    PAD_BUTTON_X,    PAD_BUTTON_Y,
                                                PAD_TRIGGER_Z,    PAD_TRIGGER_L,   PAD_TRIGGER_R,   PAD_BUTTON_START,
                                                PAD_BUTTON_UP,    PAD_BUTTON_DOWN, PAD_BUTTON_LEFT, PAD_BUTTON_RIGHT,
                                                0 /* HbFrameDump: no GameCube button */,
                                                0, 0, 0, 0 /* HbCUp..HbCRight: the C-stick, below */,
                                                0 /* HbVrRecenter: no GameCube button */};

// the settings as the menu left them (copied on its thread: configure)
struct Wanted {
    bool enabled = false;
    std::string device;
    int port = 0;  // 0-based
    int pitch = 1, roll = kHotasAuto, yaw = kHotasAuto, throttle = kHotasAuto, cstickX = kHotasNone, cstickY = kHotasNone;
    bool invPitch = false, invRoll = false, invYaw = false, invThrottle = false, hatDpad = true, hatCStick = false;
    int throttleMode = settings::kHotasThrottleSplit;
    float boostZone = 0.1f;  // speed lever: the top of the travel that boosts (0..0.5)
    bool flightSim = false;  // flight sim controls: roll on its own (settings.h hotasFlightSim, flightSimRoll)
    float deadzone = 0.05f;
    float exponent = 1.5f;  // pitch, roll and yaw: |v| ^ this (hotas_curve, hotas_sensitivity: shapeAxis)
    int buttons[kHotasButtonCount] = {};
};

Wanted fromSettings() {
    const settings::Settings& st = settings::get();
    Wanted w;
    w.enabled = st.hotas;
    w.device = st.hotasDevice;
    w.port = std::clamp(st.hotasPort, 1, 4) - 1;
    w.pitch = st.hotasPitch;
    w.roll = st.hotasRoll;
    w.yaw = st.hotasYaw;
    w.throttle = st.hotasThrottle;
    w.cstickX = st.hotasCStickX;
    w.cstickY = st.hotasCStickY;
    w.invPitch = st.hotasInvertPitch;
    w.invRoll = st.hotasInvertRoll;
    w.invYaw = st.hotasInvertYaw;
    w.flightSim = st.hotasFlightSim;
    w.invThrottle = st.hotasInvertThrottle;
    w.throttleMode = std::clamp(st.hotasThrottleMode, 0, int(settings::kHotasThrottleModes) - 1);
    w.boostZone = float(std::clamp(st.hotasBoostZone, 0, 50)) / 100.f;
    w.hatDpad = st.hotasHatDpad && !st.hotasHatCStick;
    w.hatCStick = st.hotasHatCStick;
    w.deadzone = float(std::clamp(st.hotasDeadzone, 0, 50)) / 100.f;
    // the response: linear 1, smooth 1.5, fine 2, times 100 / sensitivity (50: twice the exponent,
    // small moves do much less; 150: two thirds of it)
    {
        static const float kExp[settings::kHotasCurves] = {1.f, 1.5f, 2.f};
        const float base = kExp[std::clamp(st.hotasCurve, 0, int(settings::kHotasCurves) - 1)];
        w.exponent = std::clamp(base * 100.f / float(std::clamp(st.hotasSensitivity, 50, 150)), 0.5f, 4.f);
    }
    std::copy(std::begin(st.hotasButtons), std::end(st.hotasButtons), w.buttons);
    return w;
}

std::mutex s_wantMutex;

// The gamepads that are a flight stick (stickGamepad): SDL takes some sticks for gamepads (a
// mapping of its own or the user's), and Aurora would then play one as a player's controller
// beside what this file sends. Kept by listDevices; read from any thread.
std::mutex s_stickPadsMutex;
std::vector<SDL_JoystickID> s_stickPads;
Wanted s_pending;
bool s_pendingSet = false;

// the mapping for the open stick: autos resolved for its layout
struct Mapping {
    int pitch = -1, roll = -1, yaw = -1, throttle = -1, cX = -1, cY = -1;
    int buttons[kHotasButtonCount] = {};
};

struct State {
    bool started = false;
    Wanted want;
    SDL_Joystick* joy = nullptr;
    std::string name;
    Mapping map;
    // the last reading (used when the controller lock is busy)
    bool have = false;
    float stickX = 0, stickY = 0, roll = 0, yaw = 0, cX = 0, cY = 0, boost = 0, brake = 0;
    float pitchLinear = 0, yawLinear = 0;  // pitch (up positive) and yaw before the response curve (flightSimAxes)
    float lever = -1;  // speed lever: the lever's place below the boost zone (0 back .. 1 its top), -1 other modes
    u16 buttons = 0;
    u64 nextLook = 0, nextLog = 0, nextList = 0;
    u64 lastApply = 0;  // the input thread's last poll
    std::atomic<u64> previewUntil{0};  // (set by the menu's thread)
    u64 polls = 0;
    std::vector<Device> devices;
    bool gamepad = false;  // the open one is a gamepad (picked by name)
    // devices connecting (input profiles: takeNewDevices): the ones seen, those not taken yet
    std::vector<SDL_JoystickID> seen;
    std::vector<Device> fresh;
    u64 firstList = 0;
    bool initialTaken = false;
} s;

// flight sim controls as the game thread sees them (flightSimRoll): set at each poll
std::atomic<bool> s_simOn{false};
std::atomic<float> s_simRoll{0.f};
std::atomic<float> s_simPitch{0.f}, s_simYaw{0.f};  // (pitch, up positive, and yaw: before the response curve)
std::atomic<float> s_exponent{1.5f};  // the response curve's (simResponse)
std::atomic<int> s_simPort{0};
// the speed lever as the game thread sees it (speedLever): set at each poll
std::atomic<bool> s_speedOn{false};
std::atomic<float> s_speedLever{1.f};
std::atomic<bool> s_speedBoost{false};
// what each port's player is doing (setPlayMode, the game's thread): the lever acts only while Flying
std::atomic<int> s_playMode[4] = {};
bool s_leverLive = false;  // the lever reached the game at the last poll (heldFor)
// the flight stick moved the port's main stick more lately than a controller's stick did (drivesMainStick)
std::atomic<bool> s_stickDrives[4] = {};
PlayMode playModeOf(int port) { return PlayMode(s_playMode[port & 3].load(std::memory_order_relaxed)); }
// The lines about what the stick's player is doing and the lever (and the response curve's) are
// logged only with R2_HOTAS_LOG=1, as 0.3.2 keeps new diagnostics opt-in: no new log lines by default.
bool hotasLog() {
    static const bool on = envFlag("R2_HOTAS_LOG");
    return on;
}

int resolveAxis(int setting, int axes, int autoValue) {
    const int a = setting == kHotasAuto ? autoValue : setting;
    return a >= 0 && a < axes ? a : -1;
}

void resolve(int axes, int buttons) {
    const Wanted& w = s.want;
    Mapping& m = s.map;
    // a gamepad picked on the page: auto is only its left stick (yaw, throttle and buttons none:
    // Aurora already plays its buttons and triggers, and its axis 2 is not a throttle)
    const int la = s.gamepad ? std::min(axes, 2) : axes;  // (the layout the autos go by)
    // SDL's usual order: X, Y, then throttle / twist; a stick with 4+ axes usually has the twist
    // (rudder) on axis 3 and the throttle on 2. Roll is the stick's X; yaw (auto) only the twist,
    // or the X when roll has none (both on one axis would turn twice as fast)
    m.pitch = resolveAxis(w.pitch, axes, 1);
    m.roll = resolveAxis(w.roll, axes, 0);
    m.yaw = resolveAxis(w.yaw, axes, la >= 4 ? 3 : m.roll < 0 ? 0 : -1);
    m.throttle = resolveAxis(w.throttle, axes, la >= 3 ? 2 : -1);
    m.cX = resolveAxis(w.cstickX, axes, -1);
    m.cY = resolveAxis(w.cstickY, axes, -1);
    for (int b = 0; b < kHotasButtonCount; b++) {
        // auto: stick buttons 0-7 are A B X Y Z L R START; the D-pad is the hat
        const int n = w.buttons[b] == kHotasAuto ? (b <= settings::HbStart && !s.gamepad ? b : -1) : w.buttons[b];
        m.buttons[b] = n >= 0 && n < buttons ? n : -1;
    }
}

void closeStick(const char* why) {
    if (!s.joy) return;
    logf("hotas", "%s: %s", s.name.c_str(), why);
    SDL_CloseJoystick(s.joy);
    s.joy = nullptr;
    s.name.clear();
    s.have = false;
    s.nextLook = 0;
}

bool nameMatches(const std::string& name, const std::string& want) {
    std::string a = name, b = want;
    std::transform(a.begin(), a.end(), a.begin(), ::tolower);
    std::transform(b.begin(), b.end(), b.begin(), ::tolower);
    return a.find(b) != std::string::npos;
}

// the settings the menu changed, at the next poll (a different device: the stick is found again)
void takeSettings() {
    if (!s.started) {
        s.started = true;
        s.want = fromSettings();
    }
    std::lock_guard lock(s_wantMutex);
    if (!s_pendingSet) return;
    s_pendingSet = false;
    const bool deviceChanged = s_pending.device != s.want.device;
    if (s.joy && s_pending.exponent != s.want.exponent && hotasLog())
        logf("hotas", "response: pitch, roll and yaw ^%.2f (was ^%.2f)", s_pending.exponent, s.want.exponent);
    s.want = s_pending;
    s.nextList = 0;  // (the gamepads kept off the players' ports: listDevices, now)
    if (s.joy && deviceChanged && !(s.want.device.empty() ? !SDL_IsGamepad(SDL_GetJoystickID(s.joy)) : nameMatches(s.name, s.want.device)))
        closeStick("another device chosen");
    else if (s.joy)
        resolve(SDL_GetNumJoystickAxes(s.joy), SDL_GetNumJoystickButtons(s.joy));
    s.nextLook = 0;
}

// R2_HOTAS_TEST: the virtual stick and its script
struct TestStep {
    u64 from = 0, to = 0;
    float axis[5] = {};
    bool axisSet[5] = {};
    float pad[6] = {};  // the test gamepad's (g<n>=)
    bool padSet[6] = {};
    u32 buttons = 0;
    u8 hat = 0;
};
SDL_Joystick* s_testJoy = nullptr;
SDL_Joystick* s_testPad = nullptr;
std::vector<TestStep> s_testSteps;

void testStick() {
    static const char* script = getenv("R2_HOTAS_TEST");
    if (!script) return;
    if (!s_testJoy) {
        static bool tried = false;
        if (tried) return;
        tried = true;
        for (const char* p = script; *p;) {  // "<from>-<to>:<items>;..."
            TestStep st;
            char* e = nullptr;
            st.from = strtoull(p, &e, 10);
            if (*e != '-') break;
            st.to = strtoull(e + 1, &e, 10);
            if (*e != ':') break;
            p = e + 1;
            while (*p && *p != ';') {
                if (*p == 'a') {
                    const int n = int(strtol(p + 1, &e, 10));
                    if (*e == '=' && n >= 0 && n < 5) st.axis[n] = std::clamp(float(strtod(e + 1, &e)), -1.f, 1.f), st.axisSet[n] = true;
                    p = e;
                } else if (*p == 'g') {
                    const int n = int(strtol(p + 1, &e, 10));
                    if (*e == '=' && n >= 0 && n < 6) st.pad[n] = std::clamp(float(strtod(e + 1, &e)), -1.f, 1.f), st.padSet[n] = true;
                    p = e;
                } else if (*p == 'b') {
                    const int n = int(strtol(p + 1, &e, 10));
                    if (n >= 0 && n < 12) st.buttons |= 1u << n;
                    p = e;
                } else if (*p == 'h') {
                    p++;
                    if (!strncmp(p, "up", 2)) st.hat |= SDL_HAT_UP;
                    else if (!strncmp(p, "down", 4)) st.hat |= SDL_HAT_DOWN;
                    else if (!strncmp(p, "left", 4)) st.hat |= SDL_HAT_LEFT;
                    else if (!strncmp(p, "right", 5)) st.hat |= SDL_HAT_RIGHT;
                    while (isalpha(u8(*p))) p++;
                } else {
                    p++;
                }
                if (*p == ',') p++;
            }
            s_testSteps.push_back(st);
            if (*p == ';') p++;
        }
        // (SDL drops joystick motion while no window has the keyboard focus: a headless run's)
        const char* bg = SDL_GetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS);
        logf("hotas", "test: background joystick events %s", bg ? bg : "(unset)");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        // (a headless run never starts SDL's joystick subsystem: the stick attaches, but
        // SDL_UpdateJoysticks then does nothing and its axes stay centered)
        if (!SDL_WasInit(SDL_INIT_JOYSTICK) && !SDL_InitSubSystem(SDL_INIT_JOYSTICK))
            logf("hotas", "test: SDL's joystick subsystem: %s", SDL_GetError());
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_FLIGHT_STICK;
        desc.naxes = 5;
        desc.nbuttons = 12;
        desc.nhats = 1;
        desc.name = "Red Three test stick";
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        s_testJoy = id ? SDL_OpenJoystick(id) : nullptr;
        logf("hotas", "test: virtual flight stick %u %s, %zu steps", unsigned(id), s_testJoy ? "attached" : SDL_GetError(),
             s_testSteps.size());
        if (!s_testJoy) return;
    }
    const u64 t = s.polls;
    // and a gamepad beside it (the device list, gamepad profiles), at the poll R2_HOTAS_TEST_GAMEPAD names
    if (static const char* g = getenv("R2_HOTAS_TEST_GAMEPAD"); g && !s_testPad && t >= std::max<u64>(1, strtoull(g, nullptr, 10))) {
        SDL_VirtualJoystickDesc pd;
        SDL_INIT_INTERFACE(&pd);
        pd.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        pd.naxes = 6;
        pd.nbuttons = 11;
        pd.name = "Xbox Test Controller";
        const SDL_JoystickID pid = SDL_AttachVirtualJoystick(&pd);
        s_testPad = pid ? SDL_OpenJoystick(pid) : nullptr;
        logf("hotas", "test: poll %llu: virtual gamepad %u, a gamepad to SDL: %d", (unsigned long long)t, unsigned(pid),
             pid ? SDL_IsGamepad(pid) : 0);
        g = nullptr;
    }
    float axis[5] = {}, pad[6] = {};
    u32 buttons = 0;
    u8 hat = 0;
    for (const TestStep& st : s_testSteps)
        if (t >= st.from && t < st.to) {
            for (int i = 0; i < 5; i++)
                if (st.axisSet[i]) axis[i] = st.axis[i];
            for (int i = 0; i < 6; i++)
                if (st.padSet[i]) pad[i] = st.pad[i];
            buttons |= st.buttons;
            hat |= st.hat;
        }
    bool ok = true;
    for (int i = 0; i < 5; i++) ok &= SDL_SetJoystickVirtualAxis(s_testJoy, i, Sint16(std::lround(axis[i] * 32767.f)));
    for (int i = 0; i < 12; i++) SDL_SetJoystickVirtualButton(s_testJoy, i, (buttons >> i & 1) != 0);
    SDL_SetJoystickVirtualHat(s_testJoy, 0, hat);
    if (s_testPad)
        for (int i = 0; i < 6; i++) SDL_SetJoystickVirtualAxis(s_testPad, i, Sint16(std::lround(pad[i] * 32767.f)));
    SDL_UpdateJoysticks();  // (the virtual values reach SDL_GetJoystickAxis at its next update)
    static u32 lastButtons = ~0u;
    static float lastAxis[5] = {9, 9, 9, 9, 9};
    if (buttons != lastButtons || memcmp(axis, lastAxis, sizeof axis)) {
        lastButtons = buttons;
        memcpy(lastAxis, axis, sizeof axis);
        logf("hotas", "test: poll %llu: axes %+.2f %+.2f %+.2f %+.2f %+.2f buttons %03X hat %u (SDL reads axis 1 as %d; %s; connected %d)",
             (unsigned long long)t, axis[0], axis[1], axis[2], axis[3], axis[4], buttons, hat, SDL_GetJoystickAxis(s_testJoy, 1),
             ok ? "set" : SDL_GetError(), SDL_JoystickConnected(s_testJoy));
    }
}

void listDevices() {
    const u64 now = tbHostNow();
    if (now < s.nextList) return;
    s.nextList = now + kTbClock;
    s.devices.clear();
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    // flight sticks first, then gamepads (listed so a controller can be set up here when picked;
    // Automatic still takes only a stick that is not a gamepad)
    std::vector<SDL_JoystickID> now_, stickPads;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; ids && i < count; i++) {
            const bool pad = SDL_IsGamepad(ids[i]);
            if (pad != (pass == 1)) continue;
            const char* n = SDL_GetJoystickNameForID(ids[i]);
            s.devices.push_back({n ? n : "Joystick", pad});
            now_.push_back(ids[i]);
            // a gamepad that is a flight stick, only with the feature on (off: every gamepad stays a
            // normal controller, as in 0.3.2): SDL's own type says so (a stick or throttle it
            // knows), or it is the device picked on the FLIGHT STICK page and
            // not a known controller (an Xbox, PlayStation or Switch one picked there - the "Xbox
            // Controller" starter profile - keeps playing as a controller too, as before)
            const SDL_JoystickType type = SDL_GetJoystickTypeForID(ids[i]);
            const SDL_GamepadType padType = pad ? SDL_GetGamepadTypeForID(ids[i]) : SDL_GAMEPAD_TYPE_UNKNOWN;
            const bool picked = s.want.enabled && !s.want.device.empty() && nameMatches(s.devices.back().name, s.want.device) &&
                                (padType == SDL_GAMEPAD_TYPE_STANDARD || padType == SDL_GAMEPAD_TYPE_UNKNOWN);
            const bool stickPad = pad && s.want.enabled && (type == SDL_JOYSTICK_TYPE_FLIGHT_STICK || type == SDL_JOYSTICK_TYPE_THROTTLE || picked);
            if (stickPad) stickPads.push_back(ids[i]);
            if (std::find(s.seen.begin(), s.seen.end(), ids[i]) == s.seen.end()) {
                s.fresh.push_back(s.devices.back());
                // (only a flight stick while the feature is on: gamepads are Aurora's, and with the
                // feature off the log stays the release's)
                if (s.want.enabled && (!pad || stickPad))
                    logf("hotas", "device connected: %s%s", s.devices.back().name.c_str(),
                         pad ? " (SDL takes it for a gamepad: kept off the players' controllers)" : "");
            }
        }
    SDL_free(ids);
    {
        std::lock_guard lock(s_stickPadsMutex);
        s_stickPads.swap(stickPads);
    }
    s.seen = now_;  // (one unplugged and plugged in again connects again)
    if (!s.firstList) s.firstList = now;
}

// finds (or keeps) the stick: the first joystick that is not a gamepad, or the one named in the settings
void findStick() {
    const bool wanted = s.want.enabled || tbHostNow() < s.previewUntil;
    if (s.joy && !wanted) return closeStick("not used");
    if (s.joy && SDL_JoystickConnected(s.joy)) return;
    if (s.joy) closeStick("disconnected");
    if (!wanted) return;
    const u64 now = tbHostNow();
    if (now < s.nextLook) return;
    s.nextLook = now + kTbClock;  // look again in a second
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    for (int i = 0; ids && i < count; i++) {
        const char* n = SDL_GetJoystickNameForID(ids[i]);
        const std::string name = n ? n : "Joystick";
        if (!(s.want.device.empty() ? !SDL_IsGamepad(ids[i]) : nameMatches(name, s.want.device))) continue;  // (gamepads stay Aurora's)
        SDL_Joystick* j = SDL_OpenJoystick(ids[i]);
        if (!j) continue;
        const int axes = SDL_GetNumJoystickAxes(j), buttons = SDL_GetNumJoystickButtons(j), hats = SDL_GetNumJoystickHats(j);
        if (axes < 2) {
            SDL_CloseJoystick(j);
            continue;
        }
        s.joy = j;
        s.name = name;
        s.gamepad = SDL_IsGamepad(ids[i]);  // (SDL hands out the same joystick Aurora's gamepad has open: its own count)
        resolve(axes, buttons);
        logf("hotas", "using %s%s: %d axes, %d buttons, %d hats; pitch axis %d, roll axis %d, yaw axis %d, throttle axis %d (%s), response ^%.2f (%s, %d%%), port %d%s",
             name.c_str(), SDL_IsGamepad(ids[i]) ? " (a gamepad, picked on the page)" : "", axes, buttons, hats, s.map.pitch, s.map.roll, s.map.yaw, s.map.throttle, settings::hotasThrottleModeKey(s.want.throttleMode),
             s.want.exponent, settings::hotasCurveKey(settings::get().hotasCurve), settings::get().hotasSensitivity, s.want.port + 1, s.want.enabled ? "" : " (the menu's FLIGHT STICK page; flying with it is off)");
        break;
    }
    SDL_free(ids);
}

float axis(int n, bool invert, float deadzone) {
    if (!s.joy || n < 0) return 0.f;
    float v = std::clamp(float(SDL_GetJoystickAxis(s.joy, n)) / 32767.f, -1.f, 1.f);
    if (invert) v = -v;
    const float a = std::abs(v);
    if (a <= deadzone) return 0.f;
    return std::copysign((a - deadzone) / (1.f - deadzone), v);
}

// Fine control (playtest, December 8: "make the controls a little less sensitive for the flight
// stick, so like minor adjustments"): pitch, roll and yaw after their deadzone go through
// |v| ^ exponent, so small moves of the hand make small changes and the full throw is still full
// (Wanted::exponent). The stick's own curve stands in for the controller's stick_curve (input.cpp
// takes the ports the stick sets as linear), and reaches the flight sim controls too, which
// read these values directly (hle_game_glre64.cpp hle_FighterRates).
float shapeAxis(float v, float exponent) { return v == 0.f || exponent == 1.f ? v : std::copysign(std::pow(std::fabs(v), exponent), v); }

void read() {
    const Wanted& w = s.want;
    const Mapping& m = s.map;
    s.pitchLinear = -axis(m.pitch, w.invPitch, w.deadzone);  // SDL: forward is negative, the GameCube's up is positive
    s.stickY = shapeAxis(s.pitchLinear, w.exponent);
    s_exponent.store(w.exponent, std::memory_order_relaxed);
    // the game's normal control model: left / right turns (and banks by itself), so roll and yaw
    // both feed the main stick's X. Flight sim controls: only yaw does (the game turns without
    // banking: hle_game_glre64.cpp takes the bank out) and roll goes to the craft on its own
    // (flightSimRoll; docs/HOTAS_FLIGHT_MODEL.md). (Not online: netplay exchanges the controllers only.)
    s.roll = shapeAxis(axis(m.roll, w.invRoll, w.deadzone), w.exponent);
    s.yawLinear = m.yaw == m.roll ? 0.f : axis(m.yaw, w.invYaw, w.deadzone);
    s.yaw = shapeAxis(s.yawLinear, w.exponent);
    const bool sim = w.flightSim && !netplay::active();
    // in a gun turret the stick is a plain position stick, like the GameCube's: its left / right is
    // the roll axis alone (the twist added to it moved the aim further than the hand did; with
    // flight sim controls the X was the twist alone), or the twist on a stick without a roll axis
    if (playModeOf(w.port) == PlayMode::Turret) s.stickX = m.roll >= 0 ? s.roll : s.yaw;
    else s.stickX = sim ? s.yaw : std::clamp(s.roll + s.yaw, -1.f, 1.f);
    s.cX = axis(m.cX, false, w.deadzone);
    s.cY = -axis(m.cY, false, w.deadzone);
    s.boost = s.brake = 0;
    s.lever = -1;
    if (m.throttle >= 0) {
        // levers read forward as -1 on most sticks
        float t = std::clamp(-float(SDL_GetJoystickAxis(s.joy, m.throttle)) / 32767.f, -1.f, 1.f);
        if (w.invThrottle) t = -t;
        // (online the speed lever is the split lever: the speed is set past the controllers, which
        // is all netplay exchanges)
        const int mode = w.throttleMode == settings::kHotasThrottleSpeed && netplay::active() ? settings::kHotasThrottleSplit : w.throttleMode;
        if (mode == settings::kHotasThrottleSpeed) {
            // the speed lever: 0 at the back .. 1 at the front; the top boostZone boosts (the R
            // trigger, the game's own boost), below it the lever sets the fighter's speed from its
            // lowest (full brake) to its normal one (hle_game_glre64.cpp, through speedLever)
            float l = std::clamp((t + 1.f) * 0.5f, 0.f, 1.f);
            if (l < w.deadzone * 0.5f) l = 0;  // (the deadzone is either side of a center: half of it here)
            const float top = 1.f - w.boostZone;
            if (w.boostZone > 0 && l >= top) {
                s.boost = 1;
                s.lever = 1;
            } else {
                s.lever = top > 0 ? std::clamp(l / top, 0.f, 1.f) : 1.f;
            }
        } else if (mode == settings::kHotasThrottleSplit) {
            if (t > w.deadzone) s.boost = (t - w.deadzone) / (1.f - w.deadzone);
            else if (t < -w.deadzone) s.brake = (-t - w.deadzone) / (1.f - w.deadzone);
        } else {
            s.boost = std::clamp((t + 1.f) * 0.5f, 0.f, 1.f);
            if (s.boost < w.deadzone) s.boost = 0;
        }
    }
    s.buttons = 0;
    for (int b = 0; b < kHotasButtonCount; b++)
        if (m.buttons[b] >= 0 && SDL_GetJoystickButton(s.joy, m.buttons[b])) s.buttons |= kButtonBits[b];
    // stick buttons as the C-stick pushed all the way (a playtest: the C-stick on the HOTAS's buttons); a
    // C-stick axis mapped as well still counts when no such button is down
    auto cBtn = [&](int b) { return m.buttons[b] >= 0 && SDL_GetJoystickButton(s.joy, m.buttons[b]); };
    if (cBtn(settings::HbCUp) != cBtn(settings::HbCDown)) s.cY = cBtn(settings::HbCUp) ? 1.f : -1.f;
    if (cBtn(settings::HbCLeft) != cBtn(settings::HbCRight)) s.cX = cBtn(settings::HbCRight) ? 1.f : -1.f;
    // the stick's frame dump button (F10, a playtest: captures without reaching for the keyboard): counted on its
    // way down, taken by hotkeys::tick on the game's thread
    {
        static bool was = false;
        const bool down = m.buttons[settings::HbFrameDump] >= 0 && SDL_GetJoystickButton(s.joy, m.buttons[settings::HbFrameDump]);
        if (down && !was) s_frameDumpPresses.fetch_add(1);
        was = down;
    }
    // the stick's VR recenter button (a playtest: reset the seated position without the keyboard), as above
    {
        static bool was = false;
        const bool down = m.buttons[settings::HbVrRecenter] >= 0 && SDL_GetJoystickButton(s.joy, m.buttons[settings::HbVrRecenter]);
        if (down && !was) s_recenterPresses.fetch_add(1);
        was = down;
    }
    // the hat as the C-stick (hotas_hat=cstick, a playtest: the C-stick on the HOTAS): pushed all the way,
    // diagonals both ways; over a C-stick axis or buttons
    if (w.hatCStick && SDL_GetNumJoystickHats(s.joy) > 0) {
        const u8 h = SDL_GetJoystickHat(s.joy, 0);
        if (bool(h & SDL_HAT_UP) != bool(h & SDL_HAT_DOWN)) s.cY = (h & SDL_HAT_UP) ? 1.f : -1.f;
        if (bool(h & SDL_HAT_LEFT) != bool(h & SDL_HAT_RIGHT)) s.cX = (h & SDL_HAT_RIGHT) ? 1.f : -1.f;
    }
    if (w.hatDpad && SDL_GetNumJoystickHats(s.joy) > 0) {
        const u8 h = SDL_GetJoystickHat(s.joy, 0);
        if (h & SDL_HAT_UP) s.buttons |= PAD_BUTTON_UP;
        if (h & SDL_HAT_DOWN) s.buttons |= PAD_BUTTON_DOWN;
        if (h & SDL_HAT_LEFT) s.buttons |= PAD_BUTTON_LEFT;
        if (h & SDL_HAT_RIGHT) s.buttons |= PAD_BUTTON_RIGHT;
    }
    s.have = true;
    static const bool log = envFlag("R2_HOTAS_LOG");
    const u64 now = tbHostNow();
    if (log && now >= s.nextLog) {
        s.nextLog = now + kTbClock / 2;
        std::string a, b;
        char t[32];
        for (int i = 0; i < SDL_GetNumJoystickAxes(s.joy); i++) {
            snprintf(t, sizeof t, " %d:%+.2f", i, float(SDL_GetJoystickAxis(s.joy, i)) / 32767.f);
            a += t;
        }
        for (int i = 0; i < SDL_GetNumJoystickButtons(s.joy); i++)
            if (SDL_GetJoystickButton(s.joy, i)) b += " " + std::to_string(i);
        logf("hotas", "axes%s; buttons down:%s; hat %u; roll %+.2f yaw %+.2f; to the game: stick %+.2f,%+.2f boost %.2f brake %.2f speed lever %.2f buttons %04X",
             a.c_str(), b.empty() ? " none" : b.c_str(), SDL_GetNumJoystickHats(s.joy) ? SDL_GetJoystickHat(s.joy, 0) : 0,
             s.roll, s.yaw, s.stickX, s.stickY, s.boost, s.brake, s.lever, s.buttons);
    }
}

// one look at the stick (the controller lock held)
void refresh() {
    takeSettings();
    s.polls++;
    testStick();
    listDevices();
    findStick();
    if (s.joy) read();
}

s8 toStick(float v) { return s8(std::lround(std::clamp(v, -1.f, 1.f) * 127.f)); }

}  // namespace

u32 apply(PADStatus* ports, bool joy) {
    if (joy) {
        refresh();
        s.lastApply = tbHostNow();
    }
    const bool sim = s.want.enabled && s.want.flightSim && s.joy && s.have && !netplay::active();
    s_simRoll.store(sim ? s.roll : 0.f, std::memory_order_relaxed);
    // (pitch and yaw before the curve: the fighters' step maps them to the pad's range first, then
    // shapes them, so the curve never falls inside the pad's own dead zone: hle_FighterRates)
    s_simPitch.store(sim ? s.pitchLinear : 0.f, std::memory_order_relaxed);
    s_simYaw.store(sim ? s.yawLinear : 0.f, std::memory_order_relaxed);
    s_simPort.store(s.want.port, std::memory_order_relaxed);
    if (sim != s_simOn.load(std::memory_order_relaxed)) {
        s_simOn.store(sim, std::memory_order_relaxed);
        logf("hotas", "flight sim controls %s", sim ? "on: roll on its own axis, yaw turns without banking" : "off");
    }
    const bool speed = s.want.enabled && s.joy && s.have && s.lever >= 0.f;  // (not online: read)
    s_speedLever.store(speed ? s.lever : 1.f, std::memory_order_relaxed);
    s_speedBoost.store(speed && s.boost > 0.f, std::memory_order_relaxed);
    if (speed != s_speedOn.load(std::memory_order_relaxed)) {
        s_speedOn.store(speed, std::memory_order_relaxed);
        logf("hotas", "speed lever %s", speed ? "on: the lever sets the fighter's speed, its top boosts" : "off");
    }
    if (!s.want.enabled || !s.joy || !s.have) {
        for (auto& d : s_stickDrives) d.store(false, std::memory_order_relaxed);
        return 0;
    }
    {  // who aims: the flight stick when it is off center, a controller's stick on the port when that is
        const PADStatus& pad = ports[s.want.port];
        const bool padMoved = pad.err == PAD_ERR_NONE && (std::abs(int(pad.stickX)) > 32 || std::abs(int(pad.stickY)) > 32);
        if (s.stickX != 0.f || s.stickY != 0.f) s_stickDrives[s.want.port].store(true, std::memory_order_relaxed);
        else if (padMoved) s_stickDrives[s.want.port].store(false, std::memory_order_relaxed);
        for (int i = 0; i < 4; i++)
            if (i != s.want.port) s_stickDrives[i].store(false, std::memory_order_relaxed);
    }
    // the throttle lever: muted in a gun turret, an AT-ST and cutscenes (setPlayMode); elsewhere as before
    const PlayMode mode = playModeOf(s.want.port);
    const bool live = mode != PlayMode::Turret && mode != PlayMode::Walker && mode != PlayMode::Cinematic;
    {  // (one line each time the stick's player changes what he does)
        static PlayMode was = PlayMode::Count;
        if (mode != was) {
            if (was != PlayMode::Count && hotasLog()) logf("hotas", "port %d: %s (was %s)", s.want.port + 1, playModeName(mode), playModeName(was));
            was = mode;
        }
    }
    if (s.map.throttle >= 0) {
        static int logged = -1;
        if (int(live) != logged && hotasLog()) {
            logged = int(live);
            if (live)
                logf("hotas", "throttle lever on (%s; %s lever)", playModeName(mode), settings::hotasThrottleModeKey(s.want.throttleMode));
            else
                logf("hotas", "throttle lever muted (%s): no R / L from it (it reads boost %.2f brake %.2f)",
                     playModeName(mode), s.boost, s.brake);
        }
    }
    s_leverLive = live;
    const float boost = live ? s.boost : 0.f, brake = live ? s.brake : 0.f;
    PADStatus& p = ports[s.want.port];
    p.err = PAD_ERR_NONE;  // the stick alone plays as a controller on its port
    // the stick's axes replace the controller's where they are off center; a controller on the
    // same port still works (a gamepad for the menus, the stick for flying)
    u32 raw = 0;
    if (s.stickX != 0.f || s.stickY != 0.f) {
        p.stickX = toStick(s.stickX);
        p.stickY = toStick(s.stickY);
        raw = 1u << s.want.port;
    }
    if (s.cX != 0.f || s.cY != 0.f) {
        p.substickX = toStick(s.cX);
        p.substickY = toStick(s.cY);
    }
    p.triggerRight = std::max<u8>(p.triggerRight, u8(std::lround(boost * 255.f)));
    p.triggerLeft = std::max<u8>(p.triggerLeft, u8(std::lround(brake * 255.f)));
    if (boost > 0.9f) p.button |= PAD_TRIGGER_R;
    if (brake > 0.9f) p.button |= PAD_TRIGGER_L;
    p.button |= s.buttons;
    return raw;
}

static bool takePress(std::atomic<int>& presses) {
    int n = presses.load();
    while (n > 0 && !presses.compare_exchange_weak(n, n - 1)) {}
    return n > 0;
}
bool takeFrameDumpPress() { return takePress(s_frameDumpPresses); }
bool takeRecenterPress() { return takePress(s_recenterPresses); }

std::string deviceName() { return s.joy ? s.name : std::string(); }

std::string heldFor(u16 gc) {
    if (!s.joy || !s.have || !s.want.enabled) return {};
    static const char* const kNames[kHotasButtonCount] = {"A", "B", "X", "Y", "Z", "L", "R", "START", "UP", "DOWN", "LEFT", "RIGHT", "F10", "C-UP", "C-DOWN", "C-LEFT", "C-RIGHT", "RECENTER"};
    std::string out;
    for (int b = 0; b < kHotasButtonCount; b++)
        if ((gc & kButtonBits[b]) && (s.buttons & kButtonBits[b])) {
            char t[64];
            if (s.map.buttons[b] >= 0 && SDL_GetJoystickButton(s.joy, s.map.buttons[b]))
                snprintf(t, sizeof t, "%sstick button %d (%s)", out.empty() ? "" : ", ", s.map.buttons[b], kNames[b]);
            else
                snprintf(t, sizeof t, "%sstick hat (%s)", out.empty() ? "" : ", ", kNames[b]);
            out += t;
        }
    if (s_leverLive && s.boost > 0.9f && (gc & PAD_TRIGGER_R)) out += out.empty() ? "throttle (R: boost)" : ", throttle (R: boost)";
    return out;
}

u16 gameButtons() { return s.joy && s.have && s.want.enabled ? u16(s.buttons) : 0; }

bool flightSimRoll(int& port, float& roll) {
    if (!s_simOn.load(std::memory_order_relaxed)) return false;
    port = s_simPort.load(std::memory_order_relaxed);
    roll = s_simRoll.load(std::memory_order_relaxed);
    return true;
}

bool speedLever(int& port, float& lever, bool& boost) {
    if (!s_speedOn.load(std::memory_order_relaxed)) return false;
    port = s_simPort.load(std::memory_order_relaxed);
    lever = s_speedLever.load(std::memory_order_relaxed);
    boost = s_speedBoost.load(std::memory_order_relaxed);
    return true;
}

bool flightSimAxes(int& port, float& roll, float& pitch, float& yaw) {
    if (!flightSimRoll(port, roll)) return false;
    pitch = s_simPitch.load(std::memory_order_relaxed);
    yaw = s_simYaw.load(std::memory_order_relaxed);
    return true;
}

bool drivesMainStick(int port) { return port >= 0 && port < 4 && s_stickDrives[port].load(std::memory_order_relaxed); }

void setPlayMode(int port, PlayMode mode) {
    if (port >= 0 && port < 4) s_playMode[port].store(int(mode), std::memory_order_relaxed);
}

const char* playModeName(PlayMode mode) {
    switch (mode) {
    case PlayMode::Flying: return "flying a fighter";
    case PlayMode::Turret: return "in a gun turret";
    case PlayMode::Walker: return "in an AT-ST";
    case PlayMode::Cinematic: return "a cutscene";
    default: return "on foot, another vehicle or a menu";
    }
}

float simResponse(float v) { return shapeAxis(v, s_exponent.load(std::memory_order_relaxed)); }

void pollDevices() { listDevices(); }

bool flightStickConnected() {
    return std::any_of(s.devices.begin(), s.devices.end(), [](const Device& d) { return !d.gamepad; });
}

bool stickGamepad(unsigned id) {
    if (!id) return false;
    std::lock_guard lock(s_stickPadsMutex);
    return std::find(s_stickPads.begin(), s_stickPads.end(), SDL_JoystickID(id)) != s_stickPads.end();
}

bool takeNewDevices(std::vector<Device>& fresh, bool& initial) {
    fresh.clear();
    initial = false;
    if (!s.firstList) return false;
    if (!s.initialTaken) {
        // the ones there at the start come over the first seconds (XInput, HIDAPI, Bluetooth):
        // taken together, as those present when it started
        if (tbHostNow() - s.firstList < 3 * kTbClock) return false;
        s.initialTaken = true;
        initial = true;
    }
    fresh.swap(s.fresh);
    return !fresh.empty();
}

void configure() {
    std::lock_guard lock(s_wantMutex);
    s_pending = fromSettings();
    s_pendingSet = true;
}

bool view(View& v) {
    s.previewUntil = tbHostNow() + kTbClock / 2;  // (the stick stays open while the page shows)
    listDevices();
    // nobody polls the controllers in the launcher (no retraces before the game starts): the page reads itself
    if (!s.lastApply || tbHostNow() - s.lastApply > kTbClock / 10) refresh();
    v = View{};
    v.devices = s.devices;
    if (!s.joy) return true;
    v.name = s.name;
    v.gamepad = s.gamepad;
    v.keptOff = s.gamepad && stickGamepad(unsigned(SDL_GetJoystickID(s.joy)));
    v.axes = SDL_GetNumJoystickAxes(s.joy);
    v.buttons = SDL_GetNumJoystickButtons(s.joy);
    v.hats = SDL_GetNumJoystickHats(s.joy);
    for (int i = 0; i < v.axes && i < 16; i++) v.axis[i] = std::clamp(float(SDL_GetJoystickAxis(s.joy, i)) / 32767.f, -1.f, 1.f);
    for (int i = 0; i < v.buttons && i < 64; i++)
        if (SDL_GetJoystickButton(s.joy, i)) v.pressed |= 1ull << i;
    v.hat = v.hats ? SDL_GetJoystickHat(s.joy, 0) : 0;
    v.pitch = s.map.pitch;
    v.roll = s.map.roll;
    v.yaw = s.map.yaw;
    v.throttle = s.map.throttle;
    v.cX = s.map.cX;
    v.cY = s.map.cY;
    static_assert(sizeof(v.buttonFor) / sizeof(v.buttonFor[0]) >= kHotasButtonCount);
    std::copy(std::begin(s.map.buttons), std::end(s.map.buttons), v.buttonFor);
    v.outX = s.stickX;
    v.outY = s.stickY;
    v.boost = s.boost;
    v.brake = s.brake;
    v.lever = s.lever;
    v.boostZone = s.want.boostZone;
    return true;
}

}  // namespace rt::hotas
