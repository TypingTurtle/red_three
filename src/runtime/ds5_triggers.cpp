// DualSense adaptive triggers (ds5_triggers.h): what each player's DualSense L2 / R2 feel like.
//
// What the triggers do in Rebel Strike (input.cpp curveTrigger; hle_game_glre64.cpp, the speed
// lever's notes): the GameCube R is the throttle - its analog travel speeds the craft up, its click
// at the end is the full boost (which closes the S-foils: no firing) - and L the brake, its click
// the full brake. Fire is A (B the secondary weapon), on face buttons by default. Aurora emulates
// the GameCube trigger's click on a controller's analog trigger at the profile's threshold (95% of
// the travel), unless the clicks are on the bumpers (settings bumper_clicks).
//
// The design (fx::effectFor), in flight only - a fighter flown by that player, its rate step run in
// the last 10 frames (paused, the game stops running it), no cutscene, no menu, the window focused:
// - the throttle trigger resists lightly over its travel, then a firmer wall where the click sits,
//   so the player feels the analog throttle against the full boost;
// - the brake trigger has the wall alone (light travel, a deliberate full brake);
// - a trigger the player bound fire (A) to shakes while fire is held;
// - everything else, and every other moment: off (the stock trigger).
// Each player's controller gets that player's moment (port 2's pad player 2's; netplay: this
// machine's player). Packets go only when an effect changes. The effects are cleared (Off) when the
// player leaves flight, the setting goes off, the controller leaves its port, the window loses the
// focus, and when the program ends; a controller connected (or reconnected) gets the current
// effects - Off included - once, so one coming with another program's effect is reset.
//
// Only a controller SDL reports as a PS5 one (SDL_GetRealGamepadType: the hardware, whatever a
// mapping says) is ever sent anything, and only through SDL_SendGamepadEffect, which SDL's HIDAPI
// PS5 driver alone takes (USB and Bluetooth). Steam Input or DS4Windows show the DualSense as an
// Xbox controller: then there is no DualSense to send to and nothing happens. If SDL refuses a
// packet (no HIDAPI driver for it), that controller is left alone until it reconnects.
// Android: nothing (no behaviour change there).
#include "ds5_triggers.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_timer.h>
#include <aurora/input.hpp>
#include <aurora/pad.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <vector>

#include "hw/gx_fifo.h"
#include "netplay.h"
#include "runtime.h"
#include "settings.h"
#include "vr/openxr.h"

namespace rt::ds5 {

namespace {
std::atomic<bool> s_flying[2] = {};     // the game's ports 1 and 2: flying in play (setFlying)
std::atomic<bool> s_anyConnected{false};  // a player's controller is a DualSense (the menu's rows)
// (both unused on Android, where nothing is sent)
[[maybe_unused]] std::atomic<bool> s_closed{false};    // shutdown ran: nothing more is sent
[[maybe_unused]] std::atomic<Uint64> s_lastUpdate{0};  // SDL_GetTicks of the last update (the game polling the pads)

#if !defined(__ANDROID__)
// One of the two players' controllers (Aurora's ports 1 and 2), as last seen.
struct Port {
    SDL_JoystickID id = 0;  // its SDL joystick (0: none)
    bool ds5 = false;       // a DualSense
    fx::PadMemory mem;      // what it was last sent
    std::shared_ptr<const aurora::binding::BindingSet> set;  // the port's bindings the roles came from
    fx::Roles roles[2];     // [0] L2, [1] R2
};
Port s_ports[2];
std::vector<SDL_JoystickID> s_refused;  // controllers SDL would not send to (until they reconnect)
bool s_sentAny = false;                 // something was sent this session (shutdown: Off to clear)

bool logOn() {
    static const bool on = envFlag("R2_DS5_LOG");
    return on;
}

// R2_DS5_ZONE=1-9 (tuning on the real controller): the zone the click's wall starts in
int zoneOverride() {
    static const int z = getenv("R2_DS5_ZONE") ? atoi(getenv("R2_DS5_ZONE")) : 0;
    return z;
}

// What L2 and R2 do on the port, from its resolved bindings (Aurora's, with the trigger click it
// emulates already in them: aurora input/profiles.cpp append). An analog trigger binding to the
// GameCube R's travel: boost; to L's: brake; the digital R / L on a trigger's axis: the click at
// its threshold; A on a trigger's axis: fire.
void triggerRoles(const aurora::binding::BindingSet& set, aurora::input::SourceId src, fx::Roles out[2]) {
    using PhysIn = aurora::binding::PhysicalInput;
    const auto& c = aurora::pad::controls();
    out[0] = out[1] = fx::Roles{};
    for (const auto& b : set.bindings) {
        const auto* ax = b.input.control.get_if<PhysIn::GamepadAxis>();
        if (!ax || !b.held.empty()) continue;  // (a combination with a held button: not the trigger alone)
        if (b.input.source && b.input.source != src) continue;
        const int t = ax->axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? 0 : ax->axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER ? 1 : -1;
        if (t < 0) continue;
        fx::Roles& r = out[t];
        if (b.target == c.triggerR) r.boost = true;
        else if (b.target == c.triggerL) r.brake = true;
        else if (b.target == c.r || b.target == c.l) r.clickAt = std::max(r.clickAt, std::clamp(b.threshold, 0.05f, 1.f));
        else if (b.target == c.a) r.fire = true;
    }
}

// Sends the two effects to the controller; false if SDL refused (the controller is then left alone)
bool send(SDL_JoystickID id, const fx::Effect& right, const fx::Effect& left, const char* why, int port) {
    SDL_Gamepad* g = SDL_GetGamepadFromID(id);
    if (!g) return false;
    uint8_t pkt[fx::kPacketSize];
    fx::buildPacket(right, left, pkt);
    const bool ok = SDL_SendGamepadEffect(g, pkt, int(sizeof pkt));
    if (ok) s_sentAny = true;
    if (!ok) {
        s_refused.push_back(id);
        logf("ds5", "port %d: '%s': SDL did not take the trigger effect (%s); its triggers are left alone until it reconnects",
             port + 1, SDL_GetGamepadName(g), SDL_GetError());
    } else if (logOn()) {
        char r[96], l[96];
        fx::describe(right, r, sizeof r);
        fx::describe(left, l, sizeof l);
        logf("ds5", "port %d (%s): R2 %s | L2 %s", port + 1, why, r, l);
    }
    return ok;
}

bool refused(SDL_JoystickID id) { return std::find(s_refused.begin(), s_refused.end(), id) != s_refused.end(); }
void clearAll();  // (below: Off to every DualSense that has an effect from us)
#endif
}  // namespace

void setFlying(int port, bool flying) {
    if (port >= 0 && port < 2) s_flying[port].store(flying, std::memory_order_relaxed);
}

bool anyConnected() {
#if !defined(__ANDROID__)
    // (no game polling the pads - the launcher, before the game boots: look at the ports here, at
    // most twice a second)
    static Uint64 s_looked = 0;
    const Uint64 now = SDL_GetTicks();
    if (now - s_lastUpdate.load(std::memory_order_relaxed) > 500 && now - s_looked > 500) {
        s_looked = now;
        if (input::JoystickAccess joy; joy) {
            bool any = false;
            for (u32 ap = 0; ap < 2; ap++) {
                const aurora::input::SourceId src = aurora::pad::port_controller(ap);
                SDL_Gamepad* g = src ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src)) : nullptr;
                any |= g && SDL_GetRealGamepadType(g) == SDL_GAMEPAD_TYPE_PS5;
            }
            s_anyConnected.store(any, std::memory_order_relaxed);
        }
    }
#endif
    return s_anyConnected.load(std::memory_order_relaxed);
}

void update() {
#if !defined(__ANDROID__)
    if (s_closed.load(std::memory_order_relaxed)) return;  // (the program is ending: the triggers stay off)
    s_lastUpdate.store(SDL_GetTicks(), std::memory_order_relaxed);
    const settings::Settings& st = settings::get();
    const bool enabled = st.adaptiveTriggers;
    const auto strength = fx::Strength(std::clamp(int(st.adaptiveTriggerStrength), 0, int(fx::Strength::Count) - 1));
    // the window has the focus (any of the program's: co-op on two monitors has two). In VR the
    // headset is where the player looks: the desktop window's focus does not count there.
    const bool focused = SDL_GetKeyboardFocus() != nullptr || vr::xr::active();
    const bool menu = gfx::menuOpen();
    const bool net = netplay::active();
    bool any = false;
    for (int ap = 0; ap < 2; ap++) {  // Aurora's ports 1 and 2: the two players' controllers here
        Port& p = s_ports[ap];
        const aurora::input::SourceId src = aurora::pad::port_controller(u32(ap));
        const SDL_JoystickID id = src ? aurora::input::gamepad_for_source(src) : 0;
        SDL_Gamepad* g = id ? SDL_GetGamepadFromID(id) : nullptr;
        const SDL_JoystickID now = g ? id : 0;
        if (now != p.id) {
            // the controller left this port (unplugged, or handed to the other port / none): a
            // DualSense still connected and not the other port's now gets Off
            const SDL_JoystickID other = s_ports[ap ^ 1].id;
            if (p.id && p.ds5 && p.mem.sent && (p.mem.right != fx::off() || p.mem.left != fx::off()) &&
                SDL_GetGamepadFromID(p.id) && p.id != other && !refused(p.id))
                send(p.id, fx::off(), fx::off(), "left the port", ap);
            if (logOn() && (p.ds5 || (g && SDL_GetRealGamepadType(g) == SDL_GAMEPAD_TYPE_PS5)))
                logf("ds5", "port %d: controller %u -> %u%s", ap + 1, unsigned(p.id), unsigned(now),
                     g && SDL_GetRealGamepadType(g) == SDL_GAMEPAD_TYPE_PS5 ? " (a DualSense)" : "");
            p = Port{};
            p.id = now;
            p.ds5 = g && SDL_GetRealGamepadType(g) == SDL_GAMEPAD_TYPE_PS5;
        }
        if (!p.ds5 || refused(p.id)) continue;
        any = true;
        if (!enabled && !p.mem.sent) continue;  // (off from the start: never touched)
        // the trigger's roles, again whenever the port's bindings change (Aurora publishes a new set)
        if (auto set = aurora::pad::binding_set(u32(ap)); set != p.set) {
            p.set = set;
            fx::Roles r[2];
            if (set) triggerRoles(*set, src, r);
            if (logOn() && (!(r[0] == p.roles[0]) || !(r[1] == p.roles[1])))
                logf("ds5", "port %d: R2 boost %d brake %d click %.2f fire %d | L2 boost %d brake %d click %.2f fire %d", ap + 1,
                     r[1].boost, r[1].brake, double(r[1].clickAt), r[1].fire, r[0].boost, r[0].brake, double(r[0].clickAt), r[0].fire);
            p.roles[0] = r[0], p.roles[1] = r[1];
        }
        // whose moment: this port's player (netplay: this machine's one, on its port 1)
        const int gamePort = net ? (ap == 0 ? netplay::localPort() : -1) : ap;
        fx::Moment m;
        m.active = enabled && focused && !menu && gamePort >= 0 && s_flying[gamePort].load(std::memory_order_relaxed);
        m.firing = m.active && (padState(ap).buttons & 0x0100) != 0;  // A, as the game gets it (idle in the menu)
        const fx::Effect right = fx::effectFor(p.roles[1], m, strength, zoneOverride());
        const fx::Effect left = fx::effectFor(p.roles[0], m, strength, zoneOverride());
        if (!p.mem.want(right, left)) continue;
        const char* why = !enabled ? "setting off" : !focused ? "no focus" : menu ? "menu" : !m.active ? "not flying"
                          : m.firing ? "firing" : "flying";
        if (send(p.id, right, left, why, ap)) p.mem.took(right, left);
    }
    s_anyConnected.store(any, std::memory_order_relaxed);
#endif
}

void shutdown() {
#if !defined(__ANDROID__)
    s_closed.store(true, std::memory_order_relaxed);
    if (!s_sentAny) return;
    // (the input thread may be scanning devices: wait up to 0.3 s for it; past that the controllers
    // keep their effect until they reconnect or another program resets them)
    for (int i = 0; i < 30; i++) {
        input::JoystickAccess joy;
        if (!joy) {
            SDL_Delay(10);
            continue;
        }
        clearAll();
        return;
    }
    logf("ds5", "exit: the controllers were busy (a device scan); trigger effects not cleared");
#endif
}

void reopen() {
#if !defined(__ANDROID__)
    // (clearAll left each controller's memory as what it was sent, so only real changes go out)
    s_closed.store(false, std::memory_order_relaxed);
#endif
}

#if !defined(__ANDROID__)
namespace {
void clearAll() {  // input::JoystickAccess held
    bool sent = false;
    for (int ap = 0; ap < 2; ap++) {
        Port& p = s_ports[ap];
        if (!p.ds5 || !p.mem.sent || refused(p.id) || (p.mem.right == fx::off() && p.mem.left == fx::off())) continue;
        sent |= send(p.id, fx::off(), fx::off(), "exit", ap);
        p.mem.took(fx::off(), fx::off());
    }
    // SDL's HIDAPI rumble thread writes the packets; the process ends without SDL's teardown
    if (sent) SDL_Delay(60);
}
}  // namespace
#endif

}  // namespace rt::ds5
