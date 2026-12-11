// DualSense adaptive triggers (ds5_triggers.cpp): the L2 / R2 motors of a PS5 DualSense (and
// DualSense Edge) give each player a feel for the GameCube trigger the game reads. Settings
// adaptive_triggers (on / off) and adaptive_trigger_strength (low / medium / high); R2_DS5_LOG=1 logs
// every change sent (tag "ds5").
//
// This header has two parts. The first (namespace rt::ds5::fx) is plain C++ with no SDL or Aurora:
// the effect blocks, the output packet and the policy that turns a player's state into an effect for
// each trigger, so tests/ds5_triggers_test.cpp can check the bytes and the state machine on a machine
// without a controller. The second is the runtime's interface (ds5_triggers.cpp).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace rt::ds5 {

namespace fx {

// --- The packet ---------------------------------------------------------------------------------
// SDL_SendGamepadEffect hands a DualSense's HIDAPI driver the body of the output report, which it
// wraps (report id, Bluetooth header and CRC) and queues on its rumble thread. The body is SDL's
// DS5EffectsState_t (src/joystick/hidapi/SDL_hidapi_ps5.c, SDL 3.4.20, the version the build
// uses): 47 bytes, byte 0 ucEnableBits1, byte 1 ucEnableBits2, the right trigger's 11-byte effect
// at 10 and the left trigger's at 21. Bit 0x04 of ucEnableBits1 says "take the right trigger's
// block", 0x08 the left's (SDL's own test program, test/testcontroller.c CyclePS5TriggerEffect,
// sends exactly such a packet). Everything else is left 0: no rumble bits (0x01 / 0x02 of byte 0,
// 0x04 of byte 38) and no light bits (byte 1), so the controller keeps the rumble, lightbar and
// player lights SDL last gave it. SDL's own packets (rumble, LEDs) never set 0x04 / 0x08, so they
// leave our trigger effects alone.
inline constexpr int kPacketSize = 47;
inline constexpr int kRightBlock = 10, kLeftBlock = 21, kBlockSize = 11;
inline constexpr uint8_t kEnableRightTrigger = 0x04, kEnableLeftTrigger = 0x08;

// One trigger's effect: a mode byte and ten parameters. The modes are the firmware's "official"
// ones as Sony's own library writes them, documented publicly by John "Nielk1" Klein
// (ExtendInput.DataTools.DualSense.TriggerEffectGenerator, MIT, gist 6d54cc2c00d2201ccb8c2720ad7538db)
// and used by dualsensectl: Off 0x05, Feedback 0x21, Weapon 0x25, Vibration 0x26. The trigger's
// travel is 10 zones (0 at rest, 9 at the end).
struct Effect {
    uint8_t b[kBlockSize] = {0x05};  // (Off)
    bool operator==(const Effect& o) const { return memcmp(b, o.b, sizeof b) == 0; }
    bool operator!=(const Effect& o) const { return !(*this == o); }
};
inline constexpr uint8_t kModeOff = 0x05, kModeFeedback = 0x21, kModeWeapon = 0x25, kModeVibration = 0x26;

inline Effect off() { return Effect{}; }

// Resistance per zone (strength 0 = none there, 1-8): Feedback 0x21 with a 10-bit mask of the zones
// that resist (bytes 1-2, little endian) and 3 bits of force (strength - 1) per zone (bytes 3-6,
// little endian, zone i at bit 3i). One strength from a position to the end is Nielk1's Feedback();
// different strengths per zone his MultiplePositionFeedback(); the same bytes. All zones 0: Off.
inline Effect feedbackZones(const uint8_t strength[10]) {
    uint32_t active = 0, force = 0;
    for (int i = 0; i < 10; i++)
        if (strength[i] > 0) {
            const uint32_t s = strength[i] > 8 ? 8u : strength[i];
            active |= 1u << i;
            force |= (s - 1u) << (3 * i);
        }
    if (!active) return off();
    Effect e;
    e.b[0] = kModeFeedback;
    e.b[1] = uint8_t(active), e.b[2] = uint8_t(active >> 8);
    e.b[3] = uint8_t(force), e.b[4] = uint8_t(force >> 8), e.b[5] = uint8_t(force >> 16), e.b[6] = uint8_t(force >> 24);
    return e;
}
inline Effect feedback(int position, int strength) {  // one strength from position (0-9) to the end
    uint8_t s[10] = {};
    for (int i = position < 0 ? 0 : position; i < 10; i++) s[i] = uint8_t(strength < 0 ? 0 : strength);
    return feedbackZones(s);
}

// A gun's trigger: resistance from start (2-7) that gives way at end (start+1 - 8), strength 1-8.
// Weapon 0x25: the two zones' bits (bytes 1-2), strength - 1 at byte 3. (Not used by the default
// design: its break can sit no further than zone 8, short of the GameCube click at 95% of the
// travel; kept, and tested, for a later choice.) Out of range: Off, as Nielk1's returns false.
inline Effect weapon(int start, int end, int strength) {
    if (start < 2 || start > 7 || end > 8 || end <= start || strength < 1 || strength > 8) return off();
    const uint32_t zones = (1u << start) | (1u << end);
    Effect e;
    e.b[0] = kModeWeapon;
    e.b[1] = uint8_t(zones), e.b[2] = uint8_t(zones >> 8);
    e.b[3] = uint8_t(strength - 1);
    return e;
}

// The trigger shakes from position (0-9) on: amplitude 1-8 (3 bits per zone, as Feedback's force),
// frequency in Hz (1-255) at byte 9. Vibration 0x26.
inline Effect vibration(int position, int amplitude, int frequency) {
    if (position < 0 || position > 9 || amplitude < 1 || amplitude > 8 || frequency < 1 || frequency > 255) return off();
    uint32_t active = 0, amp = 0;
    for (int i = position; i < 10; i++) {
        active |= 1u << i;
        amp |= uint32_t(amplitude - 1) << (3 * i);
    }
    Effect e;
    e.b[0] = kModeVibration;
    e.b[1] = uint8_t(active), e.b[2] = uint8_t(active >> 8);
    e.b[3] = uint8_t(amp), e.b[4] = uint8_t(amp >> 8), e.b[5] = uint8_t(amp >> 16), e.b[6] = uint8_t(amp >> 24);
    e.b[9] = uint8_t(frequency);
    return e;
}

// The packet for both triggers (both enable bits: a packet always states both, so when SDL's queue
// merges two of ours - it replaces a pending packet whose two enable bytes are the same - nothing
// of the first is lost).
inline void buildPacket(const Effect& right, const Effect& left, uint8_t out[kPacketSize]) {
    memset(out, 0, kPacketSize);
    out[0] = kEnableRightTrigger | kEnableLeftTrigger;
    memcpy(out + kRightBlock, right.b, kBlockSize);
    memcpy(out + kLeftBlock, left.b, kBlockSize);
}

// --- The design -----------------------------------------------------------------------------------
enum class Strength : int { Low = 0, Medium, High, Count };

// What one physical trigger (L2 or R2) does on its player's port, from the port's resolved bindings
// (ds5_triggers.cpp triggerRoles): it carries the analog boost (the GameCube R's travel: the
// throttle), the analog brake (L's), the digital click (the GameCube trigger's click: full boost /
// full brake) at clickAt of its travel (0: the click is elsewhere, e.g. on the bumpers), or fire (A).
struct Roles {
    bool boost = false, brake = false, fire = false;
    float clickAt = 0.f;
    bool operator==(const Roles& o) const {
        return boost == o.boost && brake == o.brake && fire == o.fire && clickAt == o.clickAt;
    }
};

// The player's moment: flying a fighter in a mission (not a menu, the pause screen, a cutscene, on
// foot, a turret or a walker), the window has the focus, and fire (A) held.
struct Moment {
    bool active = false;  // flying, and nothing above it (menu, pause, cutscene, focus): else neutral
    bool firing = false;
};

// The numbers per strength: the throttle's light resistance over its travel, the wall at the click,
// and the fire trigger's shake (amplitude; frequency fixed).
struct Levels {
    int throttle, wall, fireAmp;
};
inline Levels levels(Strength s) {
    switch (s) {
    case Strength::Low: return {1, 3, 2};
    case Strength::High: return {3, 7, 6};
    default: return {2, 5, 4};
    }
}
inline constexpr int kFireHz = 30;

// The zone where the click sits: the zone that holds clickAt (Aurora's default 95% is zone 9).
// zoneOverride (R2_DS5_ZONE=1-9) moves it for tuning on the real controller.
inline int clickZone(float clickAt, int zoneOverride = 0) {
    if (zoneOverride >= 1 && zoneOverride <= 9) return zoneOverride;
    int z = int(clickAt * 10.f);
    return z < 1 ? 1 : z > 9 ? 9 : z;
}

// One trigger's effect. Neutral (Off) unless the player is active. A trigger that fires (A on it)
// shakes while fire is held. Otherwise: the boost trigger resists lightly from zone 1 up to the
// click; the click's trigger (boost or brake) has a firmer wall from the click's zone to the end, so
// the analog travel and the full press feel different, as on a GameCube trigger. Nothing on it: Off.
inline Effect effectFor(const Roles& r, const Moment& m, Strength s, int zoneOverride = 0) {
    if (!m.active) return off();
    const Levels l = levels(s);
    if (r.fire && m.firing) return vibration(0, l.fireAmp, kFireHz);
    uint8_t z[10] = {};
    const bool click = r.clickAt > 0.f && (r.boost || r.brake);
    const int cz = click ? clickZone(r.clickAt, zoneOverride) : 10;
    if (r.boost)
        for (int i = 1; i < cz && i < 10; i++) z[i] = uint8_t(l.throttle);
    if (click)
        for (int i = cz; i < 10; i++) z[i] = uint8_t(l.wall);
    return feedbackZones(z);
}

// One controller's last packet: a new one goes out only when an effect differs (or nothing was sent
// to this controller yet: the first is sent whatever it is, so a controller that comes with an
// effect another program left gets ours, Off included).
struct PadMemory {
    bool sent = false;
    Effect right, left;
    // the packet to send now, if any (false: the controller already has these)
    bool want(const Effect& r, const Effect& l) const { return !sent || r != right || l != left; }
    void took(const Effect& r, const Effect& l) {
        sent = true;
        right = r, left = l;
    }
};

// A short text for the log: "off", "feedback z1-8:2 z9:5", "vibration a4 30Hz", "weapon 7-8 s5"
inline void describe(const Effect& e, char* out, int size) {
    if (size <= 0) return;
    out[0] = 0;
    int n = 0;
    // (each piece written where the last one ended; the text is cut at size)
    auto at = [&]() { return out + n; };
    auto room = [&]() { return size_t(size - n); };
    auto moved = [&](int k) { n = k < 0 ? n : (n + k >= size ? size - 1 : n + k); };
    const uint32_t mask = uint32_t(e.b[1]) | uint32_t(e.b[2]) << 8;
    const uint32_t v = uint32_t(e.b[3]) | uint32_t(e.b[4]) << 8 | uint32_t(e.b[5]) << 16 | uint32_t(e.b[6]) << 24;
    switch (e.b[0]) {
    case kModeOff: moved(snprintf(at(), room(), "off")); break;
    case kModeFeedback: {
        moved(snprintf(at(), room(), "feedback"));
        int i = 0;
        while (i < 10) {
            if (!(mask >> i & 1)) {
                i++;
                continue;
            }
            const uint32_t s = (v >> (3 * i) & 7) + 1;
            int j = i;
            while (j + 1 < 10 && (mask >> (j + 1) & 1) && (v >> (3 * (j + 1)) & 7) + 1 == s) j++;
            if (j > i) moved(snprintf(at(), room(), " z%d-%d:%u", i, j, s));
            else moved(snprintf(at(), room(), " z%d:%u", i, s));
            i = j + 1;
        }
        break;
    }
    case kModeVibration: {
        int from = 0;
        while (from < 10 && !(mask >> from & 1)) from++;
        moved(snprintf(at(), room(), "vibration from z%d a%u %uHz", from, (v >> (3 * from) & 7) + 1, unsigned(e.b[9])));
        break;
    }
    case kModeWeapon: {
        int a = -1, b = -1;
        for (int i = 0; i < 10; i++)
            if (mask >> i & 1) (a < 0 ? a : b) = i;
        moved(snprintf(at(), room(), "weapon %d-%d s%u", a, b, unsigned(e.b[3]) + 1));
        break;
    }
    default: moved(snprintf(at(), room(), "mode %02X", unsigned(e.b[0]))); break;
    }
}

}  // namespace fx

// --- The runtime's side (ds5_triggers.cpp) ------------------------------------------------------
// From the game's thread every frame (hle_game_glre64.cpp ds5Frame): whether the player on the
// game's port (0-based) flies a fighter in play right now (not a cutscene).
void setFlying(int port, bool flying);
// From input::poll after the game's pads are filled, with input::JoystickAccess held: sends what
// changed to each player's DualSense (desktop only; nothing on Android).
void update();
// A player's controller is a DualSense now (as of the last update): the menu shows its rows.
bool anyConnected();
// The program ends (main.cpp quit): every DualSense that has an effect from us gets Off, and the
// packets get a moment to go out (SDL sends them from its own thread).
void shutdown();
// A restart that could not start the new instance (main.cpp restartGame returns): the program goes
// on, so the triggers work again (shutdown had stopped them; the next update sends what is due).
void reopen();

}  // namespace rt::ds5
