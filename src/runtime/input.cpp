// Controllers: Aurora reads gamepads (SDL3, GameCube adapters) and the keyboard; the result
// feeds the SI model (hw/hw.cpp), which answers the game's own controller polling.
#ifdef _WIN32
#include <windows.h>
#endif

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_keyboard.h>
#include <aurora/input.hpp>
#include <aurora/pad.hpp>
#include <dolphin/pad.h>

#include <algorithm>
#include <utility>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ds5_triggers.h"
#include "gyro.h"
#include "hotas.h"
#include "netplay.h"
#include "hw/gx_fifo.h"
#include "hotkeys.h"
#include "runtime.h"
#include "settings.h"

namespace rt {
u16 g_injectButtons = 0;  // (runtime.h)
}

namespace rt::input {

namespace {
bool s_ready = false;

// R2_INPUT="<vblank>:<BUTTON>[*frames],...": scripted presses for automated runs.
struct Press {
    u64 start, frames;
    u32 button;  // GameCube buttons; kStick* / kTrig* above them
    u8 value = 0;  // kTrig*: the analog trigger value
};
// script names SUP / SDOWN / SLEFT / SRIGHT: the main stick pushed fully that way; LT<n> / RT<n>:
// the left / right trigger's analog value n (0-255) without the digital L / R press; CUP / CDOWN /
// CLEFT / CRIGHT: the C stick pushed fully that way (looking around in the AT-ST's cockpit)
constexpr u32 kStickUp = 1u << 16, kStickDown = 1u << 17, kStickLeft = 1u << 18, kStickRight = 1u << 19;
constexpr u32 kTrigL = 1u << 20, kTrigR = 1u << 21;
constexpr u32 kCUp = 1u << 22, kCDown = 1u << 23, kCLeft = 1u << 24, kCRight = 1u << 25;
std::vector<Press> s_script;
std::vector<Press> s_script2;  // R2_INPUT2: the same for port 2 (a second controller, co-op)
u64 s_vblank = 0;

void parseScript(const char* s, std::vector<Press>& s_script) {
    static const struct {
        const char* name;
        u32 bit;
    } names[] = {{"LEFT", 0x0001},      {"RIGHT", 0x0002},     {"DOWN", 0x0004},      {"UP", 0x0008},
                 {"Z", 0x0010},         {"R", 0x0020},         {"L", 0x0040},         {"A", 0x0100},
                 {"B", 0x0200},         {"X", 0x0400},         {"Y", 0x0800},         {"START", 0x1000},
                 {"SUP", kStickUp},     {"SDOWN", kStickDown}, {"SLEFT", kStickLeft}, {"SRIGHT", kStickRight},
                 {"CUP", kCUp},         {"CDOWN", kCDown},     {"CLEFT", kCLeft},     {"CRIGHT", kCRight}};
    while (*s) {
        char* end;
        const u64 start = strtoull(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        std::string name;
        while (*s && *s != '*' && *s != ',') name += *s++;
        u64 frames = 6;
        if (*s == '*') frames = strtoull(s + 1, const_cast<char**>(&s), 10);
        for (auto& n : names)
            if (name == n.name) s_script.push_back({start, frames, n.bit});
        if (name.size() > 2 && (name[0] == 'L' || name[0] == 'R') && name[1] == 'T' && isdigit(u8(name[2])))
            s_script.push_back({start, frames, name[0] == 'L' ? kTrigL : kTrigR, u8(std::min(255, atoi(name.c_str() + 2)))});
        while (*s == ',') s++;
    }
    logf("input", "%zu scripted presses%s", s_script.size(), &s_script == &s_script2 ? " (port 2)" : "");
}

std::vector<aurora::binding::Binding> s_keyboardKeys;  // the default keyboard bindings (defaultKeyboard)

void defaultKeyboard() {
    using aurora::binding::Binding;
    using aurora::binding::PhysicalInput;
    const auto& c = aurora::pad::controls();
    std::vector<Binding> keys;
    auto key = [&](aurora::binding::ControlId target, SDL_Scancode k, float scale = 1.f) {
        keys.push_back({.input = {.control = PhysicalInput::Key{k}}, .target = target, .scale = scale});
    };
    // Flight: WASD or the arrow keys; C-stick: IJKL.
    key(c.leftX, SDL_SCANCODE_A, -1.f);
    key(c.leftX, SDL_SCANCODE_D, 1.f);
    key(c.leftY, SDL_SCANCODE_W, 1.f);
    key(c.leftY, SDL_SCANCODE_S, -1.f);
    key(c.leftX, SDL_SCANCODE_LEFT, -1.f);
    key(c.leftX, SDL_SCANCODE_RIGHT, 1.f);
    key(c.leftY, SDL_SCANCODE_UP, 1.f);
    key(c.leftY, SDL_SCANCODE_DOWN, -1.f);
    key(c.rightX, SDL_SCANCODE_J, -1.f);
    key(c.rightX, SDL_SCANCODE_L, 1.f);
    key(c.rightY, SDL_SCANCODE_I, 1.f);
    key(c.rightY, SDL_SCANCODE_K, -1.f);
    key(c.a, SDL_SCANCODE_SPACE);
    key(c.b, SDL_SCANCODE_LSHIFT);
    key(c.x, SDL_SCANCODE_E);
    key(c.y, SDL_SCANCODE_Q);
    key(c.z, SDL_SCANCODE_R);
    key(c.l, SDL_SCANCODE_1);
    key(c.triggerL, SDL_SCANCODE_1);
    key(c.r, SDL_SCANCODE_2);
    key(c.triggerR, SDL_SCANCODE_2);
    key(c.start, SDL_SCANCODE_RETURN);
    key(c.up, SDL_SCANCODE_T);
    key(c.down, SDL_SCANCODE_G);
    key(c.left, SDL_SCANCODE_F);
    key(c.right, SDL_SCANCODE_H);
    s_keyboardKeys = std::move(keys);
    aurora::pad::replace_default_keyboard_bindings(0, s_keyboardKeys);
}

// Player 1 and Player 2 (the options). Player 2: port 2 off, automatic (the next controller no
// other port has), or the keyboard's (its default bindings move from port 1 to port 2, so one
// controller plus the keyboard is a two-player game). Player 1: automatic (the controller in use,
// followActiveController, and the keyboard unless player 2 has it), a controller alone (no
// keyboard), or the keyboard alone (no controller on port 1, so player 2's automatic controller
// can be the first one). Only one player has the keyboard (settings::player2Effective). Applied
// when an option changes, and once at start.
void applyPlayers() {  // JoystickAccess held
    static int s_applied = -1;
    const auto p1 = settings::get().player1;
    const auto p2 = settings::player2Effective();
    const int now = int(p1) * 16 + int(p2);
    if (now == s_applied) return;
    s_applied = now;
    using Keys = std::vector<aurora::binding::Binding>;
    const bool p2Keys = p2 == settings::Player2::Keyboard, p1Keys = !p2Keys && p1 != settings::Player1::Controller;
    aurora::pad::replace_default_keyboard_bindings(0, p1Keys ? s_keyboardKeys : Keys{});
    aurora::pad::replace_default_keyboard_bindings(1, p2Keys ? s_keyboardKeys : Keys{});
    if (p1 == settings::Player1::Keyboard) aurora::pad::clear_port(0);
    else if (!aurora::pad::port_controller(0)) aurora::pad::set_port_auto(0);
    if (p2 == settings::Player2::Controller) aurora::pad::set_port_auto(1);
    else aurora::pad::clear_port(1);
    logf("input", "player 1: %s; player 2: %s",
         p1 == settings::Player1::Keyboard     ? "the keyboard alone"
         : p1 == settings::Player1::Controller ? "a controller alone"
         : p1Keys                              ? "the controller in use and the keyboard"
                                               : "the controller in use",
         p2 == settings::Player2::Controller ? "the next free controller" : p2Keys ? "the keyboard" : "off");
}

// --- controller updates off the game thread ---------------------------------------------------
// SDL rescans its controllers inside SDL_UpdateJoysticks when Windows reports a device change:
// DirectInput, SDL's HIDAPI driver and its raw input driver each open every HID device and ask
// it for its names (on the user's machine 52 interfaces, ~0.5 s a pass: a Steam Controller
// puck's 13 at 18 ms each, wireless receivers, RGB controllers), holding SDL's joystick lock.
// SDL's event pump ran that on the game's thread: frames of 3-4 s at random moments, mid-cutscene
// too (Battle of Hoth; the profile showed hid.dll under dinput8.dll and SDL3.dll). The input
// thread now updates the controllers (SDL_HINT_AUTO_UPDATE_JOYSTICKS is off, gx_bridge.cpp)
// under s_joyMutex, and the game thread's own SDL controller calls (pads, rumble, hotkeys, menu)
// only try that mutex (JoystickAccess): while a scan runs they keep the previous state. Aurora's
// controller state itself comes from SDL events, which the window's event pump still delivers.
std::mutex s_joyMutex;

void joystickThread() {
#ifdef _WIN32
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    LARGE_INTEGER due{};
    due.QuadPart = -20000;  // 2 ms (100 ns units), then every 2 ms: 500 Hz
    SetWaitableTimer(timer, &due, 2, nullptr, nullptr, FALSE);
#else
    auto next = std::chrono::steady_clock::now();
#endif
    u64 lastLog = 0;
    for (;;) {
#ifdef _WIN32
        WaitForSingleObject(timer, INFINITE);
#else
        next += std::chrono::milliseconds(2);  // 500 Hz
        std::this_thread::sleep_until(next);
#endif
        // A controller came or went: Aurora opens or closes it on the game thread (SDL calls that
        // wait for the joystick lock), so no new scan starts before it has.
        if (SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_GAMEPAD_ADDED, SDL_EVENT_GAMEPAD_REMAPPED) > 0) continue;
        const u64 t0 = tbNow();
        {
            std::lock_guard lock(s_joyMutex);
            SDL_UpdateJoysticks();
        }
        const u64 t1 = tbNow();
        if (t1 - t0 > kTbClock / 10 && t1 - lastLog > kTbClock) {
            lastLog = t1;
            logf("input", "controller scan: %.0f ms on the input thread (the game kept running)",
                 double(t1 - t0) * 1000.0 / double(kTbClock));
        }
    }
}

// R2_JOY_SCAN_TEST=<seconds>: from then on, every 5 s the input thread holds SDL's joystick lock
// for 3 s, as a slow device scan does (the game thread must keep its frame rate)
void scanTest() {
    const char* e = getenv("R2_JOY_SCAN_TEST");
    if (!e) return;
    const double start = atof(e);
    std::thread([start] {
        std::this_thread::sleep_for(std::chrono::duration<double>(start));
        for (int i = 0; i < 6; i++) {
            {
                std::lock_guard lock(s_joyMutex);
                SDL_LockJoysticks();
                logf("input", "scan test: joystick lock held for 3 s");
                std::this_thread::sleep_for(std::chrono::seconds(3));
                SDL_UnlockJoysticks();
            }
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }).detach();
}

PADStatus s_lastPads[PAD_CHANMAX] = {};  // what PADRead gave last (reused while a scan runs)
u32 s_rumbleWant[PAD_CHANMAX] = {}, s_rumbleSent[PAD_CHANMAX] = {};

void applyRumble() {  // JoystickAccess held
    for (u32 i = 0; i < PAD_CHANMAX; i++)
        if (s_rumbleWant[i] != s_rumbleSent[i]) {
            s_rumbleSent[i] = s_rumbleWant[i];
            PADControlMotor(i, s_rumbleWant[i]);
        }
}

// Port 1 follows the controller in use: one on no port that has a button pressed (or a trigger
// or stick pushed most of the way) takes port 1 over. Aurora's automatic assignment gives port 1
// to the first controller it saw, and the order in which SDL finds them (XInput, Bluetooth, USB
// receivers, Steam's virtual pads) is arbitrary: the user's 8BitDo on its USB receiver did nothing
// next to an Elite 2. The takeover pins port 1 to that controller in Aurora; a pin left in
// input.json (the menu saves the profiles) is undone at the next start, and a pin whose
// controller went away goes back to automatic.
void followActiveController() {  // JoystickAccess held
    if (settings::get().player1 == settings::Player1::Keyboard) return;  // (port 1 has no controller)
    const aurora::input::SourceId current = aurora::pad::port_controller(0);
    if (!current && aurora::pad::port_preference(0).state == aurora::pad::PortAssignment::Controller) aurora::pad::set_port_auto(0);
    static std::vector<std::pair<SDL_JoystickID, bool>> s_active;  // per gamepad: in use at the last poll
    decltype(s_active) now;
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (!ids) return;
    for (int i = 0; i < n; i++) {
        SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]);
        const aurora::input::SourceId src = g ? aurora::input::source_for_gamepad(ids[i]) : 0;
        if (!src || hotas::stickGamepad(ids[i])) continue;  // (a flight stick SDL takes for a gamepad: never a player's)
        bool active = false;
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && !active; b++) active = SDL_GetGamepadButton(g, SDL_GamepadButton(b));
        for (SDL_GamepadAxis a : {SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER})
            active |= SDL_GetGamepadAxis(g, a) > 16000;
        for (SDL_GamepadAxis a : {SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY})
            active |= std::abs(int(SDL_GetGamepadAxis(g, a))) > 24000;
        // a controller seen for the first time counts as in use: one connecting with a button held
        // (or a stick resting off-centre) takes nothing over until it is let go and used again
        bool was = true;
        for (const auto& [id, act] : s_active)
            if (id == ids[i]) was = act;
        now.emplace_back(ids[i], active);
        if (!active || was || src == current) continue;
        bool otherPort = false;
        for (u32 p = 1; p < 4; p++) otherPort |= aurora::pad::port_controller(p) == src;
        if (otherPort || !aurora::pad::set_port_controller(0, src)) continue;
        logf("input", "port 1: '%s' (vid %04x, pid %04x) took over, a button was pressed", SDL_GetGamepadName(g),
             SDL_GetGamepadVendor(g), SDL_GetGamepadProduct(g));
    }
    SDL_free(ids);
    s_active = std::move(now);
}

bool s_port1PlayStation = false;  // port 1's controller is a PlayStation one (button prompts)

// the session log says which controller port 1 has whenever that changes (automatic or taken over)
void logPort1() {  // JoystickAccess held
    static aurora::input::SourceId s_logged = 0;
    const auto src = aurora::pad::port_controller(0);
    if (src == s_logged) return;
    s_logged = src;
    SDL_Gamepad* g = src ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src)) : nullptr;
    const SDL_GamepadType type = g ? SDL_GetGamepadType(g) : SDL_GAMEPAD_TYPE_UNKNOWN;
    s_port1PlayStation = isPlayStation(type);
    const char* typeName = SDL_GetGamepadStringForType(type);
    if (g)
        logf("input", "port 1 controller: '%s' (vid %04x, pid %04x, type %s)", SDL_GetGamepadName(g), SDL_GetGamepadVendor(g),
             SDL_GetGamepadProduct(g), typeName ? typeName : "standard");
    else
        logf("input", "port 1 controller: none (keyboard only)");
}

// Aurora's stick deadzone works on each axis alone and cuts without rescaling: with its default
// (24%) an axis jumped from 0 to a quarter of its travel as the stick left the deadzone, and
// small aiming moves snapped to the axes ("jittery, not smooth": issue #9). It is turned off for
// every controller (the profile's useDeadzones, once per controller and session) and shapeStick
// applies the settings instead.
// Triggers: Aurora presses the digital L / R (the GameCube trigger's click) at the profile's
// trigger threshold (95% of the travel). A trigger rebound in the Controls page before 1.1 bound
// the click to the trigger's axis at the default threshold (0.5): full boost / brake from half
// travel on ("only full-press boosts and full brakes": issue #6). Such bindings get the
// profile's threshold here; the menu binds new ones with it (menu.cpp bindRow).
// s_curveTriggers: the port's controller has emulated triggers (not a GameCube adapter's).
bool s_curveTriggers[4] = {};
std::vector<aurora::input::SourceId> s_setUp;  // controllers set up this session
// --- the triggers' clicks on the bumpers (settings bumper_clicks) ---------------------------------
// What players set up in Dolphin for this game (issue #6): a trigger pulled all the way clicks -
// full boost, which closes the S-foils (no firing), or full brake - easy to do by accident on a
// trigger with no click to feel. With the option the triggers are analog only, over their whole
// travel (curveTrigger), and LB / RB give the clicks (Aurora reads a digital L / R as the full
// press, 180); Z, on RB by default (a chase camera while held), moves to the right stick click.
// Done in the controller's bindings, so the Controls page shows them, and undone when the option
// goes off unless the player changed them since. L / R without bindings of their own are read
// from the triggers past the profile's threshold (Aurora's emulated triggers).
// The player's own L TRIGGER = LB and R TRIGGER = RB (Controls page, the option off) look the
// same in the clicks and were undone at every start: "the game does not save when I bind
// buttons" (issue #27; the rows read "-" again and LB / RB no longer clicked). The page binds a
// row's analog half to the button too (menu.cpp bindRow), which the option never does: with LB /
// RB there the layout is the player's and stays. Each side is judged on its own, since a player
// may have bound only one of the two (L TRIGGER = LB, then the option on and off again): the
// player's side keeps its click, the other is read from its trigger again. Z goes back to RB only
// when R's click left RB, so RB never does both; with R kept on RB, Z stays where the option put
// it (the right stick click), so it can still be pressed.
using aurora::binding::Binding;
using PhysIn = aurora::binding::PhysicalInput;
bool s_bumperClicks[4];  // per port: the clicks are on the bumpers (the triggers' whole travel is analog)

Binding buttonBinding(SDL_GamepadButton b) {
    Binding x;
    x.input.control = PhysIn::GamepadButton{b};
    return x;
}
bool onlyButton(const std::vector<Binding>& list, SDL_GamepadButton b) {
    if (list.size() != 1) return false;
    const auto* gb = list[0].input.control.get_if<PhysIn::GamepadButton>();
    return gb && gb->button == b;
}

bool hasButton(const std::vector<Binding>& list, SDL_GamepadButton b) {
    for (const Binding& x : list)
        if (const auto* gb = x.input.control.get_if<PhysIn::GamepadButton>(); gb && gb->button == b) return true;
    return false;
}

void placeClicks(aurora::pad::ProfileTarget target, bool bumpers, u32 port) {
    const auto& c = aurora::pad::controls();
    const auto l = aurora::pad::bindings_for_control(target, c.l), r = aurora::pad::bindings_for_control(target, c.r);
    auto z = aurora::pad::bindings_for_control(target, c.z);
    if (bumpers) {
        if (onlyButton(l, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) && onlyButton(r, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) return;
        aurora::pad::set_binding(target, c.l, {buttonBinding(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)});
        aurora::pad::set_binding(target, c.r, {buttonBinding(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)});
        const auto onRb = [](const Binding& b) {
            const auto* gb = b.input.control.get_if<PhysIn::GamepadButton>();
            return gb && gb->button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
        };
        if (std::erase_if(z, onRb)) {
            if (z.empty()) z.push_back(buttonBinding(SDL_GAMEPAD_BUTTON_RIGHT_STICK));
            aurora::pad::set_binding(target, c.z, std::move(z));
        }
        logf("input", "port %u: the triggers' clicks on LB / RB, Z on the right stick click", port + 1);
    } else if (onlyButton(l, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) && onlyButton(r, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
        // the player's own binding, side by side (see above)
        const bool keepL = hasButton(aurora::pad::bindings_for_control(target, c.triggerL), SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        const bool keepR = hasButton(aurora::pad::bindings_for_control(target, c.triggerR), SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        if (keepL && keepR) {
            // Logged so a support log shows why the clicks stayed on the bumpers with the option off.
            logf("input", "port %u: L / R on LB / RB are the player's own (kept)", port + 1);
            return;
        }
        if (!keepL) aurora::pad::set_binding(target, c.l, {});  // read from the trigger again
        if (!keepR) aurora::pad::set_binding(target, c.r, {});
        const bool zBack = !keepR && onlyButton(z, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
        if (zBack) aurora::pad::set_binding(target, c.z, {buttonBinding(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)});
        if (keepL)
            logf("input", "port %u: L on LB is the player's own (kept); R's click back on the trigger, Z %s", port + 1,
                 zBack ? "on RB" : "left as it is");
        else if (keepR)
            logf("input", "port %u: R on RB is the player's own (kept); L's click back on the trigger, Z left as it is",
                 port + 1);
        else
            logf("input", "port %u: the triggers' clicks back on the triggers, Z %s", port + 1,
                 zBack ? "on RB" : "left as it is");
    }
}

// A flight stick that SDL takes for a gamepad (hotas::stickGamepad) is never a player's
// controller: Aurora's automatic assignment could give it port 1 or 2 (the first gamepad it saw),
// and then it would play as a controller beside the flight stick's own mapping - or, with the
// flight stick off, at all. A port that has it gets another free gamepad, or none until one comes.
bool s_portKeptFromStick[2] = {};
void keepStickOffPorts() {  // JoystickAccess held
    if (!settings::get().hotas) {  // off: Aurora's assignment as in 0.3.2 (a port this kept goes back to automatic)
        for (u32 port = 0; port < 2; port++)
            if (std::exchange(s_portKeptFromStick[port], false)) aurora::pad::set_port_auto(port);
        return;
    }
    const bool wanted[2] = {settings::get().player1 != settings::Player1::Keyboard,
                            settings::player2Effective() == settings::Player2::Controller};
    for (u32 port = 0; port < 2; port++) {
        if (!wanted[port]) {  // (applyPlayers cleared it)
            s_portKeptFromStick[port] = false;
            continue;
        }
        const aurora::input::SourceId src = aurora::pad::port_controller(port);
        const bool stick = src && hotas::stickGamepad(aurora::input::gamepad_for_source(src));
        if (src && !stick) continue;
        if (!src && !s_portKeptFromStick[port]) continue;  // (no controller: Aurora's own business)
        // another gamepad: not a flight stick, not on another port
        aurora::input::SourceId other = 0;
        int n = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n && !other; i++) {
                const aurora::input::SourceId o = aurora::input::source_for_gamepad(ids[i]);
                if (!o || o == src || hotas::stickGamepad(ids[i])) continue;
                bool taken = false;
                for (u32 p = 0; p < 4; p++) taken |= p != port && aurora::pad::port_controller(p) == o;
                if (!taken) other = o;
            }
            SDL_free(ids);
        }
        if (other && aurora::pad::set_port_controller(port, other)) {
            logf("input", "port %u: '%s' instead of the flight stick SDL takes for a gamepad", port + 1,
                 aurora::input::source_name(other).c_str());
            s_portKeptFromStick[port] = true;
        } else if (stick) {
            aurora::pad::clear_port(port);
            logf("input", "port %u: no controller (the only one is a flight stick SDL takes for a gamepad)", port + 1);
            s_portKeptFromStick[port] = true;
        }
    }
}

void setUpControllers() {  // JoystickAccess held
    applyPlayers();
    keepStickOffPorts();
    auto& s_done = s_setUp;
    // an option changed (player 1's or player 2's): every controller is set up again
    static int s_bumpersApplied = -1;
    const int bumpersNow = int(settings::padFeel(0).bumperClicks) | int(settings::padFeel(1).bumperClicks) << 1;
    if (bumpersNow != s_bumpersApplied) {
        s_bumpersApplied = bumpersNow;
        s_done.clear();
    }
    // a controller that moved to another port (the Player 1 / Player 2 options, a hand-over) is
    // set up again: the two players' trigger clicks can differ
    static aurora::input::SourceId s_portSrc[4] = {};
    for (u32 port = 0; port < 4; port++) {
        const bool bumpers = settings::padFeel(int(port)).bumperClicks;
        const auto src = aurora::pad::port_controller(port);
        if (src != s_portSrc[port]) {
            if (src) std::erase(s_done, src);
            s_portSrc[port] = src;
        }
        const auto target = aurora::pad::ProfileTarget::controller(src);
        const aurora::pad::Profile* prof = src ? aurora::pad::profile(target) : nullptr;
        s_curveTriggers[port] = prof && prof->settings.emulateTriggers;
        s_bumperClicks[port] = s_curveTriggers[port] && bumpers;
        if (!src || std::find(s_done.begin(), s_done.end(), src) != s_done.end()) continue;
        s_done.push_back(src);
        aurora::pad::ProfileSettings s = prof ? prof->settings : aurora::pad::ProfileSettings{};
        if (s.useDeadzones) {
            s.useDeadzones = false;
            if (!aurora::pad::set_settings(target, s)) logf("input", "port %u: Aurora's stick deadzone could not be turned off", port + 1);
        }
        const auto& c = aurora::pad::controls();
        for (const bool left : {true, false}) {
            const float threshold = left ? s.leftTriggerThreshold : s.rightTriggerThreshold;
            auto list = aurora::pad::bindings_for_control(target, left ? c.l : c.r);
            bool changed = false;
            for (auto& b : list)
                if (const auto* ax = b.input.control.get_if<aurora::binding::PhysicalInput::GamepadAxis>();
                    ax && (ax->axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || ax->axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) &&
                    b.threshold < threshold) {
                    b.threshold = threshold;
                    changed = true;
                }
            if (changed && aurora::pad::set_binding(target, left ? c.l : c.r, std::move(list)))
                logf("input", "port %u: the %s trigger's click moved to %.0f%% of its travel (was a rebind at half)", port + 1,
                     left ? "left" : "right", threshold * 100.f);
        }
        if (s.emulateTriggers) placeClicks(target, bumpers, port);
    }
}

// A controller's analog trigger spread over its travel up to the click. The game takes a trigger
// through the SDK's PADClamp (values up to 30 read 0, 170 and more full: (v - 30) / 140, measured
// in flight) as an analog throttle and brake (0x7FC31D30: half a trigger = half throttle, the
// click adds the boost / full brake). Aurora reports the travel as 0-255, so the throttle was
// full at 67% and the last quarter before the click did nothing; a GameCube trigger builds up
// until it clicks. Now 4% of the travel reads 0 and the click's threshold full (170) - or the
// whole travel when the clicks are on the bumpers (wholeTravel).
void curveTrigger(u8& v, bool clicked, bool wholeTravel = false) {
    if (clicked) return;  // Aurora's full press with the click (180)
    constexpr float kRest = 0.04f, kClick = 31151.f / 32767.f;  // Aurora's trigger threshold
    const float t = float(v) / 255.f, full = wholeTravel ? 1.f : kClick;
    v = t <= kRest ? 0 : u8(std::min(170l, std::lround(30.f + (t - kRest) / (full - kRest) * 140.f)));
}

// R2_TRIGGER_TEST=<seconds> (automated runs, with R2_BG_PADS=1): a virtual gamepad takes port 1
// with a full right trigger, then holds it at several depths and logs what port 1 gets; then
// the right trigger's click is bound at half travel (a rebind from before 1.1) and set up again:
// at 60% the click must stay off.
void triggerTest(const PADStatus& p1) {  // JoystickAccess held
    static const double start = getenv("R2_TRIGGER_TEST") ? atof(getenv("R2_TRIGGER_TEST")) : -1.0;
    if (start < 0) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() - start;
    static SDL_Joystick* joy = nullptr;
    static SDL_JoystickID id = 0;
    static int step = -1;
    constexpr int kSteps = 14, kRebind = 9;
    if (t < 0 || step >= kSteps) return;
    if (!joy) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "Red Two trigger test pad";
        id = SDL_AttachVirtualJoystick(&desc);
        joy = id ? SDL_OpenJoystick(id) : nullptr;
        logf("input", "trigger test: virtual gamepad %s", joy ? "attached" : SDL_GetError());
        if (!joy) step = 99;
        return;
    }
    // every 0.5 s from 1 s on: set the trigger, and log what port 1 got from the previous one
    static const float depth[kSteps] = {1.f, 0.f, 0.02f, 0.25f, 0.5f, 0.75f, 0.9f, 0.94f, 0.97f, 0.f, 0.f, 0.6f, 0.97f, 0.f};
    const int now = int((t - 1.0) / 0.5);
    if (now <= step || now < 0) return;
    if (step >= 0)
        logf("input", "trigger test: right trigger at %3.0f%%: port 1 trigger R %3u, R click %d", depth[step] * 100.f,
             p1.triggerRight, int((p1.button & PAD_TRIGGER_R) != 0));
    step = now;
    if (step >= kSteps) return;
    if (step == kRebind) {  // an old rebind: the click on the trigger's axis at half travel
        const auto src = aurora::pad::port_controller(0);
        const auto target = aurora::pad::ProfileTarget::controller(src);
        aurora::binding::Binding b;
        b.input.control = aurora::binding::PhysicalInput::GamepadAxis{SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
                                                                       aurora::binding::PhysicalInput::GamepadAxis::Direction::Positive};
        const bool ok = aurora::pad::set_binding(target, aurora::pad::controls().r, {b});
        std::erase(s_setUp, src);  // set up again at the next poll
        logf("input", "trigger test: R click bound at half travel (%s), controller %llu", ok ? "ok" : "failed",
             (unsigned long long)src);
    }
    // (a virtual joystick's trigger axis spans -32768 (released) to 32767)
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, Sint16(std::lround(-32768.0 + depth[step] * 65535.0)));
}

// R2_BUMPER_TEST=<seconds> (automated runs, with R2_BG_PADS=1 and bumper_clicks=1): a virtual
// gamepad takes port 1; every 0.5 s from 1 s on one step (the right trigger, LB, RB, the right stick
// click), port 1's L / R / Z and triggers logged for each; halfway the option goes off (the clicks
// back on the triggers, Z on RB) and the same steps run again.
void bumperTest(const PADStatus& p1) {  // JoystickAccess held
    static const double start = getenv("R2_BUMPER_TEST") ? atof(getenv("R2_BUMPER_TEST")) : -1.0;
    if (start < 0) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() - start;
    static SDL_Joystick* joy = nullptr;
    static int step = -1;
    struct Step {
        const char* what;
        float rt;
        int button;  // SDL_GamepadButton held, -1 none
    };
    static const Step kSteps[] = {
        {"nothing", 0.f, -1},
        {"right trigger 50%", 0.5f, -1},
        {"right trigger 100%", 1.f, -1},
        {"RB", 0.f, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {"LB", 0.f, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {"right stick click", 0.f, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {"nothing", 0.f, -1},
    };
    constexpr int kN = int(std::size(kSteps));
    if (t < 0 || step >= 2 * kN) return;
    if (!joy) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "Red Two bumper test pad";
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        joy = id ? SDL_OpenJoystick(id) : nullptr;
        logf("input", "bumper test: virtual gamepad %s", joy ? "attached" : SDL_GetError());
        if (!joy) step = 99;
        return;
    }
    const int now = int((t - 1.0) / 0.5);
    if (now <= step || now < 0) return;
    if (step >= 0)
        logf("input", "bumper test (option %s): %-18s -> L %d R %d Z %d, triggers %3u %3u", step < kN ? "on" : "off",
             kSteps[step % kN].what, int((p1.button & PAD_TRIGGER_L) != 0), int((p1.button & PAD_TRIGGER_R) != 0),
             int((p1.button & PAD_TRIGGER_Z) != 0), p1.triggerLeft, p1.triggerRight);
    step = now;
    if (step >= 2 * kN) return;
    if (step == kN) {
        settings::get().bumperClicks = false;
        logf("input", "bumper test: option off");
    }
    const Step& s = kSteps[step % kN];
    for (int b : {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_STICK})
        SDL_SetJoystickVirtualButton(joy, b, b == s.button);
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, Sint16(std::lround(-32768.0 + s.rt * 65535.0)));
}

// R2_STICK_TEST=<seconds> (automated runs, with R2_BG_PADS=1; R2_GYRO_LOG=1 logs the craft's
// turn rate meanwhile): a virtual gamepad takes port 1 and holds its left stick right at several
// deflections, 3 s each; what port 1 got and the turn rate expected are logged for each.
void stickTest(const PADStatus& p1) {  // JoystickAccess held
    static const double start = getenv("R2_STICK_TEST") ? atof(getenv("R2_STICK_TEST")) : -1.0;
    if (start < 0) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() - start;
    static SDL_Joystick* joy = nullptr;
    static int step = -1;
    static const float kDefl[] = {0.f, 0.2f, 0.35f, 0.5f, 0.65f, 0.8f, 0.9f, 1.f, 0.f};
    constexpr int kN = int(std::size(kDefl));
    if (step >= kN) return;
    if (!joy) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "Red Two stick test pad";
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        joy = id ? SDL_OpenJoystick(id) : nullptr;
        logf("input", "stick test: virtual gamepad %s", joy ? "attached" : SDL_GetError());
        if (!joy) step = 99;
        return;
    }
    if (t < 0) return;
    const int now = int(t / 3.0);
    if (now <= step) return;
    if (step >= 0) {
        s8 rx = 0, ry = 0;
        float rate = 0.f;
        mainStickToGame(kDefl[step], 0.f, rx, ry, &rate);
        logf("input", "stick test (%s): stick %3.0f%% -> port 1 x %d, turn rate expected %3.0f%%",
             settings::stickCurveName(settings::get().stickCurve), kDefl[step] * 100.f, p1.stickX, rate * 100.f);
    }
    step = now;
    if (step < kN) SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, Sint16(std::lround(kDefl[step] * 32767.f)));
}

}  // namespace

// --- the control stick as the game takes it (issues #9, #20: "small movements barely do anything,
// then a sudden jump") ---
// The game's PADClamp (the SDK's, ClampRegion r13-0x51C0) takes 15 units off each axis and limits
// the stick to an octagon of 72 (40 each on the diagonal), and in flight the craft turns and
// pitches at half the stick's fraction up to 80% of it, then three times as steep to its maximum
// (measured for gyro.cpp: X-wing, Death Star Attack, both axes). Aurora reports a controller's
// travel as -127..127: on top of the settings' deadzone the clamp's 15 left the first quarter of
// the travel dead, 87 was full at 73% of it, and the game's steep last fifth - 40% to 100% of the
// turn rate - was a tenth of the stick's travel. Now the travel past the deadzone is the game's
// range (15 put back in front, full at full), and the rate follows the stick by settings
// stick_curve: Smooth (deflection^1.5), Linear, or the game's own curve (GameCube).
constexpr int kStickDead = 15, kStickMax = 72, kStickXY = 40;
constexpr int kSubMax = 59, kSubXY = 31;  // the C-stick's (the SDK's ClampRegion, read from the game's copy)
float gameStickResponse(float g) {  // the craft's rate (fraction of its maximum) for a stick fraction
    const float a = std::min(std::fabs(g), 1.f);
    return std::copysign(a <= 0.8f ? a * 0.5f : 0.4f + (a - 0.8f) * 3.f, g);
}
float gameStickInverse(float r) {
    const float a = std::min(std::fabs(r), 1.f);
    return std::copysign(a <= 0.4f ? a * 2.f : 0.8f + (a - 0.4f) / 3.f, r);
}
void gameStickClamp(int& x, int& y, int max = kStickMax, int xy = kStickXY) {  // the SDK's ClampStick
    const int sx = x < 0 ? -1 : 1, sy = y < 0 ? -1 : 1;
    x = std::abs(x) <= kStickDead ? 0 : std::abs(x) - kStickDead;
    y = std::abs(y) <= kStickDead ? 0 : std::abs(y) - kStickDead;
    if (x == 0 && y == 0) return;
    const int d = y <= x ? xy * x + (max - xy) * y : xy * y + (max - xy) * x;
    if (xy * max < d) {
        x = xy * max * x / d;
        y = xy * max * y / d;
    }
    x *= sx;
    y *= sy;
}

// a fraction of a stick's range (-1..1) as a raw value: the clamp's 15 in front, full at full
s8 stickRaw(float v, int max) {
    const int u = int(std::lround(std::fabs(v) * float(max)));
    return u ? s8(v < 0 ? -(kStickDead + u) : kStickDead + u) : 0;
}

void cStickToGame(float x, float y, s8& rawX, s8& rawY, float* gameX, float* gameY, int port) {
    shapeStick(x, y, false, port);  // its deadzone and sensitivity
    rawX = stickRaw(x, kSubMax);
    rawY = stickRaw(y, kSubMax);
    if (gameX || gameY) {
        int cx = rawX, cy = rawY;
        gameStickClamp(cx, cy, kSubMax, kSubXY);
        if (gameX) *gameX = float(cx) / float(kSubMax);
        if (gameY) *gameY = float(cy) / float(kSubMax);
    }
}

void mainStickToGame(float x, float y, s8& rawX, s8& rawY, float* rateX, float* rateY, bool shaped, int port) {
    if (shaped) shapeStick(x, y, true, port);  // deadzone and sensitivity
    const float m = std::min(1.f, std::sqrt(x * x + y * y));
    float g[2] = {0.f, 0.f};
    if (m > 0.f) {
        // (a port whose stick a flight stick set: its own response curve already shaped each axis,
        // hotas.cpp shapeAxis: linear here, so the two curves do not stack)
        const auto curve = shaped ? settings::padFeel(port).stickCurve : settings::StickCurve::Linear;
        const float target = curve == settings::StickCurve::Smooth ? std::pow(m, 1.5f) : m;
        const float n = std::sqrt(x * x + y * y);
        const float t[2] = {x / n * target, y / n * target};
        for (int i = 0; i < 2; i++) g[i] = curve == settings::StickCurve::GameCube ? t[i] : gameStickInverse(t[i]);
    }
    rawX = stickRaw(g[0], kStickMax);
    rawY = stickRaw(g[1], kStickMax);
    if (rateX || rateY) {
        int cx = rawX, cy = rawY;
        gameStickClamp(cx, cy);
        if (rateX) *rateX = gameStickResponse(float(cx) / float(kStickMax));
        if (rateY) *rateY = gameStickResponse(float(cy) / float(kStickMax));
    }
}

// A round deadzone (settings stick_deadzone) the output rescales from, so it starts at 0 at the
// deadzone's edge and keeps its direction, then the control stick's sensitivity; x, y in -1..1
// (a keyboard's diagonal reaches past 1: it stays full on both axes). port: whose settings
// (player 2's for port 2).
void shapeStick(float& x, float& y, bool mainStick, int port) {
    const settings::PadFeel s = settings::padFeel(port);
    const float dz = float(std::clamp(mainStick ? s.stickDeadzone : s.cStickDeadzone, 0, 50)) / 100.f;
    const float sens = float(std::clamp(mainStick ? s.stickSensitivity : s.cStickSensitivity, 25, 200)) / 100.f;
    const float m = std::sqrt(x * x + y * y);
    if (m <= dz || m <= 0.f) {
        x = y = 0.f;
        return;
    }
    const float k = (m - dz) / (1.f - dz) / m * sens;
    x = std::clamp(x * k, -1.f, 1.f);
    y = std::clamp(y * k, -1.f, 1.f);
}

bool isPlayStation(int sdlGamepadType) {
    return sdlGamepadType == SDL_GAMEPAD_TYPE_PS3 || sdlGamepadType == SDL_GAMEPAD_TYPE_PS4 ||
           sdlGamepadType == SDL_GAMEPAD_TYPE_PS5;
}
bool port1PlayStation() { return s_port1PlayStation; }

JoystickAccess::JoystickAccess() : m_held(s_joyMutex.try_lock()) {}
JoystickAccess::~JoystickAccess() {
    if (m_held) s_joyMutex.unlock();
}

bool s_pads = false;  // Aurora PAD available (not with R2_NO_GFX)

void init(bool pads) {
    s_pads = pads;
    for (auto& e : s_lastPads) e.err = PAD_ERR_NO_CONTROLLER;
    if (pads) {
        defaultKeyboard();
        PADInit();
        // a port 1 pin is followActiveController's, from the last session: start automatic
        if (aurora::pad::port_preference(0).state == aurora::pad::PortAssignment::Controller)
            aurora::pad::set_port_auto(0);
        // The mouse pointer hides after 2 s without mouse input (Aurora's AutoHide; any movement,
        // click or wheel shows it again), windowed or fullscreen. A passive input layer under the
        // game's states that preference; ImGui's layer above keeps the pointer while the menu
        // has the mouse.
        (void)aurora::input::register_layer({
            .label = "red_two.pointer",
            .priority = aurora::input::kGameLayerPriority - 1,
            .onEvent = [](const aurora::input::InputEvent&, void*) { return aurora::input::EventResult::Pass; },
            .pointerMode = [](void*) { return aurora::input::PointerMode::AutoHide; },
        });
        if (gyro::enabled()) gyro::init();  // (hidden unless R2_GYRO=1: gyro.h)
        std::thread(joystickThread).detach();
        scanTest();
    }
    if (const char* s = getenv("R2_INPUT")) parseScript(s, s_script);
    if (const char* s = getenv("R2_INPUT2")) parseScript(s, s_script2);
    s_ready = true;
}

void rumble(int chan, u32 cmd) {
    if (!s_pads || chan < 0 || chan > 3) return;
    s_rumbleWant[chan] = cmd;
    if (JoystickAccess joy; joy) applyRumble();  // else at the next poll
}

namespace {
PADStatus s_portGame[2]{};  // ports 1 and 2 as the last poll shaped them (the trigger meter)
u64 s_port1Tb = 0;

void curvePort(PADStatus& e, int i) {
    if (!s_curveTriggers[i]) return;
    curveTrigger(e.triggerLeft, e.button & PAD_TRIGGER_L, s_bumperClicks[i]);
    curveTrigger(e.triggerRight, e.button & PAD_TRIGGER_R, s_bumperClicks[i]);
}
}  // namespace

int portTriggers(TriggerView& v, int port) {
    if (!s_ready || !s_pads || port < 0 || port > 1) return 0;
    JoystickAccess joy;
    if (!joy) return -1;
    const auto src = aurora::pad::port_controller(u32(port));
    SDL_Gamepad* g = src ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src)) : nullptr;
    if (!g) return 0;
    PADStatus p = s_portGame[port];
    if (!s_port1Tb || tbNow() - s_port1Tb > kTbClock / 10) {  // no game reading the pads (the launcher)
        setUpControllers();
        PADStatus st[PAD_CHANMAX] = {};
        PADRead(st);
        curvePort(st[port], port);
        p = st[port];
    }
    const aurora::pad::Profile* prof = aurora::pad::profile(aurora::pad::ProfileTarget::controller(src));
    for (int i = 0; i < 2; i++) {
        v.travel[i] = float(SDL_GetGamepadAxis(g, i ? SDL_GAMEPAD_AXIS_RIGHT_TRIGGER : SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) / 32767.f;
        v.analog[i] = i ? p.triggerRight : p.triggerLeft;
        v.click[i] = p.button & (i ? PAD_TRIGGER_R : PAD_TRIGGER_L);
        v.clickAt[i] = !prof || !prof->settings.emulateTriggers || s_bumperClicks[port] ? 0.f
                       : i ? prof->settings.rightTriggerThreshold : prof->settings.leftTriggerThreshold;
    }
    return 1;
}

// Fire watch (the tester's fourth session: "my guns are shooting a bunch, even when I'm not controlling
// them" - from a flight on, to the end of the run, whatever he touched; the log could not tell who
// held the button). When the game's port 1 has A or B held for 5 s on end, the log says who holds
// it: Aurora's own controller and keyboard bindings, the flight stick's mapped buttons, the keys
// down, the cinematic skip's taps, a test script; then every 60 s while it lasts, and when it ends.
// Opt-in: R2_FIRE_WATCH=1.
constexpr u16 kFireButtons = 0x0300;  // A, B
u16 s_fireRawPad = 0;          // port 1 as Aurora's PADRead gave it (controller and keyboard), this poll
bool s_fireWatchWant = false;  // a long hold is on: name the flight stick's part at the next poll
std::string s_fireHotas;

void fireWatch(u32 scripted, bool menu) {
    static u64 heldSince[2] = {}, lastLog[2] = {};
    const u64 now = tbNow();
    const PadState& p = padState(0);
    bool want = false;
    for (int i = 0; i < 2; i++) {
        const u16 bit = i ? 0x0200 : 0x0100;
        const bool held = (p.buttons & bit) && !menu;
        if (!held) {
            if (heldSince[i] && lastLog[i])
                logf("input", "port 1: %s let go after %.0f s held", i ? "B" : "A", double(now - heldSince[i]) / double(kTbClock));
            heldSince[i] = lastLog[i] = 0;
            continue;
        }
        if (!heldSince[i]) heldSince[i] = now;
        const double secs = double(now - heldSince[i]) / double(kTbClock);
        want |= secs > 4.0;
        if (secs < 5.0 || (lastLog[i] && now - lastLog[i] < 60 * kTbClock)) continue;
        lastLog[i] = now;
        std::string keys;
        int n = 0;
        if (const bool* k = SDL_GetKeyboardState(&n))
            for (int sc = 0; sc < n; sc++)
                if (k[sc]) keys += std::string(keys.empty() ? "" : ", ") + SDL_GetScancodeName(SDL_Scancode(sc));
        logf("input", "port 1: %s held for %.0f s (fire watch): Aurora's controller/keyboard %s, flight stick %s, keys down: %s%s%s",
             i ? "B" : "A", secs, (s_fireRawPad & bit) ? "holds it" : "no", s_fireHotas.empty() ? "no" : s_fireHotas.c_str(),
             keys.empty() ? "none" : keys.c_str(), (g_injectButtons & bit) ? "; the cinematic skip's taps" : "",
             (scripted & bit) ? "; the test script" : "");
    }
    s_fireWatchWant = want;
    if (!want) s_fireHotas.clear();
}

// D-pad watch (the tester's fifth session: "after entering a wingman command on the D-pad, I couldn't
// shoot for about a second"; the log could not say why). The hotkeys are not it there: the D-pad is
// a modifier only while port 1's binding set has no controller (his first log of December 1: no
// gamepad until 1476 s), and heldPad reads SDL gamepads only, which the flight stick is not; with
// the Xbox controller on port 1 (his second log) the modifiers were Back, LB and the stick clicks. When port 1's D-pad goes down in
// play, the next 2 s are watched poll by poll: where A was held (the flight stick, Aurora's
// controller), whether a hotkey muted the game, and whether A reached the game. One line each, the
// first 40 times: if A was held but did not reach the game the runtime dropped it; if it reached
// the game all along, the game itself held its fire. Opt-in: R2_DPAD_WATCH=1.
constexpr u16 kDpad = 0x000F;
struct DpadWatch {
    u64 until = 0;
    u16 dir = 0;
    bool fromStick = false, fromPad = false;
    u32 polls = 0, stickA = 0, padA = 0, muted = 0, gameA = 0, heldNotGame = 0;
    u64 gapStart = 0, longestGap = 0;
} s_dpad;

void dpadWatch(u16 rawPad, u16 stick, bool muted, bool menu) {
    static u16 was = 0;
    static int logs = 0;
    const u64 now = tbNow();
    const u16 game = padState(0).buttons;
    const u16 dpad = u16((rawPad | stick) & kDpad);  // (as the devices hold it: a muted press counts too)
    const u16 down = u16(dpad & ~was);
    was = menu ? 0 : dpad;
    if (s_dpad.until && now >= s_dpad.until) {
        if (s_dpad.gapStart) s_dpad.longestGap = std::max(s_dpad.longestGap, now - s_dpad.gapStart);
        static const char* const kDir[4] = {"left", "right", "down", "up"};
        std::string dir;
        for (int b = 0; b < 4; b++)
            if (s_dpad.dir & (1 << b)) dir += (dir.empty() ? "" : "+") + std::string(kDir[b]);
        logf("input", "port 1: D-pad %s (%s): the next 2 s, %u polls: A held on the flight stick %u, on Aurora's controller %u; "
             "a hotkey muted the game %u; A reached the game %u; held but not in the game %u (longest %.0f ms)%s",
             dir.c_str(), s_dpad.fromStick && s_dpad.fromPad ? "stick hat and controller" : s_dpad.fromStick ? "the stick's hat" : "a controller",
             s_dpad.polls, s_dpad.stickA, s_dpad.padA, s_dpad.muted, s_dpad.gameA, s_dpad.heldNotGame,
             double(s_dpad.longestGap) * 1000.0 / double(kTbClock), logs == 40 ? " (last report)" : "");
        s_dpad = DpadWatch{};
    }
    if (down && !menu && !s_dpad.until && logs < 40) {
        logs++;
        s_dpad.until = now + 2 * kTbClock;
        s_dpad.dir = down;
        s_dpad.fromStick = (stick & down) != 0;
        s_dpad.fromPad = (rawPad & down) != 0;
    }
    if (!s_dpad.until) return;
    s_dpad.polls++;
    const bool sA = stick & 0x0100, pA = rawPad & 0x0100, gA = (game & 0x0100) && !menu;
    s_dpad.stickA += sA, s_dpad.padA += pA, s_dpad.muted += muted, s_dpad.gameA += gA;
    const bool lost = (sA || pA) && !gA;
    s_dpad.heldNotGame += lost;
    if (lost && !s_dpad.gapStart) s_dpad.gapStart = now;
    if (!lost && s_dpad.gapStart) {
        s_dpad.longestGap = std::max(s_dpad.longestGap, now - s_dpad.gapStart);
        s_dpad.gapStart = 0;
    }
}

// R2_COOP_SPEED_LOG=1 (log only; playtest, December 9: "player 2 controls sometimes bleed into player 1").
// Each poll, ports 1 and 2 at every stage (runtime.h CoopInputPeriod): the port's controller read from
// SDL itself, the keyboard on the port that has its bindings, Aurora's port, the flight stick's part,
// gyro / touch / taps / scripts, and what the SI poll gives the game. hle_game_glre64.cpp takes a
// period each second and judges it. Also every change of which controller feeds port 1 or 2 (a
// take-over, a connect, a disconnect), and any time both ports resolve to the same controller.
// With the switch unset none of this runs.
namespace {
bool coopInputOn() {
    static const bool on = envFlag("R2_COOP_SPEED_LOG");
    return on;
}
CoopInputPeriod s_coopIn;
int s_coopKeysPort = -1;  // the port the keyboard's bindings are on this poll (-1: none)

void coopPadValues(const PADStatus& e, int v[6]) {
    v[0] = e.stickX, v[1] = e.stickY, v[2] = e.substickX, v[3] = e.substickY, v[4] = e.triggerLeft, v[5] = e.triggerRight;
}
bool coopPadSame(const PADStatus& a, const PADStatus& b) {
    return a.err == b.err && a.button == b.button && a.stickX == b.stickX && a.stickY == b.stickY && a.substickX == b.substickX &&
           a.substickY == b.substickY && a.triggerLeft == b.triggerLeft && a.triggerRight == b.triggerRight;
}
// the stage's reading of a port, where its pad is present
void coopAddPad(CoopStage& s, const PADStatus& e) {
    if (e.err != PAD_ERR_NONE) return;
    int v[6];
    coopPadValues(e, v);
    s.add(v, e.button);
}
// the stage that changed the port (the flight stick, gyro, a script...): its result, where it changed it
void coopAddChange(CoopStage& s, const PADStatus& before, const PADStatus& after) {
    if (!coopPadSame(before, after)) coopAddPad(s, after);
}

// Which controller feeds ports 1 and 2, and the two controllers' own state (JoystickAccess held),
// with Aurora's port reading (st, right after PADRead). Logs each change of a port's controller.
void coopDevices(const PADStatus* st) {
    static aurora::input::SourceId s_src[2] = {};
    static SDL_JoystickID s_id[2] = {};
    static int s_keys = -2;
    static bool s_same = false;
    static u32 s_sameSince = 0, s_changes = 0;
    static std::string s_stickName = "?";
    const auto p1 = settings::get().player1;
    const auto p2 = settings::player2Effective();
    const bool p2Keys = p2 == settings::Player2::Keyboard, p1Keys = !p2Keys && p1 != settings::Player1::Controller;
    s_coopKeysPort = p2Keys ? 1 : p1Keys ? 0 : -1;
    aurora::input::SourceId src[2];
    SDL_JoystickID id[2];
    for (int i = 0; i < 2; i++) {
        src[i] = aurora::pad::port_controller(u32(i));
        id[i] = src[i] ? aurora::input::gamepad_for_source(src[i]) : 0;
    }
    static std::string s_desc[2];  // (the last description of each port's device: a controller that went away has no name left)
    const auto describe = [](aurora::input::SourceId s, SDL_JoystickID j, bool keys) {
        SDL_Gamepad* g = j ? SDL_GetGamepadFromID(j) : nullptr;
        const char* name = g ? SDL_GetGamepadName(g) : nullptr;
        std::string d = !s ? std::string("no controller")
                           : "'" + std::string(name ? name : j ? "?" : "not an SDL gamepad") + "' (SDL instance id " + std::to_string(j) +
                                 ", source " + std::to_string(s) + ")";
        return keys ? d + " + the keyboard" : d;
    };
    for (int i = 0; i < 2; i++) {
        const bool keys = s_coopKeysPort == i, keysWas = s_keys == i;
        if (s_keys != -2 && src[i] == s_src[i] && id[i] == s_id[i] && keys == keysWas) continue;
        const std::string now = describe(src[i], id[i], keys);
        if (s_changes++ < 200)
            logf("coopin", "port %d's device: %s (was %s)", i + 1, now.c_str(), s_keys == -2 ? "nothing yet: the first poll" : s_desc[i].c_str());
        else if (s_changes == 201)
            logf("coopin", "port devices: more than 200 changes; no more lines for them");
        s_src[i] = src[i], s_id[i] = id[i], s_desc[i] = now;
    }
    s_keys = s_coopKeysPort;
    // (two sources that are one SDL gamepad count too)
    const bool same = (src[0] && src[0] == src[1]) || (id[0] && id[0] == id[1]);
    if (same) s_coopIn.samePolls++;
    if (same != s_same && s_changes++ < 200) {
        if (same) logf("coopin", "ports 1 and 2 resolve to the SAME controller: %s", s_desc[0].c_str());
        else logf("coopin", "ports 1 and 2 no longer share a controller (they did for %u polls)", unsigned(s_vblank - s_sameSince));
    }
    if (same && !s_same) s_sameSince = u32(s_vblank);
    s_same = same;
    if (const std::string n = hotas::deviceName(); n != s_stickName) {
        logf("coopin", "flight stick: %s", n.empty() ? "none" : ("'" + n + "' (its axes and buttons go into its port where off center / held)").c_str());
        s_stickName = n;
    }
    // the flight stick's own port, so its part on the other port counts as a bleed, not as that player's
    s_coopIn.stickPort = s_stickName.empty() ? -1 : std::clamp(settings::get().hotasPort, 1, 4) - 1;
    // each port's own controller, straight from SDL
    for (int i = 0; i < 2; i++) {
        SDL_Gamepad* g = id[i] ? SDL_GetGamepadFromID(id[i]) : nullptr;
        s_coopIn.devFromAurora[i] = !g;
        if (!g) {
            coopAddPad(s_coopIn.dev[i], st[i]);
            continue;
        }
        const SDL_GamepadAxis axes[6] = {SDL_GAMEPAD_AXIS_LEFTX,  SDL_GAMEPAD_AXIS_LEFTY,        SDL_GAMEPAD_AXIS_RIGHTX,
                                         SDL_GAMEPAD_AXIS_RIGHTY, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER};
        int v[6];
        for (int a = 0; a < 6; a++) v[a] = int(SDL_GetGamepadAxis(g, axes[a])) / (a < 4 ? 258 : 128);
        u32 b = 0;
        for (int k = 0; k < SDL_GAMEPAD_BUTTON_COUNT && k < 32; k++) b |= SDL_GetGamepadButton(g, SDL_GamepadButton(k)) ? 1u << k : 0u;
        s_coopIn.dev[i].add(v, b);
    }
    // the keyboard, on the port that has its bindings: how many keys are down and which (a hash)
    if (s_coopKeysPort >= 0) {
        int n = 0;
        const bool* k = SDL_GetKeyboardState(&n);
        int v[6] = {};
        u32 h = 2166136261u;
        for (int i = 0; k && i < n; i++)
            if (k[i]) v[0]++, h = (h ^ u32(i)) * 16777619u;
        s_coopIn.keys[s_coopKeysPort].add(v, v[0] ? h : 0u);
    }
}
}  // namespace

void coopInputTake(CoopInputPeriod& out) {
    out = s_coopIn;
    s_coopIn = {};
}

void poll() {
    if (!s_ready) return;
    s_vblank++;
    PADStatus st[PAD_CHANMAX] = {};
    // the sticks' deadzone and sensitivity (settings) and the triggers' travel, then gyro aiming
    // on port 1's main stick (its own scale: not through the thumb's deadzone and sensitivity)
    // (ports whose main stick a flight stick set: its own deadzone, not the controller's)
    static u32 hotasSticks = 0;
    const bool coopIn = coopInputOn();  // (R2_COOP_SPEED_LOG: each stage of ports 1 and 2, log only)
    PADStatus coopBefore[2] = {};
    auto shape = [&st] {
        for (int i = 0; i < PAD_CHANMAX; i++)
            if (auto& e = st[i]; e.err == PAD_ERR_NONE) {
                mainStickToGame(float(e.stickX) / 127.f, float(e.stickY) / 127.f, e.stickX, e.stickY, nullptr, nullptr,
                                !(hotasSticks >> i & 1), i);
                cStickToGame(float(e.substickX) / 127.f, float(e.substickY) / 127.f, e.substickX, e.substickY, nullptr,
                             nullptr, i);
                curvePort(e, i);
            }
        for (int i = 0; i < 2; i++) s_portGame[i] = st[i];
        s_port1Tb = tbNow();
    };
    if (!s_pads) {
        for (auto& e : st) e.err = PAD_ERR_NO_CONTROLLER;
    } else if (JoystickAccess joy; joy) {
        followActiveController();
        logPort1();
        setUpControllers();
        PADRead(st);
        s_fireRawPad = st[0].err == PAD_ERR_NONE ? st[0].button : 0;  // (the fire watch: Aurora's own, before the stick)
        if (coopIn) [[unlikely]] {
            s_coopIn.devPolls++;
            for (int i = 0; i < 2; i++) coopBefore[i] = st[i], coopAddPad(s_coopIn.aurora[i], st[i]);
            coopDevices(st);
        }
        hotasSticks = hotas::apply(st, true);  // (experimental) a flight stick's axes and buttons
        if (coopIn) [[unlikely]]
            for (int i = 0; i < 2; i++) coopAddChange(s_coopIn.stick[i], coopBefore[i], st[i]);
        if (s_fireWatchWant) s_fireHotas = hotas::heldFor(kFireButtons);
        if (s_curveTriggers[0] && st[0].err == PAD_ERR_NONE) {  // (the test's log: after the curve)
            PADStatus p1 = st[0];
            curveTrigger(p1.triggerRight, p1.button & PAD_TRIGGER_R);
            triggerTest(p1);
        } else {
            triggerTest(st[0]);
        }
        memcpy(s_lastPads, st, sizeof st);
        applyRumble();
        shape();
        bumperTest(st[0]);
        stickTest(st[0]);
        coopBefore[0] = st[0];
        if (gyro::enabled()) gyro::apply(st[0], true);
    } else {
        memcpy(st, s_lastPads, sizeof st);
        shape();
        coopBefore[0] = st[0];
        if (gyro::enabled()) gyro::apply(st[0], false);
    }
    if (coopIn) [[unlikely]] coopAddChange(s_coopIn.extra[0], coopBefore[0], st[0]);  // (gyro aiming: player 1's own)
    // a hotkey's modifier (Back) is down, or a hotkey just fired: its buttons are not the game's
    const bool hotkeyMute = hotkeys::muteGame();
    if (hotkeyMute)
        for (auto& e : st) {
            e.button = 0;
            e.triggerLeft = e.triggerRight = 0;
        }
    if (coopIn) [[unlikely]] {
        s_coopIn.mutedPolls += hotkeyMute;
        coopBefore[0] = st[0], coopBefore[1] = st[1];
    }
    gfx::touchApply(&st[0]);  // on-screen touch controls (Android), with or without a controller
    if (g_injectButtons) {  // (the cinematic skip's taps, hle_game_glre64.cpp)
        st[0].err = PAD_ERR_NONE;
        st[0].button |= g_injectButtons;
    }
    u32 scripted = 0;
    // script times count 59.94 Hz retraces, whatever the retrace rate (settings fps; it also
    // changes while a cinematic is skipped)
    static double scriptTime = 0;
    scriptTime += (60000.0 / 1001.0) / viRate();
    const u64 t = u64(scriptTime);
    u8 trigL = 0, trigR = 0;
    for (auto& p : s_script)
        if (t >= p.start && t < p.start + p.frames) {
            scripted |= p.button;
            if (p.button == kTrigL) trigL = std::max(trigL, p.value);
            if (p.button == kTrigR) trigR = std::max(trigR, p.value);
        }
    if (scripted) {
        st[0].err = PAD_ERR_NONE;
        st[0].button |= u16(scripted);
        if (scripted & kTrigL) st[0].triggerLeft = trigL;
        if (scripted & kTrigR) st[0].triggerRight = trigR;
        if (scripted & kStickUp) st[0].stickY = 127;
        if (scripted & kStickDown) st[0].stickY = -127;
        if (scripted & kStickLeft) st[0].stickX = -127;
        if (scripted & kStickRight) st[0].stickX = 127;
        if (scripted & kCUp) st[0].substickY = 127;
        if (scripted & kCDown) st[0].substickY = -127;
        if (scripted & kCLeft) st[0].substickX = -127;
        if (scripted & kCRight) st[0].substickX = 127;
    }
    // R2_INPUT2: a second controller for automated runs (co-op), connected from the start
    if (getenv("R2_INPUT2")) {
        u32 b2 = 0;
        u8 trigL2 = 0, trigR2 = 0;  // (LT<n> / RT<n>: player 2's analog boost / brake, R2_COOP_SPEED_LOG's test)
        for (auto& p : s_script2)
            if (t >= p.start && t < p.start + p.frames) {
                b2 |= p.button;
                if (p.button == kTrigL) trigL2 = std::max(trigL2, p.value);
                if (p.button == kTrigR) trigR2 = std::max(trigR2, p.value);
            }
        st[1].err = PAD_ERR_NONE;
        st[1].button = u16(b2);
        st[1].stickX = (b2 & kStickLeft) ? -127 : (b2 & kStickRight) ? 127 : 0;
        st[1].stickY = (b2 & kStickDown) ? -127 : (b2 & kStickUp) ? 127 : 0;
        st[1].substickX = st[1].substickY = 0;
        st[1].triggerLeft = trigL2, st[1].triggerRight = trigR2;
    }
    if (coopIn) [[unlikely]]  // (touch controls, the skip's taps, R2_INPUT / R2_INPUT2: the port's own input)
        for (int i = 0; i < 2; i++) coopAddChange(s_coopIn.extra[i], coopBefore[i], st[i]);
    static const bool padLog = envFlag("R2_PAD_LOG");
    if (padLog && s_vblank % 30 == 0) {
        for (int i = 0; i < 2; i++) {
            const auto src = s_pads ? aurora::pad::port_controller(u32(i)) : 0;
            logf("pad", "port %d: err %d buttons %04X stick %d,%d c %d,%d triggers %u,%u controller %llu", i, st[i].err,
                 st[i].button, st[i].stickX, st[i].stickY, st[i].substickX, st[i].substickY, st[i].triggerLeft,
                 st[i].triggerRight, (unsigned long long)src);
        }
    }
    const bool menu = gfx::menuOpen();
    // After the menu closes, a controller stays idle until its buttons are let go: B (which
    // closes the menu) or A must not reach the game as a press.
    static bool heldFromMenu[PAD_CHANMAX] = {};
    for (int i = 0; i < PAD_CHANMAX; i++) {
        PadState& p = padState(i);
        if (menu) heldFromMenu[i] = true;
        else if (heldFromMenu[i] && (st[i].err != PAD_ERR_NONE || (st[i].button & 0x1F7F) == 0)) heldFromMenu[i] = false;
        const bool idle = menu || heldFromMenu[i];
        if (coopIn && i < 2 && idle) [[unlikely]] s_coopIn.idlePolls[i]++;
        if (st[i].err == PAD_ERR_NO_CONTROLLER || idle) {
            // Port 1 always has a controller: the game asks for one otherwise.
            p.connected = i == 0 || (idle && st[i].err != PAD_ERR_NO_CONTROLLER);
            p.buttons = 0x0080;
            p.stickX = p.stickY = p.substickX = p.substickY = 0x80;
            p.triggerL = p.triggerR = 0;
            continue;
        }
        p.connected = true;
        p.buttons = u16((st[i].button & 0x1F7F) | 0x0080);  // PAD_USE_ORIGIN
        p.stickX = u8(st[i].stickX + 128);
        p.stickY = u8(st[i].stickY + 128);
        p.substickX = u8(st[i].substickX + 128);
        p.substickY = u8(st[i].substickY + 128);
        p.triggerL = st[i].triggerLeft;
        p.triggerR = st[i].triggerRight;
    }
    // the fire and D-pad watches (log only, for a tester's report): R2_FIRE_WATCH=1, R2_DPAD_WATCH=1
    static const bool fireWatchOn = envFlag("R2_FIRE_WATCH"), dpadWatchOn = envFlag("R2_DPAD_WATCH");
    if (fireWatchOn) [[unlikely]] fireWatch(scripted, menu);
    if (dpadWatchOn) [[unlikely]] dpadWatch(s_fireRawPad, hotas::gameButtons(), hotkeyMute, menu);
    // a DualSense's adaptive triggers (ds5_triggers.cpp): after the game's pads are filled (fire held),
    // before netplay replaces port 1 with the session's
    if (s_pads)
        if (JoystickAccess joy; joy) ds5::update();
    netplay::exchange();  // (experimental) online: both players' controllers, the same on both machines
    if (coopIn) [[unlikely]] {  // what the SI poll answers the game until the next poll
        s_coopIn.polls++, s_coopIn.menuPolls += menu;
        for (int i = 0; i < 2; i++)
            if (const PadState& p = padState(i); p.connected) {
                const int v[6] = {p.stickX - 128, p.stickY - 128, p.substickX - 128, p.substickY - 128, p.triggerL, p.triggerR};
                s_coopIn.si[i].add(v, p.buttons & ~0x0080u);
            }
    }
}

}  // namespace rt::input
