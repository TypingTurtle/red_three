// A gun turret aimed with a flight stick that keeps its aim when the stick is let go (setting
// hotas_turret_aim=follow|stay|center; hle_game_glre64.cpp hle_TurretAim). A playtest, December 9: "the
// turret needs to stop moving when the stick stops moving", "aim and hold the stick still: the gun
// should stop where the stick is", and letting go of the stick must leave the gun where it is, not send
// it back to the center.
//
// A flight stick springs back to its center when let go, so the game's own turret (the gun's target is
// wherever the stick is: "center") goes back to the center, and an aim moved by stick x time
// (turret_aim_hold, made for the controller) keeps moving while the hand rests a little off center.
//
// Follow (the default): the gun follows the stick's position while it is held, as the game's own turret
// does (from the center the first time: exactly the game's own), and the stick's spring is not followed.
// A return toward the center faster than kFastRate (a fifth of the deflection in a 60 Hz frame) and
// kFastSpeed is the spring, or a hand flicking back: the aim is frozen where it was before it began. If
// the stick then reaches its center (inside kRest), the gun stays there, and the next push moves it from
// there (the aim = where the gun was + the stick). If instead the hand stops the stick (no fast return for
// kSettle) or pushes out again, the aim carries on from where it was frozen (no jump), when the stick came
// back at least kFlick; after a shorter quick return the gun follows the stick again as before it (a small
// correction is followed, and a stick jittering near its center cannot walk the gun away). A hand easing the
// stick back slowly moves the gun back with it, all the way to where the push began. Small corrections
// back and forth follow the stick exactly (no creep). At the end of the gun's reach the stick's "zero"
// moves along, so easing back moves the gun at once (no dead travel).
//
// Stay: the gun moves as far as the stick is pushed AWAY from its center (a ratchet): held still, still;
// let go, it stays; easing back does nothing, to bring it back push the other way. Small shakes do not add
// up (the stick must come back more than kBacklash first), but repeated deliberate in-out corrections do
// (each outward part counts).
//
// Pure (no game memory): tools/stick_hold_test/stick_hold_test.cpp checks it (run.sh).
#pragma once
#include <algorithm>
#include <cmath>

namespace rt::stickhold {

constexpr float kRest = 0.02f;      // the stick counts as at its center within this (after its deadzone)
constexpr float kBacklash = 0.03f;  // stay: how far back the stick must come before pushing out moves the gun again
// follow: a return toward the center counts as the spring (or a flick) when, in one step, it takes away at
// least kFastRate x dt of the deflection (12 / s: a fifth in a 60 Hz frame) and at least kFastSpeed x dt
// of the stick's travel (0.5 / s: 0.8% a frame), in the values the game reads (after the deadzone,
// Response and Sensitivity). A spring's return takes 40-70% of the deflection a frame; a hand easing
// back, or correcting by 5% at half deflection in a quarter second, 1-3%.
constexpr float kFastRate = 12.f, kFastSpeed = 0.5f;
constexpr float kSettle = 0.05f;  // follow: a frozen aim carries on after the stick has stopped returning this long (s)
constexpr float kOutEps = 0.002f;  // follow: an outward move larger than this carries a frozen aim on at once
// follow: a frozen aim is kept (carried on from) only if the stick came back at least this far (or reached its
// center) while frozen. A smaller quick return that then stops or turns is a hand's small correction, or the
// jitter of a stick resting a little off its center: the gun goes back to following the stick where the push
// began (a step of less than this). Without it, jitter near the center (each quick dip frozen, each rise
// followed) walked the gun to the end of its reach by itself in a few seconds (review, December 9: a stick
// resting at 3% with 1% noise, values as the game reads them: 0.6 -> 1.0 in 10 s).
constexpr float kFlick = 0.04f;

// Stay, one axis: the aim (-1..1, the stick position the game is given) and the furthest the stick got
// in the push now going on (signed; 0: at the center).
struct Axis {
    float aim = 0.f, peak = 0.f;
    // s: the stick now (-1..1, as the game would read it). Returns the aim to give the game.
    float step(float s) {
        if (!std::isfinite(s)) return aim;
        if (std::fabs(s) <= kRest) {  // at the center: let go, or between two pushes
            peak = 0.f;
            return aim;
        }
        if (s * peak < 0.f) peak = 0.f;  // across the center: a push the other way starts from the center
        const float m = std::fabs(s), pm = std::fabs(peak);
        if (m > pm) {  // pushed further out: the aim moves as far as the stick did
            aim = std::clamp(aim + (s - peak), -1.f, 1.f);
            peak = s;
        } else if (m < pm - kBacklash) {  // came back: a push out moves the gun again after kBacklash
            peak = std::copysign(m + kBacklash, peak);
        }
        return aim;
    }
};

// Follow (see the top), in two parts: Gate tells, from the stick the game reads as the objects read it
// (+0x80), whether it is held, frozen (the spring) or at its center; Aim keeps one array's aim by those
// decisions, so the four arrays (raw, smoothed, inverted, final) all freeze and let go together.
struct FollowStep {
    bool rest = false;       // at the center (inside kRest)
    bool restEntry = false;  // reached it this step
    bool keep = false;       // reached it from a spring (or frozen): keep the aim; else the gun goes back with the hand
    bool frozen = false;     // held, returning fast: the aim is not followed
    bool unfroze = false;    // the hand stopped the return or pushed out again: carry on from the frozen aim
    bool resumed = false;    // the same, after a return shorter than kFlick: follow the stick from where the push began
};
struct Gate {
    float prev = 0.f, still = 0.f;
    float from = 0.f, least = 0.f;  // frozen: the deflection when the return began, and the least since
    bool held = false, frozen = false;
    bool fastBack(float pm, float m, float dt) const {
        const float back = pm - m;
        return back > 0.f && back >= kFastRate * pm * dt && back >= kFastSpeed * dt;
    }
    // s: the stick now (-1..1). dt: the frame's time in seconds.
    FollowStep step(float s, float dt) {
        FollowStep r;
        if (!std::isfinite(s)) s = held ? prev : 0.f;
        dt = std::clamp(std::isfinite(dt) ? dt : 1.f / 60.f, 1.f / 240.f, 0.1f);
        const float m = std::fabs(s), pm = held ? std::fabs(prev) : 0.f;
        if (m <= kRest) {
            r.rest = true;
            if (held) r.restEntry = true, r.keep = frozen || fastBack(pm, m, dt);
            held = frozen = false, prev = 0.f, still = 0.f;
            return r;
        }
        const bool crossed = held && s * prev < 0.f;
        held = true;
        if (!crossed && fastBack(pm, m, dt)) {
            if (!frozen) from = pm, least = pm;
            frozen = true, still = 0.f, least = std::min(least, m);  // the spring (or a flick back): not followed
        } else if (frozen) {
            still += dt;
            least = crossed ? 0.f : std::min(least, m);
            if (crossed || m > pm + kOutEps || still >= kSettle) {
                frozen = false;
                if (from - least >= kFlick) r.unfroze = true;  // a real flick: carry on from the frozen aim
                else r.resumed = true;                         // a small one (or jitter): follow the stick again
            }
        }
        r.frozen = frozen;
        prev = s;
        return r;
    }
};
struct Aim {
    float anchor = 0.f, aim = 0.f;
    // s: this array's stick now. Returns the aim to give the game.
    float apply(const FollowStep& st, float s) {
        if (!std::isfinite(s)) return aim;
        if (st.rest) {
            if (st.restEntry) {
                if (!st.keep) aim = anchor;  // eased back by hand: the gun where the push began
                anchor = aim;
            }
            return aim;
        }
        if (st.unfroze) anchor = aim - s;  // carry on from the frozen aim, no jump
        // (st.resumed: the anchor is unchanged, so the aim is the stick's again from where the push began)
        if (st.frozen) return aim;
        // at the end of the reach the stick's zero moves along (no dead travel when easing back)
        anchor = std::clamp(anchor, -1.f - s, 1.f - s);
        aim = std::clamp(anchor + s, -1.f, 1.f);
        return aim;
    }
};
// One array driving itself (the tests; the game uses one Gate per axis for all four arrays).
struct Follow {
    Gate gate;
    Aim a;
    float step(float s, float dt) { return a.apply(gate.step(s, dt), s); }
    float aim() const { return a.aim; }
};

// Whether a port's turret aims carry on: the same gun, level and mode, and the player has not flown a
// fighter or driven an AT-ST since (their seats' last frames unchanged). A pause, or any frames without the
// gun's aim function, change none of these, so the aim is kept through them.
struct Seat {
    unsigned gun = 0, level = 0, otherSeat = 0;
    int mode = -1;
    bool operator==(const Seat& o) const { return gun == o.gun && level == o.level && otherSeat == o.otherSeat && mode == o.mode; }
};

}  // namespace rt::stickhold
