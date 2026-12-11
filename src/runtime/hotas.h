// HOTAS / flight stick support (experimental build, hotas.cpp): a joystick that is not a gamepad
// (Thrustmaster, Logitech, VKB, Saitek...) flies the craft with its axes mapped one by one -
// pitch and yaw on separate axes (the stick's Y and its twist or pedals), the throttle lever as
// boost / brake or as a speed lever - and its buttons mapped to the GameCube's. Off by default;
// set up on the menu's FLIGHT STICK page (settings.h hotas*; an older hotas.ini is taken over once, settings.cpp).
// Roll (the stick's left / right) and yaw (twist / pedals) both turn the craft: the game's
// control model banks by itself, so both go to the main stick's X, summed. With flight sim
// controls on (hotas_flight_sim), only yaw goes to the main stick's X and roll rolls the craft
// on its own (flightSimRoll, used by the fighters' flight step in hle_game_glre64.cpp;
// docs/HOTAS_FLIGHT_MODEL.md).
#pragma once
#include <string>
#include <vector>

#include "runtime.h"

struct PADStatus;

namespace rt::hotas {

// once per retrace from input::poll, right after PADRead (before the sticks are shaped for the
// game): the stick's axes and buttons go into the configured port. joy: the input thread's
// controller lock is held (SDL's joystick API may be called); without it the last reading is used.
// Returns the ports whose main stick the flight stick set this time (bit n: port n): those skip
// the controller's stick deadzone and sensitivity (the stick has its own deadzone).
u32 apply(PADStatus* ports, bool joy);
std::string deviceName();  // the stick in use (empty: none)
// The stick's buttons (and hat directions) that hold any of these GameCube buttons right now, as
// text ("button 17 (A)"; empty: none), from the last reading; for the log (input.cpp's fire watch).
std::string heldFor(u16 gcButtons);
// The GameCube buttons the stick holds right now (its mapped buttons and hat), from the last
// reading; 0 with no stick in use. For the log (input.cpp's D-pad watch).
u16 gameButtons();

// Flight sim controls (hotas_flight_sim): true while they are in effect - the flight stick on and in
// use, the setting on, no online game (the roll is not part of what netplay exchanges) - with the
// stick's roll axis (-1..1, right positive, after invert and deadzone) and the GameCube port it
// plays as (0-based). False: the game's own model (the main stick's X turns and banks). Any thread.
bool flightSimRoll(int& port, float& roll);
// The same with the pitch (up positive) and yaw (right positive) axes the main stick was sent
// (-1..1, after invert and deadzone): the fighters take each at full strength on its own, past the
// pad's octagonal stick region (hle_game_glre64.cpp hle_FighterRates).
// (roll after the response curve; pitch and yaw before it: simResponse shapes them once they are in
// the pad's range, so the curve does not widen the pad's dead zone)
bool flightSimAxes(int& port, float& roll, float& pitch, float& yaw);
float simResponse(float v);  // the stick's response curve (hotas_curve, hotas_sensitivity) on -1..1
// The speed lever (hotas_throttle_mode=speed): true while it is in effect - the flight stick on and
// in use, a throttle axis, that mode, no online game (there the lever is the split lever) - with the
// GameCube port, the lever's place below the boost zone (0 at the back: the fighter's lowest speed,
// full brake; 1 at the top of that range: its normal speed) and whether it is in the boost zone
// (then the R trigger is held on the port, the game's own boost, and lever is 1). The fighters'
// speed step takes it (hle_game_glre64.cpp hle_FighterSpeed). Any thread.
bool speedLever(int& port, float& lever, bool& boost);

// What the player on each GameCube port is doing, told by the game's thread every frame
// (hle_game_glre64.cpp playModeFrame). In a gun Turret, an AT-ST (Walker) or a Cinematic the
// throttle lever sends nothing (no R / L, analog or click), so it cannot fire a turret's gun
// (playtest, December 8); elsewhere (Flying, Other) it acts as before. (The ImGui menu idles the
// ports by itself.) A stick button mapped to R or L still works.
// In a Turret the stick's left / right is its roll axis alone, a plain position stick like the
// GameCube's (the twist is not added). Other until the game says otherwise.
enum class PlayMode : int { Other = 0, Flying, Turret, Walker, Cinematic, Count };
void setPlayMode(int port, PlayMode mode);  // game thread
const char* playModeName(PlayMode mode);
// The flight stick aims for this port (0-based) now: it moved the port's main stick more lately
// than a controller's stick on the port did (any thread). A gun turret then takes it as a position,
// not through turret_aim_hold's held aim (hle_game_glre64.cpp hle_TurretAim).
bool drivesMainStick(int port);

// The settings changed (the menu, on its thread): the input thread takes them at its next poll.
void configure();

// For the menu's FLIGHT STICK page. Call with input::JoystickAccess held: while the page shows,
// the stick is open (and read) even with the feature off, so its axes can be seen moving.
struct Device {
    std::string name;
    bool gamepad = false;  // SDL takes it for a gamepad (Aurora plays it as a controller too)
};
struct View {
    std::vector<Device> devices;       // connected joysticks: flight sticks first, then gamepads
    std::string name;                  // the stick in use ("": none found)
    bool gamepad = false;              // it is a gamepad (picked on the page: read as a joystick)
    bool keptOff = false;              // a gamepad that is a flight stick (stickGamepad): only read here
    int axes = 0, buttons = 0, hats = 0;
    float axis[16] = {};               // -1..1 as SDL reads them (no invert or deadzone)
    unsigned long long pressed = 0;    // buttons down (bit n: button n)
    u8 hat = 0;                        // the first hat (SDL_HAT_*)
    // the mapping in effect (autos resolved for this stick), -1 none
    int pitch = -1, roll = -1, yaw = -1, throttle = -1, cX = -1, cY = -1;
    int buttonFor[32] = {};            // settings::HotasButton -> stick button (room for settings::kHotasButtonCount)
    // what the game gets from it: the main stick (-1..1, up positive), boost and brake (0..1)
    float outX = 0, outY = 0, boost = 0, brake = 0;
    float lever = -1;       // speed lever: the lever's place below the boost zone (0..1), -1 other modes
    float boostZone = 0.f;  // speed lever: the boost zone (0..0.5 of the travel)
};
bool view(View& out);  // only with input::JoystickAccess held

// Input profiles (the menu loads the one saved for a device that connects). With
// input::JoystickAccess held: pollDevices looks at the connected joysticks (once a second; the
// input thread does too); takeNewDevices gives those connected since the last call - first, after
// 3 s, all that were there at the start (initial) - and false when there are none.
bool takeFrameDumpPress();  // the stick's frame dump button went down since the last call (game thread)
bool takeRecenterPress();   // the stick's VR recenter button went down since the last call (game thread)
void pollDevices();
bool takeNewDevices(std::vector<Device>& fresh, bool& initial);
bool flightStickConnected();  // a joystick that is not a gamepad is connected (after pollDevices; input::JoystickAccess held)
// A gamepad (SDL joystick ID) that is a flight stick, only with the feature on (off: none, every
// gamepad is a controller as in 0.3.2): SDL's type for it is a flight stick or a throttle, or it
// is the device picked on the FLIGHT STICK page and SDL
// does not know it as an Xbox, PlayStation or Switch controller. Such a
// one is never a player's controller (input.cpp), and the menu and the hotkeys do not read it as
// a gamepad. As of the last device list (at most
// a second old); any thread.
bool stickGamepad(unsigned id);

}  // namespace rt::hotas
