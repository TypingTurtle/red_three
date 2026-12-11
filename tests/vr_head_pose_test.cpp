// g++ -std=c++20 -I src/runtime tests/vr_head_pose_test.cpp -o /tmp/vr_test && /tmp/vr_test
#include "vr/head_pose.h"

#include <cstdio>
#include <cstdlib>

using namespace rt::vr;

static int fails = 0;
static void near(float a, float b, const char* what) {
    if (std::fabs(a - b) > 1e-4f) printf("FAIL %s: %g, expected %g\n", what, a, b), fails++;
}
static std::array<float, 3> apply(const std::array<float, 12>& m, float x, float y, float z) {
    return {m[0] * x + m[1] * y + m[2] * z + m[3], m[4] * x + m[5] * y + m[6] * z + m[7], m[8] * x + m[9] * y + m[10] * z + m[11]};
}

int main() {
    // a head at rest changes nothing
    const auto id = viewFromHead(Pose{}, 1.f);
    const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    for (int i = 0; i < 12; i++) near(id[i], identity[i], "identity");

    // the same matrix as free look (Aurora patch 0130): Rx(-pitch) Ry(yaw)
    const float yaw = 0.4f, pitch = 0.25f;
    const auto m = viewFromHead(fromAngles(yaw, pitch, 0.f), 1.f);
    const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(-pitch), sp = std::sin(-pitch);
    const float free[12] = {cy, 0, sy, 0, sp * sy, cp, -sp * cy, 0, -cp * sy, sp, cp * cy, 0};
    for (int i = 0; i < 12; i++) near(m[i], free[i], "free look");

    // looking right: what was straight ahead is now to the left
    auto p = apply(viewFromHead(fromAngles(0.5f, 0.f, 0.f), 1.f), 0.f, 0.f, -10.f);
    if (!(p[0] < -1.f)) printf("FAIL yaw: ahead should move left (%g)\n", p[0]), fails++;
    // looking up: what was straight ahead is now below
    p = apply(viewFromHead(fromAngles(0.f, 0.5f, 0.f), 1.f), 0.f, 0.f, -10.f);
    if (!(p[1] < -1.f)) printf("FAIL pitch: ahead should move down (%g)\n", p[1]), fails++;
    // tilting the head right: what was to the right is now lower... no: it stays level, the view turns: right goes up
    p = apply(viewFromHead(fromAngles(0.f, 0.f, 0.5f), 1.f), 10.f, 0.f, -10.f);
    if (!(p[1] > 1.f)) printf("FAIL roll: the right side should rise (%g)\n", p[1]), fails++;

    // leaning 10 cm to the right at 20 units a metre: the world moves 2 units left
    p = apply(viewFromHead(fromAngles(0.f, 0.f, 0.f, 0.1f, 0.f, 0.f), 20.f), 0.f, 0.f, -10.f);
    near(p[0], -2.f, "lean x");
    near(p[2], -10.f, "lean z");
    // leaning forward (-z) brings what is ahead closer
    p = apply(viewFromHead(fromAngles(0.f, 0.f, 0.f, 0.f, 0.f, -0.1f), 20.f), 0.f, 0.f, -10.f);
    near(p[2], -8.f, "lean forward");

    // eyes: 64 mm apart, the left eye sees a point ahead further right than the right eye does
    const auto l = apply(viewFromHead(Pose{}, 1.f, -0.032f), 0.f, 0.f, -1.f);
    const auto r = apply(viewFromHead(Pose{}, 1.f, +0.032f), 0.f, 0.f, -1.f);
    near(l[0] - r[0], 0.064f, "eye separation");
    // the eye offset turns with the head: looking right 90 degrees, the right eye is behind the left along the old z... it is at +z
    const auto e = viewFromHead(fromAngles(1.5707963f, 0.f, 0.f), 1.f, 0.032f);
    p = apply(e, 0.f, 0.f, 0.032f);  // the right eye's place in origin space
    near(p[0], 0.f, "eye turns with the head x");
    near(p[2], 0.f, "eye turns with the head z");

    // a symmetric 90-degree field of view: tangents of +-45 degrees
    const auto t = tangents(Fov{-0.7853982f, 0.7853982f, 0.7853982f, -0.7853982f});
    near(t[0], -1.f, "tan left"), near(t[1], 1.f, "tan right"), near(t[2], 1.f, "tan up"), near(t[3], -1.f, "tan down");

    // an eye's off-centre frustum as a GX projection: its edges land on the edges of the picture
    {
        const Fov fov{-0.9f, 0.7f, 0.8f, -0.85f};  // wider to the left and downwards, like a left eye
        const auto g = gxPerspective(fov, 0.15f, 5000.f);
        const auto tn = tangents(fov);
        const auto ndcX = [&](float x, float z) { return (g[0] * x + g[1] * z) / -z; };
        const auto ndcY = [&](float y, float z) { return (g[2] * y + g[3] * z) / -z; };
        near(ndcX(tn[0] * 7.f, -7.f), -1.f, "left edge"), near(ndcX(tn[1] * 7.f, -7.f), 1.f, "right edge");
        near(ndcY(tn[2] * 3.f, -3.f), 1.f, "top edge"), near(ndcY(tn[3] * 3.f, -3.f), -1.f, "bottom edge");
        // depth as the SDK's MTXPerspective: the near plane at -1, the far plane at 0 (z / w)
        const auto depth = [&](float z) { return (g[4] * z + g[5]) / -z; };
        near(depth(-0.15f), -1.f, "near plane"), near(depth(-5000.f), 0.f, "far plane");
        // the game's own values for a symmetric view come back (Rebel Strike: p4 -3.00009e-05, p5 -0.150004)
        near(g[4], -3.00009e-05f, "p4"), near(g[5], -0.150004f, "p5");
        const auto sym = gxPerspective(Fov{-0.7853982f, 0.7853982f, 0.7853982f, -0.7853982f}, 0.15f, 5000.f);
        near(sym[0], 1.f, "symmetric p0"), near(sym[1], 0.f, "symmetric p1");
    }
    // both eyes: the same turn, 64 mm apart
    {
        const auto s2 = stereoFromHead(fromAngles(0.3f, 0.1f, 0.f), 1.f, 0.064f);
        for (int i = 0; i < 12; i++)
            if (i % 4 != 3) near(s2.left[i], s2.right[i], "eyes share the head's turn");
        near(s2.left[3] - s2.right[3], 0.064f, "eyes 64 mm apart along the head's x");
    }

    // culling reach: an eye looking ahead with a 45-degree half view needs tan 45 both ways; turned 30
    // degrees right, the right edge reaches 75 degrees; turned past 80, the cap
    {
        const Fov f{-0.7853982f, 0.7853982f, 0.7853982f, -0.7853982f};
        const auto a = reach(Pose{}, f);
        near(a.tanX, 1.f, "reach ahead x"), near(a.tanY, 1.f, "reach ahead y");
        const auto b = reach(fromAngles(0.5235988f, 0.f, 0.f), f);
        near(b.tanX, std::tan(1.3089969f), "reach turned 30 degrees");
        const auto c = reach(fromAngles(1.2f, 0.f, 0.f), f);
        near(c.tanX, 5.67f, "reach capped"), near(c.tanY, 5.67f, "reach capped y");
        const auto d = reach(fromAngles(0.f, 0.5235988f, 0.f), Fov{-0.5f, 0.5f, 0.4f, -0.4f});
        near(d.tanY, std::tan(0.5235988f + 0.4f), "reach pitched up 30 degrees");
    }

    // the seat (recentering): a head turned 30 degrees right, pitched 20 up, rolled 10, at
    // (0.1, 1.2, 0.3) m; its seat is where it is, turned 30 degrees right, level; seen from that
    // seat the head is at the origin with only its pitch and roll
    {
        const Pose head = fromAngles(0.5235988f, 0.3490659f, 0.1745329f, 0.1f, 1.2f, 0.3f);
        near(turnAboutY(head), -0.5235988f, "turn about y of a head looking 30 degrees right");
        near(turnAboutY(fromAngles(-1.0f, -0.6f, 0.f)), 1.0f, "turn about y, looking left and down");
        const Pose seat = seatOf(head);
        near(seat.qx, 0.f, "seat level x"), near(seat.qz, 0.f, "seat level z"), near(seat.y, 1.2f, "seat height");
        const Pose r = relativeTo(seat, head);
        const Pose want = fromAngles(0.f, 0.3490659f, 0.1745329f);
        near(r.x, 0.f, "seated head x"), near(r.y, 0.f, "seated head y"), near(r.z, 0.f, "seated head z");
        const float sign = (r.qw * want.qw < 0.f) ? -1.f : 1.f;
        near(sign * r.qx, want.qx, "seated head qx"), near(sign * r.qy, want.qy, "seated head qy");
        near(sign * r.qz, want.qz, "seated head qz"), near(sign * r.qw, want.qw, "seated head qw");
        // leaning 10 cm forward from the seat (along where it faces): 10 cm ahead in the seat's space
        const float a = turnAboutY(head);
        const Pose lean{head.qx, head.qy, head.qz, head.qw, 0.1f - 0.1f * std::sin(a), 1.2f, 0.3f - 0.1f * std::cos(a)};
        const Pose l = relativeTo(seat, lean);
        near(l.x, 0.f, "lean x"), near(l.y, 0.f, "lean y"), near(l.z, -0.1f, "lean ahead");
    }

    // culling where the head looks: a head turned 60 degrees right with two straight 45-degree eyes
    // culls with a camera turned the same way and tan 45 each way; the tester's headset's frustums
    // (left eye -49.2..39.5 sideways, 38.4 up, 50.3 down; the right eye mirrored) aim the camera
    // 5.95 degrees below where the head looks: narrower up and down than a camera aimed where the
    // head looks (tan 50.3 down), and still the eyes' full width sideways
    {
        const float d = 0.01745329f;
        const Fov f{-45.f * d, 45.f * d, 45.f * d, -45.f * d};
        const Pose head = fromAngles(60.f * d, 0.f, 0.f);
        Pose eyes[2] = {head, head};
        eyes[0].x = -0.03f, eyes[1].x = 0.03f;
        const Fov fs[2] = {f, f};
        const CullView v = cullView(eyes, fs);
        float yaw, pitch;
        lookAngles(v.turn, yaw, pitch);
        near(yaw, 60.f * d, "cull turned with the head"), near(pitch, 0.f, "cull level");
        near(v.tanX, 1.f, "cull x as the eye"), near(v.tanY, 1.f, "cull y as the eye");
        const CullView m = cullView(eyes, fs, 5.f * d);
        near(m.tanX, std::tan(50.f * d), "cull with a margin");
        const Fov bl{-49.2f * d, 39.5f * d, 38.4f * d, -50.3f * d}, br{-39.5f * d, 49.2f * d, 38.4f * d, -50.3f * d};
        const Pose up = fromAngles(-30.f * d, 20.f * d, 0.f);
        Pose e2[2] = {up, up};
        const Fov b[2] = {bl, br};
        const CullView s = cullView(e2, b);
        lookAngles(s.turn, yaw, pitch);
        near(yaw, -30.f * d, "cull bigscreen yaw"), near(pitch, (20.f - 5.95f) * d, "cull bigscreen aimed lower");
        Reach plain;
        for (int e = 0; e < 2; ++e) {
            const Reach r = reach(multiply(conjugate(up), e2[e]), b[e]);
            plain.tanX = std::max(plain.tanX, r.tanX), plain.tanY = std::max(plain.tanY, r.tanY);
        }
        near(plain.tanY, std::tan(50.3f * d), "cull bigscreen y, aimed where the head looks");
        if (!(s.tanY < 0.85f * plain.tanY)) fails++, printf("FAIL cull bigscreen y aimed lower: %g vs %g\n", s.tanY, plain.tanY);
        if (!(s.tanX >= std::tan(49.2f * d) - 1e-4f)) fails++, printf("FAIL cull bigscreen x: %g\n", s.tanX);
    }

    // the chase view's world scale (R2_VR_CHASE_SCALE): the craft ahead of the camera along its forward
    // (any length), the view told after 5 samples in a row, and the eyes' separation growing by the factor
    {
        const float cam[3] = {10.f, 2.f, -5.f}, fwd[3] = {0.f, 0.f, -2.f};  // (looking along -z, forward not unit)
        const float chaseCraft[3] = {10.5f, 0.f, -17.f}, cockpitCraft[3] = {10.f, 1.8f, -3.5f};
        near(aheadOf(cam, fwd, chaseCraft), 12.f, "chase: craft 12 units ahead");
        near(aheadOf(cam, fwd, cockpitCraft), -1.5f, "cockpit: the craft's origin behind the eye");
        ChaseDetect d;
        for (int i = 0; i < 4; i++)
            if (d.step(true, 12.f)) fails++, printf("FAIL chase: switched before 5 samples\n");
        if (!d.step(true, 12.f)) fails++, printf("FAIL chase: on after 5 samples\n");
        d.step(true, -1.5f);  // (one stray sample: still the chase view)
        if (!d.step(true, 12.f)) fails++, printf("FAIL chase: a stray sample turned it off\n");
        if (d.step(false, 12.f)) fails++, printf("FAIL chase: off at once when not flying\n");
        for (int i = 0; i < 5; i++) d.step(true, 2.f);  // (2 units: under the 3-unit threshold)
        if (d.chase) fails++, printf("FAIL chase: 2 units ahead is not the chase view\n");
        near(chaseScale(true, 8.f), 8.f, "chase scale on"), near(chaseScale(false, 8.f), 1.f, "chase scale: cockpit");
        near(chaseScale(true, 0.f), 1.f, "chase scale: unset");
        // the eyes 64 mm apart are 8 x 64 mm apart in game units at 8 x the scale; a 10 cm lean moves 0.8 units
        const auto s8 = stereoFromHead(Pose{}, 1.f * chaseScale(true, 8.f), 0.064f);
        near(s8.left[3] - s8.right[3], 0.512f, "chase scale: eyes 8 x as far apart");
        const auto lean = apply(viewFromHead(fromAngles(0.f, 0.f, 0.f, 0.1f, 0.f, 0.f), chaseScale(true, 8.f)), 0.f, 0.f, -10.f);
        near(lean[0], -0.8f, "chase scale: a lean moves 8 x as far");
    }

    // the HUD panel's lazy follow: still within the dead zone, then easing in front of the head
    {
        const float d = 0.01745329f;
        LazyFollow f;
        f.reset(0.f, 0.f);
        f.step(15.f * d, 0.f, 1.f / 60.f, 20.f * d);
        near(f.yaw, 0.f, "follow: still within the dead zone");
        f.step(30.f * d, 5.f * d, 1.f / 60.f, 20.f * d);
        if (!(f.moving && f.yaw > 0.f && f.yaw < 30.f * d)) fails++, printf("FAIL follow: starts easing\n");
        for (int i = 0; i < 120; i++) f.step(30.f * d, 5.f * d, 1.f / 60.f, 20.f * d);
        // (it settles within 2 degrees)
        if (!(std::abs(f.yaw - 30.f * d) < 2.1f * d && std::abs(f.pitch - 5.f * d) < 2.1f * d))
            fails++, printf("FAIL follow: in front of the head again: %g %g\n", f.yaw / d, f.pitch / d);
        if (f.moving) fails++, printf("FAIL follow: settled\n");
        const float settled = f.yaw;
        f.step(45.f * d, 5.f * d, 1.f / 60.f, 20.f * d);
        near(f.yaw, settled, "follow: still again within the dead zone");
    }

    // the culling turned ahead of the head: a turn scaled about its own axis
    {
        const float d = 0.01745329f;
        const Pose t = fromAngles(10.f * d, 0.f, 0.f);
        float yaw, pitch;
        lookAngles(scaledTurn(t, 2.f), yaw, pitch);
        near(yaw, 20.f * d, "scaled turn: twice");
        lookAngles(scaledTurn(t, 0.5f), yaw, pitch);
        near(yaw, 5.f * d, "scaled turn: half");
        near(turnAngle(fromAngles(30.f * d, 0.f, 0.f)), 30.f * d, "turn angle");
        near(turnAngle(scaledTurn(t, 0.f)), 0.f, "scaled turn: none");
        // a head turned 150 degrees, then ahead by a frame's turn of 5 degrees more
        const Pose head = fromAngles(150.f * d, 0.f, 0.f), next = fromAngles(155.f * d, 0.f, 0.f);
        const Pose turn = multiply(next, conjugate(head));
        lookAngles(multiply(scaledTurn(turn, 1.f), next), yaw, pitch);
        near(yaw, 160.f * d, "ahead of a head turned 150 degrees");
    }

    // a calmer in-engine cutscene camera (R2_VR_CUTSCENE_CAM)
    {
        const float d = 0.01745329f;
        // two eyes 64 mm apart of a head turned 40 degrees right, leaning 20 cm left and 10 cm up
        const Pose head = fromAngles(40.f * d, 10.f * d, 0.f, -0.2f, 0.1f, 0.f);
        const auto R = rotation(head);
        Pose eyes[2] = {head, head};
        for (int e = 0; e < 2; ++e) {
            const float ex = e == 0 ? -0.032f : 0.032f;
            eyes[e].x += R[0] * ex, eyes[e].y += R[3] * ex, eyes[e].z += R[6] * ex;
        }
        const Pose mid = middleOf(eyes);
        near(mid.x, -0.2f, "middle x"), near(mid.y, 0.1f, "middle y"), near(mid.z, 0.f, "middle z");
        // mode 1: the turn stays, the lean goes, the eyes stay 64 mm apart along the head's x
        Pose m1[2] = {eyes[0], eyes[1]};
        rotationOnly(m1);
        near(m1[0].x + m1[1].x, 0.f, "turn only: no lean x"), near(m1[0].y + m1[1].y, 0.f, "turn only: no lean y");
        near(std::hypot(m1[1].x - m1[0].x, m1[1].y - m1[0].y, m1[1].z - m1[0].z), 0.064f, "turn only: the eyes' separation");
        near(m1[0].qy, eyes[0].qy, "turn only: the turn kept");
        float yaw, pitch;
        // mode 2: recentred on the head at the cut: the head then looks straight ahead (yaw 0, its pitch
        // kept) from the origin; a later 20-degree turn to the right moves the view 20 degrees
        const Pose ref = seatOf(mid);
        Pose m2[2] = {eyes[0], eyes[1]};
        recentred(ref, m2);
        const Pose at = middleOf(m2);
        lookAngles(at, yaw, pitch);
        near(yaw, 0.f, "recentred: ahead at the cut"), near(pitch, 10.f * d, "recentred: pitch kept");
        near(at.x, 0.f, "recentred: at the origin x"), near(at.y, 0.f, "recentred: y"), near(at.z, 0.f, "recentred: z");
        Pose later[2] = {multiply(fromAngles(20.f * d, 0.f, 0.f), eyes[0]), multiply(fromAngles(20.f * d, 0.f, 0.f), eyes[1])};
        later[0].x = eyes[0].x, later[0].y = eyes[0].y, later[0].z = eyes[0].z;  // (turned about the vertical, in place)
        later[1].x = eyes[1].x, later[1].y = eyes[1].y, later[1].z = eyes[1].z;
        // (fromAngles' yaw: positive looks right; applied in the seat's frame, about its vertical)
        recentred(ref, later);
        lookAngles(middleOf(later), yaw, pitch);
        if (!(std::abs(yaw - 20.f * d) < 0.5f * d)) fails++, printf("FAIL recentred: the head's turn after the cut (%g)\n", yaw / d);
        // the cut detector: a camera gliding 0.5 units and 1 degree a sample is no cut; a 30-unit jump is,
        // and so is a 90-degree turn (after a glide that set the new shot's pace); repeated samples are
        // left out
        CutDetector cd;
        float p[3] = {0.f, 0.f, 0.f}, f[3] = {0.f, 0.f, -1.f};
        int cuts = 0;
        for (int i = 0; i < 40; i++) {
            p[2] -= 0.5f;
            const float a = float(i) * d;
            f[0] = std::sin(a), f[2] = -std::cos(a);
            cuts += cd.sample(p, f);
            cuts += cd.sample(p, f);  // (a retrace without a new frame)
        }
        if (cuts) fails++, printf("FAIL cut detector: a glide taken for a cut (%d)\n", cuts);
        p[0] += 30.f;
        if (!cd.sample(p, f)) fails++, printf("FAIL cut detector: a 30-unit jump\n");
        for (int i = 0; i < 10; i++) p[2] -= 0.5f, cuts += cd.sample(p, f);
        f[0] = 1.f, f[2] = 0.f;
        if (!cd.sample(p, f)) fails++, printf("FAIL cut detector: a 90-degree turn\n");
        if (cuts || cd.cuts != 2) fails++, printf("FAIL cut detector: %d extra cuts, %u in all\n", cuts, cd.cuts);
        // a fast camera (8 units a sample) does not cut on its own speed; 6 x faster does
        CutDetector fast;
        for (int i = 0; i < 20; i++) p[0] += 8.f, cuts += fast.sample(p, f);
        if (cuts) fails++, printf("FAIL cut detector: a fast camera taken for a cut\n");
        p[0] += 60.f;
        if (!fast.sample(p, f)) fails++, printf("FAIL cut detector: a jump of 7.5 x a fast camera's step\n");
    }

    printf(fails ? "%d FAILED\n" : "vr head pose: all passed\n", fails);
    return fails ? 1 : 0;
}
