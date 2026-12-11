// VR groundwork (docs/VR_DESIGN.md): the head's pose as the renderer takes it. Plain math, no
// dependencies, so it is tested on its own (tests/vr_head_pose_test.cpp).
//
// Spaces: OpenXR's and GX's view space agree - x to the right, y up, -z ahead, right-handed - so a
// pose from the headset, taken in a space whose origin is the seated head looking ahead, applies
// to the game's view space directly: the cockpit camera is the seated head.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace rt::vr {

struct Pose {  // as OpenXR's XrPosef: a unit quaternion and a position in metres
    float qx = 0.f, qy = 0.f, qz = 0.f, qw = 1.f;
    float x = 0.f, y = 0.f, z = 0.f;
};

struct Fov {  // as OpenXR's XrFovf: radians, left and down negative
    float left = 0.f, right = 0.f, up = 0.f, down = 0.f;
};

inline Pose multiply(const Pose& a, const Pose& b) {  // rotations only: a after b
    Pose r;
    r.qw = a.qw * b.qw - a.qx * b.qx - a.qy * b.qy - a.qz * b.qz;
    r.qx = a.qw * b.qx + a.qx * b.qw + a.qy * b.qz - a.qz * b.qy;
    r.qy = a.qw * b.qy - a.qx * b.qz + a.qy * b.qw + a.qz * b.qx;
    r.qz = a.qw * b.qz + a.qx * b.qy - a.qy * b.qx + a.qz * b.qw;
    return r;
}

// A pose from angles (radians) the way free look names them: yaw positive looks right, pitch
// positive looks up, roll positive tilts the head to the right; position in metres.
inline Pose fromAngles(float yaw, float pitch, float roll, float x = 0.f, float y = 0.f, float z = 0.f) {
    const auto axis = [](float angle, int a) {
        Pose p;
        const float s = std::sin(angle * 0.5f);
        p.qw = std::cos(angle * 0.5f);
        p.qx = a == 0 ? s : 0.f, p.qy = a == 1 ? s : 0.f, p.qz = a == 2 ? s : 0.f;
        return p;
    };
    // right-handed: looking right turns about +y by -yaw, tilting right about +z (towards the viewer) by -roll
    Pose p = multiply(multiply(axis(-yaw, 1), axis(pitch, 0)), axis(-roll, 2));
    p.x = x, p.y = y, p.z = z;
    return p;
}

// The rows of the 3x4 matrix that takes a position in the game's view space (as its camera sees
// it) to the same position as an eye sees it: the inverse of the eye's pose.
//   head:          the head relative to the seated origin
//   unitsPerMetre: the game's units in a metre (the world's scale: too small and the cockpit is a
//                  toy, too large and the eyes sit together)
//   eyeX:          the eye's offset to the right of the head's centre in metres (-ipd/2 for the
//                  left eye, +ipd/2 for the right, 0 for a single view)
inline std::array<float, 12> viewFromHead(const Pose& head, float unitsPerMetre, float eyeX = 0.f) {
    float n = std::sqrt(head.qx * head.qx + head.qy * head.qy + head.qz * head.qz + head.qw * head.qw);
    if (!(n > 0.f)) n = 1.f;
    const float x = head.qx / n, y = head.qy / n, z = head.qz / n, w = n > 0.f ? head.qw / n : 1.f;
    // R: head to origin space (columns are the head's right, up and back)
    const float R[3][3] = {{1.f - 2.f * (y * y + z * z), 2.f * (x * y - z * w), 2.f * (x * z + y * w)},
                           {2.f * (x * y + z * w), 1.f - 2.f * (x * x + z * z), 2.f * (y * z - x * w)},
                           {2.f * (x * z - y * w), 2.f * (y * z + x * w), 1.f - 2.f * (x * x + y * y)}};
    // the eye in origin space, in the game's units
    const float e[3] = {(head.x + eyeX * R[0][0]) * unitsPerMetre, (head.y + eyeX * R[1][0]) * unitsPerMetre,
                        (head.z + eyeX * R[2][0]) * unitsPerMetre};
    std::array<float, 12> m{};
    for (int i = 0; i < 3; i++) {  // p' = R^T (p - e)
        m[i * 4 + 0] = R[0][i], m[i * 4 + 1] = R[1][i], m[i * 4 + 2] = R[2][i];
        m[i * 4 + 3] = -(R[0][i] * e[0] + R[1][i] * e[1] + R[2][i] * e[2]);
    }
    return m;
}

// The seat (vr/openxr.cpp, "the seat"): a head pose's turn about +y (radians, positive turning
// left, as a rotation about +y is), from where it faces; 0 for a head looking straight up or down.
inline float turnAboutY(const Pose& head) {
    const float x = head.qx, y = head.qy, z = head.qz, w = head.qw;
    // its forward (-z) turned by the head: minus the rotation matrix's third column
    const float fx = -2.f * (x * z + y * w), fz = -(1.f - 2.f * (x * x + y * y));
    if (!(fx * fx + fz * fz > 1e-6f)) return 0.f;
    return std::atan2(-fx, -fz);  // a turn of a about +y takes -z to (-sin a, 0, -cos a)
}
// The seat a head gives: where it is, turned as it faces, level (no pitch or roll).
inline Pose seatOf(const Pose& head) {
    const float a = turnAboutY(head);
    return Pose{0.f, std::sin(0.5f * a), 0.f, std::cos(0.5f * a), head.x, head.y, head.z};
}
// A pose in the seat's space (what the runtime gives in a space made with the seat as its origin).
inline Pose relativeTo(const Pose& seat, const Pose& p) {
    const Pose inv{-seat.qx, -seat.qy, -seat.qz, seat.qw};
    Pose r = multiply(inv, p);
    const float d[3] = {p.x - seat.x, p.y - seat.y, p.z - seat.z};
    // rotate d by inv: v' = v + 2 w (q x v) + 2 q x (q x v)
    const float qx = inv.qx, qy = inv.qy, qz = inv.qz, qw = inv.qw;
    const float tx = 2.f * (qy * d[2] - qz * d[1]), ty = 2.f * (qz * d[0] - qx * d[2]), tz = 2.f * (qx * d[1] - qy * d[0]);
    r.x = d[0] + qw * tx + (qy * tz - qz * ty);
    r.y = d[1] + qw * ty + (qz * tx - qx * tz);
    r.z = d[2] + qw * tz + (qx * ty - qy * tx);
    return r;
}

// The eye's frustum as the renderer takes it: tangents of left, right, up, down.
inline std::array<float, 4> tangents(const Fov& f) {
    return {std::tan(f.left), std::tan(f.right), std::tan(f.up), std::tan(f.down)};
}

// The eye's frustum as a GX perspective projection: the six values the game loads into XF
// 0x1020-0x1025 (type 0), where clip.x = p0 x + p1 z, clip.y = p2 y + p3 z, clip.z = p4 z + p5
// and clip.w = -z. An eye's frustum is off-centre (p1, p3), which GX's projection can express,
// so the bridge can send an eye's view through the path it already sends projections by; the
// depth terms are the SDK's (MTXPerspective), from the game's own near and far.
inline std::array<float, 6> gxPerspective(const Fov& f, float nearZ, float farZ) {
    const auto t = tangents(f);
    const float w = t[1] - t[0], h = t[2] - t[3], d = farZ - nearZ;
    return {2.f / w, (t[1] + t[0]) / w, 2.f / h, (t[2] + t[3]) / h, -nearZ / d, -farZ * nearZ / d};
}

// Both eyes from one head pose: the matrices for the left and the right eye, ipd metres apart.
struct StereoViews {
    std::array<float, 12> left, right;
};
inline StereoViews stereoFromHead(const Pose& head, float unitsPerMetre, float ipd) {
    return {viewFromHead(head, unitsPerMetre, -0.5f * ipd), viewFromHead(head, unitsPerMetre, 0.5f * ipd)};
}

// World scale measured (docs/VR_DESIGN.md, "World scale"): the opening disco scene's Luke stands
// 1.76 game units from the soles to the top of the head, Mark Hamill 1.75 m: one unit is a metre.
// The flight camera's near plane (0.15) fits that too. The default for the eye separation.
constexpr float kUnitsPerMetre = 1.0f;

// The chase view's world scale (docs/VR_DESIGN.md, "The chase view's world scale"; hle_game_glre64.cpp,
// chaseFrame): how far a point (the player's craft) is ahead of a camera along the camera's forward,
// in the game's units (any length of forward).
inline float aheadOf(const float cam[3], const float forward[3], const float p[3]) {
    const float n = std::sqrt(forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2]);
    if (!(n > 1e-6f)) return 0.f;
    return ((p[0] - cam[0]) * forward[0] + (p[1] - cam[1]) * forward[1] + (p[2] - cam[2]) * forward[2]) / n;
}
// The chase view told from the cockpit view: the craft's origin more than `minAhead` units ahead of
// the camera (in the cockpit it is at or behind the eye), held for `frames` samples in a row before
// the view changes either way (a camera swinging round in a roll does not flicker it); not flying: the
// cockpit's scale at once.
struct ChaseDetect {
    bool chase = false;
    int run = 0;  // samples in a row that disagree with `chase`
    bool step(bool flying, float ahead, float minAhead = 3.f, int frames = 5) {
        if (!flying) {
            chase = false, run = 0;
            return chase;
        }
        const bool looks = ahead > minAhead;
        run = looks != chase ? run + 1 : 0;
        if (run >= frames) chase = looks, run = 0;
        return chase;
    }
};
// The world scale's factor: `factor` in the chase view (when it is set), else 1. The eyes' views take
// the world scale times it (viewFromHead's unitsPerMetre): the eyes, their separation and the head's
// movement grow by it in game units, so the world looks that much smaller.
inline float chaseScale(bool chase, float factor) { return chase && factor > 0.f ? factor : 1.f; }

// Culling for a headset: how wide the game's culling volume must be for an eye to see nothing it
// culled. The game's test is |x| <= tanX (-z) and |y| <= tanY (-z) in its view space (the seated
// head looking ahead); an eye's frustum is convex, so the largest |x| / -z and |y| / -z over it
// are at its four corners. Returned as tangents, capped (an eye turned past ~80 degrees would ask
// for an unbounded volume: those corners take the cap).
struct Reach {
    float tanX = 0.f, tanY = 0.f;
};
inline Reach reach(const Pose& eye, const Fov& f, float cap = 5.67f) {  // (tan 80 degrees)
    float n = std::sqrt(eye.qx * eye.qx + eye.qy * eye.qy + eye.qz * eye.qz + eye.qw * eye.qw);
    if (!(n > 0.f)) n = 1.f;
    const float x = eye.qx / n, y = eye.qy / n, z = eye.qz / n, w = eye.qw / n;
    const float R[3][3] = {{1.f - 2.f * (y * y + z * z), 2.f * (x * y - z * w), 2.f * (x * z + y * w)},
                           {2.f * (x * y + z * w), 1.f - 2.f * (x * x + z * z), 2.f * (y * z - x * w)},
                           {2.f * (x * z - y * w), 2.f * (y * z + x * w), 1.f - 2.f * (x * x + y * y)}};
    const auto t = tangents(f);
    Reach r;
    for (int c = 0; c < 4; ++c) {
        const float d[3] = {c & 1 ? t[1] : t[0], c & 2 ? t[2] : t[3], -1.f};  // the corner's direction in the eye
        const float o[3] = {R[0][0] * d[0] + R[0][1] * d[1] + R[0][2] * d[2],
                            R[1][0] * d[0] + R[1][1] * d[1] + R[1][2] * d[2],
                            R[2][0] * d[0] + R[2][1] * d[1] + R[2][2] * d[2]};
        const float ahead = -o[2];
        if (!(ahead > 1e-3f)) {
            r.tanX = r.tanY = cap;
            return r;
        }
        r.tanX = std::max(r.tanX, std::min(cap, std::abs(o[0]) / ahead));
        r.tanY = std::max(r.tanY, std::min(cap, std::abs(o[1]) / ahead));
    }
    return r;
}

// Culling where the head looks (docs/VR_DESIGN.md, "Culling where the head looks"): the game's
// culling camera turned by `turn` (relative to the seat, as a head pose's rotation), with its
// volume `tanX` / `tanY` wide (symmetric, as the game's test is) - enough for both eyes' frustums.
struct CullView {
    Pose turn;  // rotation only
    float tanX = 0.f, tanY = 0.f;
    float lead = 0.f, margin = 0.f;  // (vr::xr: how far it was turned ahead of the head, its margin; radians)
};
inline Pose conjugate(const Pose& p) { return Pose{-p.qx, -p.qy, -p.qz, p.qw}; }
inline Pose normalized(Pose p) {
    float n = std::sqrt(p.qx * p.qx + p.qy * p.qy + p.qz * p.qz + p.qw * p.qw);
    if (!(n > 0.f)) return Pose{};
    p.qx /= n, p.qy /= n, p.qz /= n, p.qw /= n;
    return p;
}
// The head's turn from both eyes' (their average: the eyes of a headset turn together).
inline Pose headTurn(const Pose& left, const Pose& right) {
    const float s = left.qx * right.qx + left.qy * right.qy + left.qz * right.qz + left.qw * right.qw < 0.f ? -1.f : 1.f;
    return normalized(Pose{left.qx + s * right.qx, left.qy + s * right.qy, left.qz + s * right.qz, left.qw + s * right.qw});
}
// The culling camera for both eyes: the head's turn, then aimed at the middle of what the eyes
// see together (a headset's frustums reach further down than up; the game's volume is symmetric,
// so aiming it at the middle keeps it narrow), widened by `margin` (radians) each way for the
// head's movement in the frame or two before the culling is used.
inline CullView cullView(const Pose eye[2], const Fov fov[2], float margin = 0.f, float cap = 5.67f) {
    const Pose head = headTurn(eye[0], eye[1]);
    // the eyes' frustums' edges as angles about the head's own axes
    float yawLo = 10.f, yawHi = -10.f, pitchLo = 10.f, pitchHi = -10.f;
    for (int e = 0; e < 2; ++e) {
        const Pose rel = multiply(conjugate(head), eye[e]);  // the eye relative to the head
        const float x = rel.qx, y = rel.qy, z = rel.qz, w = rel.qw;
        const float R[3][3] = {{1.f - 2.f * (y * y + z * z), 2.f * (x * y - z * w), 2.f * (x * z + y * w)},
                               {2.f * (x * y + z * w), 1.f - 2.f * (x * x + z * z), 2.f * (y * z - x * w)},
                               {2.f * (x * z - y * w), 2.f * (y * z + x * w), 1.f - 2.f * (x * x + y * y)}};
        const auto t = tangents(fov[e]);
        for (int c = 0; c < 4; ++c) {
            const float d[3] = {c & 1 ? t[1] : t[0], c & 2 ? t[2] : t[3], -1.f};
            const float o[3] = {R[0][0] * d[0] + R[0][1] * d[1] + R[0][2] * d[2],
                                R[1][0] * d[0] + R[1][1] * d[1] + R[1][2] * d[2],
                                R[2][0] * d[0] + R[2][1] * d[1] + R[2][2] * d[2]};
            const float yaw = std::atan2(o[0], -o[2]), pitch = std::atan2(o[1], -o[2]);
            yawLo = std::min(yawLo, yaw), yawHi = std::max(yawHi, yaw);
            pitchLo = std::min(pitchLo, pitch), pitchHi = std::max(pitchHi, pitch);
        }
    }
    CullView v;
    // (fromAngles: yaw positive looks right, pitch positive up)
    const Pose aim = fromAngles(0.5f * (yawLo + yawHi), 0.5f * (pitchLo + pitchHi), 0.f);
    v.turn = normalized(multiply(head, aim));
    for (int e = 0; e < 2; ++e) {
        const Reach r = reach(multiply(conjugate(v.turn), eye[e]), fov[e], cap);
        v.tanX = std::max(v.tanX, r.tanX), v.tanY = std::max(v.tanY, r.tanY);
    }
    const auto wider = [&](float t) {
        const float a = std::atan(t) + margin;
        return a >= 1.4f ? cap : std::min(cap, std::tan(a));  // (80 degrees: the cap)
    };
    v.tanX = wider(v.tanX), v.tanY = wider(v.tanY);
    return v;
}

// A turn scaled by k (k = 0.5: half of it; k = 2: twice it; about the same axis). For predicting
// where the head will be: the turn over the last frame, scaled to the time ahead.
inline Pose scaledTurn(const Pose& d, float k) {
    Pose q = normalized(d);
    if (q.qw < 0.f) q.qx = -q.qx, q.qy = -q.qy, q.qz = -q.qz, q.qw = -q.qw;  // (the short way)
    const float s = std::sqrt(q.qx * q.qx + q.qy * q.qy + q.qz * q.qz);
    if (!(s > 1e-7f)) return Pose{};
    const float half = std::atan2(s, q.qw) * k;
    const float f = std::sin(half) / s;
    return normalized(Pose{q.qx * f, q.qy * f, q.qz * f, std::cos(half)});
}
// The angle of a turn (radians, 0..pi)
inline float turnAngle(const Pose& d) {
    const Pose q = normalized(d);
    return 2.f * std::atan2(std::sqrt(q.qx * q.qx + q.qy * q.qy + q.qz * q.qz), std::abs(q.qw));
}

// The 3x3 rotation of a pose (rows), x right, y up, z back: what turns a direction in the turned
// frame into the frame it is relative to.
inline std::array<float, 9> rotation(const Pose& p) {
    const Pose q = normalized(p);
    const float x = q.qx, y = q.qy, z = q.qz, w = q.qw;
    return {1.f - 2.f * (y * y + z * z), 2.f * (x * y - z * w),       2.f * (x * z + y * w),
            2.f * (x * y + z * w),       1.f - 2.f * (x * x + z * z), 2.f * (y * z - x * w),
            2.f * (x * z - y * w),       2.f * (y * z + x * w),       1.f - 2.f * (x * x + y * y)};
}

// Where a pose looks: its yaw (positive right) and pitch (positive up), radians.
inline void lookAngles(const Pose& p, float& yaw, float& pitch) {
    const auto R = rotation(p);
    const float fx = -R[2], fy = -R[5], fz = -R[8];  // its -z
    yaw = std::atan2(fx, -fz);
    pitch = std::atan2(fy, std::sqrt(fx * fx + fz * fz));
}

// The HUD panel that follows the head lazily (docs/VR_DESIGN.md, "The HUD panel follows the head"):
// it stays put while the head looks within `deadZone` (radians) of it; past that it eases toward
// where the head looks (time constant `ease` seconds) until it is within `settle` of it again.
struct LazyFollow {
    float yaw = 0.f, pitch = 0.f;
    bool moving = false;
    void reset(float y, float p) { yaw = y, pitch = p, moving = false; }
    void step(float headYaw, float headPitch, float dt, float deadZone, float ease = 0.25f, float settle = 0.035f) {
        float dy = headYaw - yaw;
        while (dy > 3.14159265f) dy -= 6.2831853f;
        while (dy < -3.14159265f) dy += 6.2831853f;
        const float dp = headPitch - pitch;
        const float off = std::sqrt(dy * dy + dp * dp);
        if (!moving && off > deadZone) moving = true;
        if (!moving) return;
        const float k = 1.f - std::exp(-std::max(dt, 0.f) / std::max(ease, 1e-3f));
        yaw += dy * k, pitch += dp * k;
        if (yaw > 3.14159265f) yaw -= 6.2831853f;
        if (yaw < -3.14159265f) yaw += 6.2831853f;
        if (off * (1.f - k) < settle) moving = false;
    }
};

// A calmer in-engine cutscene camera (R2_VR_CUTSCENE_CAM; docs/VR_DESIGN.md, "A calmer in-engine
// cutscene camera"). The head between both eyes: their average turn, their middle.
inline Pose middleOf(const Pose eye[2]) {
    Pose h = headTurn(eye[0], eye[1]);
    h.x = 0.5f * (eye[0].x + eye[1].x), h.y = 0.5f * (eye[0].y + eye[1].y), h.z = 0.5f * (eye[0].z + eye[1].z);
    return h;
}
// Mode 1, the head's turn only: the eyes keep their turn and their offsets from the head's middle (the
// separation, turned with the head), not the head's place - leaning and moving about do not move the view.
inline void rotationOnly(Pose eye[2]) {
    const Pose h = middleOf(eye);
    for (int e = 0; e < 2; ++e) eye[e].x -= h.x, eye[e].y -= h.y, eye[e].z -= h.z;
}
// Mode 2, recentred at each camera cut: the eyes as seen from `ref` (the seat a head gave at the cut,
// seatOf: its place and its turn about the vertical), so at the cut the game's camera looks where the
// head looks, and the head's movement after it moves the view as usual.
inline void recentred(const Pose& ref, Pose eye[2]) {
    for (int e = 0; e < 2; ++e) eye[e] = relativeTo(ref, eye[e]);
}
// A cut in the game's camera: a jump or a turn far beyond the camera's own recent movement (smoothed).
// Samples that did not change (a retrace with no new frame) are left out. The first sample is no cut,
// and the first movement after it (or after a cut) only sets the camera's pace: a shot that starts
// fast is not a cut.
struct CutDetector {
    bool have = false, paced = false;
    float pos[3] = {}, fwd[3] = {};
    float step = 0.f, turn = 0.f;  // the camera's movement a sample (units, degrees), smoothed
    unsigned cuts = 0;
    bool sample(const float p[3], const float f[3], float minJump = 2.f, float minTurn = 25.f, float k = 6.f) {
        const float n = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        if (!(n > 1e-6f)) return false;
        const float u[3] = {f[0] / n, f[1] / n, f[2] / n};
        if (!have) {
            have = true;
            for (int i = 0; i < 3; ++i) pos[i] = p[i], fwd[i] = u[i];
            return false;
        }
        const float d[3] = {p[0] - pos[0], p[1] - pos[1], p[2] - pos[2]};
        const float st = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        const float dot = std::clamp(u[0] * fwd[0] + u[1] * fwd[1] + u[2] * fwd[2], -1.f, 1.f);
        const float tu = std::acos(dot) * 57.29578f;
        if (st == 0.f && tu < 1e-3f) return false;  // (not updated since)
        for (int i = 0; i < 3; ++i) pos[i] = p[i], fwd[i] = u[i];
        if (!paced) {
            paced = true, step = st, turn = tu;
            return false;
        }
        const bool cut = st > std::max(minJump, k * step) || tu > std::max(minTurn, k * turn);
        if (cut) {
            cuts++;
            paced = false, step = turn = 0.f;  // (a new shot: its own pace is not known yet)
        } else {
            step = 0.8f * step + 0.2f * st;
            turn = 0.8f * turn + 0.2f * tu;
        }
        return cut;
    }
};

}  // namespace rt::vr
