// VR through OpenXR: see openxr.h. UNTESTED (no headset was available when this was written).
//
// Frame flow (docs/VR_DESIGN.md, "OpenXR"):
//   game thread, frame start   xrWaitFrame, xrBeginFrame, xrLocateViews -> the eyes' poses and
//                              frustums go to Aurora (GX_AURORA_SET_STEREO, gx_bridge.cpp): the
//                              frame is drawn side by side, left eye in the left half
//   render thread, frame end   (Aurora's vr_hooks) each half of the picture is copied into a
//                              texture of our own (a D3D12 resource Dawn imported), then, after
//                              Dawn's submit, a D3D12 copy on Dawn's own queue puts it into the
//                              eye's swapchain image; xrEndFrame with a projection layer that
//                              carries the same poses the frame was drawn with (the compositor
//                              reprojects what the head moved since)
// Frames shown on the VR screen (cutscenes, movies, menus: Aurora's GX_AURORA_SET_VR_LAYERS, vr/layers.h)
// go to the headset as one quad layer instead - the game's picture as it composed it, on a flat
// screen fixed to the seat (in the LOCAL space) - with no projection layer.
// The in-game menu (F1, menu.cpp) goes to the headset as a quad layer of its own over the frame's
// layer (menuFrame below): Aurora draws the frame's ImGui overlay a second time, alone, into a
// texture (patch 0149, menu_picture), copied into the menu's swapchain like the screen's picture.
// The window never gets that quad (it is the compositor's layer, not drawn into the eyes'
// picture), so the window shows the menu once, as ImGui draws it there.
// The swapchain images are not imported into Dawn directly: SteamVR's are typeless resources and
// must stay in RENDER_TARGET state between frames, which Dawn's shared-texture path does not
// promise. The extra copy is two small blits a frame.
//
// R2_VR_PACE (on by default with VR; R2_VR_PACE=0: the game's thread as before): the headset's frame
// loop runs on a thread of its own instead (paceThread below): xrWaitFrame / xrBeginFrame at the runtime's cadence, the
// newest eyes handed to the game's thread without blocking it, xrEndFrame with the newest finished
// picture (the last one again when none is new). The game's thread never waits on the headset's
// clock. R2_VR_FAKE_XR=<Hz>[,<running start ms>[,<head turn deg/s>]] (tests, no headset): a
// stand-in runtime (namespace fake) whose xrWaitFrame keeps a headset's cadence and which counts
// OpenXR call-order errors.
#include "openxr.h"
#include "layers.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <aurora/aurora.h>
#include <aurora/gfx.hpp>
#include <aurora/vr_hooks.hpp>

#include "../runtime.h"
#include "../settings.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#if __has_include(<dawn/native/D3D12Backend.h>)
#include <dawn/native/D3D12Backend.h>
#define R2_VR_D3D12 1
#endif
#else
#include <dlfcn.h>
#endif

// the toast's text in the headset is drawn on the CPU with stb_truetype (Dear ImGui's copy*,
// imstb_truetype.h; its functions static to this file, as in imgui_draw.cpp)
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <imstb_truetype.h>
#include "toast_image.h"
#include "skipbar_image.h"

#define XR_NO_PROTOTYPES 1
#ifdef R2_VR_D3D12
#define XR_USE_PLATFORM_WIN32 1
#define XR_USE_GRAPHICS_API_D3D12 1
#endif
#include <openxr/openxr.h>
#ifdef R2_VR_D3D12
#include <openxr/openxr_platform.h>
#endif

namespace rt::vr::xr {
namespace {

// --- the loader and the functions ---------------------------------------------------------
void* s_loader = nullptr;
PFN_xrGetInstanceProcAddr pGetInstanceProcAddr = nullptr;
#define R2_XR_FUNCS(X)                                                                                                 \
    X(xrEnumerateInstanceExtensionProperties) X(xrCreateInstance) X(xrDestroyInstance) X(xrGetInstanceProperties)    \
    X(xrGetSystem) X(xrGetSystemProperties) X(xrEnumerateViewConfigurationViews) X(xrCreateSession)                    \
    X(xrDestroySession) X(xrBeginSession) X(xrEndSession) X(xrRequestExitSession) X(xrPollEvent)                       \
    X(xrCreateReferenceSpace) X(xrDestroySpace) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews)          \
    X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) X(xrDestroySwapchain) X(xrEnumerateSwapchainImages)            \
    X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrResultToString)                \
    X(xrLocateSpace)
#define R2_XR_DECL(n) PFN_##n p_##n = nullptr;
R2_XR_FUNCS(R2_XR_DECL)
#ifdef R2_VR_D3D12
PFN_xrGetD3D12GraphicsRequirementsKHR p_xrGetD3D12GraphicsRequirementsKHR = nullptr;
#endif
PFN_xrGetDisplayRefreshRateFB p_xrGetDisplayRefreshRateFB = nullptr;  // (XR_FB_display_refresh_rate: R2_GAME_HZ=hmd)

XrInstance s_instance = XR_NULL_HANDLE;
XrSystemId s_system = XR_NULL_SYSTEM_ID;
XrSession s_session = XR_NULL_HANDLE;
XrSpace s_space = XR_NULL_HANDLE;       // the seated space: LOCAL moved to the seat (below)
XrSpace s_localSpace = XR_NULL_HANDLE;  // LOCAL as the runtime has it
XrSpace s_viewSpace = XR_NULL_HANDLE;   // VIEW: the head
XrSessionState s_state = XR_SESSION_STATE_UNKNOWN;
bool s_ready = false;          // preInit succeeded: the renderer was set up for the headset
std::atomic<bool> s_running{false};  // between xrBeginSession and xrEndSession
std::atomic<bool> s_failed{false};   // gave up this session (logged): the window only

const char* resultName(XrResult r) {
    static thread_local char buf[XR_MAX_RESULT_STRING_SIZE];
    if (p_xrResultToString && s_instance && p_xrResultToString(s_instance, r, buf) == XR_SUCCESS) return buf;
    snprintf(buf, sizeof buf, "XrResult %d", int(r));
    return buf;
}
bool ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    logf("vr", "%s failed: %s", what, resultName(r));
    return false;
}

bool loadLoader() {
#ifdef _WIN32
    HMODULE m = LoadLibraryA("openxr_loader.dll");
    if (!m) {
        logf("vr", "no OpenXR loader: openxr_loader.dll was not found next to the program or on PATH "
                   "(docs/VR_DESIGN.md: where to get it); VR off, the game runs in its window");
        return false;
    }
    s_loader = m;
    pGetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(m, "xrGetInstanceProcAddr"));
#else
    for (const char* name : {"libopenxr_loader.so.1", "libopenxr_loader.so"}) {
        if ((s_loader = dlopen(name, RTLD_NOW | RTLD_LOCAL))) break;
    }
    if (!s_loader) {
        logf("vr", "no OpenXR loader (libopenxr_loader.so.1); VR off, the game runs in its window");
        return false;
    }
    pGetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(s_loader, "xrGetInstanceProcAddr"));
#endif
    if (!pGetInstanceProcAddr) {
        logf("vr", "the OpenXR loader has no xrGetInstanceProcAddr; VR off");
        return false;
    }
    return true;
}

template <class F>
bool getProc(XrInstance inst, const char* name, F& out) {
    PFN_xrVoidFunction f = nullptr;
    if (XR_FAILED(pGetInstanceProcAddr(inst, name, &f)) || !f) return false;
    out = reinterpret_cast<F>(f);
    return true;
}

// R2_VR_PACE: the headset's frame loop on its own thread (paceThread); R2_VR_PACE=0: on the game's
// thread at the frame's first draw, as before. On by default with VR (wanted(): R2_VR=1, settings.ini
// vr=1, the stand-in runtime): the game's thread waiting on the headset's clock held it at 54 fps
// (docs/VR_DESIGN.md, December 1); the frame thread's poses were made right on December 1 (night).
bool pacing() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_PACE");
        if (e && *e) return *e != '0';
        return wanted();
    }();
    return on;
}

// --- R2_GAME_HZ=hmd | hmd/2: the headset's refresh for the game's rate (headsetRefreshHz) -------
// The rate is fixed before the game boots (settings.cpp gameHzSettle): every reader of the game's
// rate takes it once (hle_game_glre64.cpp, SetVideoRate). Read right after the session is made with
// XR_FB_display_refresh_rate (SteamVR lists it), else from the first frame period the frame thread's
// xrWaitFrame gives (R2_VR_PACE); with neither, none (the game's own rate).
// Then, while the game runs at that rate, the frame thread locks the game's retrace to the headset's
// frames (pictureDone -> lockStep, rt::viTrim): the two clocks are not the same clock (the retrace is
// the host's timer), so at a rate equal to the refresh a picture slowly drifts against the headset's
// frames and, each time it crosses the moment a frame stops waiting for it, one refresh shows the
// last picture again and the next one skips a picture (judder, and at hmd/2 a picture shown 1 and
// 3 times instead of 2 and 2). The lock keeps each new picture in the middle of a frame's wait.
namespace hz {
int asked() {  // 0 not asked, 1 hmd, 2 hmd/2
    static const int a = [] {
        const char* e = getenv("R2_GAME_HZ");
        return !e ? 0 : !strcmp(e, "hmd") ? 1 : !strcmp(e, "hmd/2") ? 2 : 0;
    }();
    return a;
}
std::mutex m;
std::condition_variable cv;
int state = 0;        // (under m) 0 no session made, 1 the frame thread will measure it, 2 known, 3 none will come
double refresh = 0.0;  // (under m) Hz, when known
void known(double hzNow, const char* how) {
    // a rate a hair off a whole number (89.99999 from a period in whole ns) is that number
    if (std::abs(hzNow - std::round(hzNow)) < 0.01) hzNow = std::round(hzNow);
    {
        std::lock_guard l{m};
        if (state >= 2) return;
        refresh = hzNow, state = 2;
    }
    cv.notify_all();
    logf("vr", "the headset refreshes at %.3f Hz (%s)", hzNow, how);
}
void none(const char* why) {
    {
        std::lock_guard l{m};
        if (state >= 2) return;
        state = 3;
    }
    cv.notify_all();
    if (asked()) logf("vr", "R2_GAME_HZ=%s: the headset's refresh is not known (%s)", asked() == 1 ? "hmd" : "hmd/2", why);
}
// the lock (R2_VR_HZ_LOCK=0: off): the frame thread's latest xrWaitFrame return and the frame period
std::atomic<int64_t> frameStartNs{0}, periodNs{0};
bool lockOn() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_HZ_LOCK");
        return asked() != 0 && pacing() && !(e && *e == '0');
    }();
    return on;
}
// the rate the game runs at when locked: the refresh, or half of it (0: not known)
double lockRate() {
    std::lock_guard l{m};
    return state == 2 ? (asked() == 2 ? refresh / 2.0 : refresh) : 0.0;
}
struct LockStats {
    uint32_t pictures = 0, trims = 0, notKeepingUp = 0, otherRate = 0;
    double errAbsMs = 0.0, errMaxMs = 0.0;
};
std::mutex statsMutex;
LockStats stats;  // (under statsMutex)
int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace hz

// --- precise waits (the frame thread's wait for a picture; the stand-in runtime's refreshes) ----
// On Windows a condition variable's or a sleep's timeout is rounded up to whole milliseconds and
// then to the system's timer tick (1 ms with timeBeginPeriod(1), events.cpp), so a wait to a
// frame's deadline wakes up to 2 ms past it - past the next frame's start: that frame's xrWaitFrame
// then returns a refresh later (every "last picture again" frame cost two refreshes). events.cpp
// keeps the retraces precise the same way as here: the coarse wait ends early, then short precise
// sleeps (a high-resolution waitable timer on Windows) and a last spin to the deadline.
namespace precise {
using Clock = std::chrono::steady_clock;
constexpr int64_t kEarlyNs = 2'000'000;  // the coarse wait ends this long before the deadline (at least)
// R2_VR_FAKE_XR_COARSE=<tick ms> (tests; only with R2_VR_FAKE_XR): the coarse waits (the frame
// thread's condition variable, the stand-in runtime's sleep) end as on Windows - the timeout rounded
// up to whole ms, then to the next tick: <tick ms> for the frame thread (1: timeBeginPeriod(1),
// 15.625: without), 1 for the stand-in runtime (a real runtime's waits are its own). coarse(d, max):
// when a wait to d ends (d itself without the switch)
Clock::time_point coarse(Clock::time_point d, double maxTickMs = 1e9) {
    static const double tickMs = [] {
        const char* f = getenv("R2_VR_FAKE_XR");
        const char* e = getenv("R2_VR_FAKE_XR_COARSE");
        return f && *f && e && *e ? std::clamp(atof(e), 0.0, 100.0) : 0.0;
    }();
    const int64_t tick = int64_t(std::min(tickMs, maxTickMs) * 1e6);
    const auto now = Clock::now();
    if (tick <= 0 || d <= now) return d;
    const int64_t rel = std::chrono::duration_cast<std::chrono::nanoseconds>(d - now).count();
    const int64_t at = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count() +
                       (rel + 999'999) / 1'000'000 * 1'000'000;
    return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds((at + tick - 1) / tick * tick)));
}
#ifdef _WIN32
// sleeps about `ns` (not to the tick); without a high-resolution timer (before Windows 10 1803) yields
bool sleepShort(int64_t ns) {
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -std::max<int64_t>(ns / 100, 1);  // (relative, 100 ns units)
    if (!timer || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return false;
    WaitForSingleObject(timer, INFINITE);
    return true;
}
#else
bool sleepShort(int64_t ns) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
    return true;
}
#endif
// to `d` - or until done() is true (polled at least every 0.25 ms) - from shortly before it: short
// sleeps while more than 0.5 ms is left, then yields. True when done() ended it.
template <class F>
bool to(Clock::time_point d, F&& done) {
    bool sleeps = true;
    for (;;) {
        if (done()) return true;
        const int64_t left = std::chrono::duration_cast<std::chrono::nanoseconds>(d - Clock::now()).count();
        if (left <= 0) return false;
        if (sleeps && left > 500'000) sleeps = sleepShort(std::min<int64_t>(left - 400'000, 250'000));
        else std::this_thread::yield();
    }
}
}  // namespace precise

// --- a stand-in runtime for tests (R2_VR_FAKE_XR=<Hz>[,<running start ms>[,<deg/s>]]) -------
// No headset here: this plays SteamVR's part in the frame loop so the pacing can be run headless.
// xrWaitFrame returns at the next "running start" (a set time before each of the display's
// refreshes) that has not been handed out yet - it blocks to the display's cadence, as a runtime
// does - and predicts the refresh after it. xrBeginFrame / xrEndFrame check OpenXR's rules: a wait
// before each begin, a begin before each end, the end's display time the one its wait predicted;
// a begin over an unended frame discards it (XR_FRAME_DISCARDED). All counted, logged every 30 s.
// Views: both eyes straight ahead with the tester's headset's frustums (left -49.2..39.5, 38.4 up, 50.3
// down; the right eye's mirrored) - or, with a third value, the head turning to the left at that many
// degrees a second (the yaw at a display time t: deg/s * t), for the pacing test: each xrEndFrame with
// the eyes' layer is then noted (its display time, the yaw its layer says the picture shows, the
// picture's handle: fakeShown). Everything else succeeds and does nothing.
namespace fake {
struct Cfg {
    bool on = false;
    int64_t period = 0, runningStart = 0;  // ns
    double turn = 0.0;                     // the head's turn, radians a nanosecond
};
const Cfg& cfg() {
    static const Cfg c = [] {
        Cfg c;
        if (const char* e = getenv("R2_VR_FAKE_XR"); e && *e) {
            double hz = 90.0, rs = 2.0, deg = 0.0;
            sscanf(e, "%lf,%lf,%lf", &hz, &rs, &deg);
            c.turn = std::clamp(deg, -1000.0, 1000.0) * 0.017453292519943295 / 1e9;
            if (hz >= 20.0 && hz <= 360.0) {
                c.on = true;
                c.period = int64_t(1e9 / hz);
                c.runningStart = int64_t(std::clamp(rs, 0.0, 1000.0 / hz) * 1e6);
            }
        }
        return c;
    }();
    return c;
}
using Clock = std::chrono::steady_clock;
const Clock::time_point t0 = Clock::now();
std::mutex m;
int64_t lastWake = INT64_MIN;
bool waited = false, begun = false;
XrTime predicted = 0, begunFor = 0;
int events = 0;
struct Stats {
    uint64_t waits = 0, begins = 0, ends = 0, discarded = 0, orderErrors = 0, timeErrors = 0, layers = 0;
    uint64_t toasts = 0, toastMisplaced = 0;  // frames with the toast's quad (VIEW space); not right over the frame's layer
    uint64_t skips = 0, skipMisplaced = 0, skipOverlaps = 0;  // ... the skip indicator's; not last; overlapping the toast's
    uint64_t cylinders = 0, cylinderMisfits = 0;  // frames with the VR screen as a cylinder (R2_VR_SCREEN_CURVE); not as asked
};
// the stand-in swapchains of the quads drawn on the CPU (submitFrame puts these on their layers)
inline XrSwapchain toastSwapchain() { return reinterpret_cast<XrSwapchain>(uintptr_t(0x70A57)); }
inline XrSwapchain skipSwapchain() { return reinterpret_cast<XrSwapchain>(uintptr_t(0x5C1B)); }
inline XrSwapchain screenSwapchain() { return reinterpret_cast<XrSwapchain>(uintptr_t(0x5C2E)); }  // (the VR screen's)
inline XrSwapchain menuSwapchain() { return reinterpret_cast<XrSwapchain>(uintptr_t(0x3E9A)); }    // (the in-game menu's)
Stats stats;
uintptr_t submitting = 0;      // the picture handle of the xrEndFrame under way (submitFrame)
std::vector<FakeShown> shown;  // (with a head turn)
// the toast's quad (a quad layer in the VIEW space): logged when it first shows and when it goes
bool toastOn = false;
int64_t toastSince = 0;
uint64_t toastFrames = 0;
int toastLogs = 0;
// the quad layer in the VIEW space on `swapchain` (nullptr: none) and its place in the list
const XrCompositionLayerQuad* viewQuad(const XrFrameEndInfo* ei, XrSwapchain swapchain, uint32_t& at) {
    const XrCompositionLayerQuad* q = nullptr;
    for (uint32_t i = 0; i < ei->layerCount; ++i)
        if (ei->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD &&
            reinterpret_cast<const XrCompositionLayerQuad*>(ei->layers[i])->space == s_viewSpace &&
            reinterpret_cast<const XrCompositionLayerQuad*>(ei->layers[i])->subImage.swapchain == swapchain)
            q = reinterpret_cast<const XrCompositionLayerQuad*>(ei->layers[i]), at = i;
    return q;
}
// whether the frame carries the in-game menu's quad (menuFrame: in the seated space, right over the
// frame's layer; the toast and the skip indicator go over it)
bool withMenuQuad(const XrFrameEndInfo* ei) {
    for (uint32_t i = 0; i < ei->layerCount; ++i)
        if (ei->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD &&
            reinterpret_cast<const XrCompositionLayerQuad*>(ei->layers[i])->subImage.swapchain == menuSwapchain())
            return true;
    return false;
}
// a head-locked quad's span below straight ahead, in degrees (top, bottom): its middle's angle down
// plus and minus half its height's, seen from the eyes
void downSpan(const XrCompositionLayerQuad* q, float& top, float& bottom) {
    const auto& p = q->pose.position;
    const float dist = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
    const float mid = std::atan2(-p.y, -p.z) * 57.29578f, half = std::atan2(q->size.height * 0.5f, dist) * 57.29578f;
    top = mid - half, bottom = mid + half;
}
// the skip indicator's quad: logged when it first shows (and its place against the toast's) and when it goes
bool skipOn = false;
int64_t skipSince = 0;
uint64_t skipFrames = 0;
int skipLogs = 0;
void noteSkip(const XrFrameEndInfo* ei, int64_t now) {
    uint32_t at = 0, toastAt = 0;
    const XrCompositionLayerQuad* q = viewQuad(ei, skipSwapchain(), at);
    const XrCompositionLayerQuad* t = viewQuad(ei, toastSwapchain(), toastAt);
    if (q) {
        stats.skips++, skipFrames++;
        if (at + 1 != ei->layerCount || ei->layerCount != (t ? 3u : 2u) + (withMenuQuad(ei) ? 1u : 0u)) stats.skipMisplaced++;
        float top = 0, bottom = 0, ttop = 0, tbottom = 0;
        downSpan(q, top, bottom);
        if (t) {
            downSpan(t, ttop, tbottom);
            if (top < tbottom && ttop < bottom) stats.skipOverlaps++;
        }
        if (!skipOn) {
            skipOn = true, skipSince = now, skipFrames = 1;
            if (skipLogs++ < 20)
                rt::logf("vr", "fake runtime: the skip indicator's quad layer (layer %u of %u, %s, VIEW space): %.3f x %.3f m, "
                               "%.1f to %.1f degrees down, x %.2f; image %dx%d; blend %s",
                         at + 1, ei->layerCount,
                         ei->layers[0]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION ? "over the eyes' projection layer" : "over the VR screen's quad",
                         q->size.width, q->size.height, top, bottom, q->pose.position.x, q->subImage.imageRect.extent.width,
                         q->subImage.imageRect.extent.height,
                         (q->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? "source alpha" : "NONE");
        }
        static int32_t lastW = 0;  // (a new picture: HOLD and SKIPPING differ in width)
        if (q->subImage.imageRect.extent.width != lastW && skipLogs++ < 40)
            rt::logf("vr", "fake runtime: the skip indicator's image now %dx%d%s", q->subImage.imageRect.extent.width,
                     q->subImage.imageRect.extent.height, t ? (top < tbottom && ttop < bottom ? ", OVERLAPPING the toast" : ", below the toast (both shown)") : "");
        lastW = q->subImage.imageRect.extent.width;
    } else if (skipOn) {
        skipOn = false;
        if (skipLogs < 60)
            rt::logf("vr", "fake runtime: the skip indicator's quad layer went after %llu headset frames (%.2f s)",
                     (unsigned long long)skipFrames, double(now - skipSince) / 1e9);
    }
}
void noteToast(const XrFrameEndInfo* ei, int64_t now) {
    uint32_t at = 0, skipAt = 0;
    const XrCompositionLayerQuad* q = viewQuad(ei, toastSwapchain(), at);
    const bool withSkip = viewQuad(ei, skipSwapchain(), skipAt) != nullptr;
    if (q) {
        stats.toasts++, toastFrames++;
        const uint32_t menu = withMenuQuad(ei) ? 1u : 0u;
        if (at != 1 + menu || ei->layerCount != (withSkip ? 3u : 2u) + menu) stats.toastMisplaced++;
        if (!toastOn) {
            toastOn = true, toastSince = now, toastFrames = 1;
            if (toastLogs++ < 20) {
                const auto& p = q->pose;
                const float dist = std::sqrt(p.position.x * p.position.x + p.position.y * p.position.y + p.position.z * p.position.z);
                // the quad's front (+z) turned by its orientation: should point back at the eyes
                const float qx = p.orientation.x, qw = p.orientation.w;
                const float fy = -2.f * qx * qw, fz = 1.f - 2.f * qx * qx;  // (a turn about +x only: +z -> (0, -sin, cos))
                const float face = (-p.position.y * fy - p.position.z * fz) / std::max(dist, 1e-6f);
                rt::logf("vr", "fake runtime: the toast's quad layer (layer %u of %u, %s, VIEW space): %.2f x %.3f m, %.2f m from "
                               "the eyes, %.1f degrees below straight ahead, x %.2f; facing the eyes %.3f (1: square on); "
                               "image %dx%d; blend %s",
                         at + 1, ei->layerCount, ei->layers[0]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION ? "over the eyes' projection layer" : "over the VR screen's quad",
                         q->size.width, q->size.height, dist, std::atan2(-p.position.y, -p.position.z) * 57.29578f, p.position.x,
                         face, q->subImage.imageRect.extent.width, q->subImage.imageRect.extent.height,
                         (q->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? "source alpha" : "NONE");
            }
        }
    } else if (toastOn) {
        toastOn = false;
        if (toastLogs < 40)
            rt::logf("vr", "fake runtime: the toast's quad layer went after %llu headset frames (%.2f s)",
                     (unsigned long long)toastFrames, double(now - toastSince) / 1e9);
    }
}
// R2_VR_SCREEN_CURVE: the VR screen's cylinder layer (the frame's first), checked against the screen's
// settings (vr/layers.h): its middle at the screen's distance and height, its width along the curve
// the screen's width, its shape the picture's, both eyes, the screen's image; logged when it first
// shows and when it goes
bool cylinderOn = false;
int cylinderLogs = 0;
void noteScreen(const XrFrameEndInfo* ei) {
    const bool cyl = ei->layerCount && ei->layers[0]->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR;
    if (cyl) {
        const auto& c = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(ei->layers[0]);
        const auto& l = rt::vr::layers();
        const float arc = c.radius * c.centralAngle, height = c.aspectRatio > 0.f ? arc / c.aspectRatio : 0.f;
        const bool fits = c.radius > 0.f && c.centralAngle > 0.f && c.centralAngle < 6.2831853f &&
                          std::abs(arc - l.screenWidth) < 1e-3f * l.screenWidth && std::abs(c.pose.position.x) < 1e-6f &&
                          std::abs(c.pose.position.y - l.screenY) < 1e-5f &&
                          std::abs((c.pose.position.z - c.radius) + l.screenDist) < 1e-4f && c.pose.orientation.w == 1.f &&
                          c.eyeVisibility == XR_EYE_VISIBILITY_BOTH && c.subImage.swapchain == screenSwapchain() &&
                          c.subImage.imageRect.extent.width > 0 && c.subImage.imageRect.extent.height > 0;
        stats.cylinders++;
        if (!fits) stats.cylinderMisfits++;
        if (!cylinderOn && cylinderLogs++ < 20)
            rt::logf("vr", "fake runtime: the VR screen as a cylinder layer: radius %.2f m, %.1f degrees of it, %.2f m along the "
                           "curve by %.2f m (aspect %.3f), its axis at %.2f, %.2f, %.2f (the middle %.2f m ahead), image %dx%d: %s",
                     c.radius, c.centralAngle * 57.29578f, arc, height, c.aspectRatio, c.pose.position.x, c.pose.position.y,
                     c.pose.position.z, c.radius - c.pose.position.z, c.subImage.imageRect.extent.width,
                     c.subImage.imageRect.extent.height, fits ? "as asked" : "NOT AS ASKED");
    } else if (cylinderOn && cylinderLogs < 40) {
        cylinderLogs++;
        rt::logf("vr", "fake runtime: the VR screen's cylinder layer went (%s)",
                 ei->layerCount && ei->layers[0]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION ? "the eyes again" : "no layer");
    }
    cylinderOn = cyl;
}
int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count(); }
inline XrSession handle() { return reinterpret_cast<XrSession>(uintptr_t(0x5E55)); }

XRAPI_ATTR XrResult XRAPI_CALL waitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* fs) {
    const int64_t P = cfg().period, rs = cfg().runningStart;
    const int64_t now = nowNs();
    int64_t wake = ((now + rs + P - 1) / P) * P - rs;  // the first running start not before now
    {
        std::lock_guard lock{m};
        if (wake <= lastWake) wake = lastWake + P;  // (one frame a refresh)
        lastWake = wake;
    }
    // (a sleep to 2 ms before, then precisely: a sleep alone wakes up to 2 ms late on Windows)
    const auto at = t0 + std::chrono::nanoseconds(wake);
    std::this_thread::sleep_until(precise::coarse(at - std::chrono::nanoseconds(precise::kEarlyNs), 1.0));
    precise::to(at, [] { return false; });
    std::lock_guard lock{m};
    stats.waits++;
    if (waited) stats.orderErrors++;  // (two waits without a begin between)
    waited = true;
    predicted = wake + rs + P;  // the refresh after the next one
    fs->predictedDisplayTime = predicted;
    fs->predictedDisplayPeriod = P;
    fs->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL beginFrame(XrSession, const XrFrameBeginInfo*) {
    std::lock_guard lock{m};
    if (!waited) {
        stats.orderErrors++;
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    waited = false;
    stats.begins++;
    XrResult r = XR_SUCCESS;
    if (begun) stats.discarded++, r = XR_FRAME_DISCARDED;
    begun = true;
    begunFor = predicted;
    return r;
}
XRAPI_ATTR XrResult XRAPI_CALL endFrame(XrSession, const XrFrameEndInfo* ei) {
    std::lock_guard lock{m};
    if (!begun) {
        stats.orderErrors++;
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    begun = false;
    stats.ends++;
    if (ei->displayTime != begunFor) stats.timeErrors++;
    if (ei->layerCount) stats.layers++;
    if (cfg().turn != 0.0 && ei->layerCount && ei->layers[0]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && shown.size() < 1'000'000) {
        const auto& q = reinterpret_cast<const XrCompositionLayerProjection*>(ei->layers[0])->views[0].pose.orientation;
        shown.push_back({int64_t(ei->displayTime), 2.0 * std::atan2(double(q.y), double(q.w)), uint64_t(submitting)});
    }
    noteToast(ei, nowNs());
    noteSkip(ei, nowNs());
    noteScreen(ei);
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL locateViews(XrSession, const XrViewLocateInfo* li, XrViewState* vs, uint32_t cap, uint32_t* n,
                                           XrView* views) {
    *n = 2;
    if (cap < 2) return cap ? XR_ERROR_SIZE_INSUFFICIENT : XR_SUCCESS;
    const float d = 0.01745329f;
    const double half = 0.5 * cfg().turn * double(li ? li->displayTime : 0);  // (a turn about +y)
    for (int e = 0; e < 2; ++e) {
        views[e].pose.orientation = {0.f, float(std::sin(half)), 0.f, float(std::cos(half))};
        views[e].pose.position = {e ? 0.032f : -0.032f, 0.f, 0.f};
        views[e].fov = e ? XrFovf{-39.5f * d, 49.2f * d, 38.4f * d, -50.3f * d} : XrFovf{-49.2f * d, 39.5f * d, 38.4f * d, -50.3f * d};
    }
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                         XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL locateSpace(XrSpace, XrSpace, XrTime, XrSpaceLocation* loc) {
    loc->pose = XrPosef{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL pollEvent(XrInstance, XrEventDataBuffer* ev) {
    std::lock_guard lock{m};
    if (events >= 2) return XR_EVENT_UNAVAILABLE;
    auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(ev);
    *sc = XrEventDataSessionStateChanged{XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED};
    sc->session = handle();
    sc->state = events++ == 0 ? XR_SESSION_STATE_READY : XR_SESSION_STATE_FOCUSED;
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL createSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* space) {
    static std::atomic<uintptr_t> next{0x5E00};
    *space = reinterpret_cast<XrSpace>(next++);
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL resultToString(XrInstance, XrResult r, char buf[XR_MAX_RESULT_STRING_SIZE]) {
    snprintf(buf, XR_MAX_RESULT_STRING_SIZE, "XrResult %d (fake runtime)", int(r));
    return XR_SUCCESS;
}
XRAPI_ATTR XrResult XRAPI_CALL beginSession(XrSession, const XrSessionBeginInfo*) { return XR_SUCCESS; }
XRAPI_ATTR XrResult XRAPI_CALL endSession(XrSession) { return XR_SUCCESS; }
XRAPI_ATTR XrResult XRAPI_CALL destroySpace(XrSpace) { return XR_SUCCESS; }
XRAPI_ATTR XrResult XRAPI_CALL destroySession(XrSession) { return XR_SUCCESS; }
XRAPI_ATTR XrResult XRAPI_CALL destroyInstance(XrInstance) { return XR_SUCCESS; }

// XR_FB_display_refresh_rate as SteamVR offers it (R2_VR_FAKE_XR_NOFB=1: as a runtime without it,
// so the frame thread measures the period)
XRAPI_ATTR XrResult XRAPI_CALL getDisplayRefreshRate(XrSession, float* rate) {
    *rate = float(1e9 / double(cfg().period));
    return XR_SUCCESS;
}

void install() {
    if (const char* e = getenv("R2_VR_FAKE_XR_NOFB"); !(e && *e == '1')) p_xrGetDisplayRefreshRateFB = getDisplayRefreshRate;
    p_xrWaitFrame = waitFrame, p_xrBeginFrame = beginFrame, p_xrEndFrame = endFrame;
    p_xrLocateViews = locateViews, p_xrLocateSpace = locateSpace, p_xrPollEvent = pollEvent;
    p_xrCreateReferenceSpace = createSpace, p_xrDestroySpace = destroySpace, p_xrResultToString = resultToString;
    p_xrBeginSession = beginSession, p_xrEndSession = endSession;
    p_xrDestroySession = destroySession, p_xrDestroyInstance = destroyInstance;
    s_instance = reinterpret_cast<XrInstance>(uintptr_t(0x5E56));
}

std::string statsText() {
    std::lock_guard lock{m};
    char buf[448];
    snprintf(buf, sizeof buf, "fake runtime: %llu waits, %llu begins, %llu ends (%llu with a layer, %llu with the toast, %llu with "
                              "it misplaced, %llu with the skip indicator, %llu with it misplaced, %llu with it overlapping the "
                              "toast), %llu discarded, %llu call-order errors, %llu wrong display times",
             (unsigned long long)stats.waits, (unsigned long long)stats.begins, (unsigned long long)stats.ends,
             (unsigned long long)stats.layers, (unsigned long long)stats.toasts, (unsigned long long)stats.toastMisplaced,
             (unsigned long long)stats.skips, (unsigned long long)stats.skipMisplaced, (unsigned long long)stats.skipOverlaps,
             (unsigned long long)stats.discarded, (unsigned long long)stats.orderErrors, (unsigned long long)stats.timeErrors);
    std::string out = buf;
    if (rt::vr::layers().screenCurve > 0.f) {  // (R2_VR_SCREEN_CURVE)
        snprintf(buf, sizeof buf, "; %llu with the VR screen as a cylinder (%llu not as asked)", (unsigned long long)stats.cylinders,
                 (unsigned long long)stats.cylinderMisfits);
        out += buf;
    }
    stats = Stats{};
    return out;
}
}  // namespace fake
bool s_fakeRuntime = false;  // R2_VR_FAKE_XR: the session is the stand-in's
bool s_cylinder = false;     // the runtime took XR_KHR_composition_layer_cylinder (asked for with R2_VR_SCREEN_CURVE)

// --- views, culling -----------------------------------------------------------------------
std::mutex s_reachMutex;
Reach s_reach;
std::chrono::steady_clock::time_point s_reachAt, s_viewsAt;

// culling where the head looks: the latest eyes' cull view (vr::cullView), aimed where the head
// will be when the frame culled now is shown, with a margin for what that guess may miss.
// The game culls in its camera update, before the frame's first draw - before the eyes that frame is
// drawn with are located (vrFrame, at the first draw): the culling works from the eyes of the frame
// before, one game frame old (17 ms at 60 frames a second, 28 at 35). A head turning at 300 degrees
// a second is 5 to 8 degrees further on by then: what came into view at the leading edge was culled
// for a frame or two (pop-in when turning fast). So the culling camera is turned ahead by the head's
// turn over the last frame (its angular velocity, smoothed) times the time to the next one, and the
// volume widened by 3 degrees plus half that lead (the guess's error: a turn that starts or stops),
// at most 15 degrees; after a fast turn the margin shrinks back over a quarter second rather than at
// once. R2_VR_CULL_LEAD=<frames> (1) scales the lead; 0: no prediction (the margin as before: 3
// degrees plus 50 ms of the head's speed).
CullView s_cull;
Pose s_head;
bool s_haveCull = false;
std::chrono::steady_clock::time_point s_cullAt, s_testAt;
Pose s_turnRate;          // the head's turn over one frame (smoothed), and that frame's length
float s_turnDt = 0.f;
float s_margin = 0.f;     // the margin last used (radians: it shrinks back slowly)
float s_leadAngle = 0.f;  // how far the culling was turned ahead (radians; for the log)

float cullLead() {
    static const float lead = [] {
        const char* e = getenv("R2_VR_CULL_LEAD");
        const float f = e && *e ? float(atof(e)) : 1.f;
        return f >= 0.f && f <= 4.f ? f : 1.f;
    }();
    return lead;
}

// The margin's parts (tests and tuning; docs/VR_DESIGN.md, December 1): R2_VR_CULL_MARGIN=<degrees>
// the fixed part (3), R2_VR_CULL_SLACK=<k> scales the part that follows the head's turn (1: half the
// lead plus half the last frame's turn; 0: none). The defaults are the margin as it was.
float cullMarginBase() {
    static const float base = [] {
        const char* e = getenv("R2_VR_CULL_MARGIN");
        if (!e || !*e) return 0.052f;  // (3 degrees, as it was)
        const float deg = float(atof(e));
        return deg >= 0.f && deg <= 20.f ? deg * 0.01745329f : 0.052f;
    }();
    return base;
}
float cullSlack() {
    static const float slack = [] {
        const char* e = getenv("R2_VR_CULL_SLACK");
        const float k = e && *e ? float(atof(e)) : 1.f;
        return k >= 0.f && k <= 4.f ? k : 1.f;
    }();
    return slack;
}

void noteCull(const Views& v, std::chrono::steady_clock::time_point now) {
    const Pose head = headTurn(v.pose[0], v.pose[1]);
    float dt = 0.f, speed = 0.f;  // seconds since the last eyes; radians a second
    Pose turn;                    // the head's turn since then (in the seat's frame: head = turn * before)
    if (s_haveCull) {
        dt = std::chrono::duration<float>(now - s_cullAt).count();
        turn = normalized(multiply(head, conjugate(s_head)));
        if (dt > 1e-3f && dt < 0.25f) speed = turnAngle(turn) / dt;
        else dt = 0.f, turn = Pose{};
    }
    const float lead = cullLead();
    float margin;
    Pose eyes[2] = {v.pose[0], v.pose[1]};
    s_leadAngle = 0.f;
    if (lead > 0.f && dt > 0.f) {
        // smoothed: halfway between the last frame's turn rate and the rate before (a turn a 60 Hz frame)
        const Pose perFrame = scaledTurn(turn, std::clamp(1.f / (dt * 60.f), 0.25f, 4.f));  // (as a 60 Hz frame's)
        s_turnRate = s_turnDt > 0.f ? normalized(multiply(scaledTurn(multiply(perFrame, conjugate(s_turnRate)), 0.5f), s_turnRate))
                                    : perFrame;
        s_turnDt = dt;
        // ahead by one frame of the game's (the time since the last eyes), at the smoothed rate
        const float frames = std::clamp(dt * 60.f, 0.5f, 3.f) * lead;
        Pose ahead = scaledTurn(s_turnRate, frames);
        if (turnAngle(ahead) > 0.35f) ahead = scaledTurn(ahead, 0.35f / turnAngle(ahead));  // (20 degrees at most)
        s_leadAngle = turnAngle(ahead);
        for (Pose& e : eyes) {
            const Pose r = normalized(multiply(ahead, e));
            e.qx = r.qx, e.qy = r.qy, e.qz = r.qz, e.qw = r.qw;
        }
        margin = cullMarginBase() + std::min(0.21f, cullSlack() * (0.5f * s_leadAngle + 0.5f * speed * dt));
    } else {
        // 3 degrees, and how far the head turns in 50 ms (three frames at 60), at most 15 degrees more
        margin = cullMarginBase() + std::min(0.26f, cullSlack() * speed * 0.05f);
    }
    // (shrinks back over a quarter second: a turn that stops does not narrow the volume at once)
    if (dt > 0.f && margin < s_margin)
        margin = std::max(margin, s_margin - (s_margin - cullMarginBase()) * std::min(1.f, dt / 0.25f));
    s_margin = margin;
    CullView c = cullView(eyes, v.fov, margin);
    c.lead = s_leadAngle, c.margin = margin;
    s_cull = c;
    s_head = head;
    s_head.x = 0.5f * (v.pose[0].x + v.pose[1].x), s_head.y = 0.5f * (v.pose[0].y + v.pose[1].y);
    s_head.z = 0.5f * (v.pose[0].z + v.pose[1].z);
    s_haveCull = true;
    s_cullAt = now;
}

// R2_VR_EYE_RES (eyeResolution): the eyes' frustum shape - tangent span across over the span up and
// down, the left eye's (a headset's are mirror images) - and the runtime's recommended size per eye
std::atomic<float> s_eyeShape{0.f};
std::atomic<uint32_t> s_recW{0}, s_recH{0};

// cullNow: the clock the head's speed is measured on - the host's for a headset; the emulated one for
// the stereo test (testViews: headless frames take far longer on the host than in the game)
void noteReach(const Views& v, std::chrono::steady_clock::time_point cullNow = {}) {
    {
        const auto t = tangents(v.fov[0]);  // (left, right, up, down)
        const float across = t[1] - t[0], upDown = t[2] - t[3];
        // (kept unless it changes by more than 0.5%: a frustum that wavers in its last digits must
        // not resize the picture back and forth)
        const float shape = across > 0.f && upDown > 0.f ? across / upDown : 0.f, kept = s_eyeShape.load(std::memory_order_relaxed);
        if (shape > 0.f && std::abs(shape - kept) > 0.005f * shape) s_eyeShape.store(shape, std::memory_order_relaxed);
    }
    Reach r;
    for (int e = 0; e < 2; ++e) {
        const Reach eye = reach(v.pose[e], v.fov[e]);
        r.tanX = std::max(r.tanX, eye.tanX), r.tanY = std::max(r.tanY, eye.tanY);
    }
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock{s_reachMutex};
    s_viewsAt = now;
    noteCull(v, cullNow == std::chrono::steady_clock::time_point{} ? now : cullNow);
    // widen at once, narrow after a second without needing it (no popping at the edge of a turn)
    if (r.tanX >= s_reach.tanX || r.tanY >= s_reach.tanY || now - s_reachAt > std::chrono::seconds(1)) {
        s_reach.tanX = now - s_reachAt > std::chrono::seconds(1) ? r.tanX : std::max(r.tanX, s_reach.tanX);
        s_reach.tanY = now - s_reachAt > std::chrono::seconds(1) ? r.tanY : std::max(r.tanY, s_reach.tanY);
        s_reachAt = now;
    }
}

// --- frames handed from the game's thread to the render thread ----------------------------
struct FramePacket {
    uint64_t seq = 0;
    XrTime displayTime = 0;
    bool shouldRender = false;
    bool viewsValid = false;
    XrSpace space = XR_NULL_HANDLE;  // the seated space the views were located in
    XrView views[2]{};
    // R2_VR_PACE: the Aurora frame (aurora::gfx::current_frame) the game's thread began it in -
    // the frame whose draws these views went into (takePacket)
    uint32_t frame = 0;
    // filled on the render thread
    bool copied = false;
    uintptr_t picture = 0;  // (R2_VR_FAKE_XR tests: the picture's handle, for fakeShown)
    uint32_t eyeW = 0, eyeH = 0;
    bool screen = false;  // the screen's quad layer (s_screen) instead of the eyes
    float screenAspect = 0.f;
    // the in-game menu's quad layer (menuFrame): its part of the menu's image, its place in the seated
    // space (p.space) and its size in metres
    bool menu = false;
    XrRect2Di menuRect{};
    XrPosef menuPose{};
    XrExtent2Df menuSize{};
};
std::mutex s_frameMutex;
std::condition_variable s_frameCv;
std::deque<FramePacket> s_pending;    // begun, not yet ended
FramePacket s_inFlight;               // the render thread's current one
bool s_haveInFlight = false;
std::atomic<uint64_t> s_nextSeq{1};
std::atomic<uint64_t> s_lastBegun{0};
std::atomic<uint64_t> s_lastEnded{0};
// what reached the headset (logged every 30 s while it runs: the tester's "the cockpit slips into a 2D
// image" - a headset given no new picture keeps turning its last one with the head, flat)
std::atomic<uint32_t> s_shownFrames{0}, s_emptyFrames{0}, s_droppedFrames{0}, s_waitTimeouts{0};

// Where the game's thread waits on the headset (the 30 s "vr" line; the tester's fourth session sat at 54
// frames a second with the game thread 77-98% busy, never 60): per game frame, the wait for the
// previous frame's end (render thread) and the wait in xrWaitFrame, and how many of each took more
// than 2 ms; the headset's frame period as the runtime gives it (XrFrameState.predictedDisplayPeriod).
// Game thread only.
struct WaitStats {
    uint32_t frames = 0, endOver = 0, xrOver = 0;
    double endMs = 0.0, xrMs = 0.0, endMax = 0.0, xrMax = 0.0;
    int64_t periodNs = 0;
};
WaitStats s_waits;

void endFrame(const FramePacket& p, bool withLayer);
void pictureDone(const FramePacket& p, bool withLayer);

// R2_VR_PACE: Aurora's render thread runs a frame's end (frameEncode) while the game's thread may
// already have begun the next frame and queued its packet - the game's thread no longer waits for
// the previous frame's end. The newest packet is then the next frame's eyes, not the ones this
// picture was drawn with: submitted with them, the compositor "corrects" the picture by the head's
// motion between the two frames (16.7 ms at 60 fps) and the world jumps by that much, back and forth
// from frame to frame as the race goes - the tester's "jerky whenever I move my head" (December 1).
// So each packet carries the Aurora frame it was begun in, and the render thread, which ends
// Aurora's frames one by one in order (frameEncode is called once for each aurora_end_frame, from
// the first frame on: the hooks are set before Aurora starts), counts them and takes the packet of
// the frame it ends. Frames without a packet (no eyes yet; loops that draw without vrFrame) give
// no new picture. Render thread; s_frameMutex held.
uint32_t s_encodeFrame = 0;  // the Aurora frame the render thread ends next
uint32_t s_aheadRun = 0;     // frames in a row with only newer frames' eyes waiting
struct TakeStats {
    uint32_t matched = 0, without = 0, resynced = 0;
};
TakeStats s_takeStats;  // (under s_frameMutex)
bool takePacketPaced() {
    const uint32_t frame = s_encodeFrame++;
    // eyes of a frame this count has passed: it ran ahead of Aurora's numbering (a packet is queued
    // while its frame is recorded and taken when that frame ends, so this should not happen):
    // follow the game's, so the pictures keep their own eyes
    if (!s_pending.empty() && int32_t(s_pending.front().frame - frame) < 0) {
        s_takeStats.resynced++;
        if (s_takeStats.resynced <= 3)
            logf("vr", "R2_VR_PACE: the render thread's frame count (%u) ran ahead of the game's (%u); followed", frame,
                 s_pending.front().frame);
        s_encodeFrame = s_pending.front().frame + 1;
        s_aheadRun = 0;
        s_inFlight = s_pending.front();
        s_pending.pop_front();
        return true;
    }
    if (s_pending.empty() || int32_t(s_pending.front().frame - frame) > 0) {
        s_aheadRun = s_pending.empty() ? 0 : s_aheadRun + 1;
        // only newer frames' eyes, frame after frame: our count fell behind Aurora's (a frame
        // ended without frameEncode; should not happen): follow the game's
        if (s_aheadRun < 30) {
            s_takeStats.without++;
            return false;  // (no eyes for this frame: the last picture stays)
        }
        s_takeStats.resynced++;
        if (s_takeStats.resynced <= 3)
            logf("vr", "R2_VR_PACE: the render thread's frame count (%u) fell behind the game's (%u); followed", frame,
                 s_pending.front().frame);
        s_encodeFrame = s_pending.front().frame + 1;
    }
    s_aheadRun = 0;
    s_inFlight = s_pending.front();
    s_pending.pop_front();
    s_takeStats.matched++;
    return true;
}
// the packet for the frame the render thread ends now (s_frameMutex held)
bool takePacket() {
    if (pacing()) return takePacketPaced();
    // the newest frame begun: older ones still waiting were discarded by its xrBeginFrame
    if (s_pending.empty()) return false;
    s_inFlight = s_pending.back();
    s_pending.clear();
    return true;
}
// R2_VR_PACE: OpenXR calls that touch the swapchains (acquire .. release on the render thread,
// xrEndFrame on the frame thread) one at a time; with pacing off nobody takes it
std::mutex s_xrCallMutex;
std::atomic<uint32_t> s_swapGen{0};  // changes whenever a swapchain is made or destroyed

// --- the in-game menu in the headset (menu.cpp: F1) -------------------------------------------
// menuFrame (the thread running ImGui, each frame) keeps whether the menu is open and its panel's
// part of the ImGui display, and asks Aurora for the frame's ImGui overlay alone (menu_picture);
// the render thread copies that picture into a swapchain of its own and puts the panel's part of it
// on a quad in the seated space: in front of the head as it was when the menu opened (its turn
// about the vertical only, so the menu stands upright), placed again at each opening and when the
// seat is recentred. submitFrame adds the quad over the frame's layer (under the toast's).
//   R2_VR_MENU=0|1 (settings.ini vr_menu, default 1)  R2_VR_MENU_DIST=<m> (1.6)
//   R2_VR_MENU_SIZE=<m wide> (1.8)  R2_VR_MENU_Y=<m up from the eyes> (-0.1)
struct MenuCfg {
    float dist = 1.6f, width = 1.8f, y = -0.1f;
};
const MenuCfg& menuCfg() {
    static const MenuCfg c = [] {
        MenuCfg r;
        const auto num = [](const char* name, float& v, float lo, float hi) {
            if (const char* e = getenv(name); e && *e) {
                const float f = float(atof(e));
                if (f >= lo && f <= hi) v = f;
            }
        };
        num("R2_VR_MENU_DIST", r.dist, 0.3f, 20.f);
        num("R2_VR_MENU_SIZE", r.width, 0.2f, 20.f);
        num("R2_VR_MENU_Y", r.y, -5.f, 5.f);
        return r;
    }();
    return c;
}
struct MenuReq {
    bool open = false;
    uint32_t serial = 0;  // counts openings (the render thread places the quad again at a new one)
    float u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
};
std::mutex s_menuMutex;  // menuFrame -> render thread
// the menu's swapchain could not be made (logged): no menu in the headset this session (render
// thread -> menuFrame, which then stops asking Aurora for the picture)
std::atomic<bool> s_menuBroken{false};
MenuReq s_menuReq;
// render thread: where the quad stands (placed for an opening, in a seated space)
uint32_t s_menuPlacedSerial = 0;
XrSpace s_menuPlacedSpace = XR_NULL_HANDLE;
XrPosef s_menuPlaced{};

// Render thread: the menu's quad for this frame's packet, the menu's picture being texW x texH.
// false: none this frame (closed, or nothing of it to show).
bool menuPlace(FramePacket& p, uint32_t texW, uint32_t texH) {
    MenuReq r;
    {
        std::lock_guard lock{s_menuMutex};
        r = s_menuReq;
    }
    if (!r.open || !texW || !texH) return false;
    const int32_t x0 = std::clamp(int32_t(std::floor(r.u0 * float(texW))), 0, int32_t(texW));
    const int32_t x1 = std::clamp(int32_t(std::ceil(r.u1 * float(texW))), 0, int32_t(texW));
    const int32_t y0 = std::clamp(int32_t(std::floor(r.v0 * float(texH))), 0, int32_t(texH));
    const int32_t y1 = std::clamp(int32_t(std::ceil(r.v1 * float(texH))), 0, int32_t(texH));
    if (x1 - x0 < 16 || y1 - y0 < 16) return false;
    const MenuCfg& c = menuCfg();
    if (r.serial != s_menuPlacedSerial || p.space != s_menuPlacedSpace) {
        // the head: the eyes' middle, and where the left eye looks (its -z turned by its orientation)
        // turned about the vertical only
        const XrPosef& e0 = p.views[0].pose;
        const XrPosef& e1 = p.views[1].pose;
        const float hx = 0.5f * (e0.position.x + e1.position.x), hy = 0.5f * (e0.position.y + e1.position.y),
                    hz = 0.5f * (e0.position.z + e1.position.z);
        const auto& q = e0.orientation;
        const float fx = -2.f * (q.x * q.z + q.w * q.y), fz = -(1.f - 2.f * (q.x * q.x + q.y * q.y));
        const float yaw = (std::abs(fx) + std::abs(fz) > 1e-4f) ? std::atan2(-fx, -fz) : 0.f;
        s_menuPlaced.orientation = {0.f, std::sin(yaw * 0.5f), 0.f, std::cos(yaw * 0.5f)};  // (its front, +z, back at the head)
        s_menuPlaced.position = {hx - std::sin(yaw) * c.dist, hy + c.y, hz - std::cos(yaw) * c.dist};
        if (r.serial != s_menuPlacedSerial)
            logf("vr", "menu in the headset: placed %.2f m ahead (%.0f degrees from the seat's ahead), %.2f m wide, image %dx%d of %ux%u",
                 double(c.dist), double(yaw) * 57.29578, double(c.width), x1 - x0, y1 - y0, texW, texH);
        s_menuPlacedSerial = r.serial;
        s_menuPlacedSpace = p.space;
    }
    p.menu = true;
    p.menuRect = {{x0, y0}, {x1 - x0, y1 - y0}};
    p.menuPose = s_menuPlaced;
    p.menuSize = {c.width, c.width * float(y1 - y0) / float(x1 - x0)};
    return true;
}

// --- the toast in the headset (gfx::toast: "Frame captured", save states, hotkeys) -----------
// toast() (any thread) keeps the newest text; the render thread draws it on the CPU (toast_image.h)
// when the text changes, and again at each step of its fade, and copies it into a small swapchain
// of its own (D3D12: from an upload buffer, on the eyes' copy list); submitFrame adds a quad layer in
// the VIEW space (locked to the head, low in the view) over the frame's layer while it shows. Its
// swapchain is not counted in s_swapGen: the frame's picture does not depend on it.
bool toastWanted() {  // R2_VR_TOAST=0: off
    static const bool on = [] {
        const char* e = getenv("R2_VR_TOAST");
        return !(e && *e == '0');
    }();
    return on;
}
using ToastClock = std::chrono::steady_clock;
std::mutex s_toastMutex;  // the newest toast and the font's path (any thread -> render thread)
std::string s_toastText, s_toastFontPath;
uint64_t s_toastSerial = 0;  // counts toasts (0: none yet)
ToastClock::time_point s_toastAt;
// render thread
toast::Font s_toastFont;
std::string s_toastFontLoaded;  // the path s_toastFont was loaded from
toast::Image s_toastFull, s_toastOut;  // the toast as drawn; the bytes for the swapchain (faded)
uint64_t s_toastDrawnSerial = 0;
int s_toastPending = 0;     // the fade level in s_toastOut, waiting to be copied (0: nothing)
int s_toastShownLevel = 0;  // the fade level in the swapchain (0: none)
uint64_t s_toastShownSerial = 0;
ToastClock::time_point s_toastPendingUntil{};
constexpr int kToastLevels = 8;  // the half-second fade in 8 steps: the image is copied 9 times a toast
// what submitFrame puts on the quad (render thread -> whichever thread ends the frame)
struct ToastLayer {
    bool ready = false;     // an image of it was released into the swapchain
    uint32_t w = 0, h = 0;  // the part of the image drawn (from its top left)
    ToastClock::time_point until{};  // gone from then (also when no new picture comes to fade it)
};
std::mutex s_toastLayerMutex;
ToastLayer s_toastLayer;
std::atomic<uint32_t> s_toastCopies{0};  // logged with the first ones

uint32_t s_toastFontGen = 0;  // render thread: counts loads of s_toastFont (the skip indicator's text drawn again)

// Render thread: the headset's font (the window's: toastFont), loaded again when its path changed
const toast::Font* headsetFont() {
    std::string fontPath;
    {
        std::lock_guard lock{s_toastMutex};
        fontPath = s_toastFontPath;
    }
    if (fontPath != s_toastFontLoaded) {
        s_toastFontLoaded = fontPath;
        s_toastFont = toast::Font{};
        if (!fontPath.empty() && !toast::loadFont(s_toastFont, fontPath))
            logf("vr", "the headset's font (%s) could not be read: the toast shows a bar in its text's place, the skip indicator its bars alone",
                 fontPath.c_str());
        s_toastFontGen++;
    }
    return s_toastFont.ok ? &s_toastFont : nullptr;
}

// Render thread, a frame with a picture: true when the swapchain needs s_toastOut (a new toast, or
// the next step of the fade); then toastCopied() once it is in the swapchain
bool toastStep(bool srgb, bool bgra) {
    if (!toastWanted()) return false;
    std::string text;
    uint64_t serial = 0;
    ToastClock::time_point at;
    {
        std::lock_guard lock{s_toastMutex};
        if (!s_toastSerial) return false;
        serial = s_toastSerial, at = s_toastAt;
        if (serial != s_toastDrawnSerial) text = s_toastText;
    }
    const int level = toast::fadeLevel(std::chrono::duration<double>(ToastClock::now() - at).count(), kToastLevels);
    if (!level) return false;  // (the quad goes by itself at its time: ToastLayer::until)
    if (serial != s_toastDrawnSerial) {
        const toast::Font* font = headsetFont();
        const auto t0 = ToastClock::now();
        s_toastFull.w = toast::kImageW, s_toastFull.h = toast::kImageH;
        toast::draw(font, text, s_toastFull, bgra);
        s_toastDrawnSerial = serial;
        static int logs = 0;
        if (logs++ < 3)
            logf("vr", "toast in the headset: \"%s\" drawn (%ux%u of %ux%u, %s) in %.1f ms", text.c_str(), s_toastFull.rectW,
                 s_toastFull.rectH, s_toastFull.w, s_toastFull.h, s_toastFont.ok ? "text" : "no font: a bar",
                 std::chrono::duration<double, std::milli>(ToastClock::now() - t0).count());
    }
    if (serial == s_toastShownSerial && level == s_toastShownLevel) return false;
    toast::encode(s_toastFull, s_toastOut, float(level) / kToastLevels, srgb);
    s_toastPending = level;
    s_toastPendingUntil = at + std::chrono::duration_cast<ToastClock::duration>(std::chrono::duration<double>(toast::kShowSecs));
    return true;
}
void toastCopied() {
    s_toastShownLevel = s_toastPending, s_toastShownSerial = s_toastDrawnSerial;
    s_toastPending = 0;
    std::lock_guard lock{s_toastLayerMutex};
    s_toastLayer = ToastLayer{true, s_toastOut.rectW, s_toastOut.rectH, s_toastPendingUntil};
    s_toastCopies++;
}
void toastForget() {  // (its swapchain destroyed)
    s_toastShownLevel = 0, s_toastShownSerial = 0, s_toastPending = 0;
    std::lock_guard lock{s_toastLayerMutex};
    s_toastLayer = ToastLayer{};
}

// --- the cutscene skip indicator in the headset ("HOLD B TO SKIP", "SKIPPING": menu.cpp) -----
// skipIndicator() (the game's thread, each frame menu.cpp draws) keeps the newest hold progress and
// skip state; the render thread turns them into steps (skipbar::stateOf: the fill in 1/32ths, the
// SKIPPING animation about 26 times a second) and draws (skipbar_image.h) and copies a picture only
// when the step changes, into a swapchain of its own as the toast's (CpuQuad); submitFrame adds its
// quad in the VIEW space, just below the toast's, while the game says one shows.
bool skipbarWanted() {  // R2_VR_SKIPBAR=0: off
    static const bool on = [] {
        const char* e = getenv("R2_VR_SKIPBAR");
        return !(e && *e == '0');
    }();
    return on;
}
std::atomic<uint32_t> s_skipHoldBits{0};  // cinematicHoldProgress() (a float's bits)
std::atomic<bool> s_skipSkipping{false};  // cinematicSkip()
std::atomic<int64_t> s_skipFedAt{0};      // when skipIndicator last ran (ToastClock, ns; 0: never)
constexpr int64_t kSkipStaleNs = 500'000'000;  // no word from the game's thread for half a second: none shows
// "SKIPPING" in the headset waits kSkipQuietNs after a skip starts (R2_VR_SKIPBAR_SKIPPING=1: at
// once, as before). The tester's Dec 8 session: each skip flashed a large SKIPPING. Most skips of an
// in-engine cutscene end within 0.1-0.2 s, so SKIPPING was on for a few headset frames and gone - a
// flash (and it was drawn bigger than HOLD B TO SKIP; skipbar_image.h now draws both at 22 px). A
// skip can also last 3 s (refused: no progress, kStallSeconds) or up to 180 s (a movie, a long
// wait): those still show SKIPPING, from half a second in, so the headset is never blank that long.
constexpr int64_t kSkipQuietNs = 500'000'000;
std::atomic<int64_t> s_skipStartAt{0};  // when the game's thread first said skipping (ToastClock, ns; skipIndicator)
bool skippingAtOnce() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_SKIPBAR_SKIPPING");
        return e && *e == '1';
    }();
    return on;
}
// the game's latest word: what shows now (Kind::None also when it is stale, and in a skip's first half
// second unless R2_VR_SKIPBAR_SKIPPING=1); `skipping` is the game's word all the same. Runs on the
// render thread and the pace thread (submitFrame): only atomics.
skipbar::Kind skipFed(float& hold, bool& skipping) {
    const int64_t at = s_skipFedAt.load(std::memory_order_acquire);
    const int64_t now = ToastClock::now().time_since_epoch() / std::chrono::nanoseconds(1);
    hold = 0.f, skipping = false;
    if (!at || now - at > kSkipStaleNs) return skipbar::Kind::None;
    const uint32_t bits = s_skipHoldBits.load(std::memory_order_relaxed);
    memcpy(&hold, &bits, sizeof hold);
    skipping = s_skipSkipping.load(std::memory_order_acquire);
    if (skipping) {
        const int64_t since = s_skipStartAt.load(std::memory_order_relaxed);
        const bool quiet = !skippingAtOnce() && (!since || now - since < kSkipQuietNs);
        return quiet ? skipbar::Kind::None : skipbar::Kind::Skipping;
    }
    return hold > 0.f ? skipbar::Kind::Hold : skipbar::Kind::None;
}
// render thread
skipbar::Painter s_skipPainter;
toast::Image s_skipFull, s_skipOut;  // the indicator as drawn; the bytes for the swapchain
skipbar::State s_skipPending, s_skipShown;  // the step in s_skipOut, waiting to be copied; the step in the swapchain
bool s_skipWasSkipping = false;
ToastClock::time_point s_skipSince{};  // when SKIPPING began (its animation's clock)
struct SkipLayer {
    bool ready = false;     // an image of it was released into the swapchain
    uint32_t w = 0, h = 0;  // the part of the image drawn (from its top left)
};
std::mutex s_skipLayerMutex;
SkipLayer s_skipLayer;
std::atomic<uint32_t> s_skipCopies{0};  // logged with the first ones
uint32_t s_skipFontGen = 0;  // the font load the indicator's text was drawn with (s_toastFontGen)
// Render thread, a frame with a picture: true when the swapchain needs s_skipOut (the step changed);
// then skipbarCopied() once it is in the swapchain. Hides the layer at once when nothing shows.
bool skipbarStep(bool srgb, bool bgra) {
    if (!skipbarWanted()) return false;
    float hold = 0.f;
    bool skipping = false;
    const skipbar::Kind kind = skipFed(hold, skipping);
    const auto now = ToastClock::now();
    if (skipping && !s_skipWasSkipping) s_skipSince = now;
    s_skipWasSkipping = skipping;
    const skipbar::State st = kind == skipbar::Kind::None
                                  ? skipbar::State{}
                                  : skipbar::stateOf(hold, skipping, std::chrono::duration<double>(now - s_skipSince).count());
    if (st.kind == skipbar::Kind::None) {
        if (s_skipShown.kind != skipbar::Kind::None) {
            static int hidLogs = 0;
            if (skipping && hidLogs < 6 && ++hidLogs)
                logf("vr", "skip indicator in the headset: hidden as the skip starts (SKIPPING only if the skip lasts "
                           "over 0.5 s; R2_VR_SKIPBAR_SKIPPING=1 shows it at once)");
            s_skipShown = skipbar::State{};
            std::lock_guard lock{s_skipLayerMutex};
            s_skipLayer = SkipLayer{};  // (the swapchain keeps its last picture: hidden until a new one is copied)
        }
        return false;
    }
    if (st == s_skipShown) return false;
    const toast::Font* font = headsetFont();
    if (s_toastFontGen != s_skipFontGen) s_skipFontGen = s_toastFontGen, s_skipPainter.forget();
    const auto t0 = ToastClock::now();
    s_skipFull.w = toast::kImageW, s_skipFull.h = toast::kImageH;
    s_skipPainter.draw(font, st, s_skipFull, bgra);
    toast::encode(s_skipFull, s_skipOut, 1.f, srgb);
    s_skipPending = st;
    static int logs = 0;
    if (logs < 6 && (st.kind != s_skipShown.kind)) {
        logs++;
        logf("vr", "skip indicator in the headset: \"%s\" step %d drawn (%ux%u of %ux%u, %s) in %.2f ms", skipbar::text(st.kind),
             st.step, s_skipFull.rectW, s_skipFull.rectH, s_skipFull.w, s_skipFull.h, font ? "text" : "no font: the bars alone",
             std::chrono::duration<double, std::milli>(ToastClock::now() - t0).count());
    }
    return true;
}
void skipbarCopied() {
    s_skipShown = s_skipPending;
    std::lock_guard lock{s_skipLayerMutex};
    s_skipLayer = SkipLayer{true, s_skipOut.rectW, s_skipOut.rectH};
    s_skipCopies++;
}
void skipbarForget() {  // (its swapchain destroyed, or a copy not submitted)
    s_skipShown = skipbar::State{};
    std::lock_guard lock{s_skipLayerMutex};
    s_skipLayer = SkipLayer{};
}

void giveUp(const char* why) {
    if (!s_failed.exchange(true)) logf("vr", "VR stops: %s; the game goes on in its window", why);
    hz::none("VR stopped");  // (R2_GAME_HZ=hmd: nothing more will come)
}

// --- the seat -------------------------------------------------------------------------------
// The game's camera is the seated head: eye poses are taken in a space whose origin is the head
// where the player sits, looking ahead. OpenXR's LOCAL space is the runtime's idea of that, and
// SteamVR's need not be at the head at all (its "seated zero pose": unless the player reset it,
// often the room's floor or wherever it was last set). The eyes were placed as far from the
// game's camera as the head was from LOCAL's origin: a head 1.2 m above it saw the cockpit 1.2 m
// below (the tester's first session: "the cockpit view rendered far too low"), and the HUD panel and the
// screen, fixed to LOCAL, sat as low. So the seat is our own: a space made from LOCAL with its
// origin at the head as it was when the seat was set (its position and its yaw, not its pitch or
// roll), lowered by the eye height setting. Eyes, the HUD panel and the screen all use it. Set
// once by itself when the session first gets the headset's focus, and on the hotkey.
std::atomic<bool> s_recenterAsked{false};
bool s_autoRecentered = false;   // the first focus's recentering was done
Pose s_seat;                     // the head when the seat was set, in LOCAL (level: its turn about +y only)
float s_seatYaw = 0.f;           // that turn (radians)
float s_seatHeightApplied = 0.f;  // the eye height the seated space was made with
struct Retired {
    XrSpace space;
    uint64_t afterSeq;  // destroyed once the frames begun before it have ended
    std::chrono::steady_clock::time_point at{};  // (R2_VR_PACE: when it was retired)
};
std::vector<Retired> s_retired;

// The seated space from the seat and the eye height; frames already begun keep the old one
// (each frame carries its space) until they ended.
bool makeSeatSpace(float eyeHeight) {
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation = {s_seat.qx, s_seat.qy, s_seat.qz, s_seat.qw};
    // the space's origin in LOCAL: the seated head, lowered by the eye height (the eyes then sit
    // that much above the game's camera)
    rs.poseInReferenceSpace.position = {s_seat.x, s_seat.y - eyeHeight, s_seat.z};
    XrSpace space = XR_NULL_HANDLE;
    if (!ok(p_xrCreateReferenceSpace(s_session, &rs, &space), "xrCreateReferenceSpace (the seat)")) return false;
    if (s_space) s_retired.push_back({s_space, s_nextSeq.load(), std::chrono::steady_clock::now()});
    s_space = space;
    s_seatHeightApplied = eyeHeight;
    return true;
}

#ifdef R2_VR_D3D12
// --- D3D12 (Windows) ----------------------------------------------------------------------
using Microsoft::WRL::ComPtr;
ComPtr<ID3D12Device> s_d3dDevice;
ComPtr<ID3D12CommandQueue> s_d3dQueue;
ComPtr<ID3D12Fence> s_copyFence;
UINT64 s_copyFenceValue = 0;
HANDLE s_fenceEvent = nullptr;
struct CopySlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 fenceValue = 0;
};
std::array<CopySlot, 3> s_slots;
size_t s_slot = 0;
std::vector<std::pair<HANDLE, ComPtr<ID3D12Fence>>> s_dawnFences;  // Dawn's shared fences, opened

struct Eye {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D12KHR> images;
    ComPtr<ID3D12Resource> staging;  // our texture Dawn copies the eye's half into
    wgpu::SharedTextureMemory memory;
    wgpu::Texture texture;
    bool accessBegun = false;
};
std::array<Eye, 2> s_eyes;
uint32_t s_eyeW = 0, s_eyeH = 0;
wgpu::TextureFormat s_eyeFormat = wgpu::TextureFormat::Undefined;
Eye s_screen;  // the VR screen's quad layer (cutscenes, menus)
uint32_t s_screenW = 0, s_screenH = 0;
wgpu::TextureFormat s_screenFormat = wgpu::TextureFormat::Undefined;
Eye s_menu;  // the in-game menu's quad layer (F1: menuFrame)
uint32_t s_menuW = 0, s_menuH = 0;
wgpu::TextureFormat s_menuFormat = wgpu::TextureFormat::Undefined;
std::chrono::steady_clock::time_point s_menuLastCopy{};  // the last frame it was copied (render thread)
std::atomic<bool> s_loggedCopy{false};

DXGI_FORMAT dxgiFormat(wgpu::TextureFormat f) {
    switch (f) {
    case wgpu::TextureFormat::RGBA8Unorm: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case wgpu::TextureFormat::BGRA8Unorm: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

void waitCopies(UINT64 value) {
    if (!s_copyFence || s_copyFence->GetCompletedValue() >= value) return;
    if (SUCCEEDED(s_copyFence->SetEventOnCompletion(value, s_fenceEvent))) WaitForSingleObject(s_fenceEvent, 2000);
}

void destroyImage(Eye& e) {
    if (e.accessBegun && e.memory) {
        wgpu::SharedTextureMemoryEndAccessState st;
        e.memory.EndAccess(e.texture, &st);
    }
    if (e.swapchain) p_xrDestroySwapchain(e.swapchain);
    e = Eye{};
}

void destroyEyes() {
    waitCopies(s_copyFenceValue);
    for (auto& e : s_eyes) destroyImage(e);
    s_eyeW = s_eyeH = 0;
    s_swapGen++;
}

void destroyScreen() {
    waitCopies(s_copyFenceValue);
    destroyImage(s_screen);
    s_screenW = s_screenH = 0;
    s_swapGen++;
}

// bumpGen false: the idle teardown after the menu closed (copyMenu) - no held picture uses the
// menu by then, and a bump would make the pace thread drop the picture it holds (a blink)
void destroyMenu(bool bumpGen = true) {
    waitCopies(s_copyFenceValue);
    destroyImage(s_menu);
    s_menuW = s_menuH = 0;
    if (bumpGen) s_swapGen++;
}

// The swapchain format for pictures in format f (0: none; logged)
int64_t swapchainFormat(wgpu::TextureFormat f) {
    const DXGI_FORMAT base = dxgiFormat(f);
    if (base == DXGI_FORMAT_UNKNOWN) {
        logf("vr", "the picture's format (%d) has no D3D12 match; VR off", int(f));
        return 0;
    }
    const DXGI_FORMAT srgb = base == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    uint32_t count = 0;
    p_xrEnumerateSwapchainFormats(s_session, 0, &count, nullptr);
    std::vector<int64_t> formats(count);
    p_xrEnumerateSwapchainFormats(s_session, count, &count, formats.data());
    for (int64_t want : {int64_t(srgb), int64_t(base)})
        if (std::find(formats.begin(), formats.end(), want) != formats.end()) return want;
    logf("vr", "the runtime offers neither DXGI format %d nor %d for swapchains; VR off", int(srgb), int(base));
    return 0;
}

// One image's swapchain (w x h, swapchain format `chosen`) and its staging texture in format f
bool makeImage(const wgpu::Device& device, Eye& eye, uint32_t w, uint32_t h, wgpu::TextureFormat f, int64_t chosen,
               const char* label) {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = chosen;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (!ok(p_xrCreateSwapchain(s_session, &ci, &eye.swapchain), "xrCreateSwapchain")) return false;
    uint32_t n = 0;
    p_xrEnumerateSwapchainImages(eye.swapchain, 0, &n, nullptr);
    eye.images.assign(n, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (!ok(p_xrEnumerateSwapchainImages(eye.swapchain, n, &n,
                                         reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images.data())),
            "xrEnumerateSwapchainImages"))
        return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = dxgiFormat(f);
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // Dawn imports a D3D12 resource as shared texture memory only with simultaneous access (its
    // "Resource did not have D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS flag", the tester's first headset run)
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (FAILED(s_d3dDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, IID_PPV_ARGS(&eye.staging)))) {
        logf("vr", "could not make the %s staging texture (%ux%u)", label, w, h);
        return false;
    }
    dawn::native::d3d12::SharedTextureMemoryD3D12ResourceDescriptor rdesc;
    rdesc.resource = eye.staging;
    wgpu::SharedTextureMemoryDescriptor md{};
    md.nextInChain = &rdesc;
    md.label = label;
    eye.memory = device.ImportSharedTextureMemory(&md);
    if (eye.memory) eye.texture = eye.memory.CreateTexture();
    if (!eye.memory || !eye.texture || eye.texture.GetFormat() != f || !(eye.texture.GetUsage() & wgpu::TextureUsage::CopyDst)) {
        logf("vr", "Dawn could not take the %s texture as its own (shared texture memory)", label);
        return false;
    }
    return true;
}

// The VR screen's swapchain and staging texture for a picture of w x h in format f.
bool makeScreen(const wgpu::Device& device, uint32_t w, uint32_t h, wgpu::TextureFormat f) {
    destroyScreen();
    const int64_t chosen = swapchainFormat(f);
    if (!chosen || !makeImage(device, s_screen, w, h, f, chosen, "VR screen")) return false;
    s_screenW = w, s_screenH = h, s_screenFormat = f;
    logf("vr", "screen swapchain (cutscenes, menus): %ux%u, DXGI format %lld", w, h, (long long)chosen);
    return true;
}

// The in-game menu's swapchain and staging texture for a menu picture of w x h in format f.
bool makeMenu(const wgpu::Device& device, uint32_t w, uint32_t h, wgpu::TextureFormat f) {
    destroyMenu();
    const int64_t chosen = swapchainFormat(f);
    if (!chosen || !makeImage(device, s_menu, w, h, f, chosen, "VR menu")) return false;
    s_menuW = w, s_menuH = h, s_menuFormat = f;
    logf("vr", "menu swapchain (F1 menu in the headset; R2_VR_MENU=0 turns it off): %ux%u, DXGI format %lld", w, h, (long long)chosen);
    return true;
}

// Render thread, onFrameEncode, after the frame's picture was copied: the menu's picture (when the
// menu is open and Aurora drew it this frame) into the menu's staging texture, and its quad in p.
void copyMenu(const wgpu::Device& device, const wgpu::CommandEncoder& encoder, FramePacket& p) {
    const wgpu::Texture menu = aurora::vr::menu_picture();
    if (!menu || s_menuBroken || !(menu.GetUsage() & wgpu::TextureUsage::CopySrc)) {
        // closed for 2 s: its swapchain and staging texture go (made again at the next opening)
        if (s_menu.swapchain && !s_menu.accessBegun &&
            std::chrono::steady_clock::now() - s_menuLastCopy > std::chrono::seconds(2)) {
            std::unique_lock xrLock{s_xrCallMutex, std::defer_lock};  // (R2_VR_PACE, as below)
            if (pacing()) xrLock.lock();
            destroyMenu(false);
            logf("vr", "menu swapchain let go (the menu closed)");
        }
        return;
    }
    // (the texture only grows: the picture is its top left extent; the swapchain follows the texture)
    const uint32_t mw = menu.GetWidth(), mh = menu.GetHeight();
    uint32_t ew = 0, eh = 0;
    aurora::vr::menu_picture_extent(ew, eh);
    if (!ew || !eh || ew > mw || eh > mh || !menuPlace(p, ew, eh)) return;
    p.menu = false;  // (until it is copied)
    if (mw != s_menuW || mh != s_menuH || menu.GetFormat() != s_menuFormat) {
        std::unique_lock xrLock{s_xrCallMutex, std::defer_lock};  // (R2_VR_PACE: not under the frame thread's xrEndFrame)
        if (pacing()) xrLock.lock();
        if (!makeMenu(device, mw, mh, menu.GetFormat())) {
            destroyMenu();
            s_menuBroken = true;
            logf("vr", "the menu's headset image could not be set up: the F1 menu shows in the window only");
            return;
        }
    }
    wgpu::SharedTextureMemoryBeginAccessDescriptor begin{};
    begin.initialized = true;
    begin.concurrentRead = false;
    begin.fenceCount = 0;
    if (s_menu.memory.BeginAccess(s_menu.texture, &begin) != wgpu::Status::Success) return;
    s_menu.accessBegun = true;
    const wgpu::TexelCopyTextureInfo src{.texture = menu};
    const wgpu::TexelCopyTextureInfo dst{.texture = s_menu.texture};
    const wgpu::Extent3D size{mw, mh, 1};
    encoder.CopyTextureToTexture(&src, &dst, &size);
    p.menu = true;
    s_menuLastCopy = std::chrono::steady_clock::now();
}

// The eyes' swapchains and staging textures for a picture half of w x h in format f.
bool makeEyes(const wgpu::Device& device, uint32_t w, uint32_t h, wgpu::TextureFormat f) {
    destroyEyes();
    // The picture holds gamma-encoded colour: an sRGB swapchain shows those bytes as they are
    // (the copy moves bytes). Without one, the plain format (colours then look lighter).
    const int64_t chosen = swapchainFormat(f);
    if (!chosen) return false;
    const DXGI_FORMAT base = dxgiFormat(f);
    if (chosen == int64_t(base)) logf("vr", "no sRGB swapchain format: colours may look lighter in the headset");
    for (int e = 0; e < 2; ++e)
        if (!makeImage(device, s_eyes[e], w, h, f, chosen, e == 0 ? "VR left eye" : "VR right eye")) return false;
    s_eyeW = w, s_eyeH = h, s_eyeFormat = f;
    logf("vr", "swapchains: 2 x %ux%u, DXGI format %lld, %zu images each", w, h, (long long)chosen, s_eyes[0].images.size());
    return true;
}

// A quad drawn on the CPU (the toast's): a swapchain of its own (w x h) and the upload buffer its
// image is copied from (the CPU writes it; the copy list copies it into the swapchain image, as the
// eyes' staging textures). Made when it first shows; a failure to make it only turns it off.
struct CpuQuad {
    const char* noun;     // in the log: "xrCreateSwapchain (the toast)", "toast swapchain: 1024x128, ..."
    const char* offHint;  // the switch that turns it off, in that line
    uint32_t w, h;
    Eye image{};  // (only its swapchain and images: no staging texture, no Dawn)
    ComPtr<ID3D12Resource> upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 uploadFence = 0;  // the copy that last read the upload buffer
    bool srgb = true, bgra = false, broken = false;
};
CpuQuad s_toastQuad{"toast", "R2_VR_TOAST=0 turns the toast in the headset off", toast::kImageW, toast::kImageH};

void destroyCpuQuad(CpuQuad& q) {
    waitCopies(s_copyFenceValue);
    if (q.image.swapchain) p_xrDestroySwapchain(q.image.swapchain);
    q.image = Eye{};
    q.upload.Reset();
}
CpuQuad s_skipQuad{"skip indicator", "R2_VR_SKIPBAR=0 turns the skip indicator in the headset off", toast::kImageW,
                   toast::kImageH};
void destroyToast() {
    destroyCpuQuad(s_toastQuad);
    toastForget();
}
void destroySkipbar() {
    destroyCpuQuad(s_skipQuad);
    skipbarForget();
}

bool makeCpuQuad(CpuQuad& q) {
    char what[96];
    uint32_t count = 0;
    p_xrEnumerateSwapchainFormats(s_session, 0, &count, nullptr);
    std::vector<int64_t> formats(count);
    p_xrEnumerateSwapchainFormats(s_session, count, &count, formats.data());
    int64_t chosen = 0;
    for (DXGI_FORMAT want : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
                             DXGI_FORMAT_B8G8R8A8_UNORM})
        if (std::find(formats.begin(), formats.end(), int64_t(want)) != formats.end()) {
            chosen = want;
            break;
        }
    if (!chosen) {
        logf("vr", "no RGBA8 / BGRA8 swapchain format for the %s: no %s in the headset", q.noun, q.noun);
        return false;
    }
    q.srgb = chosen == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || chosen == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    q.bgra = chosen == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || chosen == DXGI_FORMAT_B8G8R8A8_UNORM;
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = chosen;
    ci.sampleCount = 1;
    ci.width = q.w;
    ci.height = q.h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    snprintf(what, sizeof what, "xrCreateSwapchain (the %s)", q.noun);
    if (!ok(p_xrCreateSwapchain(s_session, &ci, &q.image.swapchain), what)) return false;
    uint32_t n = 0;
    p_xrEnumerateSwapchainImages(q.image.swapchain, 0, &n, nullptr);
    q.image.images.assign(n, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    snprintf(what, sizeof what, "xrEnumerateSwapchainImages (the %s)", q.noun);
    if (!n || !ok(p_xrEnumerateSwapchainImages(q.image.swapchain, n, &n,
                                               reinterpret_cast<XrSwapchainImageBaseHeader*>(q.image.images.data())),
                  what))
        return false;
    // the upload buffer laid out as the copy wants it (rows 256-byte aligned: 4096 bytes here)
    const D3D12_RESOURCE_DESC td = q.image.images[0].texture->GetDesc();
    UINT64 total = 0;
    s_d3dDevice->GetCopyableFootprints(&td, 0, 1, 0, &q.footprint, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (!total || q.footprint.Footprint.Width < q.w || q.footprint.Footprint.Height < q.h ||
        FAILED(s_d3dDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&q.upload)))) {
        logf("vr", "could not make the %s's upload buffer (%llu bytes)", q.noun, (unsigned long long)total);
        return false;
    }
    logf("vr", "%s swapchain: %ux%u, DXGI format %lld, %u images (%s)", q.noun, q.w, q.h, (long long)chosen, n, q.offHint);
    return true;
}

// Render thread, onFrameSubmitted, the copy list open and (R2_VR_PACE) s_xrCallMutex held: a CPU
// quad's new image into its upload buffer and a copy of it into its swapchain image on the list.
// step(srgb, bgra, again): true when the swapchain needs `out` (made by it for that format; again:
// the format changed since the last call, so draw it again whatever was drawn). True: an image is
// acquired (released by the caller after the list is submitted).
template <class Step>
bool recordCpuQuadCopy(CpuQuad& q, ID3D12GraphicsCommandList* list, const toast::Image& out, Step&& step) {
    if (q.broken) return false;
    // (format unknown before the swapchain is made: the first image decides it, drawn as RGBA sRGB)
    if (!step(q.srgb, q.bgra, false)) return false;
    if (!q.image.swapchain) {
        if (!makeCpuQuad(q)) {
            destroyCpuQuad(q);
            q.broken = true;  // (logged; the game and the rest of VR go on)
            return false;
        }
        if (q.bgra || !q.srgb) {  // drawn for another format: again, for this one
            if (!step(q.srgb, q.bgra, true)) return false;
        }
    }
    if (out.w != q.w || out.h != q.h || out.rgba.size() < size_t(q.w) * q.h * 4) return false;
    waitCopies(q.uploadFence);  // (the last copy from the buffer done: long ago, in practice)
    uint8_t* mapped = nullptr;
    const D3D12_RANGE none{0, 0};
    if (FAILED(q.upload->Map(0, &none, reinterpret_cast<void**>(&mapped))) || !mapped) return false;
    for (uint32_t y = 0; y < q.h; ++y)
        memcpy(mapped + q.footprint.Offset + size_t(y) * q.footprint.Footprint.RowPitch, out.rgba.data() + size_t(y) * q.w * 4,
               size_t(q.w) * 4);
    q.upload->Unmap(0, nullptr);
    char what[96];
    uint32_t index = 0;
    snprintf(what, sizeof what, "xrAcquireSwapchainImage (the %s)", q.noun);
    if (!ok(p_xrAcquireSwapchainImage(q.image.swapchain, nullptr, &index), what)) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100'000'000;  // 100 ms
    snprintf(what, sizeof what, "xrWaitSwapchainImage (the %s)", q.noun);
    if (!ok(p_xrWaitSwapchainImage(q.image.swapchain, &wi), what)) {
        p_xrReleaseSwapchainImage(q.image.swapchain, nullptr);
        return false;
    }
    ID3D12Resource* target = q.image.images[index].texture;
    D3D12_RESOURCE_BARRIER b{};  // (RENDER_TARGET <-> COPY_DEST, as the eyes')
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = target;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = target;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = q.upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = q.footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    return true;
}

// the toast's image, when it changed (a new toast, a step of its fade)
bool recordToastCopy(ID3D12GraphicsCommandList* list) {
    if (!toastWanted()) return false;
    return recordCpuQuadCopy(s_toastQuad, list, s_toastOut, [](bool srgb, bool bgra, bool again) {
        if (again) s_toastShownSerial = 0, s_toastDrawnSerial = 0;
        return toastStep(srgb, bgra);
    });
}
// the skip indicator's image, when its step changed
bool recordSkipbarCopy(ID3D12GraphicsCommandList* list) {
    if (!skipbarWanted()) return false;
    return recordCpuQuadCopy(s_skipQuad, list, s_skipOut, [](bool srgb, bool bgra, bool again) {
        if (again) s_skipShown = skipbar::State{};
        return skipbarStep(srgb, bgra);
    });
}

// Aurora, render thread: the frame's commands are recorded; copy each half of the picture into
// the eye's staging texture.
void onFrameEncode(const wgpu::Device& device, const wgpu::CommandEncoder& encoder, const wgpu::Texture& picture,
                   uint32_t width, uint32_t height) {
    {
        std::lock_guard lock{s_frameMutex};
        s_haveInFlight = takePacket();
        if (!s_haveInFlight) return;
    }
    FramePacket& p = s_inFlight;
    if (s_failed || !p.shouldRender || !p.viewsValid || !picture) return;
    // a frame shown on the VR screen: the game's own picture, whole, for the screen's quad layer
    if (const wgpu::Texture screen = aurora::vr::screen_picture()) {
        const uint32_t sw = screen.GetWidth(), sh = screen.GetHeight();
        if (sw < 16 || sh < 16 || !(screen.GetUsage() & wgpu::TextureUsage::CopySrc)) return;
        if (sw != s_screenW || sh != s_screenH || screen.GetFormat() != s_screenFormat) {
            std::unique_lock xrLock{s_xrCallMutex, std::defer_lock};  // (R2_VR_PACE: not under the frame thread's xrEndFrame)
            if (pacing()) xrLock.lock();
            if (!makeScreen(device, sw, sh, screen.GetFormat())) {
                destroyScreen();
                giveUp("the headset's screen image could not be set up");
                return;
            }
        }
        wgpu::SharedTextureMemoryBeginAccessDescriptor begin{};
        begin.initialized = true;
        begin.concurrentRead = false;
        begin.fenceCount = 0;
        if (s_screen.memory.BeginAccess(s_screen.texture, &begin) != wgpu::Status::Success) {
            giveUp("Dawn refused access to the screen's texture");
            return;
        }
        s_screen.accessBegun = true;
        const wgpu::TexelCopyTextureInfo src{.texture = screen};
        const wgpu::TexelCopyTextureInfo dst{.texture = s_screen.texture};
        const wgpu::Extent3D size{sw, sh, 1};
        encoder.CopyTextureToTexture(&src, &dst, &size);
        p.copied = true;
        p.screen = true;
        p.screenAspect = aurora::vr::screen_aspect() > 0.f ? aurora::vr::screen_aspect() : float(sw) / float(sh);
        p.eyeW = sw, p.eyeH = sh;
        copyMenu(device, encoder, p);
        return;
    }
    const uint32_t w = width / 2, h = height;
    if (w < 16 || h < 16 || picture.GetSampleCount() != 1 || !(picture.GetUsage() & wgpu::TextureUsage::CopySrc)) return;
    if (w != s_eyeW || h != s_eyeH || picture.GetFormat() != s_eyeFormat) {
        std::unique_lock xrLock{s_xrCallMutex, std::defer_lock};  // (R2_VR_PACE, as above)
        if (pacing()) xrLock.lock();
        if (!makeEyes(device, w, h, picture.GetFormat())) {
            destroyEyes();
            giveUp("the headset's images could not be set up");
            return;
        }
    }
    for (int e = 0; e < 2; ++e) {
        Eye& eye = s_eyes[e];
        wgpu::SharedTextureMemoryBeginAccessDescriptor begin{};
        begin.initialized = true;
        begin.concurrentRead = false;
        begin.fenceCount = 0;  // (one queue: Dawn's own; our copies ran before on it)
        if (eye.memory.BeginAccess(eye.texture, &begin) != wgpu::Status::Success) {
            giveUp("Dawn refused access to the eye's texture");
            return;
        }
        eye.accessBegun = true;
        wgpu::TexelCopyTextureInfo src{};
        src.texture = picture;
        src.origin = {uint32_t(e) * w, 0, 0};
        wgpu::TexelCopyTextureInfo dst{};
        dst.texture = eye.texture;
        const wgpu::Extent3D size{w, h, 1};
        encoder.CopyTextureToTexture(&src, &dst, &size);
    }
    p.copied = true;
    p.eyeW = w, p.eyeH = h;
    copyMenu(device, encoder, p);
}

// Aurora, render thread: the frame was submitted. Hand the staging textures back from Dawn, copy
// them into the swapchain images on Dawn's queue, end the OpenXR frame.
void onFrameSubmitted(const wgpu::Device&) {
    if (!s_haveInFlight) return;
    s_haveInFlight = false;
    FramePacket& p = s_inFlight;
    bool layer = false;
    // R2_VR_PACE: from the first acquire until the picture is handed to the frame thread, its
    // xrEndFrame waits: the images it submits are always the ones its picture's poses belong to
    std::unique_lock xrLock{s_xrCallMutex, std::defer_lock};
    if (p.copied) {
        // the images this frame fills: both eyes, or the screen alone; and the menu's
        std::array<Eye*, 3> images{&s_eyes[0], &s_eyes[1], nullptr};
        int imageCount = p.screen ? 1 : 2;
        if (p.screen) images[0] = &s_screen;
        const int frameImages = imageCount;  // (the menu's goes last, outside the frame's all-or-nothing)
        if (p.menu && s_menu.accessBegun) images[imageCount++] = &s_menu;
        for (int i = 0; i < imageCount; ++i) {
            Eye& eye = *images[i];
            if (!eye.accessBegun) continue;
            wgpu::SharedTextureMemoryEndAccessState st;
            eye.memory.EndAccess(eye.texture, &st);
            eye.accessBegun = false;
            // Dawn's work on it done before ours (on the queue): wait on the fences it gives
            for (size_t i = 0; i < st.fenceCount; ++i) {
                wgpu::SharedFenceDXGISharedHandleExportInfo handleInfo{};
                wgpu::SharedFenceExportInfo info{};
                info.nextInChain = &handleInfo;
                st.fences[i].ExportInfo(&info);
                if (!handleInfo.handle) continue;
                const HANDLE handle = static_cast<HANDLE>(handleInfo.handle);
                ID3D12Fence* fence = nullptr;
                for (auto& [hd, f] : s_dawnFences)
                    if (hd == handle) fence = f.Get();
                if (!fence) {
                    ComPtr<ID3D12Fence> opened;
                    if (SUCCEEDED(s_d3dDevice->OpenSharedHandle(handle, IID_PPV_ARGS(&opened)))) {
                        fence = opened.Get();
                        s_dawnFences.emplace_back(handle, std::move(opened));
                    }
                }
                if (fence) s_d3dQueue->Wait(fence, st.signaledValues[i]);
            }
        }
        CopySlot& slot = s_slots[s_slot];
        s_slot = (s_slot + 1) % s_slots.size();
        waitCopies(slot.fenceValue);
        bool good = SUCCEEDED(slot.allocator->Reset()) && SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr));
        if (pacing()) xrLock.lock();
        std::array<uint32_t, 3> index{};
        std::array<bool, 3> acquired{};
        for (int e = 0; e < imageCount && good; ++e) {
            Eye& eye = *images[e];
            // the menu's image (last): a failure only leaves the menu's quad out of this frame
            const bool menuImage = e >= frameImages;
            bool got = ok(p_xrAcquireSwapchainImage(eye.swapchain, nullptr, &index[e]), "xrAcquireSwapchainImage");
            if (got) {
                acquired[e] = true;
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                wi.timeout = 100'000'000;  // 100 ms
                got = ok(p_xrWaitSwapchainImage(eye.swapchain, &wi), "xrWaitSwapchainImage");
            }
            if (!got) {
                if (menuImage) {
                    p.menu = false;
                    break;
                }
                good = false;
                break;
            }
            ID3D12Resource* target = eye.images[index[e]].texture;
            // OpenXR hands D3D12 colour images over in RENDER_TARGET state and takes them back in it;
            // the staging texture is in COMMON and is promoted to COPY_SOURCE by the copy itself
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = target;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            slot.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = target;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.pResource = eye.staging.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            slot.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            slot.list->ResourceBarrier(1, &b);
        }
        // the toast's image, when it changed (a new toast, a step of its fade), on the same list
        const bool toastAcquired = good && recordToastCopy(slot.list.Get());
        // the skip indicator's, when its step changed
        const bool skipAcquired = good && recordSkipbarCopy(slot.list.Get());
        if (SUCCEEDED(slot.list->Close()) && good) {
            ID3D12CommandList* lists[] = {slot.list.Get()};
            s_d3dQueue->ExecuteCommandLists(1, lists);
            layer = true;
        }
        slot.fenceValue = ++s_copyFenceValue;
        s_d3dQueue->Signal(s_copyFence.Get(), slot.fenceValue);
        for (int e = 0; e < imageCount; ++e)
            if (acquired[e]) p_xrReleaseSwapchainImage(images[e]->swapchain, nullptr);
        if (toastAcquired) {
            s_toastQuad.uploadFence = slot.fenceValue;
            p_xrReleaseSwapchainImage(s_toastQuad.image.swapchain, nullptr);
            if (layer) toastCopied();
            else toastForget();  // (the copy was not submitted: that image holds nothing to show)
            if (s_toastCopies.load() == 1 && layer) logf("vr", "first toast in the headset: copied");
        }
        if (skipAcquired) {
            s_skipQuad.uploadFence = slot.fenceValue;
            p_xrReleaseSwapchainImage(s_skipQuad.image.swapchain, nullptr);
            if (layer) skipbarCopied();
            else skipbarForget();  // (the copy was not submitted: that image holds nothing to show)
            if (s_skipCopies.load() == 1 && layer) logf("vr", "first skip indicator in the headset: copied");
        }
        if (!s_loggedCopy.exchange(true))
            logf("vr", "first frame to the headset: %s (eyes %ux%u)", layer ? "copied" : "copy FAILED", p.eyeW, p.eyeH);
        static std::atomic<bool> loggedMenu{false};
        if (p.menu && !loggedMenu.exchange(true))
            logf("vr", "first frame with the menu in the headset (quad layer): %s (%dx%d)", layer ? "copied" : "copy FAILED",
                 p.menuRect.extent.width, p.menuRect.extent.height);
        static std::atomic<bool> loggedScreen{false};
        if (p.screen && !loggedScreen.exchange(true))
            logf("vr", "first frame on the VR screen (quad layer): %s (%ux%u)", layer ? "copied" : "copy FAILED", p.eyeW, p.eyeH);
    }
    pictureDone(p, layer);
}

bool d3d12Session() {
    const wgpu::Device device = aurora::vr::device();
    if (!device || aurora::vr::backend() != wgpu::BackendType::D3D12) {
        logf("vr", "the renderer is not on D3D12 (backend %d); VR needs it on Windows: VR off", int(aurora::vr::backend()));
        return false;
    }
    if (!aurora::vr::feature_enabled(wgpu::FeatureName::SharedTextureMemoryD3D12Resource)) {
        logf("vr", "Dawn's device lacks SharedTextureMemoryD3D12Resource; VR off");
        return false;
    }
    s_d3dDevice = dawn::native::d3d12::GetD3D12Device(device.Get());
    s_d3dQueue = dawn::native::d3d12::GetD3D12CommandQueue(device.Get());
    if (!s_d3dDevice || !s_d3dQueue) {
        logf("vr", "Dawn gave no D3D12 device or queue; VR off");
        return false;
    }
    if (FAILED(s_d3dDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_copyFence)))) return false;
    s_fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    for (auto& slot : s_slots) {
        if (FAILED(s_d3dDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(s_d3dDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                                                  IID_PPV_ARGS(&slot.list))))
            return false;
        slot.list->Close();
    }
    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = s_d3dDevice.Get();
    binding.queue = s_d3dQueue.Get();
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &binding;
    ci.systemId = s_system;
    return ok(p_xrCreateSession(s_instance, &ci, &s_session), "xrCreateSession (D3D12)");
}
#endif  // R2_VR_D3D12

// xrEndFrame for the frame that will be shown at displayTime, with picture p's layer (or none)
void submitFrame(const FramePacket& p, bool withLayer, XrTime displayTime) {
    XrCompositionLayerProjectionView pv[2]{};
    for (int e = 0; e < 2; ++e) {
        pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        pv[e].pose = p.views[e].pose;  // the pose the frame was drawn with
        pv[e].fov = p.views[e].fov;
    }
#ifdef R2_VR_D3D12
    for (int e = 0; e < 2; ++e) {
        pv[e].subImage.swapchain = s_eyes[e].swapchain;
        pv[e].subImage.imageRect = {{0, 0}, {int32_t(p.eyeW), int32_t(p.eyeH)}};
        pv[e].subImage.imageArrayIndex = 0;
    }
#else
    if (!s_fakeRuntime) withLayer = false;  // (the stand-in runtime only counts layers)
#endif
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    proj.space = p.space;
    proj.viewCount = 2;
    proj.views = pv;
    // the VR screen (cutscenes, menus): one quad fixed to the seat (the seated space), the game's
    // picture on it at the shape the window shows it, nothing else around it
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    // R2_VR_SCREEN_CURVE=<radius m> (vr/layers.h), with a runtime that took
    // XR_KHR_composition_layer_cylinder: the same picture on part of a cylinder instead. The cylinder's
    // pose is its axis (the image centred on the pose's -z side, as the extension places it): the axis
    // sits `radius` behind the screen's middle, so the middle stays where the flat screen's was, and
    // the angle makes the width along the curve the screen's width (an arc under a full turn: the
    // radius at least width / 5.9).
    XrCompositionLayerCylinderKHR cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    bool curved = false;
    if (p.screen) {
        const auto& l = vr::layers();
#ifdef R2_VR_D3D12
        const XrSwapchain screenImage = s_fakeRuntime ? fake::screenSwapchain() : s_screen.swapchain;
#else
        const XrSwapchain screenImage = fake::screenSwapchain();  // (the stand-in runtime's)
#endif
        const float aspect = p.screenAspect > 0.f ? p.screenAspect : 16.f / 9.f;
        quad.space = p.space;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = screenImage;
        quad.subImage.imageRect = {{0, 0}, {int32_t(p.eyeW), int32_t(p.eyeH)}};
        quad.subImage.imageArrayIndex = 0;
        quad.pose.orientation.w = 1.f;
        quad.pose.position = {0.f, l.screenY, -l.screenDist};
        quad.size = {l.screenWidth, l.screenWidth / aspect};
        if (s_cylinder && l.screenCurve > 0.f) {
            curved = true;
            const float r = std::max(l.screenCurve, l.screenWidth / 5.9f);
            cylinder.space = p.space;
            cylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            cylinder.subImage = quad.subImage;
            cylinder.pose.orientation.w = 1.f;
            cylinder.pose.position = {0.f, l.screenY, -l.screenDist + r};
            cylinder.radius = r;
            cylinder.centralAngle = l.screenWidth / r;
            cylinder.aspectRatio = aspect;
        }
    }
    // the in-game menu (F1: menuFrame): a quad in the seated space where it was placed as it opened,
    // its picture's panel (premultiplied alpha: ImGui's blending over a transparent clear), over the
    // frame's layer
    XrCompositionLayerQuad menuQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const bool withMenu = withLayer && p.menu;
    if (withMenu) {
        menuQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        menuQuad.space = p.space;
        menuQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
#ifdef R2_VR_D3D12
        menuQuad.subImage.swapchain = s_fakeRuntime ? fake::menuSwapchain() : s_menu.swapchain;
#else
        menuQuad.subImage.swapchain = fake::menuSwapchain();  // (the stand-in runtime's)
#endif
        menuQuad.subImage.imageRect = p.menuRect;
        menuQuad.subImage.imageArrayIndex = 0;
        menuQuad.pose = p.menuPose;
        menuQuad.size = p.menuSize;
    }
    // the toast (gfx::toast): a quad in the VIEW space - it moves with the head - low in the view,
    // facing the eyes, over the frame's layer, while one shows
    XrCompositionLayerQuad toastQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    bool withToast = false;
    if (withLayer && toastWanted()) {
        ToastLayer t;
        {
            std::lock_guard lock{s_toastLayerMutex};
            t = s_toastLayer;
        }
        if (t.ready && t.w && t.h && ToastClock::now() < t.until) {
            withToast = true;
            const toast::Placement at = toast::place(toast::kDistance, toast::kDownDegrees);
            toastQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // (premultiplied: toast_image.h)
            toastQuad.space = s_viewSpace;
            toastQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
#ifdef R2_VR_D3D12
            toastQuad.subImage.swapchain = s_fakeRuntime ? fake::toastSwapchain() : s_toastQuad.image.swapchain;
#else
            toastQuad.subImage.swapchain = fake::toastSwapchain();  // (the stand-in runtime's)
#endif
            toastQuad.subImage.imageRect = {{0, 0}, {int32_t(t.w), int32_t(t.h)}};
            toastQuad.subImage.imageArrayIndex = 0;
            toastQuad.pose.orientation = {at.qx, at.qy, at.qz, at.qw};
            toastQuad.pose.position = {at.px, at.py, at.pz};
            toastQuad.size = {toast::kQuadHeight * float(t.w) / float(t.h), toast::kQuadHeight};
        }
    }
    // the cutscene skip indicator ("HOLD B TO SKIP", "SKIPPING"): the same kind of quad, just below
    // the toast's, while the game says one shows and a picture of it was copied
    XrCompositionLayerQuad skipQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    bool withSkip = false;
    if (withLayer && skipbarWanted()) {
        SkipLayer l;
        {
            std::lock_guard lock{s_skipLayerMutex};
            l = s_skipLayer;
        }
        float hold = 0.f;
        bool skipping = false;
        if (l.ready && l.w && l.h && skipFed(hold, skipping) != skipbar::Kind::None) {
            withSkip = true;
            const toast::Placement at = toast::place(skipbar::kDistance, skipbar::kDownDegrees);
            skipQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // (premultiplied, as the toast's)
            skipQuad.space = s_viewSpace;
            skipQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
#ifdef R2_VR_D3D12
            skipQuad.subImage.swapchain = s_fakeRuntime ? fake::skipSwapchain() : s_skipQuad.image.swapchain;
#else
            skipQuad.subImage.swapchain = fake::skipSwapchain();  // (the stand-in runtime's)
#endif
            skipQuad.subImage.imageRect = {{0, 0}, {int32_t(l.w), int32_t(l.h)}};
            skipQuad.subImage.imageArrayIndex = 0;
            skipQuad.pose.orientation = {at.qx, at.qy, at.qz, at.qw};
            skipQuad.pose.position = {at.px, at.py, at.pz};
            skipQuad.size = {skipbar::kQuadHeight * float(l.w) / float(l.h), skipbar::kQuadHeight};
        }
    }
    const XrCompositionLayerBaseHeader* layers[4] = {p.screen ? curved ? reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cylinder)
                                                                       : reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)
                                                              : reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj)};
    uint32_t count = 1;
    if (withMenu) layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menuQuad);
    if (withToast) layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&toastQuad);
    if (withSkip) layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&skipQuad);
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = displayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = withLayer ? count : 0;
    ei.layers = layers;
    (ei.layerCount ? s_shownFrames : s_emptyFrames)++;
    if (s_fakeRuntime) {
        std::lock_guard lock{fake::m};
        fake::submitting = p.picture;
    }
    const XrResult r = p_xrEndFrame(s_session, &ei);
    if (XR_FAILED(r)) {
        static int n = 0;
        if (n++ < 5) logf("vr", "xrEndFrame failed: %s", resultName(r));
    }
}

void endFrame(const FramePacket& p, bool withLayer) {
    // a frame the game's thread has since begun past was discarded by xrBeginFrame: not ours to end
    if (p.seq != s_lastBegun.load()) {
        s_droppedFrames++;
        s_lastEnded = p.seq;
        s_frameCv.notify_all();
        return;
    }
    submitFrame(p, withLayer, p.displayTime);
    s_lastEnded = p.seq;
    s_frameCv.notify_all();
}

// --- R2_VR_PACE: the headset's frames on a thread of their own ------------------------------
// The game's thread used to run the headset's frame loop itself, at the frame's first draw: wait
// for the previous frame's xrEndFrame (render thread), then xrWaitFrame - which blocks to the
// headset's own refresh. The game also keeps its own 60 Hz (its retraces), so each frame waited on
// two clocks in a row; the tester's fourth session sat at 54 frames a second (3 of every 5 refreshes at
// 90 Hz) wherever the game thread had time to spare.
// Here the frame thread keeps the headset's cadence alone: xrWaitFrame, xrBeginFrame, the eyes
// located for when a picture started now will be shown (published: the game's thread takes the
// newest at its frame's first draw and never waits), then xrEndFrame as soon as the render thread
// finished a new picture - or, at the end of the refresh, with the last picture again (its own
// poses: the compositor turns it to the head as it does any late frame). Every xrBeginFrame has its
// xrEndFrame on the same thread before the next xrWaitFrame. The swapchains are filled on the render
// thread as before; s_xrCallMutex keeps an xrEndFrame from running between a picture's release and
// its hand-over, so the images submitted always go with the poses submitted.
struct PacePicture {
    FramePacket p;
    bool layer = false;
    uint32_t gen = 0;  // s_swapGen when its images were released
    uint64_t number = 0;  // (pictures counted from 1: how many refreshes each was shown for, R2_GAME_HZ=hmd)
};
std::mutex s_paceMutex;
std::condition_variable s_paceCv;
bool s_paceNew = false;          // s_pacePic is new: not submitted yet
PacePicture s_pacePic;           // the newest picture finished (new or already submitted)
bool s_paceHavePic = false;
struct PaceViews {
    bool valid = false, shouldRender = false;
    XrSpace space = XR_NULL_HANDLE;
    XrTime time = 0;  // the time they were located for
    XrView views[2]{};
};
PaceViews s_paceViews;           // the newest eyes (frame thread -> game thread)
std::thread s_paceThread;
std::atomic<bool> s_paceStop{false};
// (frame thread) frames ended with a new picture, with the last again, with none; pictures the
// render thread finished that a newer one replaced before any frame took them; the frame thread's
// own waits in xrWaitFrame; frames ended more than half a period past their deadline (late), and
// after the next frame's start (xrWaitFrame's return + a period: that frame's xrWaitFrame then
// returns a refresh later)
struct PaceStats {
    uint32_t frames = 0, fresh = 0, again = 0, none = 0, superseded = 0, waitOver = 0, late = 0, pastNext = 0;
    uint32_t shownFor[4] = {};  // pictures shown for 1, 2, 3 and 4 or more refreshes (R2_GAME_HZ=hmd's line)
    double waitMs = 0.0, lateMs = 0.0;
    int64_t periodNs = 0;
};
PaceStats s_paceStats;  // (under s_paceMutex)
// VR two-player stage 5 (the bridge's 30 s pacing line, cadence() below): the headset's frame loop
// counted since the start, on whichever thread runs it (the frame thread, or the game's thread with
// R2_VR_PACE=0). A refresh is "missed" when two xrWaitFrame returns are more than 1.5 periods apart
// (the runtime then hands out a later refresh: the frame loop was held). Counting only: nothing waits
// on these and nothing reads them but cadence().
namespace cad {
std::atomic<uint64_t> frames{0}, fresh{0}, again{0}, none{0}, late{0}, missed{0};
std::atomic<int64_t> periodNs{0}, maxGapNs{0};
int64_t lastWake = 0;  // (the frame loop's thread)
void wake(int64_t period) {
    const int64_t now = hz::nowNs();
    if (lastWake && period > 0) {
        const int64_t gap = now - lastWake;
        if (gap > period + period / 2) missed.fetch_add(uint64_t((gap + period / 2) / period - 1), std::memory_order_relaxed);
        int64_t m = maxGapNs.load(std::memory_order_relaxed);
        while (gap > m && !maxGapNs.compare_exchange_weak(m, gap, std::memory_order_relaxed)) {}
    }
    lastWake = now;
    frames.fetch_add(1, std::memory_order_relaxed);
    if (period > 0) periodNs.store(period, std::memory_order_relaxed);
}
}  // namespace cad
int64_t s_paceLead = -1;  // ns from a frame's predicted display time to the one its picture is shown at

// R2_GAME_HZ=hmd | hmd/2 (hz:: above): a new picture came now (render thread). Where in the headset's
// frame it came - measured from the frame thread's latest xrWaitFrame return, wrapped to a period -
// against the middle of the time that frame waits for one (half of max(P/2, P - 1 ms)): the retrace
// is moved by a part of the difference (rt::viTrim; hw.cpp takes at most 1/32 of a period a
// retrace), so the pictures settle there and stay (the retrace then keeps the headset's clock).
// Only while the retrace runs at the locked rate (not while a cutscene is skipped) and the game keeps
// it up (pictures no further apart than 5% over the game's period, smoothed): a game that cannot
// keep up is not paced by its retrace, and moving the retrace would only change its speed.
void lockStep() {
    if (!hz::lockOn()) return;
    const double rate = hz::lockRate();
    const int64_t now = hz::nowNs(), t1 = hz::frameStartNs.load(), P = hz::periodNs.load();
    static int64_t prev = 0;
    static double interval = 0.0;  // ns between pictures, smoothed
    const double dt = prev ? double(now - prev) : 0.0;
    prev = now;
    if (dt > 0.0) interval = interval > 0.0 ? 0.9 * interval + 0.1 * dt : dt;
    std::lock_guard l{hz::statsMutex};
    auto& st = hz::stats;
    st.pictures++;
    if (rate <= 0.0 || !t1 || P <= 0) return;
    if (std::abs(rt::viRate() - rate) > 0.01 * rate) {
        st.otherRate++;
        return;
    }
    if (!(interval > 0.0 && interval < 1.05e9 / rate)) {
        st.notKeepingUp++;
        return;
    }
    const double window = double(std::max<int64_t>(P / 2, P - 1'000'000));
    double d = std::fmod(double(now - t1), double(P));
    if (d < 0.0) d += double(P);
    double e = d - 0.5 * window;  // ns late (> 0) or early against the middle of the wait
    if (e > 0.5 * double(P)) e -= double(P);
    if (e < -0.5 * double(P)) e += double(P);
    st.errAbsMs += std::abs(e) / 1e6;
    st.errMaxMs = std::max(st.errMaxMs, std::abs(e) / 1e6);
    if (std::abs(e) < 300'000.0) return;  // (within 0.3 ms: left as it is)
    st.trims++;
    rt::viTrim(int64_t(-0.15 * e));  // (late: the retrace earlier)
}

void pictureDone(const FramePacket& p, bool withLayer) {
    if (!pacing()) {
        endFrame(p, withLayer);
        return;
    }
    if (!withLayer) return;  // (nothing new in the images: the last picture stays)
    lockStep();
    std::lock_guard lock{s_paceMutex};
    if (s_paceNew) s_paceStats.superseded++;
    static uint64_t pictures = 0;
    s_pacePic = PacePicture{p, true, s_swapGen.load(), ++pictures};
    s_paceNew = s_paceHavePic = true;
    s_paceCv.notify_all();
}

// R2_VR_FAKE_XR (tests): the render thread's part without swapchains - the frame's packet taken
// as onFrameEncode takes it, "copied" when there is a picture, ended (or handed over) after the submit
void onFrameEncodeTest(const wgpu::Device&, const wgpu::CommandEncoder&, const wgpu::Texture& picture, uint32_t width,
                       uint32_t height) {
    {
        std::lock_guard lock{s_frameMutex};
        s_haveInFlight = takePacket();
        if (!s_haveInFlight) return;
    }
    FramePacket& p = s_inFlight;
    if (s_failed || !p.shouldRender || !p.viewsValid || !picture || width < 32 || height < 16) return;
    p.copied = true;
    p.picture = uintptr_t(picture.Get());
    p.screen = bool(aurora::vr::screen_picture());
    p.eyeW = width / 2, p.eyeH = height;
    if (aurora::vr::menu_picture()) {
        uint32_t ew = 0, eh = 0;
        aurora::vr::menu_picture_extent(ew, eh);
        menuPlace(p, ew, eh);
    }
}
void onFrameSubmittedTest(const wgpu::Device&) {
    if (!s_haveInFlight) return;
    s_haveInFlight = false;
    // the toast as on D3D12 (drawn, faded, "copied" into the stand-in's swapchain), under the lock
    // the copy holds there
    std::unique_lock xrLock{s_xrCallMutex, std::defer_lock};
    if (pacing()) xrLock.lock();
    if (s_inFlight.copied && toastStep(true, false)) toastCopied();
    if (s_inFlight.copied && skipbarStep(true, false)) skipbarCopied();
    pictureDone(s_inFlight, s_inFlight.copied);
}

void pollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (p_xrPollEvent(s_instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            const auto& sc = *reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
            s_state = sc.state;
            logf("vr", "session state %d", int(sc.state));
            if (sc.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (ok(p_xrBeginSession(s_session, &bi), "xrBeginSession")) s_running = true;
            } else if (sc.state == XR_SESSION_STATE_STOPPING) {
                s_running = false;
                p_xrEndSession(s_session);
            } else if (sc.state == XR_SESSION_STATE_EXITING || sc.state == XR_SESSION_STATE_LOSS_PENDING) {
                s_running = false;
                giveUp(sc.state == XR_SESSION_STATE_EXITING ? "the runtime closed the session" : "the headset was lost");
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            s_running = false;
            giveUp("the OpenXR runtime is going away");
            break;
        case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {  // (only with the extension: R2_GAME_HZ=hmd)
            const auto& rc = *reinterpret_cast<XrEventDataDisplayRefreshRateChangedFB*>(&ev);
            logf("vr", "the headset's refresh changed from %.3f to %.3f Hz; the game keeps the rate it started with "
                       "(R2_GAME_HZ=hmd: fixed for the session; restart the game to follow it)",
                 double(rc.fromDisplayRefreshRate), double(rc.toDisplayRefreshRate));
            break;
        }
        default:
            break;
        }
        ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
    }
}

}  // namespace

bool wanted() {
    // (decided once, on whichever thread asks first: a function-local static is thread-safe)
    static const bool want = [] {
        bool w;
        if (const char* e = getenv("R2_VR"); e && *e) w = *e != '0';
        else w = settings::get().vr;
        if (fake::cfg().on) w = true;  // (tests: R2_VR_FAKE_XR)
        return w;
    }();
    return want;
}

int cutsceneCamMode() {
    static const int mode = [] {
        const char* e = getenv("R2_VR_CUTSCENE_CAM");
        const int m = e && *e ? atoi(e) : 0;
        if (m == 1 || m == 2)
            logf("vr", "R2_VR_CUTSCENE_CAM=%d: in-engine cinematics %s", m,
                 m == 1 ? "follow the head's turn only (not its place)" : "recentred at each camera cut");
        else if (m != 0)
            logf("vr", "R2_VR_CUTSCENE_CAM=%d: not a mode (1 or 2): off", m);
        return m == 1 || m == 2 ? m : 0;
    }();
    return mode;
}

namespace {
bool s_cineInEngine = false;  // (cutsceneFrame: the game's thread)
uint32_t s_cineCuts = 0, s_cineCutsUsed = 0;
bool s_cineHaveRef = false;
Pose s_cineRef;
}  // namespace

void cutsceneFrame(bool inEngine, uint32_t cuts) {
    s_cineInEngine = inEngine;
    s_cineCuts = cuts;
}

void cutsceneAdjust(Views& v) {
    const int mode = cutsceneCamMode();
    if (mode == 0 || !s_cineInEngine) {
        if (s_cineHaveRef) logf("vr", "in-engine cinematic over: the view follows the head as in play again");
        s_cineHaveRef = false;
        return;
    }
    if (mode == 1) {
        if (!s_cineHaveRef) logf("vr", "in-engine cinematic: the view follows the head's turn only");
        s_cineHaveRef = true;  // (only for the log lines)
        rotationOnly(v.pose);
        return;
    }
    if (!s_cineHaveRef || s_cineCuts != s_cineCutsUsed) {
        s_cineRef = seatOf(middleOf(v.pose));
        static int logs = 0;
        if (logs < 60 && ++logs) {
            float yaw, pitch;
            lookAngles(s_cineRef, yaw, pitch);
            logf("vr", "in-engine cinematic: view recentred (%s, cut %u): the head at %.2f, %.2f, %.2f m, facing %.0f degrees %s%s",
                 s_cineHaveRef ? "a camera cut" : "the cinematic started", s_cineCuts, s_cineRef.x, s_cineRef.y, s_cineRef.z,
                 std::abs(yaw) * 57.29578, yaw >= 0.f ? "right" : "left", logs == 60 ? " (last report)" : "");
        }
        s_cineHaveRef = true;
        s_cineCutsUsed = s_cineCuts;
    }
    recentred(s_cineRef, v.pose);
}

float unitsPerMetre() {
    if (const char* e = getenv("R2_VR_SCALE"); e && *e) {
        const float v = float(atof(e));
        if (v > 0.f) return v;
    }
    if (settings::get().vrScale > 0.f) return settings::get().vrScale;
    return kUnitsPerMetre;
}

// R2_VR_EYE_RES (openxr.h). Without it each eye was half of the window's picture: 1092x1350 in the
// session 5 log against the 2688x2688 SteamVR recommends for that headset (its "recommended" line), and
// 0.81:1 against a frustum of 0.99:1 - pixels 1.23 times wider than tall, stretched over a panel
// 2.5 times wider and 2 times taller (session 5: "the sky is a little fuzzy").
namespace {
struct EyeResCfg {
    int mode = 0;  // 0 off, 1 the recommended size times `scale`, 2 exactly w x h
    float scale = 1.f;
    uint32_t w = 0, h = 0;
    bool test = false;  // the stereo test (R2_STEREO_TEST): on without a session
};

const EyeResCfg& eyeResCfg() {
    static const EyeResCfg cfg = [] {
        EyeResCfg c;
        const char* e = getenv("R2_VR_EYE_RES");
        if (!e || !*e) return c;
        unsigned a = 0, b = 0;
        if (!strcmp(e, "hmd")) {
            c.mode = 1;
        } else if (sscanf(e, "%ux%u", &a, &b) == 2 && a >= 64 && b >= 64 && a <= 8192 && b <= 8192) {
            c.mode = 2, c.w = a, c.h = b;
        } else if (const float s = float(atof(e)); s >= 0.25f && s <= 4.f && !strchr(e, 'x')) {
            c.mode = 1, c.scale = s;
        } else {
            logf("vr", "R2_VR_EYE_RES=%s: not hmd, <W>x<H> (64-8192) or a scale (0.25-4): off", e);
            return c;
        }
        c.test = getenv("R2_STEREO_TEST") != nullptr;
        logf("vr", "R2_VR_EYE_RES=%s: each eye %s; the game's picture is both eyes side by side, whatever the window is "
                   "(with a headset's session or the stereo test)",
             e, c.mode == 2 ? "at exactly that size" : "at the headset's recommended height times the scale, as wide as its frustum");
        return c;
    }();
    return cfg;
}

// The game's display copy (noteDisplayCopy): its width in the frame buffer's 640 columns << 16 | the
// VI's lines; 0 until the first full-height one (then taken as the whole 640x480)
std::atomic<uint32_t> s_dispCopy{0};

// The size asked for and the render target that gives it (eyeResolution, eyeRenderTarget)
struct EyeRes {
    uint32_t w = 0, h = 0;    // each eye, as asked (after the limits)
    uint32_t tw = 0, th = 0;  // the render target (Aurora's frame buffer)
    float scale = 0.f, aspect = 0.f;
};

bool eyeRes(EyeRes& out) {
    const EyeResCfg& cfg = eyeResCfg();
    if (!cfg.mode) return false;
    if (!cfg.test && !(s_ready && s_session != XR_NULL_HANDLE && !s_failed.load())) return false;
    // The eyes are cut from the XFB (onFrameEncode: its halves), which the game's display copy fills
    // from part of the frame buffer: in Rebel Strike's missions 512 of its 640 columns and 450 of its
    // 480 lines (the VI widens it 1.25 times only on the way to the window: Aurora's xfbScaleX). So the
    // render target is sized for that part to come out 2W x H: 640 / copyW times wider and
    // 480 / lines times taller (2W x H gave eyes 80% as wide and 94% as tall as asked, the pixels 1.16
    // times wider than tall). Before the first copy, the whole 640x480.
    const uint32_t dc = s_dispCopy.load(std::memory_order_relaxed);
    const uint32_t copyW = dc ? dc >> 16 : 640u, lines = dc ? dc & 0xFFFFu : 480u;
    uint32_t W = cfg.w, H = cfg.h;
    const uint32_t rw = s_recW.load() ? s_recW.load() : 2688u, rh = s_recH.load() ? s_recH.load() : 2688u;
    const float shape = s_eyeShape.load(std::memory_order_relaxed);
    uint32_t asked = 0;  // (hmd / a scale: the height before it was made a whole render scale)
    if (cfg.mode == 1) {
        // the height at a whole multiple of the lines copied, the nearest (at least 1): the render
        // scale (480 lines of the frame buffer for `lines` of the eye) then is whole, as "Window size"
        // renders (menu.cpp windowRenderScale: at a fractional scale the passes the game copies into
        // textures came out a pixel short at their edges - lines along the water's tiles); <W>x<H>
        // keeps its exact size, at a fractional scale
        asked = uint32_t(std::lround(double(rh) * cfg.scale));
        H = lines * uint32_t(std::max(1L, std::lround(double(asked) / double(lines))));
        // the frustum's shape once eyes were seen (the recommended size's before)
        const double k = shape > 0.2f && shape < 5.f ? double(shape) : double(rw) / double(rh);
        W = uint32_t(std::lround(double(H) * k));
    }
    // the render target for each eye W x H: the copy's part comes out 2W wide (Aurora maps the copy's
    // columns as ceil(copyW * targetW / 640), so the target's width rounded down) and H tall (its lines
    // as round(lines * targetH / 480))
    const auto target = [&](uint32_t& tw, uint32_t& th) {
        tw = uint32_t(std::floor(2.0 * W * 640.0 / double(copyW) + 1e-6));
        th = uint32_t(std::lround(double(H) * 480.0 / double(lines)));
    };
    uint32_t TW = 0, TH = 0;
    target(TW, TH);
    // limits: the render target within 8192 pixels each way (WebGPU's guaranteed texture size) and
    // no wider than the widest shape the game draws (settings::kMaxAspect, 64:27: a wider picture's
    // sides are not drawn) - the render target's shape: the picture as shown (the copy widened by the
    // VI and stretched to 480 lines), not the eyes'
    const char* limited = nullptr;
    if (TW > 8192 || TH > 8192) {
        const double k = std::min(8192.0 / TW, 8192.0 / TH);
        H = uint32_t(H * k);
        if (cfg.mode == 1) H = lines * std::max(1u, H / lines);  // (still a whole render scale)
        W = uint32_t(W * k);
        limited = "8192 pixels each way";
    }
    const double widen = (640.0 / double(copyW)) * (double(lines) / 480.0);  // target shape / both eyes' shape
    if (double(2 * W) / double(H) * widen > double(settings::kMaxAspect)) {
        W = uint32_t(double(H) * double(settings::kMaxAspect) / (2.0 * widen));
        limited = "the game's widest shape, 64:27";
    }
    W = std::max(W, 64u), H = std::max(H, 64u);
    target(TW, TH);
    out.w = W, out.h = H, out.tw = TW, out.th = TH;
    out.scale = float(TH) / 480.f, out.aspect = float(TW) / float(TH);
    // the eye image that will be sent: the XFB as Aurora sizes it from this target (GXFrameBuffer.cpp
    // copy_disp, gx.cpp map_logical_scissor; a copy from the frame buffer's left edge), halved across
    const uint32_t xfbW = uint32_t(std::ceil(float(copyW) * (float(TW) / 640.f))),
                   xfbH = uint32_t(float(lines) * (float(TH) / 480.f) + 0.5f);
    const uint32_t sentW = xfbW / 2, sentH = xfbH;
    static std::mutex logMutex;  // (any thread may ask: the log line once per size)
    static uint32_t loggedW = 0, loggedH = 0, loggedTW = 0, loggedTH = 0, loggedCopy = ~0u;
    static bool loggedShape = false;
    std::lock_guard logLock{logMutex};
    if (W != loggedW || H != loggedH || TW != loggedTW || TH != loggedTH || dc != loggedCopy || (shape > 0.f) != loggedShape) {
        loggedW = W, loggedH = H, loggedTW = TW, loggedTH = TH, loggedCopy = dc, loggedShape = shape > 0.f;
        // the render targets: the frame buffer's color, depth and normal at the MSAA sample count (and
        // the resolved color with MSAA) at the target's size; at the picture's (both eyes) the XFB
        // and the VR screen's kept picture, our staging copies for the eyes and the screen, and the
        // runtime's swapchains (about 3 images each); the game's scaled EFB copies come on top
        const int msaa = settings::get().msaa >= 4 ? 4 : 1;
        const double perTarget = 12.0 * msaa + (msaa > 1 ? 4.0 : 0.0), perPicture = 4.0 + 4.0 + 8.0 + 24.0;
        const double gib = (perTarget * TW * TH + perPicture * 2.0 * sentW * sentH) / double(1u << 30);
        const double pixelShape = shape > 0.f ? (double(sentW) / double(sentH)) / double(shape) : 1.0;
        char whole[96] = "", sent[160], copy[96];
        if (asked && asked != H) snprintf(whole, sizeof whole, ", %u lines asked: a whole render scale (%u)", asked, H / lines);
        if (sentW == W && sentH == H) snprintf(sent, sizeof sent, "each eye %ux%u", W, H);
        else snprintf(sent, sizeof sent, "each eye %ux%u (%ux%u asked: the nearest the copy's rounding gives)", sentW, sentH, W, H);
        if (!dc) snprintf(copy, sizeof copy, "640x480 (not seen yet: re-derived at the first)");
        else snprintf(copy, sizeof copy, "%u of the frame buffer's 640 columns and %u of its 480 lines", copyW, lines);
        logf("vr",
             "R2_VR_EYE_RES: %s, the picture (XFB) %ux%u (recommended %ux%u%s%s; pixels %s)%s%s; the render target %ux%u "
             "(scale %g, aspect %.4f) for the display copy's %s; about %.1f GiB of render targets (MSAA %dx)%s",
             sent, xfbW, xfbH, rw, rh, s_recW.load() ? "" : ": a headset's, no runtime gave one", whole,
             shape <= 0.f                       ? "as the eyes' frustum will make them: not seen yet"
             : std::abs(pixelShape - 1.0) < 0.01 ? "square"
             : pixelShape > 1.0                  ? "wider than tall"
                                                 : "taller than wide",
             limited ? "; held to " : "", limited ? limited : "", TW, TH, double(out.scale), double(out.aspect), copy, gib, msaa,
             gib > 2.0 ? " - WARNING: large; with texture packs and SteamVR's own buffers the GPU may run short of memory "
                         "(a scale below 1, e.g. R2_VR_EYE_RES=0.8)"
                       : "");
    }
    return true;
}
}  // namespace

bool eyeResolution(uint32_t& w, uint32_t& h) {
    EyeRes r;
    if (!eyeRes(r)) return false;
    w = r.w, h = r.h;
    return true;
}

bool eyeRenderTarget(float& scale, float& aspect) {
    EyeRes r;
    if (!eyeRes(r)) return false;
    scale = r.scale, aspect = r.aspect;
    return true;
}

void noteDisplayCopy(uint32_t copyWidth, uint32_t lines) {
    if (!eyeResCfg().mode || copyWidth < 64 || copyWidth > 1024 || lines == 0 || lines > 576) return;
    if (lines < 400) {
        // a letterboxed picture (cinematics: 304 lines): the render target stays sized for the full
        // one (a resize at every cut would drain the GX worker and remake every target), so its eyes
        // come out shorter, the eye's height times lines / the full picture's
        static std::atomic<bool> logged{false};
        if (EyeRes r; !logged.load(std::memory_order_relaxed) && eyeRes(r) && !logged.exchange(true)) {
            logf("vr", "R2_VR_EYE_RES: a letterboxed picture (%u lines, %u columns copied): each eye %ux%u while it lasts "
                       "(%ux%u asked; the render target stays sized for the full picture; once in the log)",
                 lines, copyWidth, uint32_t(std::ceil(float(copyWidth) * (float(r.tw) / 640.f))) / 2,
                 uint32_t(float(lines) * (float(r.th) / 480.f) + 0.5f), r.w, r.h);
        }
        return;
    }
    // (the full-height picture's: a change, front end to a mission, re-derives the target - menu.cpp
    // menuDraw asks every frame, as for the frustum's shape)
    s_dispCopy.store(copyWidth << 16 | lines, std::memory_order_relaxed);
}

bool preInit(int* backend) {
    if (!wanted()) return false;
    if (fake::cfg().on) {
        // tests: the stand-in runtime, on whatever renderer this is; the render thread's part
        // without swapchains (onFrameEncodeTest)
        fake::install();
        s_fakeRuntime = true;
        auto& hooks = aurora::vr::hooks();
        hooks.frameEncode = onFrameEncodeTest;
        hooks.frameSubmitted = onFrameSubmittedTest;
        s_ready = true;
        if (vr::layers().screenCurve > 0.f) {  // (R2_VR_SCREEN_CURVE: the stand-in takes the cylinder and checks it)
            s_cylinder = true;
            logf("vr", "R2_VR_SCREEN_CURVE=%g: the stand-in runtime takes XR_KHR_composition_layer_cylinder", vr::layers().screenCurve);
        }
        logf("vr", "R2_VR_FAKE_XR (tests): a stand-in OpenXR runtime refreshing at %.2f Hz (running start %.1f ms); "
                   "frame loop %s",
             1e9 / double(fake::cfg().period), double(fake::cfg().runningStart) / 1e6,
             pacing() ? "on its own thread (R2_VR_PACE)" : "on the game's thread");
        (void)backend;
        return true;
    }
    logf("vr", "VR asked for (UNTESTED code path): looking for an OpenXR runtime");
    if (!loadLoader()) return false;
    getProc(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", p_xrEnumerateInstanceExtensionProperties);
    getProc(XR_NULL_HANDLE, "xrCreateInstance", p_xrCreateInstance);
    if (!p_xrEnumerateInstanceExtensionProperties || !p_xrCreateInstance) {
        logf("vr", "the OpenXR loader lacks its global functions; VR off");
        return false;
    }
    uint32_t n = 0;
    if (!ok(p_xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr), "xrEnumerateInstanceExtensionProperties"))
        return false;
    std::vector<XrExtensionProperties> exts(n, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
    p_xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data());
    const auto has = [&](const char* name) {
        for (const auto& e : exts)
            if (!strcmp(e.extensionName, name)) return true;
        return false;
    };
#ifdef R2_VR_D3D12
    const char* graphicsExt = XR_KHR_D3D12_ENABLE_EXTENSION_NAME;
#else
    // Linux (and Windows builds without Dawn's D3D12 header): XR_KHR_vulkan_enable2 wants the
    // VkPhysicalDevice and VkDevice the renderer uses, and Dawn hands out neither.
    logf("vr", "this build has no graphics path to an OpenXR session (runtime %s Vulkan; Dawn does not expose "
               "its Vulkan device); VR off, the game runs in its window",
         has("XR_KHR_vulkan_enable2") ? "offers" : "does not offer");
    return false;
#endif
#ifdef R2_VR_D3D12
    if (!has(graphicsExt)) {
        logf("vr", "the OpenXR runtime has no %s (is SteamVR the active OpenXR runtime?); VR off", graphicsExt);
        return false;
    }
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(ci.applicationInfo.applicationName, "Red Three", XR_MAX_APPLICATION_NAME_SIZE - 1);
    ci.applicationInfo.applicationVersion = 1;
    strncpy(ci.applicationInfo.engineName, "Aurora", XR_MAX_ENGINE_NAME_SIZE - 1);
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    // (R2_GAME_HZ=hmd | hmd/2: the headset's refresh rate, when the runtime offers it; asked for only then)
    std::vector<const char*> extNames{graphicsExt};
    const bool refreshExt = hz::asked() && has(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    if (refreshExt) extNames.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    // R2_VR_SCREEN_CURVE: the VR screen as a cylinder, when the runtime offers it (asked for only then)
    const bool cylinderExt = vr::layers().screenCurve > 0.f && has(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    if (cylinderExt) extNames.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    if (vr::layers().screenCurve > 0.f)
        logf("vr", "R2_VR_SCREEN_CURVE=%g: %s", vr::layers().screenCurve,
             cylinderExt ? "the screen as part of a cylinder (XR_KHR_composition_layer_cylinder)"
                         : "the runtime does not offer XR_KHR_composition_layer_cylinder: the flat screen");
    ci.enabledExtensionCount = uint32_t(extNames.size());
    ci.enabledExtensionNames = extNames.data();
    if (!ok(p_xrCreateInstance(&ci, &s_instance), "xrCreateInstance")) return false;
    if (refreshExt && !getProc(s_instance, "xrGetDisplayRefreshRateFB", p_xrGetDisplayRefreshRateFB))
        p_xrGetDisplayRefreshRateFB = nullptr;
    s_cylinder = cylinderExt;
#define R2_XR_LOAD(fn)                                                                                                 \
    if (!getProc(s_instance, #fn, p_##fn)) {                                                                           \
        logf("vr", "the runtime lacks %s; VR off", #fn);                                                               \
        shutdown();                                                                                                    \
        return false;                                                                                                  \
    }
    R2_XR_FUNCS(R2_XR_LOAD)
    if (!getProc(s_instance, "xrGetD3D12GraphicsRequirementsKHR", p_xrGetD3D12GraphicsRequirementsKHR)) {
        logf("vr", "the runtime lacks xrGetD3D12GraphicsRequirementsKHR; VR off");
        shutdown();
        return false;
    }
    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(p_xrGetInstanceProperties(s_instance, &ip)))
        logf("vr", "OpenXR runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
             XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!ok(p_xrGetSystem(s_instance, &si, &s_system), "xrGetSystem (is the headset on and SteamVR running?)")) {
        shutdown();
        return false;
    }
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_SUCCEEDED(p_xrGetSystemProperties(s_instance, s_system, &sp))) logf("vr", "headset: %s", sp.systemName);
    uint32_t vc = 0;
    p_xrEnumerateViewConfigurationViews(s_instance, s_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vc, nullptr);
    std::vector<XrViewConfigurationView> vcv(vc, XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if (vc && XR_SUCCEEDED(p_xrEnumerateViewConfigurationViews(s_instance, s_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                               vc, &vc, vcv.data()))) {
        s_recW = vcv[0].recommendedImageRectWidth, s_recH = vcv[0].recommendedImageRectHeight;
        logf("vr", "%u views, recommended %ux%u per eye (%s)", vc, vcv[0].recommendedImageRectWidth,
             vcv[0].recommendedImageRectHeight,
             getenv("R2_VR_EYE_RES") ? "R2_VR_EYE_RES: the eyes' size follows it" : "the game sends half its picture per eye instead");
    }
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    if (!ok(p_xrGetD3D12GraphicsRequirementsKHR(s_instance, s_system, &req), "xrGetD3D12GraphicsRequirementsKHR")) {
        shutdown();
        return false;
    }
    auto& hooks = aurora::vr::hooks();
    hooks.pinAdapter = true;
    memcpy(hooks.adapterLuid.data(), &req.adapterLuid.LowPart, 4);
    memcpy(hooks.adapterLuid.data() + 4, &req.adapterLuid.HighPart, 4);
    hooks.wantFeatures = {wgpu::FeatureName::SharedTextureMemoryD3D12Resource,
                          wgpu::FeatureName::SharedFenceDXGISharedHandle};
    hooks.frameEncode = onFrameEncode;
    hooks.frameSubmitted = onFrameSubmitted;
    *backend = BACKEND_D3D12;
    s_ready = true;
    logf("vr", "headset found: the renderer goes on D3D12, on the headset's adapter");
    return true;
#endif
}

namespace {
void paceThread();
}

void postInit() {
    if (!s_ready) return;
    if (s_fakeRuntime) {
        s_session = fake::handle();
    } else {
#ifdef R2_VR_D3D12
        if (!d3d12Session()) {
            aurora::vr::hooks().frameEncode = nullptr;
            aurora::vr::hooks().frameSubmitted = nullptr;
            shutdown();
            return;
        }
#else
        return;
#endif
    }
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.f;
    XrReferenceSpaceCreateInfo vs = rs;
    vs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    // the seated space starts as LOCAL itself (lowered by the eye height), until the seat is set
    if (!ok(p_xrCreateReferenceSpace(s_session, &rs, &s_localSpace), "xrCreateReferenceSpace (LOCAL)") ||
        !ok(p_xrCreateReferenceSpace(s_session, &vs, &s_viewSpace), "xrCreateReferenceSpace (VIEW)") ||
        !makeSeatSpace(eyeHeight())) {
        aurora::vr::hooks().frameEncode = nullptr;
        aurora::vr::hooks().frameSubmitted = nullptr;
        shutdown();
        return;
    }
    logf("vr", "OpenXR session made; waiting for the runtime to start it (put the headset on)");
    // R2_GAME_HZ=hmd | hmd/2: the headset's refresh, now if the runtime says it, else from the frame
    // thread's first frame (settings.cpp gameHzSettle waits for it)
    if (hz::asked()) {
        float rate = 0.f;
        if (p_xrGetDisplayRefreshRateFB && XR_SUCCEEDED(p_xrGetDisplayRefreshRateFB(s_session, &rate)) && rate > 1.f) {
            hz::known(double(rate), "XR_FB_display_refresh_rate");
        } else if (pacing()) {
            {
                std::lock_guard l{hz::m};
                if (hz::state == 0) hz::state = 1;
            }
            logf("vr", "R2_GAME_HZ: the runtime does not say the headset's refresh (no XR_FB_display_refresh_rate): the frame "
                       "thread measures it from its first frame");
        } else {
            hz::none("no XR_FB_display_refresh_rate, and with R2_VR_PACE=0 the frame period comes only once the game draws");
        }
    }
    if (pacing()) {
        logf("vr", "R2_VR_PACE%s: the headset's frames on a thread of their own (the game's thread does not wait on the headset)",
             getenv("R2_VR_PACE") ? "" : " (the default with VR; R2_VR_PACE=0: the game's thread as before)");
        s_paceThread = std::thread(paceThread);
    }
}

namespace {
// R2_VR_PACE: a seated space the newest eyes or the last picture still use
bool spaceInUse(XrSpace space) {
    std::lock_guard lock{s_paceMutex};
    return s_paceViews.space == space || (s_paceHavePic && s_pacePic.p.space == space);
}

// Each frame before the views are located: retire old seated spaces, set the seat when asked (or
// at the first focus), follow the eye height setting.
void seatFrame(XrTime time) {
    if (pacing()) {
        // (frame thread) once nothing uses it: a second after it was retired (a picture under way
        // takes far less), unless the last picture - shown again while no new one comes - has it
        std::erase_if(s_retired, [](const Retired& r) {
            if (std::chrono::steady_clock::now() - r.at < std::chrono::seconds(1) || spaceInUse(r.space)) return false;
            p_xrDestroySpace(r.space);
            return true;
        });
    } else {
        std::erase_if(s_retired, [](const Retired& r) {
            if (r.afterSeq > s_lastEnded.load()) return false;
            p_xrDestroySpace(r.space);
            return true;
        });
    }
    const bool focused = s_state == XR_SESSION_STATE_FOCUSED;
    const bool automatic = focused && !s_autoRecentered;
    if (s_recenterAsked.load() || automatic) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        if (XR_SUCCEEDED(p_xrLocateSpace(s_viewSpace, s_localSpace, time, &loc)) && (loc.locationFlags & need) == need) {
            const bool asked = s_recenterAsked.exchange(false);
            s_autoRecentered = s_autoRecentered || focused;
            const auto& q = loc.pose.orientation;
            const Pose head{q.x, q.y, q.z, q.w, loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
            s_seat = seatOf(head);  // (its position, its turn about +y: vr/head_pose.h)
            s_seatYaw = turnAboutY(head);
            const float h = eyeHeight();
            if (makeSeatSpace(h))
                logf("vr", "seated position %s: the head at %.2f, %.2f, %.2f m in LOCAL (its origin %.2f m %s the head), facing %.0f degrees; eye height %+.0f cm",
                     asked ? "reset (hotkey)" : "set (the session got the headset's focus)", loc.pose.position.x,
                     loc.pose.position.y, loc.pose.position.z, std::abs(loc.pose.position.y),
                     loc.pose.position.y >= 0.f ? "below" : "above", double(s_seatYaw) * 57.29578, 100.0 * h);
        } else if (static int n = 0; n++ < 3) {
            logf("vr", "seated position: the head is not tracked now; tried again next frame");
        }
    }
    if (const float h = eyeHeight(); h != s_seatHeightApplied && makeSeatSpace(h))
        logf("vr", "eye height %+.0f cm", 100.0 * h);
}

// R2_VR_PACE: the frame thread (see "the headset's frames on a thread of their own" above)
void paceThread() {
    using Clock = std::chrono::steady_clock;
    auto lastLog = Clock::now();
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);  // (its waits are short; it must not miss a refresh)
#endif
    // (the wait for a picture, below: R2_VR_PACE_COARSE=1 as before; how early its coarse part ends)
    const bool coarseWait = [] {
        const char* e = getenv("R2_VR_PACE_COARSE");
        return e && *e && *e != '0';
    }();
    if (coarseWait) logf("vr", "R2_VR_PACE_COARSE=1: the frame thread waits for a picture on the condition variable alone (as before)");
    int64_t early = precise::kEarlyNs;
    while (!s_paceStop.load()) {
        pollEvents();
        if (!s_running || s_failed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        const auto t0 = Clock::now();
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        if (!ok(p_xrWaitFrame(s_session, nullptr, &fs), "xrWaitFrame")) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        const auto t1 = Clock::now();
        cad::wake(int64_t(fs.predictedDisplayPeriod));
        // (R2_GAME_HZ=hmd: the refresh from the frame period when the runtime gave no other way;
        // and the frame's start and period for the retrace's lock, lockStep)
        if (fs.predictedDisplayPeriod > 0) {
            hz::frameStartNs = hz::nowNs();
            hz::periodNs = int64_t(fs.predictedDisplayPeriod);
            if (hz::asked()) hz::known(1e9 / double(fs.predictedDisplayPeriod), "the frame period xrWaitFrame gives");
        }
        const XrResult br = p_xrBeginFrame(s_session, nullptr);
        if (XR_FAILED(br)) {
            ok(br, "xrBeginFrame");
            continue;
        }
        const int64_t period = fs.predictedDisplayPeriod > 0 ? int64_t(fs.predictedDisplayPeriod) : 11'111'111;
        seatFrame(fs.predictedDisplayTime);
        // the eyes for a picture the game starts now: shown at this frame's time plus how much later
        // pictures have been shown than the time their eyes were located for (learned below; at
        // first a refresh), at most 100 ms ahead (what runtimes predict reliably)
        {
            const int64_t lead = s_paceLead >= 0 ? s_paceLead : period;
            PaceViews pv;
            pv.time = fs.predictedDisplayTime + std::clamp<int64_t>(lead, 0, 100'000'000);
            pv.space = s_space;
            pv.shouldRender = fs.shouldRender;
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = pv.time;
            li.space = s_space;
            XrViewState vs{XR_TYPE_VIEW_STATE};
            uint32_t count = 0;
            pv.views[0] = pv.views[1] = XrView{XR_TYPE_VIEW};
            pv.valid = XR_SUCCEEDED(p_xrLocateViews(s_session, &li, &vs, 2, &count, pv.views)) && count == 2 &&
                       (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
            std::lock_guard lock{s_paceMutex};
            s_paceViews = pv;
        }
        // a new picture now, or wait for one until shortly before the refresh this frame is for
        // must be submitted (a millisecond before the next frame's turn). The condition variable's
        // wait ends `early` before that (its timeout is not precise: "precise waits" above), then
        // precisely to it - still at once when a new picture comes. `early`: at least 2 ms, more
        // while the condition variable's timeouts have woken later than that (a coarser timer tick);
        // R2_VR_PACE_COARSE=1: the condition variable to the deadline, as before (for comparison)
        const auto deadline = t1 + std::chrono::nanoseconds(std::max<int64_t>(period / 2, period - 1'000'000));
        {
            const auto ready = [] { return s_paceNew || s_paceStop.load(); };
            std::unique_lock lock{s_paceMutex};
            if (coarseWait) {
                s_paceCv.wait_until(lock, precise::coarse(deadline), ready);
            } else {
                const auto until = deadline - std::chrono::nanoseconds(early);
                if (Clock::now() < until && !s_paceCv.wait_until(lock, precise::coarse(until), ready)) {
                    const int64_t over = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - until).count();
                    // (an eighth of the way to 0.5 ms past the latest wake when that is more - one
                    // thread held up once moves it little, a coarse tick soon all the way - else back
                    // by 5 us)
                    const int64_t want = over + 500'000;
                    early = want > early ? std::min<int64_t>(early + (want - early + 7) / 8, period)
                                         : std::max<int64_t>(precise::kEarlyNs, early - 5'000);
                }
                lock.unlock();
                precise::to(deadline, [&] {
                    std::lock_guard l{s_paceMutex};
                    return ready();
                });
            }
        }
        // xrEndFrame with the newest picture (its images released, its poses), or none
        {
            std::lock_guard xrLock{s_xrCallMutex};
            PacePicture pic;
            bool have = false, fresh = false;
            {
                std::lock_guard lock{s_paceMutex};
                have = s_paceHavePic && s_pacePic.gen == s_swapGen.load();  // (its swapchains still the current ones)
                fresh = have && s_paceNew;
                if (have) pic = s_pacePic;
                s_paceNew = false;
            }
            const bool layer = have && fs.shouldRender && !s_failed;
            submitFrame(pic.p, layer, fs.predictedDisplayTime);
            const auto ended = Clock::now();  // (xrEndFrame returned)
            int64_t late = 0;
            if (fresh) {
                // how much later the picture is shown than the time its eyes were located for: the
                // eyes are located that much further ahead from now on (a slow average)
                late = int64_t(fs.predictedDisplayTime) - int64_t(pic.p.displayTime);
                const int64_t lead = s_paceLead >= 0 ? s_paceLead : period;
                s_paceLead = std::clamp<int64_t>(lead + late / 8, 0, 100'000'000);
            }
            std::lock_guard lock{s_paceMutex};
            auto& st = s_paceStats;
            st.lateMs += double(late) / 1e6;
            st.frames++;
            (layer ? (fresh ? st.fresh : st.again) : st.none)++;
            (layer ? (fresh ? cad::fresh : cad::again) : cad::none).fetch_add(1, std::memory_order_relaxed);
            // how many refreshes each picture was shown for (counted when the next one is shown)
            static uint64_t showing = 0;
            static uint32_t shows = 0;
            if (layer && pic.number != showing) {
                if (shows) st.shownFor[std::min<uint32_t>(shows, 4) - 1]++;
                showing = pic.number, shows = 1;
            } else if (layer) {
                shows++;
            }
            const double waitMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
            st.waitMs += waitMs;
            st.waitOver += waitMs > 2.0;
            if (ended > deadline + std::chrono::nanoseconds(period / 2)) st.late++, cad::late.fetch_add(1, std::memory_order_relaxed);
            if (ended > t1 + std::chrono::nanoseconds(period)) st.pastNext++;
            st.periodNs = period;
        }
        if (Clock::now() - lastLog >= std::chrono::seconds(30)) {
            lastLog = Clock::now();
            PaceStats st;
            {
                std::lock_guard lock{s_paceMutex};
                st = s_paceStats;
                s_paceStats = PaceStats{};
            }
            const uint32_t shown = s_shownFrames.exchange(0), empty = s_emptyFrames.exchange(0);
            TakeStats take;
            {
                std::lock_guard lock{s_frameMutex};
                take = s_takeStats;
                s_takeStats = TakeStats{};
            }
            logf("vr", "30 s (R2_VR_PACE): render thread: %u frames ended with the eyes they were drawn with, %u without "
                       "eyes of their own (no new picture), %u recounts (should be 0)",
                 take.matched, take.without, take.resynced);
            logf("vr", "30 s (R2_VR_PACE): %u headset frames (%.1f Hz; period %.2f ms): %u with a new picture, %u with the last one "
                       "again, %u without one; %u pictures replaced by a newer one before a frame took them; frame thread in "
                       "xrWaitFrame avg %.2f ms (%u over 2 ms), %u frames ended late, %u after the next frame's start (its "
                       "xrWaitFrame + a period; precise wait from %.1f ms before the deadline%s); eyes located %.1f ms past the frame's "
                       "display time, new pictures shown %+.1f ms from their eyes' time (avg); %u frames to the headset with "
                       "a picture, %u without%s%s",
                 st.frames, st.periodNs ? 1e9 / double(st.periodNs) : 0.0, double(st.periodNs) / 1e6, st.fresh, st.again, st.none,
                 st.superseded, st.frames ? st.waitMs / st.frames : 0.0, st.waitOver, st.late, st.pastNext, double(early) / 1e6,
                 coarseWait ? ", unused: R2_VR_PACE_COARSE=1" : "", double(s_paceLead) / 1e6,
                 st.fresh ? st.lateMs / st.fresh : 0.0, shown, empty, s_fakeRuntime ? "; " : "",
                 s_fakeRuntime ? fake::statsText().c_str() : "");
            if (hz::asked()) {
                hz::LockStats ls;
                {
                    std::lock_guard l{hz::statsMutex};
                    ls = hz::stats;
                    hz::stats = hz::LockStats{};
                }
                const uint32_t measured = ls.pictures - ls.otherRate - ls.notKeepingUp;
                logf("vr", "30 s (R2_GAME_HZ=%s, game %.3f Hz): pictures shown for 1 refresh %u, 2 %u, 3 %u, 4 or more %u; "
                           "the retrace's lock%s: %u pictures, %u moved the retrace, %u while the game did not keep up, %u at "
                           "another retrace rate (a skip); a new picture's distance from the middle of a frame's wait avg %.2f "
                           "ms, max %.2f",
                     hz::asked() == 1 ? "hmd" : "hmd/2", hz::lockRate(), st.shownFor[0], st.shownFor[1], st.shownFor[2],
                     st.shownFor[3], hz::lockOn() ? "" : " (off: R2_VR_HZ_LOCK=0)", ls.pictures, ls.trims, ls.notKeepingUp,
                     ls.otherRate, measured ? ls.errAbsMs / measured : 0.0, ls.errMaxMs);
            }
        }
    }
}
}  // namespace

Cadence cadence() {
    Cadence c;
    c.paced = pacing();
    c.frames = cad::frames.load(std::memory_order_relaxed);
    c.fresh = cad::fresh.load(std::memory_order_relaxed);
    c.again = cad::again.load(std::memory_order_relaxed);
    c.none = cad::none.load(std::memory_order_relaxed);
    c.late = cad::late.load(std::memory_order_relaxed);
    c.missed = cad::missed.load(std::memory_order_relaxed);
    c.periodMs = double(cad::periodNs.load(std::memory_order_relaxed)) / 1e6;
    c.maxGapMs = double(cad::maxGapNs.exchange(0, std::memory_order_relaxed)) / 1e6;
    return c;
}

double headsetRefreshHz(int waitMs) {
    std::unique_lock l{hz::m};
    if (hz::state == 1 && !hz::cv.wait_for(l, std::chrono::milliseconds(std::max(0, waitMs)), [] { return hz::state != 1; })) {
        hz::state = 3;  // (too late from here on: the game's rate is fixed now)
        l.unlock();
        logf("vr", "R2_GAME_HZ: the headset's first frame did not come within %d ms (headset off or asleep?)", waitMs);
        return 0.0;
    }
    return hz::state == 2 ? hz::refresh : 0.0;
}

std::vector<FakeShown> fakeShown() {
    std::lock_guard lock{fake::m};
    std::vector<FakeShown> out;
    out.swap(fake::shown);
    return out;
}
double fakeHeadYaw(int64_t displayTime) { return fake::cfg().turn * double(displayTime); }

void toast(const char* text) {
    if (!text || !*text || !toastWanted() || !s_session || s_failed) return;
    std::lock_guard lock{s_toastMutex};
    s_toastText = text;
    s_toastSerial++;
    s_toastAt = ToastClock::now();
}

void toastFont(const char* path) {
    std::lock_guard lock{s_toastMutex};
    s_toastFontPath = path ? path : "";
}

bool menuFrame(bool open, float u0, float v0, float u1, float v1) {
    static const int env = [] {
        const char* e = getenv("R2_VR_MENU");
        return e && *e ? (*e == '0' ? 0 : 1) : -1;
    }();
    const bool on = open && !s_menuBroken && s_ready && !s_failed && aurora::vr::hooks().frameEncode && active() &&
                    (env >= 0 ? env == 1 : settings::get().vrMenu);
    {
        std::lock_guard lock{s_menuMutex};
        if (on && !s_menuReq.open) s_menuReq.serial++;
        s_menuReq.open = on;
        if (on) s_menuReq.u0 = u0, s_menuReq.v0 = v0, s_menuReq.u1 = u1, s_menuReq.v1 = v1;
    }
    if (on) aurora::vr::want_menu_picture();
    return on;
}

void skipIndicator(float hold, bool skipping) {
    if (!s_session || s_failed || !skipbarWanted()) return;
    uint32_t bits = 0;
    memcpy(&bits, &hold, sizeof bits);
    s_skipHoldBits.store(bits, std::memory_order_relaxed);
    const int64_t now = ToastClock::now().time_since_epoch() / std::chrono::nanoseconds(1);
    if (skipping && !s_skipSkipping.load(std::memory_order_relaxed)) s_skipStartAt.store(now, std::memory_order_relaxed);
    s_skipSkipping.store(skipping, std::memory_order_release);  // (after the start time: a reader that sees it sees that)
    s_skipFedAt.store(now, std::memory_order_release);
}

void recenter() {
    if (!s_session || !s_running || s_failed) {
        logf("vr", "reset seated position: no headset session running");
        return;
    }
    s_recenterAsked = true;
}

float eyeHeight() {
    static const char* env = getenv("R2_VR_SEAT_Y");
    if (env && *env) return std::clamp(float(atof(env)), -2.f, 2.f);
    return std::clamp(float(settings::get().vrEyeHeight) / 100.f, -2.f, 2.f);
}

namespace {
// R2_VR_PACE: the game's thread at its frame's first draw - the newest eyes the frame thread
// located, no OpenXR call and no wait
bool beginFramePaced(Views& out) {
    if (!s_running || s_failed) return false;
    PaceViews pv;
    {
        std::lock_guard lock{s_paceMutex};
        pv = s_paceViews;
    }
    if (!pv.valid) return false;
    FramePacket p;
    p.seq = s_nextSeq++;
    p.displayTime = pv.time;  // (the time the eyes were located for)
    p.frame = aurora::gfx::current_frame();  // (the frame being recorded: its draws get these eyes)
    p.shouldRender = pv.shouldRender;
    p.space = pv.space;
    p.viewsValid = true;
    p.views[0] = pv.views[0], p.views[1] = pv.views[1];
    {
        std::lock_guard lock{s_frameMutex};
        s_pending.push_back(p);
        while (s_pending.size() > 3) s_pending.pop_front();
    }
    for (int e = 0; e < 2; ++e) {
        const auto& v = p.views[e];
        out.pose[e] = Pose{v.pose.orientation.x, v.pose.orientation.y, v.pose.orientation.z, v.pose.orientation.w,
                           v.pose.position.x,    v.pose.position.y,    v.pose.position.z};
        out.fov[e] = Fov{v.fov.angleLeft, v.fov.angleRight, v.fov.angleUp, v.fov.angleDown};
    }
    cutsceneAdjust(out);  // (R2_VR_CUTSCENE_CAM: the eyes as drawn, before the culling sees them)
    noteReach(out);
    return true;
}
}  // namespace

bool beginFrame(Views& out) {
    if (!s_session || s_failed) return false;
    if (pacing()) return beginFramePaced(out);
    pollEvents();
    if (!s_running || s_failed) return false;
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    // the previous frame ended first (or wait at most a moment: a frame the renderer dropped
    // never reaches its end; xrBeginFrame then discards it)
    {
        std::unique_lock lock{s_frameMutex};
        if (!s_frameCv.wait_for(lock, std::chrono::milliseconds(100), [] { return s_lastEnded.load() >= s_lastBegun.load(); }))
            s_waitTimeouts++;
    }
    const auto t1 = Clock::now();
    {
        static auto lastLog = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - lastLog >= std::chrono::seconds(30)) {
            lastLog = now;
            const uint32_t shown = s_shownFrames.exchange(0), empty = s_emptyFrames.exchange(0);
            const uint32_t dropped = s_droppedFrames.exchange(0), late = s_waitTimeouts.exchange(0);
            const WaitStats w = s_waits;
            s_waits = WaitStats{};
            const double n = std::max(1u, w.frames);
            logf("vr", "30 s: %u frames to the headset with a picture, %u without one (nothing copied), %u dropped "
                       "(the next began before the renderer finished it), %u waits for the renderer past 100 ms; "
                       "game thread per frame (%u frames): waiting for the previous frame's end avg %.2f ms, max %.1f "
                       "(%u over 2 ms), in xrWaitFrame avg %.2f ms, max %.1f (%u over 2 ms); headset frame period %.2f ms "
                       "(%.1f Hz)%s%s",
                 shown, empty, dropped, late, w.frames, w.endMs / n, w.endMax, w.endOver, w.xrMs / n, w.xrMax, w.xrOver,
                 double(w.periodNs) / 1e6, w.periodNs ? 1e9 / double(w.periodNs) : 0.0, s_fakeRuntime ? "; " : "",
                 s_fakeRuntime ? fake::statsText().c_str() : "");
        }
    }
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (!ok(p_xrWaitFrame(s_session, nullptr, &fs), "xrWaitFrame")) return false;
    cad::wake(int64_t(fs.predictedDisplayPeriod));
    {
        const double endMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double xrMs = std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
        auto& w = s_waits;
        w.frames++;
        w.endMs += endMs, w.xrMs += xrMs;
        w.endMax = std::max(w.endMax, endMs), w.xrMax = std::max(w.xrMax, xrMs);
        w.endOver += endMs > 2.0, w.xrOver += xrMs > 2.0;
        w.periodNs = int64_t(fs.predictedDisplayPeriod);
    }
    const XrResult br = p_xrBeginFrame(s_session, nullptr);
    if (XR_FAILED(br)) {
        ok(br, "xrBeginFrame");
        return false;
    }
    seatFrame(fs.predictedDisplayTime);
    FramePacket p;
    p.seq = s_nextSeq++;
    p.displayTime = fs.predictedDisplayTime;
    p.shouldRender = fs.shouldRender;
    p.space = s_space;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = fs.predictedDisplayTime;
    li.space = s_space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    uint32_t count = 0;
    p.views[0] = p.views[1] = XrView{XR_TYPE_VIEW};
    if (XR_SUCCEEDED(p_xrLocateViews(s_session, &li, &vs, 2, &count, p.views)) && count == 2 &&
        (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        p.viewsValid = true;
    s_lastBegun = p.seq;
    {
        std::lock_guard lock{s_frameMutex};
        s_pending.push_back(p);
        while (s_pending.size() > 3) s_pending.pop_front();  // (a renderer that stopped presenting)
    }
    if (!p.viewsValid) return false;
    for (int e = 0; e < 2; ++e) {
        const auto& v = p.views[e];
        out.pose[e] = Pose{v.pose.orientation.x, v.pose.orientation.y, v.pose.orientation.z, v.pose.orientation.w,
                           v.pose.position.x,    v.pose.position.y,    v.pose.position.z};
        out.fov[e] = Fov{v.fov.angleLeft, v.fov.angleRight, v.fov.angleUp, v.fov.angleDown};
    }
    cutsceneAdjust(out);  // (R2_VR_CUTSCENE_CAM: the eyes as drawn, before the culling sees them)
    noteReach(out);
    return true;
}

namespace {
bool testActive() {
    std::lock_guard lock{s_reachMutex};
    return std::chrono::steady_clock::now() - s_testAt < std::chrono::milliseconds(500);
}
}  // namespace

bool active() {
    if (!s_running || s_failed) return false;
    std::lock_guard lock{s_reachMutex};
    return std::chrono::steady_clock::now() - s_viewsAt < std::chrono::milliseconds(500);
}

Reach cullReach() {
    // R2_VR_REACH_TEST=<tanX>,<tanY> (tests without a headset): the eyes reach that far, always,
    // so the game's culling widens as it does in a headset (horizontally by tanX / the game's
    // own tangent, capped by R2_VR_CULL_MAX; vertically the same way)
    static const Reach test = [] {
        Reach r;
        if (const char* e = getenv("R2_VR_REACH_TEST"); e && *e) sscanf(e, "%f,%f", &r.tanX, &r.tanY);
        return r;
    }();
    if (test.tanX > 0.f || test.tanY > 0.f) return test;
    // nothing VR asked for (no headset, no stereo test): no reach, without the lock or the clock
    // (the game's culling asks every camera update)
    static const bool any = wanted() || getenv("R2_STEREO_TEST") != nullptr;
    if (!any) return {};
    if (!active() && !testActive()) return {};
    std::lock_guard lock{s_reachMutex};
    return s_reach;
}

bool headCulling() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_HEAD_CULL");
        return !(e && *e == '0');
    }();
    return on;
}

bool cullView(CullView& out) {
    if (!headCulling() || getenv("R2_VR_REACH_TEST")) return false;  // (the symmetric tests)
    if (!active() && !testActive()) return false;
    std::lock_guard lock{s_reachMutex};
    if (!s_haveCull) return false;
    out = s_cull;
    return true;
}

bool latestHead(Pose& out) {
    if (!active() && !testActive()) return false;
    std::lock_guard lock{s_reachMutex};
    if (!s_haveCull) return false;
    out = s_head;
    return true;
}

void testViews(const Views& v) {
    {
        std::lock_guard lock{s_reachMutex};
        s_testAt = std::chrono::steady_clock::now();
    }
    // the head's speed on the game's clock (a headless frame takes 100 ms or more on the host, which
    // read as no speed at all: the culling's lead was never tried in the stereo tests);
    // R2_VR_TEST_CLOCK=host: the host's, as before
    static const bool hostClock = [] {
        const char* e = getenv("R2_VR_TEST_CLOCK");
        return e && !strcmp(e, "host");
    }();
    if (hostClock) {
        noteReach(v);
        return;
    }
    const u64 tb = tbNow();
    const auto ns = std::chrono::nanoseconds(int64_t(tb / kTbClock) * 1'000'000'000 + int64_t(tb % kTbClock * 1'000'000'000 / kTbClock));
    noteReach(v, std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(ns) +
                                                       std::chrono::hours(1)));
}

void shutdown() {
    if (s_paceThread.joinable()) {
        s_paceStop = true;
        s_paceCv.notify_all();
        s_paceThread.join();
    }
    s_running = false;
    auto& hooks = aurora::vr::hooks();
    hooks.frameEncode = nullptr;
    hooks.frameSubmitted = nullptr;
#ifdef R2_VR_D3D12
    if (s_session) destroyEyes(), destroyScreen(), destroyMenu(), destroyToast(), destroySkipbar();
#endif
    toastForget();
    if (p_xrDestroySpace) {
        for (const Retired& r : s_retired) p_xrDestroySpace(r.space);
        for (XrSpace sp : {s_space, s_localSpace, s_viewSpace})
            if (sp) p_xrDestroySpace(sp);
    }
    s_retired.clear();
    if (s_session && p_xrDestroySession) p_xrDestroySession(s_session);
    if (s_instance && p_xrDestroyInstance) p_xrDestroyInstance(s_instance);
    s_space = s_localSpace = s_viewSpace = XR_NULL_HANDLE, s_session = XR_NULL_HANDLE, s_instance = XR_NULL_HANDLE;
    s_ready = false;
}

}  // namespace rt::vr::xr
