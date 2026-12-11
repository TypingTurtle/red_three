// R2_VR_EYE_RES (vr/openxr.cpp, eyeResolution / eyeRenderTarget), headless: the size each eye is
// asked at for each form of the switch, the render target that gives it and the eye image Aurora's
// display copy then makes, with the stereo test's eyes (R2_STEREO_TEST: no session needed) given the
// test headset's frustum (left eye -49.2..39.5 degrees across, 38.4 up, 50.3 down: a shape of 0.993)
// and a headset's 2688x2688 as the recommended size. R2_TEST_COPY=<w>x<lines>[,...] gives the display
// copies seen first (noteDisplayCopy; Rebel Strike's missions: 512 of 640 columns, 450 of 480 lines).
// Checks: off when unset or not understood; hmd at the recommended height made the nearest whole
// multiple of the copied lines (2880 before any copy, 2700 in a mission) and as wide as the frustum
// (square pixels); <W>x<H> exact; a scale; the 8192-pixel and widest-shape limits on the render
// target; the frustum's shape taken from the eyes once seen (before them the recommended size's); a
// letterboxed copy (304 lines) changes nothing; no size without the stereo test or a session. For
// each size the render target is put through Aurora's own arithmetic (efb.cpp calculate_size,
// gx.cpp map_logical_scissor, GXFrameBuffer.cpp copy_disp) and the eye image it gives must be the
// size asked.
//
// Build (from the repository; Dawn's headers for openxr.cpp's includes):
//   clang++ -std=c++20 -O2 -I src/runtime -I extern/aurora/include -I extern/openxr/include \
//       -isystem <dawn>/include -isystem <imgui> -c src/runtime/vr/openxr.cpp -o /tmp/openxr.o
//   clang++ -std=c++20 -O2 -I src/runtime -I extern/aurora/include -I extern/openxr/include \
//       -isystem <dawn>/include tests/vr_eye_res_test.cpp /tmp/openxr.o -no-pie -o /tmp/vr_eye_res_test -lpthread
//   /tmp/vr_eye_res_test
#include "runtime.h"
#include "settings.h"
#include "vr/openxr.h"

#include <aurora/vr_hooks.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// --- what openxr.cpp needs from the rest of the program --------------------------------------
namespace rt {
void logf(const char* tag, const char* fmt, ...) {
    if (!getenv("R2_TEST_VERBOSE") && strncmp(fmt, "R2_VR_EYE_RES", 13) != 0) return;
    va_list a;
    va_start(a, fmt);
    printf("  [%s] ", tag);
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
}
static const auto s_t0 = std::chrono::steady_clock::now();
u64 tbNow() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - s_t0).count()) * 81 / 2000;
}
namespace settings {
Settings& get() {
    static Settings s;
    return s;
}
}  // namespace settings
double viRate() { return 60000.0 / 1001.0; }  // (R2_GAME_HZ=hmd's lock: not used here)
void viTrim(int64_t) {}
}  // namespace rt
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
extern "C" void wgpuTextureAddRef(WGPUTexture) {}
extern "C" void wgpuDeviceRelease(WGPUDevice) {}
extern "C" void wgpuCommandEncoderRelease(WGPUCommandEncoder) {}

// The eye image Aurora makes from a render target given as a scale and an aspect, for a display copy
// copyW x lines of the logical 640x480 (from its left edge): the eye is half the XFB across
static void eyeImage(float scale, float aspect, uint32_t copyW, uint32_t lines, uint32_t& w, uint32_t& h) {
    const auto extent = [](double v) { return uint32_t(std::max(1.0, std::round(v))); };
    const uint32_t fbH = extent(480.0 * double(scale)), fbW = extent(fbH * double(aspect));  // efb.cpp calculate_size
    const float sx = float(fbW) / 640.f, sy = float(fbH) / 480.f;                            // gx.cpp target_scales
    w = uint32_t(std::ceil(float(copyW) * sx)) / 2;  // map_logical_scissor's width; onFrameEncode's half
    h = uint32_t(float(lines) * sy + 0.5f);          // GXFrameBuffer.cpp copy_disp's xfbHeight
}

// one case in this process: prints "SIZE <before eyes> <after eyes> <eye image after>" (w x h, 0x0
// when off)
static int child() {
    uint32_t copyW = 640, lines = 480;
    if (const char* c = getenv("R2_TEST_COPY")) {
        for (const char* p = c; p && *p; p = strchr(p, ',') ? strchr(p, ',') + 1 : nullptr) {
            unsigned a = 0, b = 0;
            if (sscanf(p, "%ux%u", &a, &b) != 2) continue;
            rt::vr::xr::noteDisplayCopy(a, b);
            if (b >= 400) copyW = a, lines = b;  // (the full-height picture's)
        }
    }
    uint32_t w0 = 0, h0 = 0, w1 = 0, h1 = 0, iw = 0, ih = 0;
    if (!rt::vr::xr::eyeResolution(w0, h0)) w0 = h0 = 0;
    // the stereo test's eyes (gx_bridge.cpp stereoTestFrame -> testViews), the test headset's frustum
    const float d = 0.01745329f;
    rt::vr::xr::Views v;
    v.fov[0] = rt::vr::Fov{-49.2f * d, 39.5f * d, 38.4f * d, -50.3f * d};
    v.fov[1] = rt::vr::Fov{-39.5f * d, 49.2f * d, 38.4f * d, -50.3f * d};
    v.pose[1].x = 0.063f;
    rt::vr::xr::testViews(v);
    if (!rt::vr::xr::eyeResolution(w1, h1)) w1 = h1 = 0;
    float scale = 0.f, aspect = 0.f;
    if (rt::vr::xr::eyeRenderTarget(scale, aspect)) {
        eyeImage(scale, aspect, copyW, lines, iw, ih);
        printf("  target scale %g aspect %.6f (%.0f lines)\n", double(scale), double(aspect), double(scale) * 480.0);
    }
    printf("SIZE %ux%u %ux%u %ux%u\n", w0, h0, w1, h1, iw, ih);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    struct Case {
        const char* env;     // the environment of the run
        const char* before;  // the size asked before any eyes were seen
        const char* after;   // ... after the stereo test's eyes (and the eye image must be this size)
        const char* what;
    } cases[] = {
        {"R2_STEREO_TEST=0.063,1", "0x0", "0x0", "unset: off"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450", "0x0", "0x0", "unset, a mission's copy: off"},
        {"R2_STEREO_TEST=0.063,1 R2_VR_EYE_RES=nonsense", "0x0", "0x0", "not understood: off"},
        {"R2_VR_EYE_RES=hmd", "0x0", "0x0", "no stereo test, no session: off"},
        // before any display copy: the whole 640x480, as before
        {"R2_STEREO_TEST=0.063,1 R2_VR_EYE_RES=hmd", "2880x2880", "2859x2880",
         "hmd, no copy yet: 2688 lines made 2880 (6 x 480); width from the frustum (0.993)"},
        {"R2_STEREO_TEST=0.063,1 R2_VR_EYE_RES=2688x2688", "2688x2688", "2688x2688", "exact, no copy yet"},
        {"R2_STEREO_TEST=0.063,1 R2_VR_EYE_RES=3000x1000", "1185x1000", "1185x1000", "held to 64:27, no copy yet"},
        // a mission's display copy: 512 of 640 columns, 450 of 480 lines
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450 R2_VR_EYE_RES=hmd", "2700x2700", "2681x2700",
         "hmd in a mission: 2688 lines made 2700 (6 x 450, render scale 6)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450 R2_VR_EYE_RES=2688x2688", "2688x2688", "2688x2688",
         "exact in a mission (render scale 5.97: 2867 lines, 6720 wide)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450 R2_VR_EYE_RES=1.25", "3150x3150", "3128x3150",
         "scale 1.25 in a mission: 3360 lines made 3150 (7 x 450)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450 R2_VR_EYE_RES=0.75", "1800x1800", "1787x1800",
         "scale 0.75 in a mission: 2016 lines made 1800 (4 x 450)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450 R2_VR_EYE_RES=5000x5000", "3276x3276", "3276x3276",
         "held to 8192 pixels each way (the render target: 8190 wide)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450 R2_VR_EYE_RES=3000x1000", "1011x1000", "1011x1000",
         "held to 64:27 (the render target's shape)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450,512x304 R2_VR_EYE_RES=hmd", "2700x2700", "2681x2700",
         "a letterboxed copy after: the target stays (logged once)"},
        {"R2_STEREO_TEST=0.063,1 R2_TEST_COPY=512x450,640x480 R2_VR_EYE_RES=hmd", "2880x2880", "2859x2880",
         "back to a whole 640x480 copy: re-derived"},
    };
    int failed = 0;
    for (const Case& c : cases) {
        const std::string cmd = std::string("env -u R2_VR_EYE_RES -u R2_STEREO_TEST -u R2_TEST_COPY ") + c.env + " " + argv[0] + " child";
        FILE* p = popen(cmd.c_str(), "r");
        char line[512], before[64] = "?", after[64] = "?", image[64] = "?";
        while (p && fgets(line, sizeof line, p)) {
            if (!strncmp(line, "SIZE ", 5)) sscanf(line + 5, "%63s %63s %63s", before, after, image);
            else fputs(line, stdout);
        }
        if (p) pclose(p);
        const bool ok = !strcmp(before, c.before) && !strcmp(after, c.after) && !strcmp(image, c.after);
        failed += !ok;
        printf("%s %-62s before eyes %-10s after %-10s eye image %-10s (want %s, %s): %s\n", ok ? "ok  " : "FAIL", c.env, before,
               after, image, c.before, c.after, c.what);
    }
    printf("%s: %d of %zu cases wrong\n", failed ? "FAIL" : "PASS", failed, sizeof cases / sizeof cases[0]);
    return failed ? 1 : 0;
}
