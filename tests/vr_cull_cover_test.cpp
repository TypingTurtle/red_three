// Culling where the head looks (vr/openxr.cpp noteCull): does the culling volume a frame is culled with
// hold the eyes that frame is drawn with, while the head turns? The game culls in its camera update,
// before the frame's first draw, with the volume made from the eyes of the frame before; the frame is
// drawn with its own eyes. Anything outside that volume but inside an eye is missing for that frame
// (pop-in at the leading edge). This feeds the real openxr.cpp (its object file, through testViews as
// the stereo test does) a head that is still, turns at a steady rate and stops, at a given frame rate,
// with the tester's headset's frustums, and measures each frame how far the eyes reach past the volume
// (degrees; 0 or less: covered) and the volume's size (its tangents' area against the exact fit of a
// still head: the cost in draws grows with it).
//
// Build (BUILD: a configured build directory; DAWN: Dawn's headers):
//   clang++ -std=c++20 -O2 -I src/runtime -I extern/aurora/include -I extern/openxr/include -isystem $DAWN \
//       tests/vr_cull_cover_test.cpp $BUILD/CMakeFiles/red_two.dir/src/runtime/vr/openxr.cpp.o -no-pie \
//       -o /tmp/vr_cull_cover_test -lpthread
//   /tmp/vr_cull_cover_test       (every setting below at 120, 240 and 360 degrees a second, 60/40/30 frames a second)
#include "runtime.h"
#include "settings.h"
#include "vr/openxr.h"

#include <aurora/vr_hooks.hpp>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// --- what openxr.cpp needs from the rest of the program -------------------------------------
namespace rt {
void logf(const char*, const char*, ...) {}
u64 g_testTb = 0;
u64 tbNow() { return g_testTb; }
namespace settings {
Settings& get() {
    static Settings s;
    return s;
}
}  // namespace settings
}  // namespace rt
// Aurora's frame number (R2_VR_PACE tags each picture with it; not used here)
namespace aurora::gfx {
uint32_t current_frame() noexcept { return 0; }
}  // namespace aurora::gfx
namespace aurora::vr {
Hooks& hooks() noexcept {
    static Hooks h;
    return h;
}
wgpu::Texture screen_picture() noexcept { return {}; }
// the in-game menu in the headset (Aurora patch 0149): never asked for here
wgpu::Texture menu_picture() noexcept { return {}; }
void want_menu_picture() noexcept {}
void menu_picture_extent(uint32_t& w, uint32_t& h) noexcept { w = h = 0; }
}  // namespace aurora::vr
extern "C" void wgpuTextureRelease(WGPUTexture) {}

using namespace rt::vr;
constexpr float kDeg = 0.01745329f;

// The tester's headset (session log of November 30): left eye -49.2..39.5 sideways, 38.4 up, 50.3 down; the right mirrored
static xr::Views eyesAt(float yawDeg) {
    xr::Views v;
    const Pose head = fromAngles(yawDeg * kDeg, 0.f, 0.f);
    const auto r = rotation(head);
    for (int e = 0; e < 2; ++e) {
        const float ex = (e == 0 ? -0.5f : 0.5f) * 0.063f;
        v.pose[e] = head;
        v.pose[e].x = r[0] * ex, v.pose[e].y = r[3] * ex, v.pose[e].z = r[6] * ex;
        v.fov[e] = e == 0 ? Fov{-49.2f * kDeg, 39.5f * kDeg, 38.4f * kDeg, -50.3f * kDeg}
                          : Fov{-39.5f * kDeg, 49.2f * kDeg, 38.4f * kDeg, -50.3f * kDeg};
    }
    return v;
}

// how far (degrees) the eyes reach past the volume: the edges of both frustums against its sides
static float pastVolume(const xr::Views& v, const CullView& c) {
    float worst = -90.f;
    const Pose toVol = conjugate(c.turn);
    for (int e = 0; e < 2; ++e) {
        const auto t = tangents(v.fov[e]);  // left, right, up, down (tangents)
        const auto R = rotation(normalized(multiply(toVol, v.pose[e])));
        for (int i = 0; i <= 8; ++i)
            for (int j = 0; j <= 8; ++j) {
                if (i != 0 && i != 8 && j != 0 && j != 8) continue;  // (the frustum's edge)
                const float d[3] = {t[0] + (t[1] - t[0]) * i / 8.f, t[3] + (t[2] - t[3]) * j / 8.f, -1.f};
                const float o[3] = {R[0] * d[0] + R[1] * d[1] + R[2] * d[2], R[3] * d[0] + R[4] * d[1] + R[5] * d[2],
                                    R[6] * d[0] + R[7] * d[1] + R[8] * d[2]};
                if (o[2] >= -1e-4f) return 180.f;  // (beside or behind the volume's apex)
                const float ax = std::atan(std::abs(o[0] / -o[2])) - std::atan(c.tanX);
                const float ay = std::atan(std::abs(o[1] / -o[2])) - std::atan(c.tanY);
                worst = std::max(worst, std::max(ax, ay) / kDeg);
            }
    }
    return worst;
}

// one setting (its switches read once: a process each): still 30 frames, turning `rate` degrees a second
// for 1.5 s, still again for 30 frames
static void run(float rate, float fps) {
    const double dt = 1.0 / fps;
    double t = 10.0;
    float yaw = 0.f;
    CullView prev{};
    bool have = false;
    float worstStart = -90.f, worstSteady = -90.f, worstStop = -90.f, areaStill = 0.f, areaTurn = 0.f, areaExact = 0.f;
    int nTurn = 0;
    const int still = 30, turning = int(1.5 * fps);
    for (int f = 0; f < still + turning + still; ++f) {
        const bool turningNow = f >= still && f < still + turning;
        if (turningNow) yaw += float(rate * dt);
        rt::g_testTb = rt::u64(t * double(rt::kTbClock));
        const xr::Views v = eyesAt(yaw);
        // this frame is culled with the volume from the frame before, drawn with these eyes
        if (have) {
            const float past = pastVolume(v, prev);
            if (f >= still && f < still + 4) worstStart = std::max(worstStart, past);
            else if (f >= still + 4 && f < still + turning) worstSteady = std::max(worstSteady, past);
            else if (f >= still + turning && f < still + turning + 6) worstStop = std::max(worstStop, past);
        }
        xr::testViews(v);  // (as the stereo test, at the frame's first draw)
        CullView c;
        if (xr::cullView(c)) {
            prev = c, have = true;
            const float area = c.tanX * c.tanY;
            if (f == still - 1) {
                areaStill = area;
                const CullView exact = cullView(v.pose, v.fov, 0.f);
                areaExact = exact.tanX * exact.tanY;
            }
            if (turningNow && f >= still + 4) areaTurn += area, nTurn++;
        }
        t += dt;
    }
    printf("  %3.0f deg/s at %2.0f fps: past the volume (degrees) turn start %+5.1f, turning %+5.1f, stop %+5.1f; "
           "volume x%.2f still, x%.2f turning (exact fit = 1)\n",
           rate, fps, worstStart, worstSteady, worstStop, areaStill / areaExact, nTurn ? areaTurn / nTurn / areaExact : 0.f);
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) {
        for (const float rate : {120.f, 240.f, 360.f})
            for (const float fps : {60.f, 40.f, 30.f}) run(rate, fps);
        return 0;
    }
    struct Setting {
        const char* name;
        const char* env;
    };
    const Setting settings[] = {
        {"as it was (lead 1, margin 3 degrees, slack 1)", ""},
        {"no lead (R2_VR_CULL_LEAD=0)", "R2_VR_CULL_LEAD=0"},
        {"exact fit (R2_VR_CULL_LEAD=0 R2_VR_CULL_MARGIN=0 R2_VR_CULL_SLACK=0)", "R2_VR_CULL_LEAD=0 R2_VR_CULL_MARGIN=0 R2_VR_CULL_SLACK=0"},
        {"lead only (R2_VR_CULL_MARGIN=0 R2_VR_CULL_SLACK=0)", "R2_VR_CULL_MARGIN=0 R2_VR_CULL_SLACK=0"},
        {"margin 1 (R2_VR_CULL_MARGIN=1)", "R2_VR_CULL_MARGIN=1"},
        {"margin 2 (R2_VR_CULL_MARGIN=2)", "R2_VR_CULL_MARGIN=2"},
        {"margin 1, slack 0.5 (R2_VR_CULL_MARGIN=1 R2_VR_CULL_SLACK=0.5)", "R2_VR_CULL_MARGIN=1 R2_VR_CULL_SLACK=0.5"},
        {"half the lead (R2_VR_CULL_LEAD=0.5 R2_VR_CULL_SLACK=0.67)", "R2_VR_CULL_LEAD=0.5 R2_VR_CULL_SLACK=0.67"},
        {"half the lead, margin 2 (R2_VR_CULL_LEAD=0.5 R2_VR_CULL_SLACK=0.67 R2_VR_CULL_MARGIN=2)",
         "R2_VR_CULL_LEAD=0.5 R2_VR_CULL_SLACK=0.67 R2_VR_CULL_MARGIN=2"},
    };
    for (const auto& s : settings) {
        if (argc > 1 && !strstr(s.env, argv[1]) && strcmp(argv[1], "all")) continue;
        printf("%s\n", s.name);
        fflush(stdout);
        const std::string cmd = std::string("env ") + s.env + " " + argv[0] + " child";
        if (system(cmd.c_str()) != 0) return 1;
    }
    return 0;
}
