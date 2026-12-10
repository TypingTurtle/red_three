// The flight stick's turret aims (src/runtime/stick_hold.h): first Stay, then Follow, checked on a
// simulated spring stick at 60 frames a second: grabbed and pushed, held still (with a shaking hand),
// moved, let go (the spring brings it back in a few frames, with a small overshoot), grabbed again,
// pushed across the center, pushed to the end of the gun's reach. Also the game's smoothed array
// (+0x50: follows the stick with a lag) and the inverted one (+0x68: the sign flipped) as
// hle_TurretAim gives each its own Axis. Prints one line per check; exits 1 on a failed check.
// Usage: tools/stick_hold_test/run.sh
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "stick_hold.h"

using rt::stickhold::Axis;
using rt::stickhold::Follow;

static int s_failed = 0;
static void check(bool ok, const char* what, double got) {
    printf("%s  %-72s %+.4f\n", ok ? "ok  " : "FAIL", what, got);
    if (!ok) s_failed++;
}
static bool near(double a, double b, double tol = 0.005) { return std::fabs(a - b) <= tol; }

// A stick sequence: the hand moves it linearly to `to` over `frames` frames (frames 0: jump).
struct Seq {
    std::vector<float> v;
    float at = 0.f;
    Seq& go(float to, int frames) {
        for (int i = 1; i <= frames; i++) v.push_back(at + (to - at) * float(i) / float(frames));
        at = to;
        return *this;
    }
    Seq& hold(int frames, float shake = 0.f) {  // held still; shake: a hand's tremor (+-)
        for (int i = 0; i < frames; i++) v.push_back(at + shake * std::sin(float(v.size()) * 2.1f) * ((i * 7919) % 3 ? 1.f : -0.6f));
        return *this;
    }
    // let go: the spring brings the stick back to the center in 4 frames, overshooting a little
    // (inside the deadzone, so the game sees 0 there), then at rest
    Seq& release() {
        const float from = at;
        for (float k : {0.55f, 0.2f, 0.04f, -0.01f, 0.f}) v.push_back(from * k);
        at = 0.f;
        return *this;
    }
    // a spring that overshoots past the deadzone (the game sees the other side for two frames)
    Seq& releaseOvershoot() {
        const float from = at;
        for (float k : {0.6f, 0.25f, 0.05f, -0.1f, -0.05f, 0.f}) v.push_back(from * k);
        at = 0.f;
        return *this;
    }
    Seq& wobble(int frames, float amp, float hz) {  // small corrections around where it is
        const float c = at;
        for (int i = 1; i <= frames; i++) v.push_back(c + amp * std::sin(6.2831853f * hz * float(i) / 60.f));
        at = v.back();
        return *this;
    }
};

// Run a sequence through an Axis; returns the aims a frame at a time.
static std::vector<float> run(Axis& a, const std::vector<float>& s) {
    std::vector<float> out;
    for (float x : s) out.push_back(a.step(x));
    return out;
}
static std::vector<float> runF(Follow& a, const std::vector<float>& s, float dt = 1.f / 60.f) {
    std::vector<float> out;
    for (float x : s) out.push_back(a.step(x, dt));
    return out;
}
static float maxStep(const std::vector<float>& aims, size_t from, size_t to) {
    float m = 0.f;
    for (size_t i = from + 1; i < to && i < aims.size(); i++) m = std::max(m, std::fabs(aims[i] - aims[i - 1]));
    return m;
}

int main() {
    // 1. Grab, push 30% right over 10 frames, hold 2 s with a tremor, let go, wait 2 s.
    {
        Axis a;
        Seq q;
        q.hold(30).go(0.3f, 10);
        const size_t held = q.v.size();
        q.hold(120, 0.004f);
        const size_t let = q.v.size();
        q.release().hold(120);
        const auto aim = run(a, q.v);
        check(near(aim[held - 1], 0.3f), "pushed 30% from the center: the aim is at 30% of the reach", aim[held - 1]);
        float lo = 1.f, hi = -1.f;
        for (size_t i = held; i < let; i++) lo = std::min(lo, aim[i]), hi = std::max(hi, aim[i]);
        check(hi - lo <= 0.005f, "held still 2 s with a 0.4% tremor: the aim moves no more than the tremor (no creep)", hi - lo);
        check(near(aim[let - 1], aim[let + 10]) && near(aim.back(), aim[let - 1], 1e-6),
              "let go (the spring brings it back): the aim stays where it was", aim.back() - aim[let - 1]);
        check(maxStep(aim, let - 1, aim.size()) < 1e-6f, "while the stick springs back: not one step of the aim (no snap)",
              maxStep(aim, let - 1, aim.size()));
    }
    // 2. Re-grab: from the 30% left behind, push 20% right again: 50%; let go: stays 50%.
    {
        Axis a;
        Seq q;
        q.go(0.3f, 8).hold(20).release().hold(30).go(0.2f, 8).hold(20);
        const size_t let = q.v.size();
        q.release().hold(60);
        const auto aim = run(a, q.v);
        check(near(aim[let - 1], 0.5f), "grabbed again, pushed 20% more: 30% + 20% = 50%", aim[let - 1]);
        check(near(aim.back(), 0.5f), "let go again: stays at 50%", aim.back());
        check(maxStep(aim, 0, aim.size()) <= 0.3f / 8.f + 0.002f, "every frame's step is no more than the stick's own step", maxStep(aim, 0, aim.size()));
    }
    // 3. Moved while held: the aim follows the stick out, frame for frame (position-like while pushing).
    {
        Axis a;
        Seq q;
        q.go(0.1f, 5).hold(10).go(0.4f, 15).hold(10).go(0.6f, 5).hold(30);
        const auto aim = run(a, q.v);
        bool follows = true;
        for (size_t i = 0; i < q.v.size(); i++) follows = follows && near(aim[i], q.v[i] > 0.02f ? q.v[i] : aim[i], 0.002);
        check(follows, "pushed out in steps from the center: the aim equals the stick at every frame", aim.back());
    }
    // 4. Eased back toward the center by hand, then out again: easing back does not move the gun; out
    //    again moves it once the stick has passed kBacklash.
    {
        Axis a;
        Seq q;
        q.go(0.5f, 10).hold(10);
        const size_t top = q.v.size();
        q.go(0.3f, 10).hold(10);
        const size_t eased = q.v.size();
        q.go(0.45f, 10).hold(10);
        const auto aim = run(a, q.v);
        check(near(aim[eased - 1], aim[top - 1], 1e-6), "eased back from 50% to 30%: the aim stays at 50%", aim[eased - 1]);
        check(near(aim.back(), 0.5f + (0.45f - 0.3f - rt::stickhold::kBacklash)),
              "out again to 45%: the aim moves by 15% less the 3% backlash", aim.back());
    }
    // 5. Across the center: from 40% right straight to 25% left (no rest between): the push left moves
    //    the gun 25% left of where it was.
    {
        Axis a;
        Seq q;
        q.go(0.4f, 10).hold(10).go(-0.25f, 6).hold(20);
        const auto aim = run(a, q.v);
        check(near(aim.back(), 0.15f), "40% right, then across to 25% left: 0.40 - 0.25 = 0.15", aim.back());
    }
    // 6. The ends: pushing past the gun's reach clamps; a push back moves it at once.
    {
        Axis a;
        Seq q;
        q.go(1.f, 10).release().go(0.8f, 10).release();
        const size_t end = q.v.size();
        q.go(-0.3f, 6).hold(5);
        const auto aim = run(a, q.v);
        check(near(aim[end - 1], 1.f), "full right, let go, 80% right again: held at the end of the reach (1.0)", aim[end - 1]);
        check(near(aim.back(), 0.7f), "then 30% left: 0.7 at once (nothing lost at the end)", aim.back());
    }
    // 7. A slow, gentle let-go (the hand rides the stick back over a second): the aim stays.
    {
        Axis a;
        Seq q;
        q.go(0.35f, 10).hold(10).go(0.f, 60).hold(30);
        const auto aim = run(a, q.v);
        check(near(aim.back(), 0.35f), "a slow ride back to the center: the aim stays at 35%", aim.back());
    }
    // 8. The game's smoothed array (+0x50) and the inverted one (+0x68), each through its own Axis as
    //    hle_TurretAim does: the same aim in the end (the inverted one with its sign).
    {
        Axis raw, smooth, inv;
        Seq q;
        q.go(0.4f, 8).hold(40).release().hold(60);
        float sm = 0.f, r = 0.f, s = 0.f, n = 0.f;
        for (float x : q.v) {
            sm += (x - sm) * 0.35f;  // (a lag of a few frames)
            r = raw.step(x), s = smooth.step(sm), n = inv.step(-x);
        }
        check(near(r, 0.4f) && near(s, 0.4f, 0.01) && near(n, -0.4f), "smoothed and inverted arrays end at the same aim (0.40, -0.40)", s);
    }
    // 9. At rest from the start (the deadzone gives 0): nothing moves; NaN from a bad read is ignored.
    {
        Axis a;
        float x = 0.f;
        for (int i = 0; i < 100; i++) x = a.step(i % 2 ? 0.01f : -0.01f);
        x = a.step(NAN);
        check(x == 0.f, "inside the rest band (+-1%) and a NaN: the aim stays at the center", x);
    }
    // 10. Stay, the review's case: deliberate +-5% corrections at 1 Hz around 50% for 4 s ratchet outward.
    {
        Axis a;
        Seq q;
        q.go(0.5f, 10).wobble(240, 0.05f, 1.f);
        const auto aim = run(a, q.v);
        check(aim.back() > 0.7f, "stay: +-5% corrections at 1 Hz for 4 s creep the gun outward (known cost of stay)", aim.back());
    }

    printf("-- follow --\n");
    // F1. Grab, push 30%, hold 2 s with a tremor, let go by the spring, wait 2 s.
    {
        Follow a;
        Seq q;
        q.hold(30).go(0.3f, 10);
        const size_t held = q.v.size();
        q.hold(120, 0.004f);
        const size_t let = q.v.size();
        q.release().hold(120);
        const auto aim = runF(a, q.v);
        check(near(aim[held - 1], 0.3f), "follow: pushed 30% from the center: the aim is at 30% (as the game's own)", aim[held - 1]);
        float lo = 1.f, hi = -1.f;
        for (size_t i = held; i < let; i++) lo = std::min(lo, aim[i]), hi = std::max(hi, aim[i]);
        check(hi - lo <= 0.009f, "follow: held still with a 0.4% tremor: the aim stays within the tremor", hi - lo);
        check(near(aim.back(), aim[let - 1], 1e-6), "follow: let go by the spring: the aim stays where it was", aim.back() - aim[let - 1]);
        check(maxStep(aim, let - 1, aim.size()) < 1e-6f, "follow: while the spring returns: not one step of the aim (no dip, no snap)",
              maxStep(aim, let - 1, aim.size()));
    }
    // F2. Overshooting spring (past the deadzone for two frames): the aim stays.
    {
        Follow a;
        Seq q;
        q.go(0.4f, 10).hold(20);
        const size_t let = q.v.size();
        q.releaseOvershoot().hold(60);
        const auto aim = runF(a, q.v);
        check(std::fabs(aim.back() - aim[let - 1]) <= 0.01f, "follow: a spring that overshoots past the deadzone: the aim stays (within 1%)",
              aim.back() - aim[let - 1]);
        check(maxStep(aim, let - 1, aim.size()) <= 0.01f, "follow: and no visible step meanwhile", maxStep(aim, let - 1, aim.size()));
    }
    // F3. Re-grab from the kept aim: 0.3 + 0.2 = 0.5; eased back slowly by hand (1 s) to the center: back to 0.3.
    {
        Follow a;
        Seq q;
        q.go(0.3f, 8).hold(20).release().hold(30).go(0.2f, 8).hold(20);
        const size_t top = q.v.size();
        q.go(0.f, 60).hold(30);
        const auto aim = runF(a, q.v);
        check(near(aim[top - 1], 0.5f), "follow: grabbed again from the kept 30%, pushed 20%: 0.50", aim[top - 1]);
        check(near(aim.back(), 0.3f, 0.01), "follow: eased back by hand over 1 s: the gun comes back to where the push began (0.30)", aim.back());
        check(maxStep(aim, top - 1, aim.size()) <= rt::stickhold::kRest + 0.2f / 60.f + 0.001f,
              "follow: easing back moves the gun smoothly (steps no bigger than the hand's + the 2% rest band)",
              maxStep(aim, top - 1, aim.size()));
    }
    // F4. The review's case: +-5% corrections at 1 Hz around 50% for 4 s: the gun follows the stick exactly.
    {
        Follow a;
        Seq q;
        q.go(0.5f, 10).wobble(240, 0.05f, 1.f);
        const auto aim = runF(a, q.v);
        float worst = 0.f;
        for (size_t i = 0; i < q.v.size(); i++) worst = std::max(worst, std::fabs(aim[i] - q.v[i]));
        check(worst < 1e-5f, "follow: +-5% corrections at 1 Hz for 4 s: the aim equals the stick every frame (no creep)", worst);
        Follow b;
        Seq r;
        r.go(0.5f, 10).wobble(240, 0.05f, 4.f);
        const auto aim2 = runF(b, r.v);
        worst = 0.f;
        for (size_t i = 0; i < r.v.size(); i++) worst = std::max(worst, std::fabs(aim2[i] - r.v[i]));
        check(worst < 1e-5f, "follow: quick +-5% corrections at 4 Hz: still the stick exactly", worst);
    }
    // F5. A flick back by hand that stops short of the center: frozen during the flick, then carries on
    //     from there with no jump; easing on back moves the gun back by as much.
    {
        Follow a;
        Seq q;
        q.go(0.5f, 10).hold(10);
        const size_t top = q.v.size();
        q.go(0.25f, 2).hold(20);
        const size_t stopped = q.v.size();
        q.go(0.15f, 30).hold(10);
        const auto aim = runF(a, q.v);
        check(near(aim[stopped - 1], aim[top - 1], 1e-6), "follow: a flick back from 50% to 25% in 2 frames that stops: the gun stays at 0.50", aim[stopped - 1]);
        check(maxStep(aim, 0, aim.size()) <= 0.5f / 10.f + 0.002f, "follow: no jump when it carries on", maxStep(aim, 0, aim.size()));
        check(near(aim.back(), 0.4f), "follow: then eased 10% further back: 0.40", aim.back());
    }
    // F6. A pause: the turret function not called (nothing changes), or called with the stick let go and
    //     a zero frame time: the aim is kept. The reset rule (Seat) does not look at gaps.
    {
        Follow a;
        Seq q;
        q.go(0.35f, 10).hold(10).release().hold(10);
        auto aim = runF(a, q.v);
        const float kept = aim.back();
        float x = kept;
        for (int i = 0; i < 600; i++) x = a.step(0.f, 0.f);
        check(near(x, kept, 1e-6) && near(kept, 0.35f), "follow: 10 s paused (stick let go, frame time 0): the aim is kept (0.35)", x);
        rt::stickhold::Seat s0{0x80001000u, 12u, 7u, 1}, same = s0;
        rt::stickhold::Seat gun = s0, lvl = s0, flew = s0, mode = s0;
        gun.gun = 0x80002000u, lvl.level = 13u, flew.otherSeat = 9000u, mode.mode = 2;
        check(s0 == same && !(s0 == gun) && !(s0 == lvl) && !(s0 == flew) && !(s0 == mode),
              "seat: kept through a pause; reset on another gun, level, a flight / AT-ST since, another mode", 0);
    }
    // F7. At the end of the reach: kept 0.5, pushed 80% (the gun at 1.0), eased back to 60%: the gun comes
    //     back at once (0.8), no dead travel.
    {
        Follow a;
        Seq q;
        q.go(0.5f, 10).hold(5).release().hold(10).go(0.8f, 10).hold(5);
        const size_t full = q.v.size();
        q.go(0.6f, 20).hold(5);
        const auto aim = runF(a, q.v);
        check(near(aim[full - 1], 1.f), "follow: past the end of the reach: 1.0", aim[full - 1]);
        check(near(aim.back(), 0.8f), "follow: eased back 20%: 0.80 at once", aim.back());
    }
    // F8. Small deflections with the Fine response (the game sees 2.5%): a spring still is a spring.
    {
        Follow a;
        Seq q;
        q.go(0.025f, 6).hold(20);
        const size_t let = q.v.size();
        q.release().hold(20);
        const auto aim = runF(a, q.v);
        check(near(aim.back(), aim[let - 1], 1e-6), "follow: a 2.5% push let go: kept", aim.back());
    }
    // F9. A quicker ease back by hand (0.3 s from 30%): reported (frozen near the end if it counts as a flick).
    {
        Follow a;
        Seq q;
        q.go(0.3f, 10).hold(10).go(0.f, 18).hold(20);
        const auto aim = runF(a, q.v);
        check(aim.back() <= 0.1f, "follow: eased back by hand in 0.3 s: the gun comes (nearly) back (left over)", aim.back());
    }
    // F10. Smoothed (+0x50) and inverted (+0x68) arrays: one Gate (driven by the final array), an Aim each,
    //      as hle_TurretAim does: the same aim after a spring, and after a slow ease all come back.
    {
        rt::stickhold::Gate g;
        rt::stickhold::Aim raw, smooth, inv;
        Seq q;
        q.go(0.4f, 8).hold(40).release().hold(60);
        float sm = 0.f, r = 0.f, s = 0.f, n = 0.f;
        for (float x : q.v) {
            sm += (x - sm) * 0.35f;
            const auto st = g.step(x, 1.f / 60.f);
            r = raw.apply(st, x), s = smooth.apply(st, sm), n = inv.apply(st, -x);
        }
        check(near(r, 0.4f) && near(s, 0.4f, 0.03) && near(n, -0.4f), "follow: smoothed and inverted arrays keep the aim (smoothed within its lag)", s);
        Seq e;
        e.go(0.4f, 8).hold(40).go(0.f, 60).hold(60);
        for (float x : e.v) {
            sm += (x - sm) * 0.35f;
            const auto st = g.step(x, 1.f / 60.f);
            r = raw.apply(st, x), s = smooth.apply(st, sm), n = inv.apply(st, -x);
        }
        check(near(r, 0.4f) && near(s, 0.4f, 0.03) && near(n, -0.4f), "follow: then grabbed, pushed 40% and eased back: all back to 0.40", s);
    }
    // F11. At 30 frames a second (the game slowed): the spring is still caught.
    {
        Follow a;
        Seq q;
        q.go(0.4f, 5).hold(10);
        const size_t let = q.v.size();
        q.release().hold(10);
        const auto aim = runF(a, q.v, 1.f / 30.f);
        check(near(aim.back(), aim[let - 1], 1e-6), "follow: at 30 fps a spring let go: kept", aim.back());
    }
    // F12. Re-grab (review, December 9): let go at +0.6, then grab and push again. The next push moves the
    //      gun from where it was left (relative), never toward where the stick is: no jump on the way out.
    for (float push : {0.1f, -0.1f, 0.8f}) {
        Follow a;
        Seq q;
        q.go(0.6f, 15).hold(30).release().hold(30);
        const size_t grab = q.v.size();
        q.go(push, 12).hold(20);
        const auto aim = runF(a, q.v);
        const float want = std::fmin(0.6f + push, 1.f);
        char what[120];
        snprintf(what, sizeof what, "follow: let go at 0.60, grabbed and pushed %+.1f: %.2f, no step over 0.07", push, want);
        check(near(aim[grab - 1], 0.6f, 1e-6) && near(aim.back(), want) && maxStep(aim, grab - 1, aim.size()) <= 0.8f / 12.f + 0.002f,
              what, aim.back());
    }
    // F13. Two let-gos in a row add up (0.6, then 0.3 more: 0.9), and a push the other way comes back (0.7).
    {
        Follow a;
        Seq q;
        q.go(0.6f, 15).hold(20).release().hold(20).go(0.3f, 10).hold(20).release().hold(20);
        const size_t back = q.v.size();
        q.go(-0.2f, 10).hold(20);
        const auto aim = runF(a, q.v);
        check(near(aim[back - 1], 0.9f) && near(aim.back(), 0.7f), "follow: two let-gos 0.6 + 0.3 = 0.9, then -0.2: 0.7", aim.back());
    }
    // F14. The spring caught mid-way by the hand and pushed out again (no center between): the gun carries on
    //      from 0.6 by the stick's new travel (0.12 -> 0.40, less the first outward step that ends the
    //      freeze: about +0.23), smoothly.
    {
        Follow a;
        Seq q;
        q.go(0.6f, 15).hold(20);
        q.v.push_back(0.33f), q.v.push_back(0.12f), q.at = 0.12f;
        const size_t caught = q.v.size();
        q.go(0.4f, 6).hold(20);
        const auto aim = runF(a, q.v);
        check(near(aim[caught - 1], 0.6f, 1e-6) && near(aim.back(), 0.83f, 0.03) && maxStep(aim, 0, aim.size()) <= 0.05f,
              "follow: spring caught mid-way and pushed out: carries on from 0.6, no jump", aim.back());
    }
    // F15. A stick that rests off its center past its deadzone (3%, with +-1% noise each frame, values as
    //      the game reads them): after a let-go at 0.6 the gun stays near 0.6 for 10 s (before kFlick the
    //      jitter's quick dips were frozen and its rises followed: the gun walked to 1.0 by itself).
    {
        Follow a;
        Seq q;
        q.go(0.6f, 15).hold(20);
        for (float k : {0.55f, 0.2f, 0.06f}) q.v.push_back(0.6f * k);
        unsigned rnd = 12345u;
        for (int i = 0; i < 600; i++) {
            rnd = rnd * 1664525u + 1013904223u;
            q.v.push_back(0.03f + 0.01f * (float(rnd >> 8) / float(1u << 24) * 2.f - 1.f));
        }
        const auto aim = runF(a, q.v);
        check(std::fabs(aim.back() - 0.6f) <= 0.05f && maxStep(aim, 0, aim.size()) <= 0.6f / 15.f + 0.002f,
              "follow: a stick resting at 3% with 1% noise, 10 s after a let-go at 0.6: stays (within 0.05)", aim.back());
    }
    // F16. A hand eases the stick back from 0.6 to 0.3 (the gun comes back with it), then lets go: 0.3 kept.
    {
        Follow a;
        Seq q;
        q.go(0.6f, 15).hold(20).go(0.3f, 40).release().hold(20);
        const auto aim = runF(a, q.v);
        check(near(aim.back(), 0.3f), "follow: eased back 0.6 -> 0.3, then let go: stays at 0.3", aim.back());
    }
    // F17. A quick small correction near the center (10% -> 7% in one frame, then held): the gun follows it
    //      (a return shorter than kFlick is not a flick).
    {
        Follow a;
        Seq q;
        q.go(0.1f, 10).hold(20).go(0.07f, 1).hold(20);
        const auto aim = runF(a, q.v);
        check(near(aim.back(), 0.07f), "follow: a quick 3% correction at 10%: followed (0.07)", aim.back());
    }
    printf(s_failed ? "FAILED (%d)\n" : "all passed\n", s_failed);
    return s_failed ? 1 : 0;
}
