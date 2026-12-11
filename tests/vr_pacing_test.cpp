// The headset's frame pacing (vr/openxr.cpp), headless: the real openxr.cpp against its stand-in
// runtime (R2_VR_FAKE_XR, refreshing at 90 Hz), a stand-in game thread kept to 59.94 Hz by a frame
// queue like Rebel Strike's own flip (0x80009EA8: it waits while 2 frames wait to be shown; each
// retrace shows one), and a stand-in render thread. Runs the frame loop on the game's thread (as
// before) and on its own thread (R2_VR_PACE=1) and prints the game's frame rate for each. Toasts
// (gfx::toast) come at set times, one of them while the VR screen shows: the stand-in runtime logs
// the toast's quad layer (place, size, how long it showed) and counts frames with it in its line.
// The cutscene skip indicator (menu.cpp: "HOLD B TO SKIP", "SKIPPING") too: B held 3-4 s, then
// skipping 4-7 s (the toast at 5 s shows with it), and on the VR screen held 15-16 s, skipping 16-18 s
// (with the toast at 16 s): the stand-in runtime logs its quad (place, against the toast's) and counts
// frames with it misplaced or overlapping the toast.
// R2_GAME_HZ=hmd and hmd/2 (two more runs, the frame loop on its own thread): the stand-in game at the
// headset's refresh (openxr.cpp headsetRefreshHz: the stand-in runtime offers XR_FB_display_refresh_rate)
// or half of it, its retrace off the headset's clock by R2_TEST_DRIFT_PPM (-500 parts in a million: slower, as a
// host timer is not the headset's clock) and moved by the frame thread's lock (rt::viTrim, taken as
// hw.cpp takes it). From 3 s on, how many refreshes each picture was shown for: at hmd every picture
// once, at hmd/2 every picture twice, none 1 or 3 times. The same once more with the lock off
// (R2_VR_HZ_LOCK=0), for comparison only (the drift then slips the cadence now and then).
// Windows' waits (R2_VR_FAKE_XR_COARSE=<tick ms>, openxr.cpp "precise waits": the frame thread's
// condition variable and the stand-in runtime's sleep wake as on Windows, the timeout rounded up to
// whole ms and then to the tick): hmd/2 and hmd with a 1 ms tick (timeBeginPeriod(1)), hmd/2 with
// 15.625 ms (without it), and hmd/2 with the old wait (R2_VR_PACE_COARSE=1, comparison only: each
// picture shown again costs two refreshes). In every run checked, the headset's frames from 3 s on
// must come at ~90 Hz (at most 3% of refreshes missed).
// R2_VR_SCREEN_CURVE=3 (one more run, the frame loop on its own thread): the VR screen (14-22 s) as a
// cylinder layer; the stand-in runtime checks its fields against the screen's settings (its middle at
// the screen's distance and height, its width along the curve the screen's width, both eyes, the
// screen's image) and counts the frames with it.
// R2_TEST_FONT=<font.ttf>: the font the toast is drawn with (menu.cpp passes the window's).
// The head turns at a constant speed (R2_TEST_TURN deg/s, default 120; the stand-in runtime's third
// value) and the render thread runs a frame's end while the game's thread has begun the next one, as
// Aurora's does (two frames in flight). Each picture carries the yaw it was drawn with; for every
// headset frame showing the eyes' layer the test checks that the layer's pose is the one its picture
// was drawn with (the compositor turns the picture by the difference between that pose and the head
// at display time: any mismatch is the world jumping by that angle) and measures how far from its
// eyes' time each picture is shown (what reprojection has to make up for).
//
// Build (from the repository; BUILD: a configured build directory, for openxr.cpp's object file
// and Dawn's headers):
//   clang++ -std=c++20 -O2 -I src/runtime -I extern/aurora/include -I extern/openxr/include \
//       -isystem <dawn>/include tests/vr_pacing_test.cpp \
//       $BUILD/CMakeFiles/red_two.dir/src/runtime/vr/openxr.cpp.o -no-pie -o /tmp/vr_pacing_test -lpthread
//   /tmp/vr_pacing_test            (both orderings; R2_TEST_WORK=<logic>,<draws>,<render> ms per frame;
//                                  R2_TEST_TURN=<deg/s> the head's turn)
#include "runtime.h"
#include "settings.h"
#include "vr/openxr.h"

#include <aurora/vr_hooks.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// --- what openxr.cpp needs from the rest of the program --------------------------------------
namespace rt {
static bool s_verbose = false;
void logf(const char* tag, const char* fmt, ...) {
    if (!s_verbose && strstr(fmt, "30 s") == nullptr && strstr(fmt, "toast") == nullptr && strstr(fmt, "skip indicator") == nullptr &&
        strstr(fmt, "cylinder") == nullptr)
        return;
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
// the stand-in game's retrace (R2_GAME_HZ=hmd runs): its rate as the game set it, and the lock's moves
static std::atomic<double> s_viRate{60000.0 / 1001.0};
static std::atomic<int64_t> s_trimNs{0};
double viRate() { return s_viRate.load(); }
void viTrim(int64_t ns) { s_trimNs.fetch_add(ns); }
}  // namespace rt
// Aurora's frame number (aurora_end_frame counts it): the stand-in game's frames
static std::atomic<uint32_t> s_auroraFrame{0};
namespace aurora::gfx {
uint32_t current_frame() noexcept { return s_auroraFrame.load(); }
}  // namespace aurora::gfx
namespace aurora::vr {
Hooks& hooks() noexcept {
    static Hooks h;
    return h;
}
// the VR screen (cutscenes, menus) from 14 to 22 s into each run: the toast must show over its quad too
std::atomic<bool> s_screen{false};
wgpu::Texture screen_picture() noexcept {
    return s_screen ? wgpu::Texture::Acquire(reinterpret_cast<WGPUTexture>(uintptr_t(0x2000))) : wgpu::Texture{};
}
// the in-game menu in the headset (Aurora patch 0149): never asked for here
wgpu::Texture menu_picture() noexcept { return {}; }
void want_menu_picture() noexcept {}
void menu_picture_extent(uint32_t& w, uint32_t& h) noexcept { w = h = 0; }
}  // namespace aurora::vr
extern "C" void wgpuTextureRelease(WGPUTexture) {}
extern "C" void wgpuTextureAddRef(WGPUTexture) {}
extern "C" void wgpuDeviceRelease(WGPUDevice) {}
extern "C" void wgpuCommandEncoderRelease(WGPUCommandEncoder) {}

using Clock = std::chrono::steady_clock;
using ms = std::chrono::duration<double, std::milli>;

static void busy(double millis) {  // work: the thread takes that long (asleep: the test machine may have 2 cores)
    std::this_thread::sleep_until(Clock::now() + std::chrono::duration_cast<Clock::duration>(ms(millis)));
}

static double yawOf(const rt::vr::Pose& p) { return 2.0 * std::atan2(double(p.qy), double(p.qw)); }
static double wrapped(double a) { return std::remainder(a, 6.283185307179586); }  // (-pi .. pi)

// one ordering, `secs` seconds: frames a second the game made
static double run(double secs, double logic, double draws, double render) {
    rt::vr::xr::preInit(nullptr);
    rt::vr::xr::postInit();
    if (const char* f = getenv("R2_TEST_FONT")) rt::vr::xr::toastFont(f);  // (menu.cpp gives the window's font)
    auto& hooks = aurora::vr::hooks();
    // render thread: each frame handed to it takes `render` ms, then the frame's end (Aurora's hooks)
    // (frames ended in order, each picture's handle 0x100000 + 16 x its frame; drawnYaw[frame]: the
    // yaw it was drawn with - the last eyes the game set, as Aurora keeps its stereo state)
    std::mutex m;
    std::condition_variable cv;
    int queued = 0;
    bool stop = false;
    std::vector<double> drawnYaw;
    std::thread renderer([&] {
        uint32_t frame = 0;
        for (;;) {
            {
                std::unique_lock l{m};
                cv.wait(l, [&] { return queued > 0 || stop; });
                if (stop) break;
                queued--;
            }
            busy(render);
            const wgpu::Texture picture =
                wgpu::Texture::Acquire(reinterpret_cast<WGPUTexture>(uintptr_t(0x100000) + 16 * uintptr_t(frame++)));
            hooks.frameEncode(wgpu::Device{}, wgpu::CommandEncoder{}, picture, 2048, 1024);
            hooks.frameSubmitted(wgpu::Device{});
        }
    });
    // the game: its retraces (59.94 Hz) show one waiting frame each; its flip waits while 2 wait.
    // R2_GAME_HZ=hmd | hmd/2: at the headset's refresh or half of it, drifting R2_TEST_DRIFT_PPM off it,
    // each retrace moved by the lock as hw.cpp moves it (at most 1/32 of a period)
    double gameHz = 59.94;
    const char* hmd = getenv("R2_GAME_HZ");
    if (hmd) {
        const double refresh = rt::vr::xr::headsetRefreshHz(5000);
        gameHz = !strcmp(hmd, "hmd/2") ? refresh / 2.0 : refresh;
        rt::s_viRate = gameHz;
    }
    const double drift = hmd ? (getenv("R2_TEST_DRIFT_PPM") ? atof(getenv("R2_TEST_DRIFT_PPM")) : -500.0) : 0.0;
    const double retrace = 1000.0 / (gameHz * (1.0 + drift * 1e-6));
    const auto start = Clock::now();
    std::deque<Clock::time_point> waiting;  // frames copied, not shown yet
    double nextRetrace = retrace;
    const auto showDue = [&](double now) {
        while (nextRetrace <= now) {
            if (!waiting.empty()) waiting.pop_front();
            const double most = retrace / 32.0;
            nextRetrace += retrace + std::clamp(double(rt::s_trimNs.exchange(0)) / 1e6, -most, most);
        }
    };
    uint64_t frames = 0, stereo = 0;
    double yaw = 0.0;
    double firstAt = -1.0;
    int toasts = 0;
    while (ms(Clock::now() - start).count() < secs * 1000.0) {
        // toasts (gfx::toast: an F10 capture) at 5, 10 (replaced at 11), 16 (on the VR screen) and 26 s
        const double at = ms(Clock::now() - start).count() / 1000.0;
        static const double kToastAt[] = {5.0, 10.0, 11.0, 16.0, 26.0};
        if (toasts < 5 && at >= kToastAt[toasts]) {
            const std::string text = "Frame captured: gx_frame_" + std::to_string(1000 + toasts) + ".txt";
            rt::vr::xr::toast(text.c_str());
            toasts++;
        }
        aurora::vr::s_screen = !hmd && at >= 14.0 && at < 22.0;  // (the hmd runs: the eyes throughout, for their cadence)
        // the skip indicator (menu.cpp, each frame: cinematicHoldProgress(), cinematicSkip())
        const float hold = at >= 3.0 && at < 4.0 ? float(at - 3.0) : at >= 15.0 && at < 16.0 ? float(at - 15.0) : 0.f;
        rt::vr::xr::skipIndicator(hold, (at >= 4.0 && at < 7.0) || (at >= 16.0 && at < 18.0));
        busy(logic);  // the game's logic, to its first draw
        rt::vr::xr::Views v;
        if (rt::vr::xr::beginFrame(v)) stereo++, yaw = yawOf(v.pose[0]);  // (the headset's frame loop, at the first draw)
        busy(draws);  // the draws, to the copy to the XFB
        {
            std::lock_guard l{m};
            drawnYaw.push_back(yaw);
            queued++;
            s_auroraFrame++;  // (aurora_end_frame: the render thread ends it when it gets to it)
        }
        cv.notify_one();
        double now = ms(Clock::now() - start).count();
        showDue(now);
        waiting.push_back(Clock::now());
        while (waiting.size() >= 2) {  // (the flip's wait: until a retrace shows one)
            std::this_thread::sleep_until(start + std::chrono::duration_cast<Clock::duration>(ms(nextRetrace)));
            showDue(ms(Clock::now() - start).count());
        }
        if (stereo == 1 && firstAt < 0.0) firstAt = ms(Clock::now() - start).count(), frames = 0;
        frames++;
    }
    {
        std::lock_guard l{m};
        stop = true;
    }
    cv.notify_one();
    renderer.join();
    const double elapsed = (ms(Clock::now() - start).count() - std::max(0.0, firstAt)) / 1000.0;
    // every headset frame with the eyes' layer: its pose against the one its picture was drawn with,
    // and the picture's age when shown
    {
        const auto shown = rt::vr::xr::fakeShown();
        uint64_t n = 0, wrong = 0, unknown = 0;
        double errMax = 0.0, errSum = 0.0, dtMax = 0.0, dtSum = 0.0, firstMax = 0.0;
        std::vector<bool> seen(drawnYaw.size());
        const double perMs = rt::vr::xr::fakeHeadYaw(1'000'000);  // radians a ms
        for (const auto& f : shown) {
            const uint64_t k = (f.picture - 0x100000) / 16;
            if (f.picture < 0x100000 || k >= drawnYaw.size()) {
                unknown++;
                continue;
            }
            n++;
            const double err = std::abs(wrapped(f.yaw - drawnYaw[k])) * 57.29578;  // the world's jump with reprojection
            wrong += err > 1e-3;
            errMax = std::max(errMax, err), errSum += err;
            const double dt = perMs != 0.0 ? wrapped(rt::vr::xr::fakeHeadYaw(f.displayTime) - drawnYaw[k]) / perMs : 0.0;  // ms
            dtMax = std::max(dtMax, std::abs(dt)), dtSum += dt;
            if (!seen[k]) seen[k] = true, firstMax = std::max(firstMax, std::abs(dt));  // (its first showing)
        }
        // R2_GAME_HZ=hmd: from 3 s on, how many refreshes each picture was shown for - from its first
        // showing to the next picture's (a refresh the frame thread missed shows the last picture
        // again: it counts); a picture whose time on screen includes a refresh the frame thread missed
        // (it woke late: the 2-core test machine's sleeps), and the picture after it (it came during
        // the missed refresh, so it is shown a refresh late and for one less), are counted apart, not
        // in the cadence. The last picture (maybe cut off) is not counted.
        if (hmd && !shown.empty()) {
            uint64_t count[5] = {}, missedPictures = 0, missed = 0;
            const int64_t from = shown.front().displayTime + 3'000'000'000LL;
            const double period = 1e9 / rt::vr::xr::headsetRefreshHz(0);
            size_t i = 0;
            while (i < shown.size() && shown[i].displayTime < from) i++;
            bool afterMissed = false;
            while (i < shown.size()) {
                size_t j = i + 1;
                while (j < shown.size() && shown[j].picture == shown[i].picture) j++;
                if (j >= shown.size()) break;
                const long refreshes = std::lround(double(shown[j].displayTime - shown[i].displayTime) / period);
                const long listed = long(j - i);  // (the refreshes the frame thread submitted it for)
                if (refreshes != listed || afterMissed) {
                    missedPictures++, missed += uint64_t(refreshes - listed);
                } else {
                    count[std::clamp<long>(refreshes, 1, 5) - 1]++;
                }
                afterMissed = refreshes != listed;
                i = j;
            }
            // the headset's frames a second from 3 s on (each a refresh: ~90 unless frames came late)
            size_t k = 0;
            while (k < shown.size() && shown[k].displayTime < from) k++;
            if (shown.size() > k + 1)
                printf("HEADSET %.2f\n", double(shown.size() - 1 - k) * 1e9 / double(shown.back().displayTime - shown[k].displayTime));
            printf("CADENCE %llu %llu %llu %llu %llu %llu %llu\n", (unsigned long long)count[0], (unsigned long long)count[1],
                   (unsigned long long)count[2], (unsigned long long)count[3], (unsigned long long)count[4],
                   (unsigned long long)missedPictures, (unsigned long long)missed);
        }
        printf("POSES %llu %llu %llu %.4f %.4f %.2f %.2f %.2f\n", (unsigned long long)n, (unsigned long long)wrong,
               (unsigned long long)unknown, errMax, n ? errSum / double(n) : 0.0, dtMax, n ? dtSum / double(n) : 0.0, firstMax);
    }
    rt::vr::xr::shutdown();
    return double(frames) / elapsed;
}

int main(int argc, char** argv) {
    double logic = 3.0, draws = 7.0, render = 4.0;
    if (const char* w = getenv("R2_TEST_WORK")) sscanf(w, "%lf,%lf,%lf", &logic, &draws, &render);
    if (argc > 1 && !strcmp(argv[1], "child")) {
        rt::s_verbose = getenv("R2_TEST_VERBOSE") != nullptr;
        const double fps = run(argc > 2 ? atof(argv[2]) : 31.0, logic, draws, render);
        printf("RESULT %.1f\n", fps);
        return 0;
    }
    // each ordering in a process of its own (openxr.cpp reads its switches once)
    printf("game thread %.1f ms logic + %.1f ms draws a frame, render thread %.1f ms; headset 90 Hz, game 59.94 Hz\n", logic,
           draws, render);
    double result[2] = {};
    double turn = 120.0;
    if (const char* t = getenv("R2_TEST_TURN")) turn = atof(t);
    struct Poses {
        unsigned long long n = 0, wrong = 0, unknown = 0;
        double errMax = 0, errAvg = 0, dtMax = 0, dtAvg = 0, firstMax = 0;
    } poses[2];
    for (int pace = 0; pace < 2; ++pace) {
        const std::string cmd = std::string("env -u R2_GAME_HZ -u R2_VR_HZ_LOCK -u R2_VR_SCREEN_CURVE -u R2_VR_FAKE_XR_COARSE -u R2_VR_PACE_COARSE R2_VR_FAKE_XR=90,2,") + std::to_string(turn) +
                                " R2_VR_PACE=" + (pace ? "1" : "0") + " " + argv[0] + " child " + (argc > 1 ? argv[1] : "31");
        printf("%s:\n", pace ? "R2_VR_PACE=1 (frame loop on its own thread)" : "as before (frame loop on the game's thread)");
        fflush(stdout);
        FILE* p = popen(cmd.c_str(), "r");
        char line[1024];
        while (p && fgets(line, sizeof line, p)) {
            auto& q = poses[pace];
            if (!strncmp(line, "RESULT ", 7)) result[pace] = atof(line + 7);
            else if (!strncmp(line, "POSES ", 6))
                sscanf(line + 6, "%llu %llu %llu %lf %lf %lf %lf %lf", &q.n, &q.wrong, &q.unknown, &q.errMax, &q.errAvg, &q.dtMax, &q.dtAvg,
                       &q.firstMax);
            else fputs(line, stdout);
        }
        if (p) pclose(p);
        const auto& q = poses[pace];
        printf("  game: %.1f frames a second\n", result[pace]);
        printf("  head turning %.0f deg/s: %llu headset frames with the eyes' layer (%llu of an unknown picture): %llu with a pose "
               "not the one its picture was drawn with; the world's jump in view (layer pose vs drawn pose) max %.3f, avg %.3f "
               "degrees; new pictures shown at most %.1f ms from their eyes' time, any picture (shown again) %.1f (avg %+.1f): "
               "%.2f degrees of head turn the compositor's reprojection makes up for\n",
               turn, q.n, q.unknown, q.wrong, q.errMax, q.errAvg, q.firstMax, q.dtMax, q.dtAvg, q.dtMax * turn / 1000.0);
    }
    // the poses: every layer the one its picture was drawn with; each new picture shown within 3
    // refreshes (33 ms; 2 at 60 fps on 90 Hz, plus the test machine's jitter) of its eyes' time
    bool posesGood = true;
    for (int pace = 0; pace < 2; ++pace)
        posesGood = posesGood && poses[pace].n > 500 && poses[pace].wrong == 0 && poses[pace].unknown == 0 &&
                    poses[pace].firstMax < 33.4;
    const bool good = result[1] > 59.0 && result[0] < 58.0 && posesGood;
    printf("%s: before %.1f, R2_VR_PACE %.1f frames a second; poses %s\n", good ? "PASS" : "FAIL", result[0], result[1],
           posesGood ? "right" : "WRONG");
    // R2_VR_SCREEN_CURVE=3: the VR screen as a cylinder (the stand-in's 30 s line counts it)
    unsigned long long cylinders = 0, misfits = 0;
    {
        const std::string cmd = std::string("env -u R2_VR_SCREEN_CURVE -u R2_GAME_HZ -u R2_VR_HZ_LOCK -u R2_VR_FAKE_XR_COARSE -u R2_VR_PACE_COARSE R2_VR_FAKE_XR=90,2,") + std::to_string(turn) +
                                " R2_VR_PACE=1 R2_VR_SCREEN_CURVE=3 " + argv[0] + " child " + (argc > 1 ? argv[1] : "31");
        printf("R2_VR_SCREEN_CURVE=3 (the VR screen from 14 to 22 s as a cylinder of 3 m radius):\n");
        fflush(stdout);
        FILE* p = popen(cmd.c_str(), "r");
        char line[2048];
        while (p && fgets(line, sizeof line, p)) {
            if (const char* c = strstr(line, " with the VR screen as a cylinder (")) {
                const char* n = c;
                while (n > line && n[-1] >= '0' && n[-1] <= '9') n--;
                cylinders += strtoull(n, nullptr, 10);
                misfits += strtoull(c + strlen(" with the VR screen as a cylinder ("), nullptr, 10);
            }
            if (strncmp(line, "RESULT ", 7) && strncmp(line, "POSES ", 6) && !strstr(line, "toast") && !strstr(line, "skip indicator"))
                fputs(line, stdout);
        }
        if (p) pclose(p);
    }
    const bool curveGood = cylinders > 300 && misfits == 0;  // (8 s of the screen at 90 Hz: about 720)
    printf("%s: %llu headset frames with the VR screen as a cylinder, %llu of them not as asked\n", curveGood ? "PASS" : "FAIL",
           cylinders, misfits);
    // R2_GAME_HZ=hmd | hmd/2 with R2_VR_PACE (the frame loop on its own thread): the cadence
    struct HzRun {
        const char* env;
        const char* what;
        const char* work;  // (the stand-in game's work: at 90 it must fit 11.1 ms)
        int want;          // refreshes each picture should be shown for (0: comparison only)
    } hzRuns[] = {
        {"R2_GAME_HZ=hmd", "hmd: the game at the headset's 90 Hz (refresh from XR_FB_display_refresh_rate), the lock on", "2,5,4", 1},
        {"R2_GAME_HZ=hmd/2 R2_VR_FAKE_XR_NOFB=1", "hmd/2: the game at 45 Hz (refresh from the frame period), the lock on", "3,7,4", 2},
        {"R2_GAME_HZ=hmd R2_VR_HZ_LOCK=0", "hmd, the lock off (comparison only)", "2,5,4", 0},
        {"R2_GAME_HZ=hmd/2 R2_VR_HZ_LOCK=0", "hmd/2, the lock off (comparison only)", "3,7,4", 0},
        {"R2_GAME_HZ=hmd/2 R2_VR_FAKE_XR_COARSE=1", "hmd/2, waits as on Windows (whole ms, 1 ms tick)", "3,7,4", 2},
        {"R2_GAME_HZ=hmd R2_VR_FAKE_XR_COARSE=1", "hmd, waits as on Windows (whole ms, 1 ms tick)", "2,5,4", 1},
        {"R2_GAME_HZ=hmd/2 R2_VR_FAKE_XR_COARSE=15.625", "hmd/2, the frame thread's waits to a 15.6 ms tick (no timeBeginPeriod(1))",
         "3,7,4", 2},
        {"R2_GAME_HZ=hmd/2 R2_VR_FAKE_XR_COARSE=1 R2_VR_PACE_COARSE=1",
         "hmd/2, waits as on Windows, the frame thread's old wait (R2_VR_PACE_COARSE=1; comparison only)", "3,7,4", 0},
    };
    bool hzGood = true;
    for (const HzRun& r : hzRuns) {
        const char* work = getenv("R2_TEST_WORK") ? getenv("R2_TEST_WORK") : r.work;
        const std::string cmd = std::string("env -u R2_GAME_HZ -u R2_VR_HZ_LOCK -u R2_VR_FAKE_XR_NOFB -u R2_VR_SCREEN_CURVE -u R2_VR_FAKE_XR_COARSE -u R2_VR_PACE_COARSE "
                                "R2_TEST_WORK=") + work +
                                " R2_VR_FAKE_XR=90,2," + std::to_string(turn) + " R2_VR_PACE=1 " + r.env + " " + argv[0] + " child " +
                                (argc > 1 ? argv[1] : "31");
        printf("%s (%s ms logic, draws, render):\n", r.what, work);
        fflush(stdout);
        FILE* p = popen(cmd.c_str(), "r");
        char line[1024];
        double fps = 0.0, headset = 0.0;
        unsigned long long c[7] = {};
        while (p && fgets(line, sizeof line, p)) {
            if (!strncmp(line, "RESULT ", 7)) fps = atof(line + 7);
            else if (!strncmp(line, "HEADSET ", 8)) headset = atof(line + 8);
            else if (!strncmp(line, "CADENCE ", 8))
                sscanf(line + 8, "%llu %llu %llu %llu %llu %llu %llu", &c[0], &c[1], &c[2], &c[3], &c[4], &c[5], &c[6]);
            else if (strncmp(line, "POSES ", 6)) fputs(line, stdout);
        }
        if (p) pclose(p);
        const unsigned long long all = c[0] + c[1] + c[2] + c[3] + c[4];
        const unsigned long long wrong = all - (r.want ? c[r.want - 1] : 0);
        // (pictures around refreshes the frame thread missed: the test machine's, at most 3% of them; and
        // at most 1 in 200 off the cadence: a stand-in thread on the loaded 2-core test machine now and
        // then wakes 5 ms late, as the lock's "max" shows - with the lock off, 1 in 70 at hmd/2; on
        // December 5's test machine hmd/2 at f725fbb gave 3 to 5 in 1230; with the old wait and
        // Windows' waits nearly all are off; and the headset's frames at 97% of 90 Hz or more)
        const bool ok = r.want == 0 || (wrong * 200 <= all && c[5] * 100 <= 3 * all && all > (r.want == 1 ? 2400u : 1200u) &&
                                        headset > 0.97 * 90.0);
        if (r.want) hzGood = hzGood && ok;
        printf("  game: %.1f frames a second, headset %.1f; from 3 s on, pictures shown for 1 refresh %llu, 2 %llu, 3 %llu, 4 %llu, 5 or more "
               "%llu; apart from those, %llu pictures around %llu refreshes the frame thread missed (it woke late)%s\n",
               fps, headset, c[0], c[1], c[2], c[3], c[4], c[5], c[6], r.want ? (ok ? ": even" : ": NOT EVEN") : "");
    }
    printf("%s: R2_GAME_HZ=hmd and hmd/2 %s\n", hzGood ? "PASS" : "FAIL", hzGood ? "even" : "NOT EVEN");
    return good && curveGood && hzGood ? 0 : 1;
}
