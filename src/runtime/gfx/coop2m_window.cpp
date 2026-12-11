// Co-op on two monitors, stage 0 (docs/TWO_MONITOR_COOP_DESIGN.md section 1 "Window", section 7
// risk 1): a second borderless window on the second display, with its own swap chain, showing a
// copy of the ordinary game picture (R2_COOP_2M_MIRROR=1, a test value; no co-op code). It exists
// to answer, before any co-op code depends on it, whether two swap chains on displays of different
// refresh rates (the reference PC: 119.88 Hz and 60 Hz) present every game frame without one
// holding the other or the game, and what the desktop does with two borderless windows of one
// program (taskbar, focus, minimize, close).
//
// How it works:
// - The window is ours (SDL, main thread); its surface and present target are Aurora's (patch
//   0156: coop::create_window_target - the wgpu::Instance is Aurora's). Aurora presents to it on the
//   render worker at each frame's end, after the main window, the same picture the main window
//   gets, resampled and fitted to this window (coop::set_mirror_target). The main window is
//   untouched.
// - Neither display paces the game: the game keeps its own 59.94 a second on the emulated retrace,
//   and both windows present without vsync (mailbox when offered). For a present mode that can
//   wait (FIFO: R2_COOP_2M_PRESENT=vsync, or a surface that offers nothing else) patch 0154's
//   budget runs for each window at its own display's refresh (0156: once per target), so a present
//   that would wait is skipped instead and the other window and the game go on.
// - The window is borderless on its display (SDL's desktop fullscreen: no mode change), cannot take
//   the focus (a click on it leaves the keyboard and the sound with the game), and is kept on top
//   while the main window has the focus, as the 48:9 spanning window is (no taskbar over it).
// - Its events are kept apart: a click, a move or a resize of it reaches neither the menu nor the
//   touch controls (event() takes them); closing it closes the game, as closing the main window
//   does. Minimized or hidden, it gets no presents (0154's hidden flag, now per target).
// - Every 30 s one `coop2m` line: the game's frames and frame-start waits, and for each window its
//   presents, skips, present times, present mode, state and display refresh.
// Test values: R2_COOP_2M_DISPLAY=<n> (the n-th display as SDL lists them; default the first one
// that is not the main window's), R2_COOP_2M_WINDOW2=<w>x<h> (a plain window of that size instead
// of borderless: also on a PC with one monitor), R2_COOP_2M_PRESENT=vsync (both windows present
// with vsync: FIFO, the mode that can wait; budgeted), R2_COOP_2M_BUDGET=0 (no budget: the control
// run), R2_COOP_2M_TEST_MINIMIZE=<retrace>[,<retrace>] (the second window minimized, then shown
// again), R2_COOP_2M_TEST_FOCUS=<retrace> (Windows: the focus given to the desktop, as a click
// elsewhere would), R2_COOP_2M_TEST_CLOSE=<retrace> (the second window asked to close, as its
// close button or Alt+F4 would: the whole close path, ending the game).
#include "coop2m_window.h"

#include "gx_bridge.h"
#include "tex_dump.h"
#include "../mods.h"
#include "../runtime.h"
#include "../settings.h"
#include "../vr/openxr.h"

#include <aurora/aurora.h>
#include <aurora/gfx.hpp>
#include <aurora/vr_hooks.hpp>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
// user32 without <windows.h> (as gx_bridge.cpp): R2_COOP_2M_TEST_FOCUS hands the focus to the desktop
extern "C" __declspec(dllimport) void* __stdcall GetShellWindow();
extern "C" __declspec(dllimport) int __stdcall SetForegroundWindow(void*);
#endif

namespace rt::gfx::coop2m {
namespace {
using Clock = std::chrono::steady_clock;

SDL_Window* s_win = nullptr;  // the second window (main thread)
u64 s_target = 0;             // its Aurora present target (aurora::gfx::PresentTargetId)
bool s_borderless = false;
bool s_vsyncTest = false, s_budgetOff = false;
// >>> coop2m stage 3
bool s_both = false;                 // R2_COOP_2M=1: in two-view play this window shows player 2's band (Aurora 0157)
// >>> vr2m (VR + two monitors, gx_bridge.cpp vr2mWanted): s_both too - the same window, band, menu and
// display handling - with VR two-player's own main window (no borderless start or aspect here, no swap),
// player 2's display from vr_two_player_display, and VR two-player on one monitor while there is no
// second window (the bridge's vr2mRoute) instead of the split screen
bool s_vr2m = false;
// <<< vr2m
bool s_made = false;                 // afterAurora has run (the band's size waits for the window)
std::atomic<bool> s_savesP2{false};  // the read back hooks are ours: gx_frame_<n>_p2.png is saved here
// <<< coop2m stage 3
// >>> coop2m stage 5 (settings and edges)
bool s_mainBorderless = false;  // beforeAurora started the main window borderless (applyDisplaySettings keeps it until F11)
SDL_DisplayID s_swapHome = 0;   // swap: the main window's own display, where player 2's window goes instead
bool s_swapped = false;         // the main window (player 1) was moved to the other display (placeMain)
bool s_fakeGone = false;        // R2_COOP_2M_TEST_UNPLUG: the second display "unplugged" (a test)
bool s_displaysDirty = false;   // a display was added or removed: looked at again at the frame's end
bool s_menuOnSecond = false;    // the F1 menu is drawn on the second window too (Aurora 0158)
bool s_sameAllowed = false;     // R2_COOP_2M_DISPLAY named the main window's own display (a test)
// R2_COOP_2M_FAKE_DISPLAYS=1 (a test): the system has one display, whatever it has (the one-monitor
// case on a PC with two)
bool fakeOneDisplay() {
    static const bool v = [] {
        const char* e = getenv("R2_COOP_2M_FAKE_DISPLAYS");
        const bool f = e && *e == '1';
        if (f) logf("coop2m", "R2_COOP_2M_FAKE_DISPLAYS=1 (a test): this run acts as if the PC had one display");
        return f;
    }();
    return v;
}
// <<< coop2m stage 5

const char* presentModeName(u32 mode) {
    switch (wgpu::PresentMode(mode)) {
    case wgpu::PresentMode::Fifo: return "FIFO (vsync: can wait; budgeted)";
    case wgpu::PresentMode::FifoRelaxed: return "FIFO relaxed (vsync: can wait; budgeted)";
    case wgpu::PresentMode::Immediate: return "immediate (never waits; may tear)";
    case wgpu::PresentMode::Mailbox: return "mailbox (never waits; the newest picture at each refresh)";
    default: return mode ? "other" : "none yet";
    }
}

std::string displayText(SDL_DisplayID d, float* hzOut = nullptr) {
    const SDL_DisplayMode* m = d ? SDL_GetCurrentDisplayMode(d) : nullptr;
    const char* name = d ? SDL_GetDisplayName(d) : nullptr;
    if (hzOut) *hzOut = m ? m->refresh_rate : 0.f;
    char buf[200];
    snprintf(buf, sizeof buf, "display %u (%s): %dx%d at %.2f Hz", unsigned(d), name ? name : "?", m ? m->w : 0, m ? m->h : 0,
             m ? double(m->refresh_rate) : 0.0);
    return buf;
}

// One window's pacing state, as the bridge's vr2pPacingFrame keeps the VR two-player window's
struct Watch {
    const char* name;
    SDL_DisplayID display = 0;
    float hz = 0.f;
    int state = -1;  // 0 shown, 1 minimized, 2 hidden, 3 occluded (presents go on: logged only)
    bool sent = false;
    float cap = 0.f;  // (vr2m: VR two-player's window cap while it bites - the second window held to it too)
};
Watch s_main{"main window"}, s_second{"second window"};
const char* const kState[] = {"shown", "minimized", "hidden", "occluded"};

struct Counts {
    u64 frames = 0;
    double beginMs = 0.0, beginMax = 0.0, endMs = 0.0, endMax = 0.0;
    u64 beginOver = 0, endOver = 0;  // over 2 ms
};
Counts s_counts;

// (render thread) the second window's picture of a dumped frame (R2_GX_DUMP / F10): read back
// through vr_hooks' frameEncode / frameSubmitted, as R2_VR_VIEW_DUMP reads the headset's
std::atomic<u64> s_pictureWanted{~0ull};
struct Pending {
    wgpu::Buffer buffer;
    u32 w = 0, h = 0, pitch = 0;
    u64 frame = 0;
    bool bgra = false;
};
Pending s_pending;  // (render thread)
Pending s_pendingMain;  // (render thread, vr2m)

// (render thread, vr2m) the main window's picture as presented (Aurora 0159 coop::main_picture: the eye's
// copy fitted, or the flat picture) copied for reading back
void mainPictureEncode(const wgpu::Device& device, const wgpu::CommandEncoder& encoder, u64 frame) {
    s_pendingMain = {};
    const wgpu::Texture pic = aurora::coop::main_picture();
    const auto f = pic ? pic.GetFormat() : wgpu::TextureFormat::Undefined;
    if (!pic || !(pic.GetUsage() & wgpu::TextureUsage::CopySrc) ||
        (f != wgpu::TextureFormat::RGBA8Unorm && f != wgpu::TextureFormat::BGRA8Unorm)) {
        logf("vr2m", "frame %llu: no picture of the main window to save (none presented this frame)", (unsigned long long)frame);
        return;
    }
    Pending p;
    p.w = pic.GetWidth(), p.h = pic.GetHeight(), p.pitch = (p.w * 4 + 255) & ~255u, p.frame = frame;
    p.bgra = f == wgpu::TextureFormat::BGRA8Unorm;
    const wgpu::BufferDescriptor bd{.label = "Main window dump", .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
                                    .size = u64(p.pitch) * p.h};
    p.buffer = device.CreateBuffer(&bd);
    const wgpu::TexelCopyTextureInfo src{.texture = pic};
    const wgpu::TexelCopyBufferInfo dst{.layout = {.offset = 0, .bytesPerRow = p.pitch, .rowsPerImage = p.h}, .buffer = p.buffer};
    const wgpu::Extent3D size{p.w, p.h, 1};
    encoder.CopyTextureToBuffer(&src, &dst, &size);
    s_pendingMain = std::move(p);
}

void pictureEncode(const wgpu::Device& device, const wgpu::CommandEncoder& encoder, const wgpu::Texture&, uint32_t, uint32_t) {
    if (s_pictureWanted.load(std::memory_order_relaxed) == ~0ull) return;
    const u64 frame = s_pictureWanted.exchange(~0ull);
    if (s_vr2m) mainPictureEncode(device, encoder, frame);  // (vr2m: the main window's too, _p1.png)
    const wgpu::Texture pic = aurora::coop::mirror_picture();
    const auto f = pic ? pic.GetFormat() : wgpu::TextureFormat::Undefined;
    if (!pic || !(pic.GetUsage() & wgpu::TextureUsage::CopySrc) ||
        (f != wgpu::TextureFormat::RGBA8Unorm && f != wgpu::TextureFormat::BGRA8Unorm)) {
        logf("coop2m", "frame %llu: no picture for the second window to save (none presented to it this frame)",
             (unsigned long long)frame);
        return;
    }
    Pending p;
    p.w = pic.GetWidth(), p.h = pic.GetHeight(), p.pitch = (p.w * 4 + 255) & ~255u, p.frame = frame;
    p.bgra = f == wgpu::TextureFormat::BGRA8Unorm;
    const wgpu::BufferDescriptor bd{.label = "Second window dump", .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
                                    .size = u64(p.pitch) * p.h};
    p.buffer = device.CreateBuffer(&bd);
    const wgpu::TexelCopyTextureInfo src{.texture = pic};
    const wgpu::TexelCopyBufferInfo dst{.layout = {.offset = 0, .bytesPerRow = p.pitch, .rowsPerImage = p.h}, .buffer = p.buffer};
    const wgpu::Extent3D size{p.w, p.h, 1};
    encoder.CopyTextureToBuffer(&src, &dst, &size);
    s_pending = std::move(p);
}

// (render thread, vr2m) the main window's picture read back and saved as gx_frame_<n><suffix>; false: the read
// back failed
bool saveMainPicture(const wgpu::Device& device, Pending& p, const char* suffix) {
    std::atomic<int> state{0};  // 1 mapped, 2 failed
    p.buffer.MapAsync(wgpu::MapMode::Read, 0, u64(p.pitch) * p.h, wgpu::CallbackMode::AllowSpontaneous,
                      [&state](wgpu::MapAsyncStatus st, wgpu::StringView) { state = st == wgpu::MapAsyncStatus::Success ? 1 : 2; });
    const auto until = Clock::now() + std::chrono::seconds(10);
    while (state == 0 && Clock::now() < until) {
        device.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (state != 1) return false;
    const u8* d = static_cast<const u8*>(p.buffer.GetConstMappedRange(0, u64(p.pitch) * p.h));
    std::vector<u8> rgba(size_t(p.w) * p.h * 4);
    for (u32 y = 0; y < p.h; y++)
        for (u32 x = 0; x < p.w; x++) {
            const u8* px = d + size_t(y) * p.pitch + x * 4;
            u8* o = &rgba[(size_t(y) * p.w + x) * 4];
            o[0] = p.bgra ? px[2] : px[0], o[1] = px[1], o[2] = p.bgra ? px[0] : px[2], o[3] = 255;
        }
    p.buffer.Unmap();
    const std::string path =
        (std::filesystem::path(mods::userDir()) / "logs" / ("gx_frame_" + std::to_string(p.frame) + suffix)).string();
    texdump::writePng(path, p.w, p.h, rgba.data());
    logf("vr2m", "frame %llu: the main window's picture as presented (%ux%u, without the bars: a copy of player 1's left eye in "
                 "play, else the game's picture) saved: %s", (unsigned long long)p.frame, p.w, p.h, path.c_str());
    return true;
}

void pictureSubmitted(const wgpu::Device& device) {
    if (s_pendingMain.buffer) [[unlikely]] {  // (vr2m: the main window's picture, _p1.png)
        Pending m = std::move(s_pendingMain);
        s_pendingMain = {};
        if (!saveMainPicture(device, m, "_p1.png"))
            logf("vr2m", "frame %llu: the main window's picture could not be read back", (unsigned long long)m.frame);
    }
    if (!s_pending.buffer) return;
    Pending p = std::move(s_pending);
    s_pending = {};
    std::atomic<int> state{0};  // 1 mapped, 2 failed
    p.buffer.MapAsync(wgpu::MapMode::Read, 0, u64(p.pitch) * p.h, wgpu::CallbackMode::AllowSpontaneous,
                      [&state](wgpu::MapAsyncStatus st, wgpu::StringView) { state = st == wgpu::MapAsyncStatus::Success ? 1 : 2; });
    const auto until = Clock::now() + std::chrono::seconds(10);
    while (state == 0 && Clock::now() < until) {
        device.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (state != 1) {
        logf("coop2m", "frame %llu: the second window's picture could not be read back", (unsigned long long)p.frame);
        return;
    }
    const u8* d = static_cast<const u8*>(p.buffer.GetConstMappedRange(0, u64(p.pitch) * p.h));
    std::vector<u8> rgba(size_t(p.w) * p.h * 4);
    for (u32 y = 0; y < p.h; y++)
        for (u32 x = 0; x < p.w; x++) {
            const u8* px = d + size_t(y) * p.pitch + x * 4;
            u8* o = &rgba[(size_t(y) * p.w + x) * 4];
            o[0] = p.bgra ? px[2] : px[0], o[1] = px[1], o[2] = p.bgra ? px[0] : px[2], o[3] = 255;
        }
    p.buffer.Unmap();
    const std::string path =
        (std::filesystem::path(mods::userDir()) / "logs" / ("gx_frame_" + std::to_string(p.frame) + "_p2.png")).string();
    texdump::writePng(path, p.w, p.h, rgba.data());
    // (review: stage 0's words kept for R2_COOP_2M_MIRROR=1 alone, so its log checks still match;
    // s_both is set once in on(), before these hooks are installed)
    logf("coop2m", "frame %llu: the second window's picture as presented (%ux%u, %s) saved: %s", (unsigned long long)p.frame, p.w, p.h,
         s_both ? "without bars: the band or the fitted picture" : "fitted: without the bars", path.c_str());
}

bool s_pictureHook = false;  // the read back hooks are ours (no VR view dump took them)

// The display for the second window: R2_COOP_2M_DISPLAY=<n> (the n-th as SDL lists them), else the
// first that is not the main window's. 0: none.
// (coop2m stage 5: else the setting coop_two_monitors_display, n > 0 the n-th display - not the main
// window's own; R2_COOP_2M_DISPLAY decides instead when set, logged. No second display while
// R2_COOP_2M_FAKE_DISPLAYS=1 or R2_COOP_2M_TEST_UNPLUG has "unplugged" it. quiet: no log lines -
// asked again after a display came or went)
SDL_DisplayID chooseDisplay(SDL_DisplayID mainDisplay, bool quiet = false) {
    if (fakeOneDisplay() || s_fakeGone) return 0;
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    SDL_DisplayID id = 0;
    // (vr2m: player 2's display is VR two-player's own setting, vr_two_player_display)
    // (Dec 10: VR + two monitors asked for by coop_two_monitors - vr_two_player itself off - takes that mode's display)
    const bool vrOwn = s_vr2m && !vr2mFromCoop();
    const int setting = vrOwn ? settings::get().vrTwoPlayerDisplay : settings::get().coopTwoMonitorsDisplay;
    const char* settingName = vrOwn ? "vr_two_player_display" : "coop_two_monitors_display";
    if (const char* e = getenv("R2_COOP_2M_DISPLAY"); e && *e) {
        const int want = atoi(e);
        if (setting > 0 && setting != want && !quiet)
            logf("coop2m", "R2_COOP_2M_DISPLAY=%s overrides the setting (%s=%d)", e, settingName, setting);
        if (ids && want >= 1 && want <= n) {
            id = ids[want - 1];
            s_sameAllowed = id == mainDisplay;
            if (!quiet)
                logf("coop2m", "R2_COOP_2M_DISPLAY=%d: display %u%s", want, unsigned(id),
                     id == mainDisplay ? " - the main window's own display (allowed: a test)" : "");
        } else if (!quiet) {
            logf("coop2m", "R2_COOP_2M_DISPLAY=%d: not there (%d display%s): the first one that is not the main window's", want, n,
                 n == 1 ? "" : "s");
        }
    } else if (setting > 0) {
        if (ids && setting <= n && ids[setting - 1] != mainDisplay) {
            id = ids[setting - 1];
            if (!quiet) logf("coop2m", "player 2's display: display %d as the setting %s asks (%u)", setting, settingName, unsigned(id));
        } else if (!quiet) {
            logf("coop2m", "the setting %s=%d: %s - the first display that is not the main window's instead", settingName,
                 setting, ids && setting <= n ? "the game window's own display" : "not connected");
        }
    }
    for (int i = 0; !id && ids && i < n; i++)
        if (ids[i] != mainDisplay) id = ids[i];
    SDL_free(ids);
    return id;
}

void sendPacing(Watch& w, bool second) {
    w.sent = true;
    aurora::vr::WindowPacing wp;
    wp.on = true;
    wp.refreshHz = s_budgetOff ? 0.f : w.hz;  // (budgeted only in a present mode that can wait: 0154)
    wp.budgetAlways = false;
    if (w.cap > 0.f && !s_budgetOff) {  // (vr2m: VR two-player's window cap, while it bites, in every present mode)
        wp.refreshHz = w.hz > 1.f ? std::min(w.cap, w.hz) : w.cap;
        wp.budgetAlways = true;
    }
    wp.vsync = s_vsyncTest;
    if (second)
        aurora::coop::set_target_pacing(s_target, wp);
    else
        aurora::vr::set_window_pacing(wp);
}

// one window's state and display, each frame; Aurora told on a change
void watch(Watch& w, SDL_Window* win, bool second) {
    if (!win) return;
    const SDL_WindowFlags f = SDL_GetWindowFlags(win);
    const int now = (f & SDL_WINDOW_MINIMIZED) ? 1 : (f & SDL_WINDOW_HIDDEN) ? 2 : (f & SDL_WINDOW_OCCLUDED) ? 3 : 0;
    if (now != w.state) {
        logf("coop2m", "the %s %s%s at frame %llu: %s", w.name, w.state < 0 ? "starts " : "", kState[now],
             (unsigned long long)s_counts.frames,
             now == 1 || now == 2 ? "no presents to it until it is shown again; the game and the other window go on"
             : now == 3          ? "the system says nobody sees it (presents go on)"
                                 : "presents");
        w.state = now;
        if (second)
            aurora::coop::set_target_hidden(s_target, now == 1 || now == 2);
        else
            aurora::vr::set_window_hidden(now == 1 || now == 2);
    }
    if (const SDL_DisplayID d = SDL_GetDisplayForWindow(win); d && d != w.display) {
        const bool first = w.display == 0;
        w.display = d;
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(win, &pw, &ph);
        const std::string disp = displayText(d, &w.hz);
        if (!first)
            logf("coop2m", "the %s moved to %s (window %dx%d pixels)%s", w.name, disp.c_str(), pw, ph,
                 w.hz > 0.f ? "" : " (refresh not known: presents not budgeted)");
        w.sent = false;
    }
    if (second && s_vr2m) [[unlikely]] {  // (vr2m: the second window held to the window cap too while it bites)
        if (const float cap = vr2pWindowCapNow(); cap != w.cap) {
            w.cap = cap;
            w.sent = false;
        }
    }
    if (!w.sent) sendPacing(w, second);
}

// the second window's pixels into its target (a resize, a move to a display of another scale)
void resizeTarget() {
    if (!s_win || !s_target) return;
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(s_win, &pw, &ph);
    if (pw <= 0 || ph <= 0) return;  // (minimized: no size; the target keeps its own)
    aurora::gfx::resize_present_target(s_target, u32(pw), u32(ph), SDL_GetWindowDisplayScale(s_win));
}

// the second window on top while the main window has the focus (no taskbar over it); not after
// Alt+Tab, so another program can come in front of it
void keepOnTop(bool mainFocused) {
    if (s_win && s_borderless) SDL_SetWindowAlwaysOnTop(s_win, mainFocused);
}
}  // namespace

bool on() {
    static const bool v = [] {
        const char* e = getenv("R2_COOP_2M_MIRROR");
        const bool mirror = e && *e == '1';
        // (coop2m stage 3: R2_COOP_2M=1 makes the window too - decided by the bridge, gx_bridge.cpp
        // coop2mMode: off there with VR, the stereo test, R2_VR_2P or three screens; stage 2's test
        // R2_COOP_2M_BAND keeps the band in the one window's frame, without a second window)
        const bool both = coop2mPlayerAlone() == 3;
        // (vr2m: VR two-player with vr_two_player_two_monitors - gx_bridge.cpp vr2mWanted - makes the window
        // too; with VR on, which the two-monitor co-op mode itself refuses)
        const bool vr2m = vr2mWanted();
        if (!mirror && !both && !vr2m) return false;
        const char* bandTest = getenv("R2_COOP_2M_BAND");
        if (!mirror && !vr2m && bandTest && *bandTest) {
            logf("coop2m", "R2_COOP_2M_BAND=%s (stage 2's test): no second window; both pictures are drawn in the one window's frame",
                 bandTest);
            return false;
        }
        const char* why = nullptr;
        if (vr::xr::wanted() && !vr2m) why = "VR is on (R2_VR / vr=1)";
        else if (getenv("R2_STEREO_TEST") && !vr2m) why = "the stereo test is on (R2_STEREO_TEST)";
        else if (envFlag("R2_HEADLESS")) why = "a headless run has no windows (R2_HEADLESS)";
        else if (fullscreenSpans()) why = "three screens (48:9) is selected";
        else if (envFlag("R2_BACKGROUND") && !envFlag("R2_ONSCREEN"))
            why = "an automated run in the background keeps the screens free (R2_ONSCREEN=1 lets it take the second display)";
        if (why && vr2m) {  // (vr2m: VR two-player goes on as without it, player 2 in the game's window)
            logf("vr2m", "VR + two monitors: no second window (%s): VR two-player as without it, player 2 in the game's window", why);
            return false;
        }
        if (why) {
            if (both)  // (coop2m stage 3: the mode itself goes on as stage 2, the band in the one window's frame)
                logf("coop2m", "R2_COOP_2M=1: no second window (%s): both pictures are drawn in the one window's frame, the band "
                               "shown nowhere (dumps only; R2_COOP_2M_SHOW=2 shows it in the window)", why);
            else
                logf("coop2m", "R2_COOP_2M_MIRROR=1 ignored: %s", why);
            return false;
        }
        s_both = both || vr2m;
        s_vr2m = vr2m;
        if (vr2m)
            logf("coop2m", "VR + two monitors (vr2m): a second window on another display shows player 2's picture in two-view play "
                           "and the game's own picture, fitted, out of play; the game's window shows a copy of player 1's left eye in "
                           "play (VR two-player's window rules for it)");
        else if (both)
            logf("coop2m", "R2_COOP_2M=1 (co-op on two monitors, stage 3): a second window on another display shows player 2's "
                           "picture in two-view play and the game's own picture, fitted, out of play%s",
                 mirror ? " (R2_COOP_2M_MIRROR=1 as well: nothing more)" : "");
        else
            logf("coop2m", "R2_COOP_2M_MIRROR=1 (co-op on two monitors, stage 0, a test): a second window on another display shows "
                           "the game's picture; no co-op code");
        return true;
    }();
    return v;
}

void beforeAurora(AuroraConfig& cfg) {
    if (!on()) return;
    if (s_vr2m) return;  // (vr2m: the game's window is VR two-player's - borderless or not by its own settings)
    if (getenv("R2_WINDOW")) {
        logf("coop2m", "the main window: a window of R2_WINDOW's size (a test size; without it borderless on its display)");
        return;
    }
    // (coop2m stage 5: with one display the mode rests from the start - today's split screen - and the
    // window is as the settings make it; plain-window test: R2_COOP_2M_WINDOW2)
    if (s_both && !getenv("R2_COOP_2M_WINDOW2")) {
        int n = 0;
        SDL_DisplayID* ids = SDL_GetDisplays(&n);
        SDL_free(ids);
        if (fakeOneDisplay() || n < 2) {
            logf("coop2m", "the main window: as the settings make it (one display: two monitors rests until a second one is there)");
            return;
        }
    }
    cfg.startFullscreen = true;
    s_mainBorderless = true;  // (coop2m stage 5: kept by applyDisplaySettings until F11 - gx_bridge.cpp vr2pBorderlessHeld)
    logf("coop2m", "the main window: borderless on its display (F11 switches)");
    // (coop2m stage 4, the stage 3 run: player 1's picture at its display's shape, as player 2's band
    // is - the aspect setting reads as "Match window" for this session, not changed or saved; the
    // three-screen choice never gets here: coop2mMode turns the mode off with it)
    if (s_both) {
        const settings::Aspect set = settings::get().aspect;
        settings::followWindowAspect();
        if (set != settings::Aspect::Window)
            logf("coop2m", "player 1's picture takes its display's shape this session (the aspect setting %s is kept, and used "
                           "again without two monitors)", settings::aspectName(set));
    }
}

// >>> coop2m stage 5
bool mainBorderless() { return s_mainBorderless; }
// Swap: R2_COOP_2M_SWAP=1/0 decides when set (logged when it differs), else the setting.
static bool swapAsked() {
    static const bool v = [] {
        const bool setting = settings::get().coopTwoMonitorsSwap;
        const char* e = getenv("R2_COOP_2M_SWAP");
        if (!(e && *e)) return setting;
        const bool want = *e == '1';
        if (want != setting)
            logf("coop2m", "R2_COOP_2M_SWAP=%s overrides the setting (coop_two_monitors_swap=%d): swap %s", e, int(setting), want ? "on" : "off");
        return want;
    }();
    return v;
}
void placeMain() {
    if (!on() || !s_both || s_vr2m || !swapAsked()) return;  // (vr2m: no swap - the headset is player 1's)
    SDL_Window* mainWin = aurora_get_window();
    if (!mainWin) return;
    if (getenv("R2_WINDOW")) {
        logf("coop2m", "swap: not with R2_WINDOW (a test window stays where it opened)");
        return;
    }
    const SDL_DisplayID home = SDL_GetDisplayForWindow(mainWin);
    const SDL_DisplayID there = chooseDisplay(home);
    if (!there || there == home) {
        logf("coop2m", "swap: one display - nothing to swap");
        return;
    }
    // (SDL moves a borderless - desktop fullscreen - window to another display by its position)
    SDL_SetWindowPosition(mainWin, int(SDL_WINDOWPOS_CENTERED_DISPLAY(there)), int(SDL_WINDOWPOS_CENTERED_DISPLAY(there)));
    SDL_SyncWindow(mainWin);
    s_swapHome = home;
    s_swapped = true;
    logf("coop2m", "swap (coop_two_monitors_swap / R2_COOP_2M_SWAP): player 1 - the game's window, with the F1 menu - on display %u, "
                   "player 2 on display %u (the main window's own); the main window is now on display %u",
         unsigned(there), unsigned(home), unsigned(SDL_GetDisplayForWindow(mainWin)));
}
// <<< coop2m stage 5

// (coop2m stage 5: the second window, its target and the mirror - at the start and again when a
// display comes back; false: not made, logged)
static bool makeWindow(SDL_Window* mainWin, SDL_DisplayID display, int plainW, int plainH, bool again) {
    const SDL_DisplayID mainDisplay = SDL_GetDisplayForWindow(mainWin);
    s_borderless = plainW == 0;
    SDL_Rect bounds{};
    SDL_GetDisplayBounds(display, &bounds);
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Red Three - player 2");
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, s64(SDL_WINDOWPOS_CENTERED_DISPLAY(display)));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, s64(SDL_WINDOWPOS_CENTERED_DISPLAY(display)));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, s_borderless ? std::max(bounds.w, 640) : plainW);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, s_borderless ? std::max(bounds.h, 480) : plainH);
    // hidden until made; borderless = SDL's desktop fullscreen on that display (no mode change);
    // never takes the focus: a click on it leaves the keyboard, the pads' focus and the sound with the game
    const SDL_WindowFlags flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_NOT_FOCUSABLE |
                                  (s_borderless ? SDL_WINDOW_FULLSCREEN : SDL_WindowFlags(0));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, s64(flags));
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_EXTERNAL_GRAPHICS_CONTEXT_BOOLEAN, true);  // (WebGPU draws it, as the main one)
    s_win = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    if (!s_win) {
        logf("coop2m", "the second window could not be made (%s): %s", SDL_GetError(),
             s_vr2m ? "player 2 in the game's window (VR two-player on one monitor) until a display comes again"
             : s_both ? "two monitors rests (split screen) until a display comes again" : "off for this session");
        return false;
    }
    const bool mainFocused = (SDL_GetWindowFlags(mainWin) & SDL_WINDOW_INPUT_FOCUS) != 0;
    SDL_ShowWindow(s_win);
    SDL_SyncWindow(s_win);
    if (mainFocused && !(SDL_GetWindowFlags(mainWin) & SDL_WINDOW_INPUT_FOCUS)) {
        SDL_RaiseWindow(mainWin);  // (showing it must not take the focus from the game)
        logf("coop2m", "showing the second window took the focus from the main window: given back");
    }
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(s_win, &pw, &ph);
    const float scale = SDL_GetWindowDisplayScale(s_win);
    s_target = aurora::coop::create_window_target(s_win, u32(std::max(pw, 1)), u32(std::max(ph, 1)), scale, s_vsyncTest,
                                                  "Second window");
    if (!s_target) {
        logf("coop2m", "the second window's present target could not be made (Aurora's log above): %s",
             s_vr2m ? "player 2 in the game's window (VR two-player on one monitor) until a display comes again"
             : s_both ? "two monitors rests (split screen) until a display comes again" : "off for this session");
        SDL_DestroyWindow(s_win);
        s_win = nullptr;
        return false;
    }
    const SDL_DisplayID shown = SDL_GetDisplayForWindow(s_win);
    logf("coop2m", "second window on %s: window %dx%d pixels (scale %.2f), %s, present mode asked: %s; it cannot take the focus%s",
         displayText(shown).c_str(), pw, ph, double(scale),
         s_borderless ? "borderless" : "a plain window (R2_COOP_2M_WINDOW2)",
         s_vsyncTest ? "vsync (FIFO: R2_COOP_2M_PRESENT=vsync)" : "no vsync (mailbox when offered, else immediate, else FIFO)",
         shown == mainDisplay && s_borderless ? " - ON THE MAIN WINDOW'S DISPLAY" : "");
    keepOnTop(mainFocused);
    // the mirror: from the next frame each picture the main window gets goes to this window too
    // (coop2m stage 3: and with R2_COOP_2M=1 a frame that drew player 2's band sends the band
    // instead - Aurora 0157, set_band_away, which the bridge sets with the band's size)
    aurora::coop::set_mirror_target(s_target);
    if (s_both)
        logf("coop2m", "%splayer 1 on %s, player 2 on %s; each picture drawn at its own display's size, neither display paces the game",
             again ? "two monitors again: " : "", displayText(mainDisplay).c_str(), displayText(shown).c_str());
    return true;
}

void afterAurora() {
    if (!on()) return;
    s_made = true;  // (coop2m stage 3: from here bandPixels knows; whatever happens below)
    SDL_Window* mainWin = aurora_get_window();
    if (!mainWin) {
        logf("coop2m", "no main window (not an SDL window): off for this session");
        s_both = false;  // (coop2m stage 5: bandPixels then answers "no second window" as before)
        return;
    }
    s_vsyncTest = [] {
        const char* e = getenv("R2_COOP_2M_PRESENT");
        return e && strcmp(e, "vsync") == 0;
    }();
    s_budgetOff = [] {
        const char* e = getenv("R2_COOP_2M_BUDGET");
        return e && *e == '0';
    }();
    if (s_vsyncTest) logf("coop2m", "R2_COOP_2M_PRESENT=vsync (a test): both windows present with vsync (FIFO), the mode that can wait");
    if (s_budgetOff) logf("coop2m", "R2_COOP_2M_BUDGET=0 (a test): no budget - a present may wait for its display (counted only)");
    // the saved picture (dumps): the read back hooks, unless a VR view dump has them (coop2m stage 5:
    // before the window - one made later, when a display comes, uses them too)
    if (auto& h = aurora::vr::hooks(); !h.frameEncode && !h.frameSubmitted) {
        h.frameEncode = pictureEncode;
        h.frameSubmitted = pictureSubmitted;
        s_pictureHook = true;
        s_savesP2.store(true, std::memory_order_relaxed);  // (coop2m stage 3)
    } else if (s_vr2m && !h.frameTap && !h.frameTapSubmitted) {
        // (vr2m: the headset's runtime, its stand-in or R2_VR_VIEW_DUMP has the hooks - Aurora 0159's second,
        // test-only pair reads both windows' pictures back beside them: _p1.png and _p2.png)
        h.frameTap = pictureEncode;
        h.frameTapSubmitted = pictureSubmitted;
        s_pictureHook = true;
        s_savesP2.store(true, std::memory_order_relaxed);
        logf("vr2m", "the frame dumps save both windows' pictures as presented: gx_frame_<n>_p1.png (the game's window) and _p2.png "
                     "(player 2's window), through Aurora's frame tap (the headset's hooks are taken)");
    } else {
        logf("coop2m", "the frame dumps' gx_frame_<n>_p2.png: not saved (R2_VR_VIEW_DUMP / R2_STEREO_CHECK have the read back hooks)");
    }
    const SDL_DisplayID mainDisplay = SDL_GetDisplayForWindow(mainWin);
    {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(mainWin, &pw, &ph);
        logf("coop2m", "the main window on %s: window %dx%d pixels, %s", displayText(mainDisplay).c_str(), pw, ph,
             (SDL_GetWindowFlags(mainWin) & SDL_WINDOW_FULLSCREEN) ? "borderless" : "a window");
    }
    // where and how big
    int plainW = 0, plainH = 0;
    if (const char* e = getenv("R2_COOP_2M_WINDOW2"); e && !(sscanf(e, "%dx%d", &plainW, &plainH) == 2 && plainW >= 320 && plainH >= 240))
        plainW = plainH = 0;
    // (coop2m stage 5: swapped - the main window went to player 2's display, player 2 takes its home)
    SDL_DisplayID display = s_swapped && s_swapHome != mainDisplay ? s_swapHome : chooseDisplay(mainDisplay);
    if (!display && !plainW) {
        if (s_vr2m)  // (vr2m: VR two-player as without it - the bridge's vr2mRoute - until a second display is there)
            logf("coop2m", "needs two monitors: one display found - VR + two monitors rests: player 2 plays in the game's window (VR "
                           "two-player on one monitor); it turns on by itself when a second display is plugged in");
        else if (s_both)  // (coop2m stage 5: the mode rests - today's split screen - until a second display is there)
            logf("coop2m", "needs two monitors: one display found - two monitors rests: the game plays its split screen on this "
                           "display; it turns on by itself when a second display is plugged in (R2_COOP_2M_WINDOW2=<w>x<h> for a "
                           "plain second window on this one, a test)");
        else
            logf("coop2m", "needs two monitors: one display found - off for this session (R2_COOP_2M_WINDOW2=<w>x<h> for a plain "
                           "second window on this one)");
        return;
    }
    if (!display) display = mainDisplay;
    makeWindow(mainWin, display, plainW, plainH, false);
}

// >>> coop2m stage 5: displays coming and going (main thread, each frame's end). Unplugged - the
// second window's display gone, or both windows on one display - the second window and its target
// go (the mode rests: the bridge stops sizing the band, so neither camera is shaped from the next
// camera update and the game plays its split screen on the main window; the band stays allocated).
// A display that comes (again) makes the window and target again, and the next two-view play is
// routed as before. R2_COOP_2M_TEST_UNPLUG=<a>,<b> (retraces; a test): "unplugged" at a, "plugged
// back in" at b, through the same code.
static void dropWindow(const char* why) {
    if (!s_win) return;
    logf("coop2m", "two monitors rests at retrace %llu: %s - the second window closes; %s; it comes back when a second display is "
                   "there again", (unsigned long long)viRetraceCount(), why,
         s_vr2m ? "player 2 plays in the game's window from the next frame (VR two-player on one monitor)"  // (vr2m)
                : "the game plays its split screen on the main window from the next camera update");
    if (s_menuOnSecond) {
        s_menuOnSecond = false;
        aurora::coop::set_mirror_menu(false);
    }
    close();
    s_second = Watch{"second window"};
}
static void displaysFrame() {
    static const std::pair<u64, u64> unplugTest = [] {
        unsigned long long a = 0, b = 0;
        const char* e = getenv("R2_COOP_2M_TEST_UNPLUG");
        if (e && sscanf(e, "%llu,%llu", &a, &b) >= 1 && a)
            logf("coop2m", "R2_COOP_2M_TEST_UNPLUG (a test): the second display as if unplugged at retrace %llu, plugged back in at %llu", a, b);
        return std::pair<u64, u64>{u64(a), u64(b)};
    }();
    if (unplugTest.first) [[unlikely]] {
        static int step = 0;
        const u64 r = u64(viRetraceCount());
        if (step == 0 && r >= unplugTest.first) {
            step = 1;
            s_fakeGone = true;
            dropWindow("R2_COOP_2M_TEST_UNPLUG (a test): as if the second display were unplugged");
        } else if (step == 1 && unplugTest.second && r >= unplugTest.second) {
            step = 2;
            s_fakeGone = false;
            s_displaysDirty = true;
            logf("coop2m", "R2_COOP_2M_TEST_UNPLUG: as if the second display were plugged back in at retrace %llu", (unsigned long long)r);
        }
    }
    SDL_Window* mainWin = aurora_get_window();
    if (!mainWin) return;
    if (s_win && s_borderless && !s_sameAllowed) {
        const SDL_DisplayID d1 = SDL_GetDisplayForWindow(mainWin), d2 = SDL_GetDisplayForWindow(s_win);
        bool gone = false;
        if (s_displaysDirty) {  // (the second window's display no longer listed)
            int n = 0;
            SDL_DisplayID* ids = SDL_GetDisplays(&n);
            gone = true;
            for (int i = 0; ids && i < n; i++) gone &= ids[i] != d2;
            SDL_free(ids);
        }
        if (gone || !d2) dropWindow("the second window's display is gone (unplugged)");
        else if (d1 && d1 == d2) dropWindow("both windows are on one display now (a display was unplugged or moved)");
    }
    if (!s_win && s_both && s_displaysDirty) {
        s_displaysDirty = false;
        const SDL_DisplayID d = chooseDisplay(SDL_GetDisplayForWindow(mainWin), true);
        if (!d) {
            static int logs = 0;
            if (logs < 8 && ++logs) logf("coop2m", "displays changed: still no second display - two monitors keeps resting");
            return;
        }
        makeWindow(mainWin, d, 0, 0, true);
        return;
    }
    s_displaysDirty = false;
}
// <<< coop2m stage 5

bool event(const SDL_Event& e) {
    if (!s_win && !(s_both && s_made)) return false;  // (coop2m stage 5: resting, display events still count)
    SDL_Window* win = SDL_GetWindowFromEvent(&e);
    if (win && win == aurora_get_window()) {  // (the main window's: they stay its own; only watched)
        if (!s_win) return false;
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) keepOnTop(true);
        else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) keepOnTop(false);
        return false;
    }
    if (!win || win != s_win) {
        if (e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED || e.type == SDL_EVENT_DISPLAY_MOVED) {
            // (coop2m stage 5: looked at again at the frame's end - displaysFrame)
            s_displaysDirty = true;
            logf("coop2m", "displays changed (%s, display %u)%s",
                 e.type == SDL_EVENT_DISPLAY_ADDED ? "one added" : e.type == SDL_EVENT_DISPLAY_REMOVED ? "one removed" : "moved",
                 unsigned(e.display.displayID), s_both ? ": the second window's place is looked at again" : "");
        }
        return false;
    }
    switch (e.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        logf("coop2m", "the second window was closed: the game closes, both windows");
        close();
        quitToDesktop();
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        resizeTarget();
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: {
        static int logged = 0;
        if (logged++ < 4) logf("coop2m", "the second window got the focus (it should not: SDL_WINDOW_NOT_FOCUSABLE)");
        break;
    }
    default: break;
    }
    return true;
}

void close() {
    if (!s_win) return;
    aurora::coop::set_mirror_target(0);
    aurora::coop::destroy_window_target(s_target);  // (waits for its last present; before the window it draws into)
    s_target = 0;
    SDL_DestroyWindow(s_win);
    s_win = nullptr;
    logf("coop2m", "closed: the second window's target, then the window");
}

void frameBegin(s64 waitNs) {
    if (!s_win) return;
    const double ms = double(waitNs) / 1e6;
    auto& c = s_counts;
    c.beginMs += ms, c.beginMax = std::max(c.beginMax, ms), c.beginOver += ms > 2.0;
}

void wantPicture(u64 frame) {
    if (s_pictureHook) s_pictureWanted.store(frame, std::memory_order_relaxed);
}

// >>> coop2m stage 3
int bandPixels(int& w, int& h) {
    if (!on()) return 0;
    if (!s_made) return -1;
    if (!s_both) return 0;
    if (!s_win) return 2;  // (coop2m stage 5: no second display now - the mode rests, split screen)
    SDL_GetWindowSizeInPixels(s_win, &w, &h);
    return w > 0 && h > 0 ? 1 : -1;  // (minimized: no size; the band keeps its own)
}
bool savesP2() { return s_savesP2.load(std::memory_order_relaxed); }
// <<< coop2m stage 3
// >>> coop2m stage 5
int displayCount() {
    if (fakeOneDisplay()) return 1;
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    SDL_free(ids);
    return n;
}
int sessionState() { return !on() || !s_both || s_vr2m ? 0 : s_win ? 1 : 2; }  // (vr2m: not the co-op mode's)
int vr2mState() { return !on() || !s_vr2m ? 0 : s_win ? 1 : 2; }
// <<< coop2m stage 5

void frameEnd(u64 frame, s64 endNs) {
    if (s_both && s_made) [[unlikely]] displaysFrame();  // (coop2m stage 5: unplugged, plugged in again)
    if (!s_win) return;
    // (coop2m stage 4, Sam's decision: the F1 menu on both displays while the players are on two
    // monitors - drawn on the second window too while it is open there and shown; Aurora 0158)
    if (s_both) {
        // The mission timer (mission_timer, menu.cpp) on the second window too, the same way: the frame's
        // ImGui overlay drawn there, fitted - so its top-left corner shows player 2 the same clock while the
        // timer shows (anything else of the overlay then, the frame rate, a toast, comes along).
        // R2_MISSION_TIMER_P2WIN=0: player 1's window only.
        static const bool timerOff = [] {
            const char* e = getenv("R2_MISSION_TIMER_P2WIN");
            return e && *e == '0';
        }();
        const bool timer = !timerOff && missionTimerShown(nullptr);
        const bool want = (menuOpen() || timer) && s_second.state == 0;
        if (want != s_menuOnSecond) {
            s_menuOnSecond = want;
            aurora::coop::set_mirror_menu(want);
        }
    }
    auto& c = s_counts;
    const double ms = double(endNs) / 1e6;
    c.frames++;
    c.endMs += ms, c.endMax = std::max(c.endMax, ms), c.endOver += ms > 2.0;
    // Test values: R2_COOP_2M_TEST_MINIMIZE=<retrace>[,<retrace>] (the second window minimized, then
    // shown again), R2_COOP_2M_TEST_FOCUS=<retrace> (Windows: the focus to the desktop, as a click on
    // another program would)
    static const std::pair<u64, u64> minimizeTest = [] {
        unsigned long long a = 0, b = 0;
        const char* e = getenv("R2_COOP_2M_TEST_MINIMIZE");
        if (e && sscanf(e, "%llu,%llu", &a, &b) >= 1 && a)
            logf("coop2m", "R2_COOP_2M_TEST_MINIMIZE (a test): the second window minimized at retrace %llu, shown again at %llu", a, b);
        return std::pair<u64, u64>{u64(a), u64(b)};
    }();
    static const u64 focusTest = [] {
        const char* e = getenv("R2_COOP_2M_TEST_FOCUS");
        const u64 r = e && *e ? u64(strtoull(e, nullptr, 10)) : 0;
        if (r) logf("coop2m", "R2_COOP_2M_TEST_FOCUS (a test): the focus given to the desktop at retrace %llu", (unsigned long long)r);
        return r;
    }();
    static const u64 closeTest = [] {
        const char* e = getenv("R2_COOP_2M_TEST_CLOSE");
        const u64 r = e && *e ? u64(strtoull(e, nullptr, 10)) : 0;
        if (r) logf("coop2m", "R2_COOP_2M_TEST_CLOSE (a test): the second window asked to close at retrace %llu", (unsigned long long)r);
        return r;
    }();
    if (closeTest) [[unlikely]] {
        static bool asked = false;
        if (const u64 r = u64(viRetraceCount()); !asked && r >= closeTest) {
            asked = true;
            SDL_Event ev{};
            ev.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
            ev.window.windowID = SDL_GetWindowID(s_win);
            const bool pushed = SDL_PushEvent(&ev);
            logf("coop2m", "R2_COOP_2M_TEST_CLOSE: the second window asked to close at retrace %llu (%s)", (unsigned long long)r,
                 pushed ? "the event is queued" : SDL_GetError());
        }
    }
    if (minimizeTest.first || focusTest) [[unlikely]] {
        static int step = 0;
        static bool focused = false;
        const u64 r = u64(viRetraceCount());
        if (step == 0 && minimizeTest.first && r >= minimizeTest.first) {
            step = 1;
            logf("coop2m", "R2_COOP_2M_TEST_MINIMIZE: minimizing the second window at retrace %llu", (unsigned long long)r);
            SDL_MinimizeWindow(s_win);
        } else if (step == 1 && minimizeTest.second && r >= minimizeTest.second) {
            step = 2;
            logf("coop2m", "R2_COOP_2M_TEST_MINIMIZE: showing the second window again at retrace %llu", (unsigned long long)r);
            SDL_RestoreWindow(s_win);
        }
        if (!focused && focusTest && r >= focusTest) {
            focused = true;
#ifdef _WIN32
            const int ok = SetForegroundWindow(GetShellWindow());
            logf("coop2m", "R2_COOP_2M_TEST_FOCUS: the focus given to the desktop at retrace %llu (%s)", (unsigned long long)r,
                 ok ? "done" : "Windows refused");
#else
            logf("coop2m", "R2_COOP_2M_TEST_FOCUS: Windows only (retrace %llu)", (unsigned long long)r);
#endif
        }
    }
    if (!s_vr2m) watch(s_main, aurora_get_window(), false);  // (vr2m: the game's window is VR two-player's: vr2pPacingFrame)
    watch(s_second, s_win, true);
    // both windows, every 30 s
    static Clock::time_point last = Clock::now();
    const Clock::time_point t = Clock::now();
    const double secs = std::chrono::duration<double>(t - last).count();
    if (secs < 30.0) return;
    last = t;
    // (vr2m: the game's window's counts are VR two-player's 30 s `vr2p: pacing` line's, not taken here)
    const aurora::vr::WindowPresentStats w1 = s_vr2m ? aurora::vr::WindowPresentStats{} : aurora::vr::take_window_present_stats();
    const aurora::vr::WindowPresentStats w2 = aurora::coop::take_target_present_stats(s_target);
    const double n = double(std::max<u64>(1, c.frames));
    char a[600], b[600];
    const auto one = [&](char* out, size_t size, const aurora::vr::WindowPresentStats& w, const Watch& watch) {
        snprintf(out, size,
                 "%s: %llu presents (%.1f a second), %llu skipped while minimized/hidden, %llu skipped by the budget, %llu not taken "
                 "by the surface, a present avg %.2f ms max %.1f (%llu over 2 ms), the longest time between two presents %.1f ms, "
                 "present mode %s, %s on display %u at %.2f Hz",
                 watch.name, (unsigned long long)w.presented, double(w.presented) / secs, (unsigned long long)w.skippedHidden,
                 (unsigned long long)w.skippedBudget, (unsigned long long)w.unavailable,
                 w.presented ? w.callMsSum / double(w.presented) : 0.0, w.callMsMax, (unsigned long long)w.slow, w.intervalMsMax,
                 presentModeName(w.presentMode), kState[std::max(0, watch.state)], unsigned(watch.display), double(watch.hz));
    };
    one(a, sizeof a, w1, s_main);
    if (s_vr2m) snprintf(a, sizeof a, "main window: see the `vr2p: pacing` line");  // (vr2m)
    one(b, sizeof b, w2, s_second);
    const auto status = aurora::gfx::present_target_status(s_target);
    static const char* const kStatus[] = {"pending", "ready", "not available for now", "Lost", "Error"};
    logf("coop2m", "pacing %.0f s at frame %llu: game %llu frames (%.1f a second), waiting at a frame's start avg %.2f ms max %.1f "
                   "(%llu over 2 ms), Aurora's frame end avg %.2f ms max %.1f (%llu over 2 ms); %s; %s; the second window's target %s; "
                   "budget %s",
         secs, (unsigned long long)frame, (unsigned long long)c.frames, double(c.frames) / secs, c.beginMs / n, c.beginMax,
         (unsigned long long)c.beginOver, c.endMs / n, c.endMax, (unsigned long long)c.endOver, a, b,
         kStatus[std::min<size_t>(size_t(status), 4)], s_budgetOff ? "off (R2_COOP_2M_BUDGET=0)" : "in a present mode that can wait");
    c = Counts{};
}
}  // namespace rt::gfx::coop2m
