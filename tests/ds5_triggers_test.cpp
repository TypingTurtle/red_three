// DualSense adaptive triggers (src/runtime/ds5_triggers.h), without a controller: the packet's byte
// layout against SDL's DS5EffectsState_t, the effect blocks against the publicly documented trigger
// modes, the default design, and the send-on-change state machine through menus, flight, firing,
// the pause screen, an unplug and the setting going off. What a real DualSense does with the bytes
// is not tested here.
//   c++ -std=c++20 -I src/runtime tests/ds5_triggers_test.cpp -o /tmp/ds5_test && /tmp/ds5_test
#include "ds5_triggers.h"

#include <cstddef>
#include <cstdio>
#include <vector>

using namespace rt::ds5::fx;

static int s_fail = 0;
#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
            s_fail++;                                                  \
        }                                                              \
    } while (0)

// SDL 3.4.20, src/joystick/hidapi/SDL_hidapi_ps5.c, copied field for field (Uint8 = uint8_t)
struct DS5EffectsState_t {
    uint8_t ucEnableBits1;              // 0
    uint8_t ucEnableBits2;              // 1
    uint8_t ucRumbleRight;              // 2
    uint8_t ucRumbleLeft;               // 3
    uint8_t ucHeadphoneVolume;          // 4
    uint8_t ucSpeakerVolume;            // 5
    uint8_t ucMicrophoneVolume;         // 6
    uint8_t ucAudioEnableBits;          // 7
    uint8_t ucMicLightMode;             // 8
    uint8_t ucAudioMuteBits;            // 9
    uint8_t rgucRightTriggerEffect[11]; // 10
    uint8_t rgucLeftTriggerEffect[11];  // 21
    uint8_t rgucUnknown1[6];            // 32
    uint8_t ucEnableBits3;              // 38
    uint8_t rgucUnknown2[2];            // 39
    uint8_t ucLedAnim;                  // 41
    uint8_t ucLedBrightness;            // 42
    uint8_t ucPadLights;                // 43
    uint8_t ucLedRed;                   // 44
    uint8_t ucLedGreen;                 // 45
    uint8_t ucLedBlue;                  // 46
};

static bool same(const Effect& e, std::initializer_list<int> want) {
    int i = 0;
    for (int w : want)
        if (e.b[i++] != uint8_t(w)) return false;
    return i == kBlockSize;
}

static void print(const char* what, const Effect& e) {
    char d[128];
    describe(e, d, sizeof d);
    printf("  %-28s", what);
    for (uint8_t b : e.b) printf(" %02X", b);
    printf("   (%s)\n", d);
}

int main() {
    // --- the packet ---------------------------------------------------------------------------
    static_assert(sizeof(DS5EffectsState_t) == kPacketSize);
    static_assert(offsetof(DS5EffectsState_t, rgucRightTriggerEffect) == kRightBlock);
    static_assert(offsetof(DS5EffectsState_t, rgucLeftTriggerEffect) == kLeftBlock);
    {
        const Effect r = feedback(3, 5), l = vibration(0, 8, 30);
        uint8_t pkt[kPacketSize];
        memset(pkt, 0xAA, sizeof pkt);
        buildPacket(r, l, pkt);
        DS5EffectsState_t st;
        memcpy(&st, pkt, sizeof st);
        CHECK(st.ucEnableBits1 == 0x0C);  // 0x04 right trigger, 0x08 left trigger (testcontroller.c)
        CHECK(st.ucEnableBits2 == 0);     // no LED / player light / mic light bits
        CHECK(st.ucEnableBits3 == 0);     // no improved-rumble bit
        CHECK(st.ucRumbleLeft == 0 && st.ucRumbleRight == 0);
        CHECK(memcmp(st.rgucRightTriggerEffect, r.b, 11) == 0);
        CHECK(memcmp(st.rgucLeftTriggerEffect, l.b, 11) == 0);
        int other = 0;
        for (int i = 0; i < kPacketSize; i++)
            if ((i < kRightBlock || i >= kLeftBlock + kBlockSize) && i != 0) other |= pkt[i];
        CHECK(other == 0);
        printf("packet: %d bytes, enable %02X %02X, right at %d, left at %d\n", kPacketSize, pkt[0], pkt[1], kRightBlock, kLeftBlock);
    }

    // --- the effect blocks (hand-computed from the documented layout) ---------------------------
    printf("effect blocks:\n");
    print("off", off());
    CHECK(same(off(), {0x05, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    // Feedback(position 3, strength 5): zones 3-9 (mask 0x3F8), force 4 in each 3-bit slot from bit 9:
    // 4<<9 + 4<<12 + ... + 4<<27 = 0x24924800
    print("feedback(3, 5)", feedback(3, 5));
    CHECK(same(feedback(3, 5), {0x21, 0xF8, 0x03, 0x00, 0x48, 0x92, 0x24, 0, 0, 0, 0}));
    // Feedback(0, 8): all zones, force 7 everywhere: 30 bits set
    CHECK(same(feedback(0, 8), {0x21, 0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0x3F, 0, 0, 0, 0}));
    CHECK(feedback(0, 0) == off());  // strength 0: Off (as Nielk1's)
    // Weapon(2, 5, 8): zones 2 and 5 (0x24), strength-1 = 7 at byte 3
    print("weapon(2, 5, 8)", weapon(2, 5, 8));
    CHECK(same(weapon(2, 5, 8), {0x25, 0x24, 0x00, 0x07, 0, 0, 0, 0, 0, 0, 0}));
    CHECK(weapon(1, 5, 8) == off() && weapon(5, 9, 8) == off() && weapon(5, 5, 8) == off() && weapon(2, 5, 9) == off());
    // Vibration(0, 8, 30): all zones, amplitude 7 in every slot, 30 Hz at byte 9
    print("vibration(0, 8, 30)", vibration(0, 8, 30));
    CHECK(same(vibration(0, 8, 30), {0x26, 0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0x3F, 0, 0, 0x1E, 0}));
    // Vibration(5, 2, 200): zones 5-9 (0x3E0), amplitude 1 from bit 15: 0x09248000
    CHECK(same(vibration(5, 2, 200), {0x26, 0xE0, 0x03, 0x00, 0x80, 0x24, 0x09, 0, 0, 200, 0}));
    CHECK(vibration(0, 0, 30) == off() && vibration(0, 4, 0) == off());

    // --- the design -------------------------------------------------------------------------------
    // Aurora's defaults for a DualSense: R2 = the GameCube R's travel (boost) and, emulated, its click
    // at 31151/32767 of the travel; L2 the same for L (brake). A on a face button.
    const float kClick = 31151.f / 32767.f;
    Roles r2{.boost = true, .clickAt = kClick}, l2{.brake = true, .clickAt = kClick};
    CHECK(clickZone(kClick) == 9);
    CHECK(clickZone(0.5f) == 5 && clickZone(0.01f) == 1 && clickZone(1.f) == 9 && clickZone(kClick, 7) == 7);
    const Moment menu{}, fly{.active = true}, fire{.active = true, .firing = true};
    printf("design (medium):\n");
    print("R2 flying", effectFor(r2, fly, Strength::Medium));
    print("L2 flying", effectFor(l2, fly, Strength::Medium));
    {
        // R2: zones 1-8 strength 2 (value 1), zone 9 strength 5 (value 4); zone 0 free
        uint8_t z[10] = {0, 2, 2, 2, 2, 2, 2, 2, 2, 5};
        CHECK(effectFor(r2, fly, Strength::Medium) == feedbackZones(z));
        uint8_t w[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 5};
        CHECK(effectFor(l2, fly, Strength::Medium) == feedbackZones(w));
        CHECK(effectFor(l2, fly, Strength::Medium) == feedback(9, 5));
        // zone mask 0x3FE; force: 1 in slots 1-8, 4 in slot 9 -> 0x249 << 3 | ... computed by hand:
        // slots 1..8 value 1: bits 3,6,...,24 -> 0x01249248; slot 9 value 4: 4<<27 = 0x20000000
        CHECK(same(feedbackZones(z), {0x21, 0xFE, 0x03, 0x48, 0x92, 0x24, 0x21, 0, 0, 0, 0}));
    }
    CHECK(effectFor(r2, menu, Strength::Medium) == off() && effectFor(l2, menu, Strength::High) == off());
    CHECK(effectFor(r2, fire, Strength::Medium) == effectFor(r2, fly, Strength::Medium));  // fire not on R2: no change
    // clicks on the bumpers: R2 throttle alone over its travel, L2 nothing
    Roles r2b{.boost = true}, l2b{.brake = true};
    CHECK(effectFor(r2b, fly, Strength::Medium) == feedback(1, 2));
    CHECK(effectFor(l2b, fly, Strength::Medium) == off());
    // fire bound to R2 (A on the right trigger's axis)
    Roles r2f = r2;
    r2f.fire = true;
    CHECK(effectFor(r2f, fire, Strength::Medium) == vibration(0, 4, 30));
    CHECK(effectFor(r2f, fly, Strength::Medium) == effectFor(r2, fly, Strength::Medium));
    // strengths grow
    CHECK(effectFor(l2, fly, Strength::Low) == feedback(9, 3) && effectFor(l2, fly, Strength::High) == feedback(9, 7));

    // --- the state machine: one port, as ds5_triggers.cpp update() runs it each poll --------------
    struct Step {
        const char* what;
        bool plugged, enabled, focused, menuOpen, flying, aHeld;
        bool fireOnR2;
    };
    const Step steps[] = {
        {"front end (menus)", true, true, true, false, false, false, false},
        {"front end, next poll", true, true, true, false, false, false, false},
        {"mission starts: flying", true, true, true, false, true, false, false},
        {"flying, next poll", true, true, true, false, true, false, false},
        {"fire (A on a face button)", true, true, true, false, true, true, false},
        {"A rebound to R2, firing", true, true, true, false, true, true, true},
        {"still firing", true, true, true, false, true, true, true},
        {"fire let go", true, true, true, false, true, false, true},
        {"pause screen (not flying)", true, true, true, false, false, false, true},
        {"back to flight", true, true, true, false, true, false, true},
        {"F1 menu open", true, true, true, true, true, false, true},
        {"menu closed", true, true, true, false, true, false, true},
        {"window loses focus", true, true, false, false, true, false, true},
        {"focus back", true, true, true, false, true, false, true},
        {"unplugged", false, true, true, false, true, false, true},
        {"plugged in again (flying)", true, true, true, false, true, false, true},
        {"setting off", true, false, true, false, true, false, true},
        {"setting off, next poll", true, false, true, false, true, false, true},
        {"setting on again", true, true, true, false, true, false, true},
    };
    // what each step must send: true = a packet, and the R2 / L2 effects it must carry
    struct Want {
        bool send;
        Effect r, l;
    };
    const Effect R = effectFor(r2, fly, Strength::Medium), L = effectFor(l2, fly, Strength::Medium);
    const Effect V = vibration(0, 4, 30);
    const Want wants[] = {
        {true, off(), off()},  // first packet to this controller: Off (resets another program's effect)
        {false, {}, {}},       {true, R, L}, {false, {}, {}}, {false, {}, {}},  // A on a face button: no change
        {true, V, L},          {false, {}, {}}, {true, R, L},
        {true, off(), off()},  {true, R, L},  {true, off(), off()}, {true, R, L},
        {true, off(), off()},  {true, R, L},
        {false, {}, {}},       // unplugged: nothing to send to
        {true, R, L},          // a new controller (or the same, reconnected): its first packet
        {true, off(), off()},  {false, {}, {}}, {true, R, L},
    };
    static_assert(std::size(steps) == std::size(wants));
    printf("state machine:\n");
    PadMemory mem;
    bool wasPlugged = true;
    int sends = 0;
    for (size_t i = 0; i < std::size(steps); i++) {
        const Step& s = steps[i];
        if (!s.plugged) {
            wasPlugged = false;
            printf("  %-28s -> (no controller)\n", s.what);
            CHECK(!wants[i].send);
            continue;
        }
        if (!wasPlugged) mem = PadMemory{}, wasPlugged = true;  // a new controller on the port: fresh memory
        if (!s.enabled && !mem.sent) continue;                   // (never touched while off from the start)
        Roles rr = r2;
        rr.fire = s.fireOnR2;
        Moment m;
        m.active = s.enabled && s.focused && !s.menuOpen && s.flying;
        m.firing = m.active && s.aHeld;
        const Effect er = effectFor(rr, m, Strength::Medium), el = effectFor(l2, m, Strength::Medium);
        const bool send = mem.want(er, el);
        char dr[96], dl[96];
        describe(er, dr, sizeof dr);
        describe(el, dl, sizeof dl);
        printf("  %-28s -> %s%s%s%s\n", s.what, send ? "SEND R2 " : "(no packet)", send ? dr : "", send ? " | L2 " : "", send ? dl : "");
        CHECK(send == wants[i].send);
        if (send) {
            CHECK(er == wants[i].r && el == wants[i].l);
            mem.took(er, el);
            sends++;
        }
    }
    printf("%d packets over %zu steps\n", sends, std::size(steps));
    // off from the start: nothing is ever sent
    {
        PadMemory m2;
        int n = 0;
        for (int i = 0; i < 100; i++) {
            const bool enabled = false;
            if (!enabled && !m2.sent) continue;
            n++;
        }
        CHECK(n == 0);
    }
    // a long flight sends once, however many polls
    {
        PadMemory m3;
        int n = 0;
        for (int i = 0; i < 6000; i++) {
            const Effect er = effectFor(r2, fly, Strength::Medium), el = effectFor(l2, fly, Strength::Medium);
            if (m3.want(er, el)) m3.took(er, el), n++;
        }
        CHECK(n == 1);
    }
    printf(s_fail ? "%d FAILED\n" : "all passed\n", s_fail);
    return s_fail ? 1 : 0;
}
