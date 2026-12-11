// In-game settings menu: Dear ImGui (through Aurora), drawn over the game's frame. F1 or the
// controller's Back/Select button (the GameCube pad has none, so the game never sees it) opens
// and closes it - Back when it is let go without another button pressed meanwhile, since Back
// also starts the save state hotkeys (Back + RB); Escape or the controller's B closes it. While
// it is open the game sees idle controllers (input.cpp, which also keeps buttons held when it
// closes from the game).
//
// Tabs run along the top: LB / RB (Q / E, Tab) switch them. The d-pad or the left stick (arrow
// keys) moves through a page's rows and left / right changes the selected value; A (Enter)
// toggles or picks, X (Delete) clears a binding. The mouse works everywhere too.
//
// The look: a holo-display over a starfield - a chamfered navy panel with glowing gold edges,
// corner brackets and scanlines, Star Wars crawl gold for titles, the radar's amber for
// highlights, Bahnschrift (Windows' DIN-style face) for type.
#include "gx_bridge.h"
#include "coop2m_window.h"  // (co-op on two monitors: its rows, stage 5)

#include <unordered_map>

#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_misc.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <aurora/aurora.h>
#include <aurora/input.hpp>
#include <aurora/pad.hpp>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <SDL3/SDL_filesystem.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <vector>

#include "../hotas.h"
#include "../hotkeys.h"
#include "../hw/musyx_dsp.h"
#include "../mods.h"
#include "../achievements.h"
#include "../cpu_speed.h"
#include "../ds5_triggers.h"
#include "../update.h"
#include "../gyro.h"
#include "../runtime.h"
#include "../hw/gx_fifo.h"
#include "../game.h"
#include "../savestate.h"
#include "../vr/openxr.h"
#include "../settings.h"
#if __has_include("../netplay.h")
#include "../netplay.h"
#endif

// the header's game (the launcher and the in-game menu)
#define kSeries "ROGUE SQUADRON III"

namespace rt::gfx {
namespace {

// ---------------------------------------------------------------------------------------
// theme
// ---------------------------------------------------------------------------------------
constexpr ImU32 kGold = IM_COL32(255, 214, 70, 255);    // the crawl's yellow
constexpr ImU32 kAmber = IM_COL32(255, 150, 40, 255);   // the radar frame
constexpr ImU32 kHolo = IM_COL32(110, 205, 255, 255);   // hologram blue
constexpr ImU32 kText = IM_COL32(226, 233, 245, 255);
constexpr ImU32 kDim = IM_COL32(128, 146, 176, 255);
constexpr ImU32 kPanelTop = IM_COL32(10, 20, 40, 238);
constexpr ImU32 kPanelBottom = IM_COL32(2, 5, 13, 246);
constexpr ImU32 kFrame = IM_COL32(13, 28, 54, 235);

ImU32 alpha(ImU32 c, int a) { return (c & ~IM_COL32_A_MASK) | (ImU32(std::clamp(a, 0, 255)) << IM_COL32_A_SHIFT); }
ImVec4 vec(ImU32 c, float a = -1.f) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    if (a >= 0.f) v.w = a;
    return v;
}

ImFont* s_font = nullptr;     // body text
ImFont* s_fontBig = nullptr;  // titles
constexpr float kFontPx = 34.f, kBigPx = 72.f;

void applyStyle() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 0.f;
    st.ChildRounding = 0.f;
    st.FrameRounding = 2.f;
    st.PopupRounding = 2.f;
    st.GrabRounding = 2.f;
    st.WindowBorderSize = 0.f;
    st.ChildBorderSize = 0.f;
    st.FrameBorderSize = 1.f;
    st.PopupBorderSize = 1.f;
    st.ScrollbarSize = 10.f;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = vec(kText);
    c[ImGuiCol_TextDisabled] = vec(kDim);
    c[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.03f, 0.07f, 0.14f, 0.98f);
    c[ImGuiCol_Border] = vec(kGold, 0.35f);
    c[ImGuiCol_FrameBg] = ImVec4(0.05f, 0.11f, 0.21f, 0.90f);
    c[ImGuiCol_FrameBgHovered] = vec(kHolo, 0.22f);
    c[ImGuiCol_FrameBgActive] = vec(kHolo, 0.35f);
    c[ImGuiCol_Button] = ImVec4(0.06f, 0.13f, 0.25f, 0.92f);
    c[ImGuiCol_ButtonHovered] = vec(kHolo, 0.30f);
    c[ImGuiCol_ButtonActive] = vec(kAmber, 0.65f);
    c[ImGuiCol_Header] = vec(kAmber, 0.22f);
    c[ImGuiCol_HeaderHovered] = vec(kHolo, 0.28f);
    c[ImGuiCol_HeaderActive] = vec(kAmber, 0.45f);
    c[ImGuiCol_CheckMark] = vec(kGold);
    c[ImGuiCol_SliderGrab] = vec(kAmber);
    c[ImGuiCol_Separator] = vec(kGold, 0.25f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0.2f);
    c[ImGuiCol_ScrollbarGrab] = vec(kGold, 0.25f);
    c[ImGuiCol_ScrollbarGrabHovered] = vec(kGold, 0.45f);
    c[ImGuiCol_ScrollbarGrabActive] = vec(kAmber, 0.7f);
    c[ImGuiCol_NavCursor] = vec(kAmber);
    c[ImGuiCol_TextSelectedBg] = vec(kHolo, 0.35f);
}

// text with letter spacing (tracking) and an optional glow, at a size in pixels
void drawText(ImDrawList* dl, ImFont* font, float px, ImVec2 at, ImU32 col, const char* text, float tracking = 0.f,
              ImU32 glow = 0) {
    if (!font) font = ImGui::GetFont();
    auto pass = [&](ImVec2 p, ImU32 c) {
        for (const char* s = text; *s; s++) {
            const char buf[2] = {*s, 0};
            dl->AddText(font, px, p, c, buf);
            p.x += font->CalcTextSizeA(px, FLT_MAX, 0.f, buf).x + tracking;
        }
    };
    if (glow) {
        const float r = std::max(1.f, px * 0.05f);
        for (int i = 0; i < 8; i++) {
            const float a = float(i) * 0.785398f;
            pass(ImVec2(at.x + std::cos(a) * r, at.y + std::sin(a) * r), glow);
        }
    }
    pass(at, col);
}
float textWidth(ImFont* font, float px, const char* text, float tracking = 0.f) {
    if (!font) font = ImGui::GetFont();
    const size_t n = strlen(text);
    return font->CalcTextSizeA(px, FLT_MAX, 0.f, text).x + tracking * float(n > 0 ? n - 1 : 0);
}

// a panel with two cut corners (top-left, bottom-right), a vertical gradient and a glowing edge
void panel(ImDrawList* dl, ImVec2 a, ImVec2 b, float cut, ImU32 top, ImU32 bottom, ImU32 edge, float thick) {
    const ImVec2 pts[6] = {ImVec2(a.x + cut, a.y), ImVec2(b.x, a.y), ImVec2(b.x, b.y - cut),
                           ImVec2(b.x - cut, b.y), ImVec2(a.x, b.y), ImVec2(a.x, a.y + cut)};
    const int start = dl->VtxBuffer.Size;
    dl->AddConvexPolyFilled(pts, 6, top);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, start, dl->VtxBuffer.Size, a, ImVec2(a.x, b.y), top, bottom);
    if (edge) {
        dl->AddPolyline(pts, 6, alpha(edge, 40), ImDrawFlags_Closed, thick * 5.f);
        dl->AddPolyline(pts, 6, alpha(edge, 70), ImDrawFlags_Closed, thick * 2.5f);
        dl->AddPolyline(pts, 6, edge, ImDrawFlags_Closed, thick);
    }
}

void brackets(ImDrawList* dl, ImVec2 a, ImVec2 b, float len, ImU32 col, float thick) {
    const float o = thick * 3.f;
    const ImVec2 tr[3] = {ImVec2(b.x - len, a.y - o), ImVec2(b.x + o, a.y - o), ImVec2(b.x + o, a.y + len)};
    const ImVec2 bl[3] = {ImVec2(a.x - o, b.y - len), ImVec2(a.x - o, b.y + o), ImVec2(a.x + len, b.y + o)};
    dl->AddPolyline(tr, 3, col, ImDrawFlags_None, thick);
    dl->AddPolyline(bl, 3, col, ImDrawFlags_None, thick);
}

// slowly drifting, twinkling stars behind the panel
void starfield(ImDrawList* dl, ImVec2 size, float t) {
    struct Star {
        float x, y, r, phase, speed;
    };
    static std::vector<Star> stars;
    if (stars.empty()) {
        u32 seed = 0x5EED2001;
        auto rnd = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return float(seed >> 8) / float(1 << 24);
        };
        for (int i = 0; i < 260; i++)
            stars.push_back({rnd(), rnd(), 0.4f + rnd() * rnd() * 1.6f, rnd() * 6.28f, 0.004f + rnd() * 0.012f});
    }
    const float scale = size.y / 1080.f;
    for (const Star& s : stars) {
        const float x = std::fmod(s.x + t * s.speed, 1.f) * size.x;
        const float tw = 0.55f + 0.45f * std::sin(t * 2.2f + s.phase);
        dl->AddCircleFilled(ImVec2(x, s.y * size.y), s.r * scale * (0.8f + 0.4f * tw), alpha(kText, int(200 * tw)), 8);
    }
}

// ---------------------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------------------
bool s_open = false;
bool s_focus = false;  // just opened: focus the window
// The launcher: this menu before the game boots (gx_bridge.cpp runLauncher), with the game's
// start on its first row; B / Esc / F1 / Back do not close it. s_launch: start was chosen.
bool s_launcher = false, s_launch = false;
// the panel's corners as drawMenu last drew it, with its glow and corner brackets (the ImGui display's
// pixels): the part of the ImGui overlay the headset shows (VR: vr::xr::menuFrame)
ImVec2 s_panelShownA, s_panelShownB;
u64 s_fpsFrames = 0, s_fpsTb = 0;
float s_fps = 0.f;
// automated runs: nobody's controller drives the menu (or opens it over a scripted test)
bool automatedRun() {
    static const bool automated = envFlag("R2_BACKGROUND") || envFlag("R2_HEADLESS") || getenv("R2_INPUT");
    return automated;
}
// R2_MENU_PAD_TEST=1 (automated runs): a virtual gamepad drives the menu (padSelfTest)
bool padTest() {
    static const bool on = envFlag("R2_MENU_PAD_TEST") && automatedRun();
    return on;
}

// (FLIGHT STICK: the experimental build's; last, so the other pages keep their numbers: R2_MENU_SECTION)
enum Section { Display, Gameplay, Audio, Controls, Cheats, Achievements, Mods, FlightStick, SectionCount };
const char* const kSectionNames[SectionCount] = {"DISPLAY", "GAMEPLAY", "AUDIO", "CONTROLS", "CHEATS", "ACHIEVEMENTS", "MODS", "FLIGHT STICK"};
int s_section = 0;
int s_rowSel[SectionCount] = {};    // each page's selected row
int s_rowCount[SectionCount] = {};  // the rows each page had when it was last drawn
bool s_stickConnected = false;      // a joystick that is not a gamepad is connected (hotasProfilePoll)
// The FLIGHT STICK tab only where it can matter: the setting on, a flight stick connected, or VR
// asked for (R2_VR, settings vr=1); otherwise the tabs are the release's. The page showing stays.
bool sectionShown(int i) {
    return i != FlightStick || i == s_section || settings::get().hotas || s_stickConnected || vr::xr::wanted();
}
// the next tab shown from i in direction dir (+1 / -1)
int nextSection(int i, int dir) {
    for (int n = 0; n < SectionCount; n++) {
        i = (i + dir + SectionCount) % SectionCount;
        if (sectionShown(i)) return i;
    }
    return s_section;
}

// --- navigation: controllers and keyboard ------------------------------------------------
// The menu reads controllers itself: every gamepad SDL has open (Aurora opens each one as it
// connects). ImGui's SDL backend lists gamepads once and refreshes the list only on connection
// events, which Aurora's input router keeps from it, so a controller that showed up after
// startup (Steam Input's virtual pad, a wireless pad waking up) never reached the menu.
enum Nav { NavUp, NavDown, NavLeft, NavRight, NavAccept, NavBack, NavClear, NavPrevTab, NavNextTab, NavStart, NavCount };
struct NavKey {
    bool held = false;
    double next = 0.0;  // directions: when the held press repeats
};
NavKey s_navKey[NavCount];
bool s_nav[NavCount];    // this frame: pressed (or repeated, for directions)
bool s_padPress[NavCount] = {};  // this frame's controller presses, also while they are not for navigating (typing)
bool s_navFresh = true;  // just opened: buttons already held are not presses
bool s_usingPad = false; // the last input came from a controller (button hints)
// that controller's type (the hints name a PlayStation controller's buttons): the last one
// pressed since the menu opened, else port 1's
SDL_GamepadType s_padType = SDL_GAMEPAD_TYPE_UNKNOWN;
bool s_padPsPressed = false;
const char* padName(const char* xbox, const char* ps) { return input::isPlayStation(s_padType) ? ps : xbox; }
const char* padBackName(bool upper = true) {  // the Back button's name on the controller
    return s_padType == SDL_GAMEPAD_TYPE_PS5 ? (upper ? "CREATE" : "Create")
         : s_padType == SDL_GAMEPAD_TYPE_PS4 ? (upper ? "SHARE" : "Share")
         : s_padType == SDL_GAMEPAD_TYPE_PS3 ? (upper ? "SELECT" : "Select")
                                             : (upper ? "BACK" : "Back");
}
const char* padStartName() { return padName("START", s_padType == SDL_GAMEPAD_TYPE_PS3 ? "START" : "OPTIONS"); }
// this frame's press is a new one, not the repeat of a held direction: ON / OFF switches take
// only these (a held d-pad / stick / arrow key repeats every 0.09 s, and on a switch row it
// flipped the setting back and forth - the user's log: fast_disc 22 times in 1.4 s)
bool s_navFirst[NavCount];

int s_hotasCapture = -1;  // the FLIGHT STICK page is listening for a stick button / axis (pageFlightStick)
// The stick's buttons and hat directions held while the page listened, or when it stopped: they
// move the menu only once let go and pressed again. Before, the press that a capture took was
// still down on the next frame and reached the menu as a new press: with A on that button it
// started the capture again at once, so every press was taken as the same button over and over
// (playtest Dec 8, build 23: "GameCube a is stick button 17" 3 times a second), and a hat push
// moved the selection off the row. R2_STICK_NAV_LATCH=0: as before.
unsigned long long s_hotasNavLatch = 0;
bool s_stickAccept = false;  // the stick's A button is down (this frame's read): for the log
u64 s_hotasPageTb = 0;       // the FLIGHT STICK page was last drawn (a capture holds the menu only while it shows)
u8 s_hotasNavHatLatch = 0;
bool stickNavLatch() {
    static const bool on = [] {
        const char* e = getenv("R2_STICK_NAV_LATCH");
        return !(e && !strcmp(e, "0"));
    }();
    return on;
}

void readPads(bool held[NavCount]) {
    static bool last[NavCount] = {};  // while the input thread updates the controllers (a device scan)
    input::JoystickAccess joy;
    if (!joy) {
        for (int k = 0; k < NavCount; k++) held[k] |= last[k];
        return;
    }
    struct Keep {  // what this read found, for the frames a scan blocks reading
        bool* held;
        ~Keep() { std::copy(held, held + NavCount, last); }
    } keep{held};
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (!ids) return;
    for (int i = 0; i < n; i++) {
        // (a flight stick SDL takes for a gamepad: read below, as the stick, only with the feature on)
        SDL_Gamepad* g = hotas::stickGamepad(ids[i]) ? nullptr : SDL_GetGamepadFromID(ids[i]);
        if (!g) continue;
        auto btn = [g](SDL_GamepadButton b) { return SDL_GetGamepadButton(g, b); };
        const int lx = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX);
        const int ly = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
        constexpr int kDead = 16000;
        const bool vertical = std::abs(ly) >= std::abs(lx);  // only the stick's main direction
        bool mine[NavCount] = {};
        mine[NavUp] = btn(SDL_GAMEPAD_BUTTON_DPAD_UP) || (vertical && ly < -kDead);
        mine[NavDown] = btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || (vertical && ly > kDead);
        mine[NavLeft] = btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || (!vertical && lx < -kDead);
        mine[NavRight] = btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || (!vertical && lx > kDead);
        mine[NavAccept] = btn(SDL_GAMEPAD_BUTTON_SOUTH);
        mine[NavBack] = btn(SDL_GAMEPAD_BUTTON_EAST);
        mine[NavClear] = btn(SDL_GAMEPAD_BUTTON_WEST);
        mine[NavPrevTab] = btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        mine[NavNextTab] = btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        mine[NavStart] = btn(SDL_GAMEPAD_BUTTON_START);  // (the launcher: start the game)
        bool any = false;
        for (int k = 0; k < NavCount; k++) {
            held[k] |= mine[k];
            any |= mine[k];
        }
        if (any) {  // (button hints: this controller's names)
            s_padType = SDL_GetGamepadType(g);
            s_padPsPressed = true;
        }
    }
    SDL_free(ids);
    // A flight stick moves the menu too, with "Use a flight stick" on: its hat and any buttons set
    // as the D-pad, and the buttons it plays A, B, Start, L and R with (the FLIGHT STICK page's
    // mapping). Only gamepads were read before, and a HOTAS's hat did nothing in the F1 / launcher
    // menu (playtest Dec 7, build 8). With the setting off it is not read (nor opened).
    // (not while the FLIGHT STICK page listens: the press is the binding, not B / A / a tab)
    {
        static hotas::View v;
        // (not while the FLIGHT STICK page listens: the press is the binding, not B / A / a tab)
        // (and a button held while it listened, or when it stopped, not until let go: s_hotasNavLatch)
        const bool latch = stickNavLatch();
        s_stickAccept = false;
        if ((latch || s_hotasCapture < 0) && settings::get().hotas && hotas::view(v) && !v.name.empty() && (!v.gamepad || v.keptOff)) {
            if (latch) {
                if (s_hotasCapture >= 0) s_hotasNavLatch |= v.pressed, s_hotasNavHatLatch |= v.hat;
                s_hotasNavLatch &= v.pressed;
                s_hotasNavHatLatch &= v.hat;
            }
        }
        if (settings::get().hotas && s_hotasCapture < 0 && !v.name.empty() && (!v.gamepad || v.keptOff)) {
            const unsigned long long pressed = latch ? v.pressed & ~s_hotasNavLatch : v.pressed;
            const u8 hat = latch ? u8(v.hat & ~s_hotasNavHatLatch) : v.hat;
            auto on = [&](int hb) {
                const int b = v.buttonFor[hb];
                return b >= 0 && b < 64 && ((pressed >> b) & 1ull) != 0;
            };
            bool mine[NavCount] = {};
            mine[NavUp] = (hat & SDL_HAT_UP) || on(settings::HbUp);
            mine[NavDown] = (hat & SDL_HAT_DOWN) || on(settings::HbDown);
            mine[NavLeft] = (hat & SDL_HAT_LEFT) || on(settings::HbLeft);
            mine[NavRight] = (hat & SDL_HAT_RIGHT) || on(settings::HbRight);
            mine[NavAccept] = on(settings::HbA);
            s_stickAccept = mine[NavAccept];
            mine[NavBack] = on(settings::HbB);
            mine[NavPrevTab] = on(settings::HbL);
            mine[NavNextTab] = on(settings::HbR);
            mine[NavStart] = on(settings::HbStart);
            for (int k = 0; k < NavCount; k++) held[k] |= mine[k];
        }
    }
    if (!s_padPsPressed) {  // nothing pressed since the menu opened: port 1's controller
        const auto src = aurora::pad::port_controller(0);
        SDL_Gamepad* g = src ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src)) : nullptr;
        s_padType = g ? SDL_GetGamepadType(g) : SDL_GAMEPAD_TYPE_UNKNOWN;
    }
}

// this frame's presses; `enabled` false (a rebind in progress) still tracks what is held
void pollNav(bool enabled) {
    bool held[NavCount] = {};
    if (!automatedRun() || padTest() || getenv("R2_HOTKEY_TEST")) readPads(held);
    const double now = double(SDL_GetTicksNS()) * 1e-9;
    for (int k = 0; k < NavCount; k++) {
        NavKey& st = s_navKey[k];
        const bool repeats = k <= NavRight;
        bool fire = false, again = false;
        if (held[k] && !st.held) {
            fire = !s_navFresh;
            st.next = now + 0.40;
        } else if (held[k] && repeats && now >= st.next) {
            fire = !s_navFresh;
            again = true;
            st.next = now + 0.09;
        }
        st.held = held[k];
        s_padPress[k] = fire;
        s_nav[k] = fire && enabled;
        s_navFirst[k] = s_nav[k] && !again;
        if (s_nav[k]) s_usingPad = true;
    }
    s_navFresh = false;
    if (!enabled) return;
    // keyboard (ImGui does the key repeat)
    const bool shift = ImGui::GetIO().KeyShift;
    bool kb[NavCount] = {};
    kb[NavUp] = ImGui::IsKeyPressed(ImGuiKey_UpArrow, true);
    kb[NavDown] = ImGui::IsKeyPressed(ImGuiKey_DownArrow, true);
    kb[NavLeft] = ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true);
    kb[NavRight] = ImGui::IsKeyPressed(ImGuiKey_RightArrow, true);
    kb[NavAccept] = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                    ImGui::IsKeyPressed(ImGuiKey_Space, false);
    kb[NavClear] = ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false);
    kb[NavPrevTab] = ImGui::IsKeyPressed(ImGuiKey_Q, false) || (shift && ImGui::IsKeyPressed(ImGuiKey_Tab, false));
    kb[NavNextTab] = ImGui::IsKeyPressed(ImGuiKey_E, false) || (!shift && ImGui::IsKeyPressed(ImGuiKey_Tab, false));
    // (ImGui's repeats: pressed with repeat but not without it)
    const ImGuiKey dirKeys[] = {ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_LeftArrow, ImGuiKey_RightArrow};
    for (int k = 0; k < NavCount; k++)
        if (kb[k]) {
            s_nav[k] = true;
            if (k > NavRight || ImGui::IsKeyPressed(dirKeys[k], false)) s_navFirst[k] = true;
            s_usingPad = false;
        }
}

// A / Enter / Space still down (a rebind starts once it is released, or it would bind it)
bool acceptHeld() {
    return s_navKey[NavAccept].held || ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_KeypadEnter) ||
           ImGui::IsKeyDown(ImGuiKey_Space);
}

// --- control remapping ---------------------------------------------------------------------
struct ControlRow {
    const char* name;
    aurora::binding::ControlId control, second;  // second: the analog half of L/R
    int sign;                                    // stick directions: +1 / -1 (0: a button)
};

std::vector<ControlRow> controlRows() {
    const auto& c = aurora::pad::controls();
    return {
        {"A", c.a, 0, 0},
        {"B", c.b, 0, 0},
        {"X", c.x, 0, 0},
        {"Y", c.y, 0, 0},
        {"Z", c.z, 0, 0},
        {"START", c.start, 0, 0},
        {"L TRIGGER", c.l, c.triggerL, 0},
        {"R TRIGGER", c.r, c.triggerR, 0},
        {"D-PAD UP", c.up, 0, 0},
        {"D-PAD DOWN", c.down, 0, 0},
        {"D-PAD LEFT", c.left, 0, 0},
        {"D-PAD RIGHT", c.right, 0, 0},
        {"STICK UP", c.leftY, 0, +1},
        {"STICK DOWN", c.leftY, 0, -1},
        {"STICK LEFT", c.leftX, 0, -1},
        {"STICK RIGHT", c.leftX, 0, +1},
        {"C-STICK UP", c.rightY, 0, +1},
        {"C-STICK DOWN", c.rightY, 0, -1},
        {"C-STICK LEFT", c.rightX, 0, -1},
        {"C-STICK RIGHT", c.rightX, 0, +1},
    };
}

bool s_padDevice = false;  // controls page: false keyboard, true controller (the edited player's)
// The CONTROLS page shows one player's settings at a time (0: player 1, 1: player 2); the hotkeys,
// shared by both, have their own device choice. s_editTopY / s_sharedTopY: where the player's
// settings and the shared ones started on screen this frame (the bar pinned at the top).
int s_editPlayer = 0;
bool s_hotkeyPad = false;
float s_editTopY = 0.f, s_sharedTopY = 0.f;
settings::PadFeel s_p1FeelScratch;  // (player 1's rows edit a copy of Settings' own fields)

aurora::pad::ProfileTarget profileTarget() {
    const u32 port = u32(s_editPlayer);
    return s_padDevice ? aurora::pad::ProfileTarget::controller(aurora::pad::port_controller(port))
                       : aurora::pad::ProfileTarget::keyboard(port);
}
SDL_Gamepad* targetGamepad() {
    if (!s_padDevice) return nullptr;
    const auto src = aurora::pad::port_controller(u32(s_editPlayer));
    return src ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src)) : nullptr;
}


// which output sign a binding produces for an axis control (0: both)
int bindingSign(const aurora::binding::Binding& b) {
    using Dir = aurora::binding::PhysicalInput::GamepadAxis::Direction;
    if (const auto* ax = b.input.control.get_if<aurora::binding::PhysicalInput::GamepadAxis>()) {
        if (ax->direction == Dir::Full) return 0;
    }
    return b.scale < 0.f ? -1 : +1;
}

std::string bindingText(const ControlRow& row) {
    std::string out;
    SDL_Gamepad* pad = targetGamepad();
    for (const auto& b : aurora::pad::bindings_for_control(profileTarget(), row.control)) {
        if (row.sign != 0) {
            const int s = bindingSign(b);
            if (s != 0 && s != row.sign) continue;
        }
        if (!out.empty()) out += " / ";
        out += aurora::binding::input_label(b.input, pad);
    }
    return out.empty() ? std::string("-") : out;
}

// apply a captured input to a row
void bindRow(const ControlRow& row, const aurora::binding::PhysicalInput& in) {
    using namespace aurora::binding;
    using Dir = PhysicalInput::GamepadAxis::Direction;
    const auto target = profileTarget();
    if (row.sign == 0) {
        // L / R on a controller's trigger: its click (the digital L / R) at the profile's trigger
        // threshold, as Aurora binds it by default - the binding's own 0.5 clicked at half travel
        // (issue #6; input.cpp setUpControllers mends older rebinds)
        Binding b{.input = in};
        const auto* ax = in.control.get_if<PhysicalInput::GamepadAxis>();
        if (row.second && ax && (ax->axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || ax->axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
            const aurora::pad::Profile* prof = aurora::pad::profile(target);
            const aurora::pad::ProfileSettings s = prof ? prof->settings : aurora::pad::ProfileSettings{};
            b.threshold = row.control == aurora::pad::controls().l ? s.leftTriggerThreshold : s.rightTriggerThreshold;
        }
        aurora::pad::rebind(target, row.control, b);
        if (row.second) aurora::pad::rebind(target, row.second, in, aurora::pad::ConflictPolicy::Allow);
    } else {
        // keep the other direction's bindings (splitting a full axis into its other half)
        std::vector<Binding> list;
        for (auto b : aurora::pad::bindings_for_control(target, row.control)) {
            const int s = bindingSign(b);
            if (s == row.sign) continue;
            if (s == 0) {
                auto ax = *b.input.control.get_if<PhysicalInput::GamepadAxis>();
                const int other = -row.sign;
                ax.direction = float(other) * b.scale > 0.f ? Dir::Positive : Dir::Negative;
                b.input.control = ax;
                b.scale = float(other);
            }
            list.push_back(b);
        }
        Binding nb{.input = in, .target = row.control};
        nb.scale = float(row.sign);
        list.push_back(nb);
        aurora::pad::set_binding(target, row.control, std::move(list));
    }
    aurora::pad::save_profiles();
}

void clearRow(const ControlRow& row) {
    const auto target = profileTarget();
    std::vector<aurora::binding::Binding> keep;
    if (row.sign != 0)
        for (const auto& b : aurora::pad::bindings_for_control(target, row.control))
            if (bindingSign(b) == -row.sign) keep.push_back(b);
    aurora::pad::set_binding(target, row.control, std::move(keep));
    if (row.second) aurora::pad::set_binding(target, row.second, {});
    aurora::pad::save_profiles();
}

// capture in progress: the row, and the input once it arrives (from the event loop)
int s_captureRow = -1;
int s_pendingCapture = -1;  // chosen with A / Enter: starts once that is released
bool s_captured = false, s_captureCancel = false, s_captureRearm = false;
aurora::binding::PhysicalInput s_capturedInput;
u64 s_navBackTb = 0;  // keyboard/controller navigation resumes after a capture (not on its press)

void startCapture(int row) {
    s_captureRow = row;
    s_captured = s_captureCancel = false;
    aurora::binding::capture_next([](const aurora::binding::PhysicalInput& in) {
        using namespace aurora::binding;
        if (const auto* k = in.control.get_if<PhysicalInput::Key>()) {
            if (k->scancode == SDL_SCANCODE_ESCAPE || k->scancode == SDL_SCANCODE_F1) {
                s_captureCancel = true;
                return;
            }
        }
        if (const auto* g = in.control.get_if<PhysicalInput::GamepadButton>()) {
            if (g->button == SDL_GAMEPAD_BUTTON_BACK) {
                s_captureCancel = true;
                return;
            }
        }
        if (in.control.get_if<PhysicalInput::MouseButton>()) {  // a click elsewhere: cancel
            s_captureCancel = true;
            return;
        }
        // keys for the keyboard page, buttons and sticks for the controller page
        const bool isKey = in.control.get_if<PhysicalInput::Key>() != nullptr;
        if (isKey == s_padDevice) {
            s_captureRearm = true;
            return;
        }
        s_capturedInput = in;
        s_captured = true;
    });
}

void finishCapture(const std::vector<ControlRow>& rows) {
    if (s_captureRow >= 0 && s_captureRearm) {  // the other device's input: keep listening
        s_captureRearm = false;
        startCapture(s_captureRow);
        return;
    }
    if (s_captureRow < 0 || !(s_captured || s_captureCancel)) return;
    if (s_captured && s_captureRow < int(rows.size())) bindRow(rows[size_t(s_captureRow)], s_capturedInput);
    s_captureRow = -1;
    s_captured = s_captureCancel = false;
    s_navBackTb = tbNow() + kTbClock / 4;
}

// hotkey rows (hotkeys.cpp captures a combination: held together, then let go)
int s_pendingHotkey = -1;  // chosen with A / Enter: the capture starts once that is released
bool s_hotkeyWasCapturing = false;

void cancelCapture() {
    if (s_captureRow >= 0) aurora::binding::cancel_capture();
    s_captureRow = s_pendingCapture = -1;
    s_pendingHotkey = -1;
    hotkeys::captureCancel();
}

// (the FLIGHT STICK page listening too: no controller, stick or key moves, picks, switches tabs or
// launches while it waits - the tester's stick button launched the game from the B row, and an
// Xbox-mode stick or a controller beside it reaches the menu as a gamepad; a click still works)
bool rebindingNow() {
    return s_captureRow >= 0 || s_pendingCapture >= 0 || s_pendingHotkey >= 0 || hotkeys::capturing() ||
           (s_hotasCapture >= 0 && stickNavLatch() && tbNow() - s_hotasPageTb < kTbClock / 5) ||
           (s_navBackTb && tbNow() < s_navBackTb);
}

// ---------------------------------------------------------------------------------------
// rows
// ---------------------------------------------------------------------------------------
// A page is a list of rows: a label on the left, its value from s_valueX. One row is selected
// (the controller's and keyboard's cursor; hovering with a moving mouse selects too) and gets
// this frame's left/right, accept and clear presses.
float s_ui = 1.f;      // size of the UI: the display's height / 1080
float s_valueX = 0.f;  // where values start in a row
struct RowInput {
    int dx = 0;       // left -1 / right +1 (repeating while held)
    int dxFirst = 0;  // the same, new presses only
    bool accept = false, clear = false;
} s_in;
int s_row = 0;               // rows drawn so far on this page
bool s_scrollToSel = false;  // the selection moved: bring it into view
const char* s_help = nullptr;  // the selected row's description

// The menu's texts name Rogue Leader and Red Two; another game's build (game.h) shows its own
// names instead. Results are kept, so the pointer stays valid.
const char* gameText(const char* s) {
    if (!s || !strcmp(game::kGame.id, "GSWE64")) return s;
    static std::unordered_map<std::string, std::string> cache;
    auto [it, fresh] = cache.try_emplace(s);
    if (fresh) {
        std::string t = s;
        const std::pair<const char*, const char*> names[] = {
            {"Star Wars: Rogue Squadron II - Rogue Leader", game::kGame.fullTitle},
            {"Rogue Leader", game::kGame.title},
            {"GSWE64", game::kGame.id},
            {"Red Two", game::kGame.app},
        };
        for (const auto& [from, to] : names)
            for (size_t at = 0; (at = t.find(from, at)) != std::string::npos; at += strlen(to)) t.replace(at, strlen(from), to);
        it->second = std::move(t);
        if (cache.size() > 4096) cache.clear(), cache[s] = it->second;  // (texts built on the fly)
        return cache[s].c_str();
    }
    return it->second.c_str();
}

void bodyFont(float px) { ImGui::SetWindowFontScale(px / kFontPx); }

// literalHelp: a description that already names the right game (discProblem's), kept as is
constexpr float kStickyBandH = 44.f;  // the CONTROLS page's pinned bar (stickyBand), unscaled
bool rowBegin(const char* text, const char* help, bool literalHelp = false) {
    text = gameText(text);
    if (!literalHelp) help = gameText(help);
    const int idx = s_row++;
    int& selRow = s_rowSel[s_section];
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight(), padY = ImGui::GetStyle().ItemSpacing.y * 0.5f;
    const ImVec2 a(p.x, p.y - padY), b(p.x + ImGui::GetContentRegionAvail().x, p.y + h + padY);
    const ImGuiIO& io = ImGui::GetIO();
    if ((io.MouseDelta.x != 0.f || io.MouseDelta.y != 0.f) && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, b))
        selRow = idx;
    const bool sel = idx == selRow;
    if (sel) {
        dl->AddRectFilledMultiColor(a, b, alpha(kHolo, 50), alpha(kHolo, 4), alpha(kHolo, 4), alpha(kHolo, 50));
        dl->AddRectFilled(a, ImVec2(a.x + 4.f * s_ui, b.y), kAmber);
        // (copied: some pages build their descriptions on the fly)
        static std::string helpText;
        helpText = help ? help : "";
        s_help = help ? helpText.c_str() : nullptr;
        if (s_scrollToSel) {
            s_scrollToSel = false;
            if (idx == 0) ImGui::SetScrollY(0.f);  // the page's first heading too
            else {  // (on CONTROLS, below the bar pinned at the top: stickyBand)
                const float bar = s_section == Controls ? kStickyBandH * s_ui : 0.f;
                ImGui::ScrollToRect(ImGui::GetCurrentWindow(), ImRect(ImVec2(a.x, a.y - bar), b), ImGuiScrollFlags_KeepVisibleEdgeY);
            }
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x + 20.f * s_ui, p.y));
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, sel ? vec(kGold) : vec(kText));
    // a label longer than its column ends in "..." before the value (it ran into it); the
    // whole text is in the description below
    const float labelEnd = p.x + s_valueX - 16.f * s_ui;
    const float room = labelEnd - ImGui::GetCursorScreenPos().x;
    if (ImGui::CalcTextSize(text).x > room) {
        std::string cut = text;
        while (!cut.empty() && ImGui::CalcTextSize((cut + "...").c_str()).x > room) {
            do cut.pop_back();
            while (!cut.empty() && (u8(cut.back()) & 0xC0) == 0x80);  // (whole UTF-8 characters)
            if (!cut.empty() && (u8(cut.back()) & 0xC0) == 0xC0) cut.pop_back();
        }
        while (!cut.empty() && cut.back() == ' ') cut.pop_back();
        ImGui::TextUnformatted((cut + "...").c_str());
    } else {
        ImGui::TextUnformatted(text);
    }
    ImGui::PopStyleColor();
    ImGui::SameLine(s_valueX);
    return sel;
}

// a framed box for a value
void valueFrame(ImDrawList* dl, ImVec2 a, ImVec2 b, bool sel, bool hot) {
    dl->AddRectFilled(a, b, hot ? IM_COL32(24, 52, 92, 240) : kFrame, 2.f);
    dl->AddRect(a, b, sel ? alpha(kAmber, 220) : alpha(kGold, hot ? 140 : 70), 2.f, 0, 1.f);
}

// ON / OFF switch
bool onOff(const char* id, bool& v, bool sel) {
    const float w = 150.f * s_ui, h = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##onoff", ImVec2(w, h));
    const bool hot = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 b(p.x + w, p.y + h);
    if (v) {
        dl->AddRectFilledMultiColor(p, b, alpha(kAmber, 170), alpha(kAmber, 120), alpha(kAmber, 90), alpha(kAmber, 140));
        dl->AddRect(p, b, sel ? kGold : alpha(kAmber, 220), 2.f, 0, 1.f);
    } else {
        valueFrame(dl, p, b, sel, hot);
    }
    const char* text = v ? "ON" : "OFF";
    const ImVec2 ts = ImGui::CalcTextSize(text);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f),
                v ? IM_COL32(255, 245, 220, 255) : kDim, text);
    if (clicked) v = !v;
    return clicked;
}

bool toggleRow(const char* text, bool& v, const char* help = nullptr) {
    const bool sel = rowBegin(text, help);
    bool changed = onOff(text, v, sel);
    if (sel && (s_in.accept || s_in.dxFirst != 0)) {  // (held: once)
        v = !v;
        changed = true;
    }
    return changed;
}

// a value with arrows either side: the mouse clicks one half, the controller presses left/right.
// Returns the step clicked (-1 / +1, 0 none).
// middle != 0: a click between the arrows returns `middle` instead of stepping (a playtest, Dec 3: on the
// FLIGHT STICK page a click on the value listens for the stick; only the arrows step the value)
int selector(const char* id, const char* text, bool canPrev, bool canNext, bool sel, int middle = 0) {
    const float w = 380.f * s_ui, h = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##selector", ImVec2(w, h));
    const bool hot = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    valueFrame(dl, p, ImVec2(p.x + w, p.y + h), sel, hot);
    const float ah = h * 0.2f, cy = p.y + h * 0.5f, inset = 18.f * s_ui;
    auto arrow = [&](float x, float dir, bool on) {
        const ImU32 c = on ? (sel ? kGold : kText) : alpha(kDim, 70);
        dl->AddTriangleFilled(ImVec2(x + dir * ah, cy), ImVec2(x - dir * ah, cy - ah * 1.3f), ImVec2(x - dir * ah, cy + ah * 1.3f), c);
    };
    arrow(p.x + inset, -1.f, canPrev);
    arrow(p.x + w - inset, +1.f, canNext);
    // The value fits between the arrows: a longer one ("Automatic (stereo, surround folded in)")
    // ran over the right arrow and past the frame. It is drawn smaller (down to 65%), and past
    // that cut with "..." at the end.
    ImFont* font = ImGui::GetFont();
    const float room = w - 2.f * (inset + ah + 10.f * s_ui);
    float fs = ImGui::GetFontSize();
    ImVec2 ts = ImGui::CalcTextSize(text);  // (as before for a value that fits)
    std::string shown = text;
    if (ts.x > room) {
        fs = std::max(fs * room / ts.x, ImGui::GetFontSize() * 0.65f);
        ts = font->CalcTextSizeA(fs, FLT_MAX, 0.f, shown.c_str());
        if (ts.x > room) {
            std::string cut = shown;
            do {  // drop whole UTF-8 characters: continuation bytes, then the lead byte
                while (!cut.empty() && (cut.back() & 0xC0) == 0x80) cut.pop_back();
                if (!cut.empty()) cut.pop_back();
                shown = cut + "...";
                ts = font->CalcTextSizeA(fs, FLT_MAX, 0.f, shown.c_str());
            } while (ts.x > room && cut.size() > 1);
        }
    }
    dl->AddText(font, fs, ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f), sel ? kGold : kText, shown.c_str());
    if (!clicked) return 0;
    const float mx = ImGui::GetIO().MousePos.x, zone = inset * 2.5f;  // the arrows' click zones
    if (middle && mx > p.x + zone && mx < p.x + w - zone) return middle;
    return mx < p.x + w * 0.5f ? -1 : +1;
}

// one of `n` choices: left/right step (stopping at the ends), A goes round
int choiceStep(int cur, int n, int clickStep, bool sel) {
    int next = std::clamp(cur + clickStep + (sel ? s_in.dx : 0), 0, n - 1);
    if (sel && s_in.accept) next = (cur + 1) % n;
    return next;
}

template <typename E>
bool enumRow(const char* text, E& value, const char* (*name)(E), const char* help = nullptr, int count = int(E::Count)) {
    const bool sel = rowBegin(text, help);
    const int n = count, cur = int(value);
    const int next = choiceStep(cur, n, selector(text, name(value), cur > 0, cur < n - 1, sel), sel);
    if (next == cur) return false;
    value = E(next);
    return true;
}

bool fpsRow(const char* text, int& fps, const char* help) {
    const bool sel = rowBegin(text, help);
    constexpr int n = int(std::size(settings::kFpsChoices));
    int cur = 0;
    for (int i = 0; i < n; i++)
        if (settings::kFpsChoices[i] == fps) cur = i;
    char buf[16];
    snprintf(buf, sizeof buf, "%d FPS", fps);
    const int next = choiceStep(cur, n, selector(text, buf, cur > 0, cur < n - 1, sel), sel);
    if (settings::kFpsChoices[next] == fps) return false;
    fps = settings::kFpsChoices[next];
    return true;
}

#if defined(R2_GAME_PAL)
// The European discs' language (settings::Language: the SDK's numbers), listed as the game lists
// its languages, each in its own (UTF-8; the menu font has Latin-1)
bool languageRow(const char* text, settings::Language& lang, const char* help) {
    using L = settings::Language;
    static constexpr L kOrder[] = {L::English, L::French, L::German, L::Spanish, L::Italian};
    static constexpr const char* kNames[] = {"English", "Fran\xC3\xA7" "ais", "Deutsch", "Espa\xC3\xB1" "ol", "Italiano"};
    constexpr int n = int(std::size(kOrder));
    const bool sel = rowBegin(text, help);
    int cur = 0;
    for (int i = 0; i < n; i++)
        if (kOrder[i] == lang) cur = i;
    const int next = choiceStep(cur, n, selector(text, kNames[cur], cur > 0, cur < n - 1, sel), sel);
    if (next == cur) return false;
    lang = kOrder[next];
    return true;
}
#endif

// 0..100: a bar the mouse drags, left/right step 5
// The Controls page's stick meter: port 1's control stick as it is (dot), the deadzone (shaded)
// and what the game gets after the deadzone and sensitivity (gold), to tune both by eye.
const char* player2Label(settings::Player2 p) {
    switch (p) {
    case settings::Player2::Controller: return "Next controller";
    case settings::Player2::Keyboard: return "Keyboard";
    default: return "Off";
    }
}

const char* player1Label(settings::Player1 p) {
    switch (p) {
    case settings::Player1::Controller: return "Controller";
    case settings::Player1::Keyboard: return "Keyboard";
    default: return "Automatic";
    }
}

// the devices a player has (the Player 1 / Player 2 options; one player has the keyboard)
void playerDevices(int player, bool& keys, bool& pad) {
    const auto& st = settings::get();
    const auto p2 = settings::player2Effective();
    if (player == 0) {
        keys = st.player1 != settings::Player1::Controller && p2 != settings::Player2::Keyboard;
        pad = st.player1 != settings::Player1::Keyboard;
    } else {
        keys = p2 == settings::Player2::Keyboard;
        pad = p2 == settings::Player2::Controller;
    }
}

// what a player plays with now, for the PLAYERS rows
std::string playerUses(int player) {
    bool keys = false, pad = false;
    playerDevices(player, keys, pad);
    std::string who;
    if (pad) {
        if (const auto src = aurora::pad::port_controller(u32(player))) {
            SDL_Gamepad* g = SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src));
            const char* name = g ? SDL_GetGamepadName(g) : nullptr;
            who = name ? name : "Controller";
        } else {
            who = player ? "Waiting for a second controller" : "No controller connected";
        }
    }
    if (keys) who += who.empty() ? "Keyboard (WASD to fly, Space fires)" : " and the keyboard";
    return who.empty() ? std::string("Nothing") : who;
}

// the Remap device the page starts on for the edited player: the controller where they have one
void editDeviceDefault() {
    bool keys = false, pad = false;
    playerDevices(s_editPlayer, keys, pad);
    s_padDevice = pad && (!keys || aurora::pad::port_controller(u32(s_editPlayer)) != 0);
}

void switchEditPlayer() {
    s_editPlayer ^= 1;
    editDeviceDefault();
    logf("menu", "controls: showing player %d's", s_editPlayer + 1);
}

const char* p2AssistLabel(settings::P2Assist a) {
    switch (a) {
    case settings::P2Assist::On: return "On";
    case settings::P2Assist::Off: return "Off";
    default: return "Same as player 1";
    }
}

const char* triggerFeelLabel(settings::TriggerFeel f) {
    switch (f) {
    case settings::TriggerFeel::Low: return "Low";
    case settings::TriggerFeel::High: return "High";
    default: return "Medium";
    }
}

const char* stickCurveLabel(settings::StickCurve c) {
    switch (c) {
    case settings::StickCurve::Linear: return "Linear";
    case settings::StickCurve::GameCube: return "GameCube";
    default: return "Smooth";
    }
}

// port 1's control stick (the controller's left stick) or C-stick (its right one): where it is, the
// deadzone, and what the game gets - the turn / pitch rate in flight for the control stick, the
// fraction of its range for the C-stick
void stickMeter(bool mainStick) {
    static float sx[2] = {}, sy[2] = {};
    static bool pads[2] = {};
    const int k = mainStick ? 0 : 1;
    float& rx = sx[k];
    float& ry = sy[k];
    bool& pad = pads[k];
    if (input::JoystickAccess joy; joy) {  // (else the last reading: the input thread is scanning)
        const auto src = aurora::pad::port_controller(u32(s_editPlayer));
        SDL_Gamepad* g = src ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(src)) : nullptr;
        pad = g != nullptr;
        if (g) {
            rx = float(SDL_GetGamepadAxis(g, mainStick ? SDL_GAMEPAD_AXIS_LEFTX : SDL_GAMEPAD_AXIS_RIGHTX)) / 32767.f;
            ry = float(SDL_GetGamepadAxis(g, mainStick ? SDL_GAMEPAD_AXIS_LEFTY : SDL_GAMEPAD_AXIS_RIGHTY)) / 32767.f;
        }
    }
    if (static const char* test = getenv("R2_STICK_METER_TEST"); test) {  // "x,y[,cx,cy]" (screenshots)
        float v[4] = {};
        const int n = sscanf(test, "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]);
        if (n >= 2 * (k + 1)) {
            pad = true;
            rx = v[2 * k];
            ry = v[2 * k + 1];
        }
    }
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float r = 54.f * s_ui, size = 2.f * r + 16.f * s_ui;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + s_valueX + r + 8.f * s_ui, p.y + size * 0.5f);
    if (!pad) {
        dl->AddText(ImVec2(p.x + 18.f * s_ui, p.y), kDim,
                    mainStick ? "Connect a controller to see its control stick here." : "Connect a controller to see its C-stick here.");
        ImGui::Dummy(ImVec2(0.f, ImGui::GetFrameHeight()));
        return;
    }
    const settings::PadFeel st = settings::padFeel(s_editPlayer);
    const float dz = float(mainStick ? st.stickDeadzone : st.cStickDeadzone) / 100.f;
    // the dot: the turn / pitch rate the stick gives the craft in flight (0..1 of its maximum), or
    // the C-stick's fraction of its range
    float ox = 0.f, oy = 0.f;
    s8 gx = 0, gy = 0;
    if (mainStick) input::mainStickToGame(rx, ry, gx, gy, &ox, &oy, true, s_editPlayer);
    else input::cStickToGame(rx, ry, gx, gy, &ox, &oy, s_editPlayer);
    auto at = [&](float x, float y) {
        const float m = std::sqrt(x * x + y * y), k = m > 1.05f ? 1.05f / m : 1.f;  // (a keyboard's diagonal)
        return ImVec2(c.x + x * k * r, c.y + y * k * r);
    };
    dl->AddCircleFilled(c, r, IM_COL32(12, 22, 40, 220), 64);
    dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), alpha(kDim, 50), 1.f);
    dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), alpha(kDim, 50), 1.f);
    dl->AddCircle(c, r, alpha(kGold, 110), 64, 1.5f);
    if (dz > 0.f) {
        dl->AddCircleFilled(c, r * dz, alpha(kAmber, 45), 48);
        dl->AddCircle(c, r * dz, alpha(kAmber, 150), 48, 1.f);
    }
    dl->AddLine(c, at(ox, oy), alpha(kGold, 140), 2.f * s_ui);
    dl->AddCircleFilled(at(rx, ry), 4.f * s_ui, kText, 16);
    dl->AddCircleFilled(at(ox, oy), 6.f * s_ui, kGold, 16);
    char buf[96];
    if (mainStick)
        snprintf(buf, sizeof buf, "STICK %3.0f%%   TURN %3.0f%%   PITCH %3.0f%%", std::min(1.f, std::sqrt(rx * rx + ry * ry)) * 100.f,
                 std::fabs(ox) * 100.f, std::fabs(oy) * 100.f);
    else
        snprintf(buf, sizeof buf, "STICK %3.0f%%   TO THE GAME %3.0f%%", std::min(1.f, std::sqrt(rx * rx + ry * ry)) * 100.f,
                 std::min(1.f, std::sqrt(ox * ox + oy * oy)) * 100.f);
    dl->AddText(ImVec2(c.x + r + 24.f * s_ui, c.y - ImGui::GetFontSize() * 0.5f), kDim, buf);
    ImGui::Dummy(ImVec2(0.f, size));
}

// Port 1's triggers, like Dolphin's controller page: how far each is pulled, where it clicks (the
// tick; none when the bumpers have the clicks), the click lighting up, and what the game gets
// (its PADClamp reads 30 and less as nothing and 170 as all: (v - 30) / 140).
void triggerMeter() {
    static input::TriggerView v{};
    static bool pad = false;
    static u64 lastTb = 0;
    if (const u64 now = tbNow(); now - lastTb > kTbClock / 120) {  // (read once a frame at most)
        lastTb = now;
        input::TriggerView n{};
        const int got = input::portTriggers(n, s_editPlayer);
        if (got > 0) v = n;
        if (got >= 0) pad = got > 0;  // (-1: the input thread is scanning - the last reading)
    }
    if (static const char* test = getenv("R2_TRIGGER_METER_TEST"); test) {  // "l,r" travel (screenshots)
        float l = 0.f, r = 0.f;
        if (sscanf(test, "%f,%f", &l, &r) == 2) {
            pad = true;
            const float t[2] = {l, r};
            for (int i = 0; i < 2; i++) {
                v.travel[i] = t[i];
                v.clickAt[i] = settings::padFeel(s_editPlayer).bumperClicks ? 0.f : 0.95f;
                v.click[i] = v.clickAt[i] > 0.f && t[i] >= v.clickAt[i];
                const float full = v.clickAt[i] > 0.f ? v.clickAt[i] : 1.f;
                v.analog[i] = v.click[i] ? 180 : t[i] <= 0.04f ? 0 : u8(std::lround(30.f + (t[i] - 0.04f) / (full - 0.04f) * 140.f));
            }
        }
    }
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!pad) {
        dl->AddText(ImVec2(p0.x + 18.f * s_ui, p0.y), kDim, "Connect a controller to see its triggers here.");
        ImGui::Dummy(ImVec2(0.f, ImGui::GetFrameHeight()));
        return;
    }
    const float h = ImGui::GetFrameHeight(), w = 300.f * s_ui, gap = 6.f * s_ui;
    static const char* const kNames[2] = {"L trigger (brake)", "R trigger (throttle)"};
    for (int i = 0; i < 2; i++) {
        const ImVec2 p(p0.x, p0.y + float(i) * (h + gap));
        const float cy = p.y + h * 0.5f;
        dl->AddText(ImVec2(p.x + 18.f * s_ui, cy - ImGui::GetFontSize() * 0.5f), kText, kNames[i]);
        const float x0 = p.x + s_valueX + 14.f * s_ui, x1 = p.x + s_valueX + w - 14.f * s_ui;
        const float th = 12.f * s_ui, t = std::clamp(v.travel[i], 0.f, 1.f), fx = x0 + (x1 - x0) * t;
        dl->AddRectFilled(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), IM_COL32(30, 52, 86, 255), th * 0.3f);
        if (t > 0.f) {
            const ImU32 a = v.click[i] ? IM_COL32(255, 120, 60, 255) : alpha(kAmber, 200);
            const ImU32 b = v.click[i] ? IM_COL32(255, 70, 40, 255) : kGold;
            dl->AddRectFilledMultiColor(ImVec2(x0, cy - th * 0.5f), ImVec2(fx, cy + th * 0.5f), a, b, b, a);
        }
        if (v.clickAt[i] > 0.f) {  // where the click is
            const float cx = x0 + (x1 - x0) * v.clickAt[i];
            dl->AddLine(ImVec2(cx, cy - th * 1.1f), ImVec2(cx, cy + th * 1.1f), alpha(kText, 200), 2.f * s_ui);
        }
        dl->AddRect(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), alpha(kGold, 90), th * 0.3f, 0, 1.f);
        const float game = std::clamp((float(v.analog[i]) - 30.f) / 140.f, 0.f, 1.f);
        char buf[64];
        snprintf(buf, sizeof buf, "%3.0f%%   GAME %3.0f%%", t * 100.f, game * 100.f);
        const float tx = p.x + s_valueX + w + 10.f * s_ui;
        dl->AddText(ImVec2(tx, cy - ImGui::GetFontSize() * 0.5f), kDim, buf);
        // the click: full brake / boost
        const char* tag = i ? "BOOST" : "BRAKE";
        const ImVec2 ts = ImGui::CalcTextSize(tag);
        const float bx = tx + ImGui::CalcTextSize(buf).x + 14.f * s_ui, pad2 = 6.f * s_ui;
        const ImVec2 b0(bx, cy - ts.y * 0.5f - 2.f * s_ui), b1(bx + ts.x + 2.f * pad2, cy + ts.y * 0.5f + 2.f * s_ui);
        if (v.click[i]) dl->AddRectFilled(b0, b1, IM_COL32(255, 90, 50, 230), 3.f * s_ui);
        dl->AddRect(b0, b1, v.click[i] ? IM_COL32(255, 160, 120, 255) : alpha(kDim, 90), 3.f * s_ui, 0, 1.f);
        dl->AddText(ImVec2(bx + pad2, cy - ts.y * 0.5f), v.click[i] ? IM_COL32(255, 255, 255, 255) : alpha(kDim, 140), tag);
    }
    ImGui::Dummy(ImVec2(0.f, 2.f * h + gap));
}

// a bar from lo to hi percent (steps of `step` from the controller / keys, any value by mouse)
bool percentRow(const char* text, int& v, const char* help, int lo = 0, int hi = 100, int step = 5, const char* fmt = "%d%%") {
    const bool sel = rowBegin(text, help);
    const float w = 380.f * s_ui, h = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(text);
    ImGui::InvisibleButton("##bar", ImVec2(w, h));
    const bool active = ImGui::IsItemActive(), hot = ImGui::IsItemHovered();
    ImGui::PopID();
    const float x0 = p.x + 14.f * s_ui, x1 = p.x + w - 14.f * s_ui, cy = p.y + h * 0.5f;
    int nv = v;
    if (active)
        nv = lo + int(std::lround(std::clamp((ImGui::GetIO().MousePos.x - x0) / (x1 - x0), 0.f, 1.f) * float(hi - lo)));
    if (sel && s_in.dx > 0) nv = std::min(hi, lo + ((v - lo) / step + 1) * step);
    if (sel && s_in.dx < 0) nv = std::max(lo, lo + ((v - lo + step - 1) / step - 1) * step);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    valueFrame(dl, p, ImVec2(p.x + w, p.y + h), sel, hot || active);
    const float th = 6.f * s_ui, fx = x0 + (x1 - x0) * float(nv - lo) / float(hi - lo);
    dl->AddRectFilled(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), IM_COL32(30, 52, 86, 255), th * 0.5f);
    for (int i = 1; i < 10; i++) {
        const float x = x0 + (x1 - x0) * float(i) / 10.f;
        dl->AddLine(ImVec2(x, cy - th * 1.4f), ImVec2(x, cy + th * 1.4f), alpha(kDim, 60), 1.f);
    }
    if (nv > lo)
        dl->AddRectFilledMultiColor(ImVec2(x0, cy - th * 0.5f), ImVec2(fx, cy + th * 0.5f), alpha(kAmber, 200), kGold, kGold,
                                    alpha(kAmber, 200));
    dl->AddCircleFilled(ImVec2(fx, cy), th * 1.5f, sel || active ? kGold : kText, 16);
    dl->AddCircle(ImVec2(fx, cy), th * 2.4f, alpha(kAmber, sel ? 160 : 60), 20, 1.f);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, sel ? vec(kGold) : vec(kText));
    ImGui::Text(fmt, nv);
    ImGui::PopStyleColor();
    if (nv == v) return false;
    v = nv;
    return true;
}

// gyro sensitivity: percent in steps of 10
bool gyroSpeedRow(const char* text, int& v, const char* help) {
    const bool sel = rowBegin(text, help);
    char buf[16];
    snprintf(buf, sizeof buf, "%d%%", v);
    int step = selector(text, buf, v > settings::kGyroSpeedMin, v < settings::kGyroSpeedMax, sel);
    if (sel) step += s_in.dx;
    const int nv = std::clamp(v + step * 10, settings::kGyroSpeedMin, settings::kGyroSpeedMax);
    if (nv == v) return false;
    v = nv;
    return true;
}

// a button with a caption; true when pressed (click or A)
bool buttonRow(const char* text, const char* caption, const char* help, ImU32 captionCol = kText) {
    const bool sel = rowBegin(text, help);
    const float w = 380.f * s_ui, h = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(text);
    const bool clicked = ImGui::InvisibleButton("##button", ImVec2(w, h));
    const bool hot = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    valueFrame(dl, p, ImVec2(p.x + w, p.y + h), sel, hot);
    caption = gameText(caption);
    const ImVec2 ts = ImGui::CalcTextSize(caption);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f),
                sel ? kGold : captionCol, caption);
    return clicked || (sel && s_in.accept);
}

// a gold heading with a rule after it
void heading(const char* text) {
    text = gameText(text);
    ImGui::Dummy(ImVec2(0, 4.f * s_ui));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float px = 21.f * s_ui;
    drawText(dl, s_font, px, p, kGold, text, 3.f * s_ui);
    const float w = textWidth(s_font, px, text, 3.f * s_ui);
    const float y = p.y + px * 0.55f;
    dl->AddLine(ImVec2(p.x + w + 12.f * s_ui, y), ImVec2(p.x + ImGui::GetContentRegionAvail().x, y), alpha(kGold, 70), 1.f);
    ImGui::Dummy(ImVec2(0, px + 4.f * s_ui));
}

// ---------------------------------------------------------------------------------------
// pages
// ---------------------------------------------------------------------------------------
bool s_changed = false, s_display = false;
bool s_confirmQuit = false;   // quitting asks for a second press
bool s_confirmReset = false;  // so does resetting
bool s_confirmLauncher = false;  // and going back to the launcher

// a button that asks for a second press (the selection moving away cancels it)
bool confirmRow(const char* text, const char* caption, const char* again, bool& armed, const char* help) {
    const int row = s_row;
    const bool pressed = buttonRow(text, armed ? again : caption, help, armed ? kAmber : kText);
    if (s_rowSel[s_section] != row) armed = false;
    if (!pressed) return false;
    if (!armed) {
        armed = true;
        return false;
    }
    armed = false;
    return true;
}

// (the game disc's page and the browser come further down)
bool discReady();
void discPageOpen();
void pageDisc();
bool discPageShown();
bool discBrowserShown();
std::string discRowText();
void pageBrowse(settings::Settings& s);

// --- updates (update.cpp): a newer release, its download and install, the restart into it ---
void infoRow(const char* text, const std::string& value, const char* help, ImU32 col);  // (below)
bool netplayActive();  // (below)
void openUrl(const std::string& url) {
    if (!SDL_OpenURL(url.c_str())) logf("menu", "cannot open %s: %s", url.c_str(), SDL_GetError());
    else logf("menu", "opened %s", url.c_str());
}

bool s_confirmUpdateRestart = false;

void restartIntoUpdate() {
    logf("menu", "restarting into Red Two %s", update::status().latest.c_str());
    setRestartProgram(update::restartProgram());
    if (s_launcher) restartGame(true);  // (returns only if it could not start the new version)
    else resetGame(true);
}

// a bar that only shows progress (not a value to change)
void progressRow(const char* text, float fraction, const std::string& caption, const char* help) {
    rowBegin(text, help);
    const float w = 380.f * s_ui, h = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float x0 = p.x + 14.f * s_ui, x1 = p.x + w - 14.f * s_ui, cy = p.y + h * 0.5f, th = 10.f * s_ui;
    dl->AddRectFilled(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), IM_COL32(30, 52, 86, 255), th * 0.3f);
    const float fx = x0 + (x1 - x0) * std::clamp(fraction, 0.f, 1.f);
    if (fx > x0) dl->AddRectFilledMultiColor(ImVec2(x0, cy - th * 0.5f), ImVec2(fx, cy + th * 0.5f), alpha(kAmber, 200), kGold, kGold, alpha(kAmber, 200));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(caption.c_str());
}

void updateSection() {
    using P = update::Phase;
    const update::Status u = update::status();
    if (u.phase != P::Available && u.phase != P::Downloading && u.phase != P::Installing && u.phase != P::Ready &&
        u.phase != P::Failed && u.phase != P::Updated)
        return;
    heading("UPDATE");
    char buf[192];
    switch (u.phase) {
    case P::Available:
        snprintf(buf, sizeof buf, "%s %s is out (you have %s)", game::kGame.app, u.latest.c_str(), update::version());
        infoRow("New version", buf, "A newer version is on GitHub. Its release notes say what changed.", kAmber);
        if (u.canInstall) {
            if (buttonRow("Update", "DOWNLOAD AND INSTALL",
                          "Downloads the new version, checks it and puts it in place of this one; then the game restarts "
                          "into it. Your settings, controls, memory card, save states and texture packs stay as they are "
                          "(save states only load into the version that made them).",
                          kAmber))
                update::install();
        } else if (buttonRow("Update", "OPEN THE DOWNLOAD PAGE",
                             "This copy cannot replace itself (built from source, or not the release download): "
                             "get the new version from its release page.",
                             kAmber)) {
            openUrl(u.pageUrl);
        }
        break;
    case P::Downloading: {
        const float frac = u.total ? float(double(u.got) / double(u.total)) : 0.f;
        snprintf(buf, sizeof buf, "%.0f / %.0f MB", double(u.got) / 1e6, double(u.total) / 1e6);
        progressRow("Downloading", frac, buf, "The new version is downloading. You can keep playing meanwhile.");
        break;
    }
    case P::Installing:
        infoRow("Installing", "Checking the download and putting it in place...", "Almost done.", kText);
        break;
    case P::Ready:
        snprintf(buf, sizeof buf, "RESTART INTO %s", u.latest.c_str());
        if (s_launcher ? buttonRow("Update installed", buf, "The game restarts into the new version.", kAmber)
                       : confirmRow("Update installed", buf, "PRESS AGAIN: RESTART", s_confirmUpdateRestart,
                                    "The game restarts into the new version, in the launcher. What the game saved to its "
                                    "memory card and your save states are kept; a mission in progress is not. Or keep "
                                    "playing: the next start is the new version."))
            restartIntoUpdate();
        break;
    case P::Failed: {
        ImGui::PushStyleColor(ImGuiCol_Text, vec(kAmber));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
        ImGui::TextUnformatted(("The update did not work. " + u.error).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        if (buttonRow("Update", "TRY AGAIN", "Download and install the new version again.", kAmber)) update::install();
        break;
    }
    case P::Updated:
        snprintf(buf, sizeof buf, "%s %s (updated from %s)", game::kGame.app, u.latest.c_str(), u.from.c_str());
        infoRow("Updated", buf, "This is the new version. Its release notes say what changed.", kGold);
        break;
    default:
        break;
    }
    if (!u.pageUrl.empty() && buttonRow("What's new", "RELEASE NOTES", "Opens the release's page on GitHub in your browser."))
        openUrl(u.pageUrl);
}

// R2_UPDATE_TEST=install (tests): restart into the update as soon as it is in place
void updatePoll() {
    static const bool autoRestart = getenv("R2_UPDATE_TEST") && !strcmp(getenv("R2_UPDATE_TEST"), "install");
    static bool done = false;
    if (autoRestart && !done && update::status().phase == update::Phase::Ready) {
        done = true;
        restartIntoUpdate();
    }
}

// Co-op on two monitors (docs/TWO_MONITOR_COOP_DESIGN.md, stage 5; experimental): the mode's rows on
// the SCREEN part of the Display page, shown only when the PC has a second display (or this session
// runs the mode). The mode, the swap, player 2's display and resolution are decided once at start
// (gx_bridge.cpp coop2mMode, coop2m_window.cpp placeMain / chooseDisplay, gx_bridge.cpp
// coop2mBandPixels): a change is saved and marked NEXT START, and the session keeps running as it
// started - never half of the mode. The field of view applies at once (hle_game_glre64.cpp reads it
// at each camera update). An R2_COOP_2M* variable set for the run decides instead of the row (the
// row's description says so). Swap is next start because it moves both windows to the other
// display and makes the picture, player 2's band and the render target anew: that has not run
// mid-session yet.
static void coopTwoMonitorsRows() {
    settings::Settings& st = settings::get();
    static const bool startOn = coop2mPlayerAlone() == 3 || coopAsksVr2pOn();  // (Dec 10: with VR on, VR two-player's way)
    static const bool startSwap = st.coopTwoMonitorsSwap;
    static const int startDisplay = st.coopTwoMonitorsDisplay, startRes = st.coopTwoMonitorsRes;
    const int state = coop2m::sessionState();
    if (coop2m::displayCount() < 2 && state == 0) return;
    const auto envNote = [](const char* name) {
        static std::string t;
        const char* e = getenv(name);
        t = e && *e ? std::string(" ") + name + "=" + e + " is set for this run and decides instead of this row." : std::string();
        return t;
    };
    {
        static std::string help;
        help = std::string("EXPERIMENTAL. On: in two-player missions (co-op and versus) each player gets a whole display of "
                           "their own instead of half of the split screen - player 1 this window, player 2 a second "
                           "borderless window on another display. Menus, the ship select, the pause screen and movies show "
                           "on both, and this menu too. With VR on, player 1 plays in the headset (this window shows player 1's view) "
                           "and player 2 on the second display. With one display or the 48:9 aspect it stays off. ") +
               (state == 1   ? "Now: on. "
                : state == 2 ? "Now: resting - no second display; the split screen until one is plugged in. "
                             : "") +
               (st.coopTwoMonitors != startOn ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_COOP_2M");
        const char* text = "Two players: two monitors";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int cur = st.coopTwoMonitors ? 1 : 0;
        const char* shown = cur ? (startOn ? "ON" : "ON (NEXT START)") : (startOn ? "OFF (NEXT START)" : "OFF");
        const int next = choiceStep(cur, 2, selector(text, shown, cur > 0, cur < 1, sel), sel);
        if (next != cur) {
            st.coopTwoMonitors = next == 1;
            s_changed = true;
        }
    }
    if (!st.coopTwoMonitors && !startOn) return;
    {
        static std::string help;
        help = std::string("On: player 1 - and this menu - on the other display, player 2 on this one. ") +
               (st.coopTwoMonitorsSwap != startSwap ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_COOP_2M_SWAP");
        const char* text = "Swap the players' monitors";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int cur = st.coopTwoMonitorsSwap ? 1 : 0;
        const bool later = st.coopTwoMonitorsSwap != startSwap;
        const char* shown = cur ? (later ? "ON (NEXT START)" : "ON") : (later ? "OFF (NEXT START)" : "OFF");
        const int next = choiceStep(cur, 2, selector(text, shown, cur > 0, cur < 1, sel), sel);
        if (next != cur) {
            st.coopTwoMonitorsSwap = next == 1;
            s_changed = true;
        }
    }
    {
        int n = 0;
        SDL_DisplayID* ids = SDL_GetDisplays(&n);
        const int cur = std::clamp(st.coopTwoMonitorsDisplay, 0, 16);
        char shown[160];
        if (cur == 0) {
            snprintf(shown, sizeof shown, "AUTOMATIC");
        } else if (ids && cur <= n) {
            const char* name = SDL_GetDisplayName(ids[cur - 1]);
            snprintf(shown, sizeof shown, "DISPLAY %d: %s", cur, name ? name : "?");
        } else {
            snprintf(shown, sizeof shown, "DISPLAY %d (NOT CONNECTED)", cur);
        }
        SDL_free(ids);
        if (cur != startDisplay) strncat(shown, " (NEXT START)", sizeof shown - strlen(shown) - 1);
        static std::string help;
        help = std::string("The display player 2's window opens on. Automatic: the first display that is not the game "
                           "window's. A display that is the game window's own or not connected leaves it automatic. ") +
               (cur != startDisplay ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_COOP_2M_DISPLAY");
        const char* text = "Player 2's monitor";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int last = std::max(n, cur);  // (a display chosen earlier and now unplugged stays reachable)
        const int next = choiceStep(cur, last + 1, selector(text, shown, cur > 0, cur < last, sel), sel);
        if (next != cur) {
            st.coopTwoMonitorsDisplay = next;
            s_changed = true;
        }
    }
    {
        // the factor on the split screen's vertical field of view: 1.33 is one-player play's look
        static const int kFov[] = {100, 110, 120, 133, 145, 160};
        constexpr int nFov = int(std::size(kFov));
        int cur = 0;
        for (int i = 0; i < nFov; i++)
            if (std::abs(kFov[i] - st.coopTwoMonitorsFov) < std::abs(kFov[cur] - st.coopTwoMonitorsFov)) cur = i;
        char shown[64];
        snprintf(shown, sizeof shown, "%d%%%s", st.coopTwoMonitorsFov,
                 st.coopTwoMonitorsFov == 133 ? " (ONE-PLAYER LOOK)" : st.coopTwoMonitorsFov == 100 ? " (SPLIT SCREEN'S)" : "");
        static std::string help;
        help = std::string("How much each player sees, in percent of the split screen's own view. 133% looks like one-player "
                           "play (the default); 100% is the split screen's tighter, zoomed-in view. Applies at once.") +
               envNote("R2_COOP_2M_FOV");
        const char* text = "Field of view (both players)";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int next = choiceStep(cur, nFov, selector(text, shown, cur > 0, cur < nFov - 1, sel), sel);
        if (next != cur) {  // (a value typed into settings.ini between the steps snaps to the nearest one)
            st.coopTwoMonitorsFov = kFov[next];
            s_changed = true;
        }
    }
    {
        static const int kRes[] = {25, 50, 75, 100};
        constexpr int nRes = int(std::size(kRes));
        int cur = 0;
        for (int i = 0; i < nRes; i++)
            if (std::abs(kRes[i] - st.coopTwoMonitorsRes) < std::abs(kRes[cur] - st.coopTwoMonitorsRes)) cur = i;
        char shown[64];
        snprintf(shown, sizeof shown, "%d%%%s", st.coopTwoMonitorsRes, st.coopTwoMonitorsRes != startRes ? " (NEXT START)" : "");
        static std::string help;
        help = std::string("Player 2's picture in percent of their display's pixels, stretched to it. Lower is lighter on the "
                           "graphics card (and its memory) and softer to look at. ") +
               (st.coopTwoMonitorsRes != startRes ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_COOP_2M_RES");
        const char* text = "Player 2's resolution";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int next = choiceStep(cur, nRes, selector(text, shown, cur > 0, cur < nRes - 1, sel), sel);
        if (next != cur) {
            st.coopTwoMonitorsRes = kRes[next];
            s_changed = true;
        }
    }
}

void pageDisplay(settings::Settings& s) {
    if (discBrowserShown()) {
        pageBrowse(s);
        return;
    }
    if (discPageShown()) {
        pageDisc();
        return;
    }
    updateSection();
    heading("GAME");
    if (s_launcher) {
        if (buttonRow("Start game", discReady() ? "LAUNCH" : "CHOOSE THE DISC FIRST",
                      "Start Rogue Leader with these settings. The controller's START button does this from any page.",
                      kAmber)) {
            if (discReady()) {
                logf("menu", "launcher: start");
                s_launch = true;
            } else {
                discPageOpen();
            }
        }
    } else {
        if (confirmRow("Reset game", "RESET", "PRESS AGAIN: RESET", s_confirmReset,
                       "Start the game over from the boot screen, like the console's reset button. What the game saved to "
                       "its memory card and your save states are kept; a mission in progress is not.")) {
            logf("menu", "reset");
            resetGame();
        }
        if (confirmRow("Back to launcher", "RESTART", "PRESS AGAIN: RESTART", s_confirmLauncher,
                       "Start over in the launcher, where every setting can be changed before the game starts. The "
                       "memory card and your save states are kept; a mission in progress is not.")) {
            logf("menu", "back to launcher");
            resetGame(true);
        }
    }
    if (buttonRow("Game disc", discRowText().c_str(),
                  s_launcher ? "Your Rogue Leader disc image: where it is, or choose another."
                             : "Your Rogue Leader disc image: where it is, or choose another (from the next start).",
                  discReady() ? kText : kAmber))
        discPageOpen();
    if (toggleRow("Show launcher at start", s.launcher,
                  s_launcher ? "Off: from the next start Red Two goes straight into the game. The launcher comes back "
                               "with this switch in the in-game menu (F1 or the controller's Back)."
                             : "On: Red Two opens the launcher before the game starts. Off: straight into the game."))
        s_changed = true;
    {
        std::string help = std::string("At start, Red Two asks GitHub whether a newer version is out, and offers it at the top "
                                       "of this page. Off: it never asks. This is Red Two ") +
                           update::version() + ".";
        if (toggleRow("Check for updates", s.checkUpdates, help.c_str())) {
            s_changed = true;
            if (s.checkUpdates) update::check();
        }
    }
    if (confirmRow("Quit to desktop", "QUIT", "PRESS AGAIN: QUIT", s_confirmQuit,
                   "Close Red Two. What the game saved to its memory card and your save states are kept; a mission in "
                   "progress is not.")) {
        logf("menu", "quit to desktop");
        quitToDesktop();
    }
    heading("SCREEN");
    if (toggleRow("Fullscreen", s.fullscreen, "Also F11 or Alt+Enter.")) {
        vr2pBorderlessRelease();  // (VR two-player: the borderless start is the player's to change, as with F11)
        s_changed = s_display = true;
    }
    if (enumRow("Internal resolution", s.resolution, settings::resolutionName,
                "What the game renders at. Window size follows the window; 4K renders 2160 lines whatever the window size."))
        s_changed = s_display = true;
    {
        // MSAA: Aurora sets it up when it starts (WebGPU has 1 or 4 samples only)
        static const int startMsaa = s.msaa;  // (what this session runs with)
        const bool sel = rowBegin("Anti-aliasing", s.msaa != startMsaa
                                                       ? "Smooths the edges of 3D objects (4x MSAA). TAKES EFFECT AT THE NEXT START."
                                                       : "Smooths the edges of 3D objects (4x MSAA). Takes effect at the next start.");
        const int cur = s.msaa >= 4 ? 1 : 0;
        const char* text = cur ? (startMsaa >= 4 ? "4x MSAA" : "4x MSAA (NEXT START)") : (startMsaa >= 4 ? "OFF (NEXT START)" : "OFF");
        const int next = choiceStep(cur, 2, selector("msaa", text, cur > 0, cur < 1, sel), sel);
        if (next != cur) {
            s.msaa = next ? 4 : 1;
            s_changed = true;
        }
    }
    {
        static const int kLevels[] = {1, 2, 4, 8, 16};
        static const char* const kNames[] = {"OFF", "2x", "4x", "8x", "16x"};
        const bool sel = rowBegin("Anisotropic filtering",
                                  "Keeps textures sharp at steep angles (the ground ahead, the Death Star's surface). "
                                  "Off: only where the game asks for it.");
        int cur = 0;
        while (cur < 4 && kLevels[cur] < s.anisotropy) cur++;
        const int next = choiceStep(cur, 5, selector("aniso", kNames[cur], cur > 0, cur < 4, sel), sel);
        if (next != cur) {
            s.anisotropy = kLevels[next];
            s_changed = s_display = true;
        }
    }
    {
        // (playtest, Dec 6) shown narrowest to widest, Match window last; settings.ini keeps the enum's numbers
        using A = settings::Aspect;
        static constexpr A kOrder[] = {A::R4_3, A::R16_9, A::R16_10, A::R21_9, A::R48_9, A::Window};
        constexpr int n = int(std::size(kOrder));
        static_assert(n == settings::kAspectChoices, "every aspect choice in the menu order");
        const bool sel = rowBegin("Aspect ratio",
                                  s.aspect == A::R48_9
                                      ? "48:9. Fullscreen covers the displays in a row with this one, or one wide display "
                                        "(NVIDIA Surround, AMD Eyefinity)."
                                  : s.aspect == A::Window
                                      ? "Follows the window's shape, up to 52:9 (one wide display over three screens with bezel "
                                        "correction: NVIDIA Surround, AMD Eyefinity). A wider window gets bars at the sides."
                                      : "Widescreen widens the 3D view and fills the screen in cutscenes. At most 21:9 (48:9, or "
                                        "52:9 matching the window): a wider window gets bars at the sides.");
        int cur = 0;
        for (int i = 0; i < n; i++)
            if (kOrder[i] == s.aspect) cur = i;
        const int next = choiceStep(cur, n, selector("Aspect ratio", settings::aspectName(s.aspect), cur > 0, cur < n - 1, sel), sel);
        if (next != cur) {
            s.aspect = kOrder[next];
            s_changed = s_display = true;
        }
    }
    coopTwoMonitorsRows();  // (co-op on two monitors: shown with a second display)
    {
        // (coop_partner_cross: gfx/gx_bridge.cpp, the command cross; applies at once)
        static const char* const kShown[] = {"GREEN", "NORMAL", "HIDDEN"};
        const char* text = "Partner's command cross";
        const bool sel = rowBegin(text,
                                  "Co-op: when your partner gives a wingman command, their command cross (the D-pad cross) "
                                  "also shows in your picture. Green: tinted green there, so you can tell it is theirs. "
                                  "Normal: as the game draws it. Hidden: only in their own picture. Your own cross never "
                                  "changes. Two monitors, VR two-player and the split screen's other half.");
        const int cur = std::clamp(s.coopPartnerCross, 0, 2);
        const int next = choiceStep(cur, 3, selector(text, kShown[cur], cur > 0, cur < 2, sel), sel);
        if (next != cur) {
            s.coopPartnerCross = next;
            s_changed = true;
        }
    }
    if (toggleRow("HUD at screen edges", s.hudEdges, "Widescreen: the flight HUD sits at the edges of the screen."))
        s_changed = true;
    if (settings::kMissionTimerVerified &&  // (the USA release only: settings.h)
        toggleRow("Mission timer", s.missionTimer,
                  "A small timer in the top-left corner during a mission: the game's own mission clock, the completion "
                  "time on the results screen. It stops in pause and cutscenes as the game's does."))
        s_changed = true;
    if (toggleRow("Draw the whole wide view", s.wideCulling,
                  "Widescreen: the game draws everything in the wider view (off: objects at the sides of the screen "
                  "can be missing, as the game only draws what a 4:3 screen would show)."))
        s_changed = true;
    if (toggleRow("Hide glows behind objects", s.glowOcclusion,
                  "Engine glows and lights hide behind ships and walls. Turn off for speed on the Steam Deck and "
                  "some AMD cards: glows then show through what is in front of them."))
        s_changed = true;
    if (toggleRow("Fill menu backgrounds", s.tileMenus,
                  "Widescreen: the menus' panel backgrounds repeat into the sides of the screen."))
        s_changed = true;
    // (issues #19, #28; hle_DitherStage: only in releases whose hooks.txt has it). In a netplay session
    // both machines draw the host's choice, fixed at the handshake (the stage is written to the memory
    // both hash), so the row only shows it there, as the hangar rows on the Cheats page do.
    if (skyDitherHooked()) {
        const char* kSkyDitherHelp =
            "The game adds a dither pattern to the sky, made for the GameCube's 640x480. At higher "
            "resolutions and on wide screens it shows as a grid of dots or a checker. Off: a smooth sky. "
            "A change shows when the game next sets up the sky.";
        if (netplayActive())
            infoRow("Sky dither pattern", s.gameDither ? "ON (netplay: the host's)" : "OFF (netplay: the host's)",
                    kSkyDitherHelp, kDim);
        else if (toggleRow("Sky dither pattern", s.gameDither, kSkyDitherHelp))
            s_changed = true;
    }
    heading("PERFORMANCE");
    if (std::size(settings::kFpsChoices) > 1 &&
        fpsRow("Frame rate", s.fps, "Above 60 the game runs more frames per second at its normal speed."))
        s_changed = s_display = true;
    if (toggleRow("Show frame rate", s.showFps, "Frames per second in the top-left corner.")) s_changed = true;
    if (toggleRow("Prepare shaders at start", s.precompileShaders,
                  s_launcher ? "Before the game starts, compiles every shader it has used on this device (PREPARING "
                               "SHADERS). Off: the game starts at once and objects may pop in while their shaders compile."
                             : "Before the game starts, compiles every shader it has used on this device (PREPARING "
                               "SHADERS). Off: the game starts at once and objects may pop in while their shaders "
                               "compile. From the next start."))
        s_changed = true;
    if (toggleRow("Ubershaders", s.ubershaders,
                  "A shader seen for the first time is drawn with a generic one while it compiles: no pop-in, but more "
                  "GPU work."))
        s_changed = s_display = true;
    // Full CPU speed (SteamOS only) * Ported from Red Two (fdee314, MIT, Copyright (c) 2026 fhclimited)
    if (cpuspeed::available()) {
        const std::string help = "SteamOS keeps the CPU near its base clock unless a game asks for more, and the busiest "
                                 "missions then drop below 60 fps on a Steam Deck. On: the CPU at full speed while the game "
                                 "runs, as it was when the game quits. Uses more battery and runs warmer: turn off to save battery. Now: " +
                                 cpuspeed::statusText() + ".";
        if (toggleRow("Full CPU speed", s.fullCpuSpeed, help.c_str())) {
            cpuspeed::apply(s.fullCpuSpeed);
            s_changed = true;
        }
    }
}

const char* tatooineTimeLabel(settings::TatooineTime t) {
    switch (t) {
    case settings::TatooineTime::Morning: return "Morning";
    case settings::TatooineTime::Day: return "Day";
    case settings::TatooineTime::Evening: return "Evening";
    case settings::TatooineTime::Night: return "Night";
    default: return "Clock";
    }
}

void pageGameplay(settings::Settings& s) {
#if defined(R2_GAME_PAL)
    // The European discs read the language from the console's settings at boot (hw.cpp sramInit)
    heading("LANGUAGE");
    if (languageRow("Language", s.language,
                    s_launcher ? "The game's text: menus, briefings and subtitles. The voices are the disc's own: " R2_GAME_VOICES
                                 "."
                               : "The game's text: menus, briefings and subtitles. The voices are the disc's own: " R2_GAME_VOICES
                                 ". Takes effect at the next start."))
        s_changed = true;
#endif
    heading("LOADING");
    if (toggleRow("Fast loading", s.fastDisc,
                  "Disc reads at SSD speed instead of the GameCube drive's 3 MB/s: a mission loads 10-15 s sooner."))
        s_changed = true;
    // (hle_game_glre64.cpp timeOfDayFrame; the USA release only: settings::kTatooineTimeVerified)
    if (settings::kTatooineTimeVerified) {
        heading("TATOOINE TRAINING");
        if (enumRow("Time of day", s.tatooineTime, tatooineTimeLabel,
                    "Clock: as on the GameCube, from the clock (this PC's): morning 6-10, day 10-16, evening 16-20, "
                    "night 20-6. The others always fly it at that time. A change made during a mission applies "
                    "from the next time a mission loads."))
            s_changed = true;
    }
}

const char* speakersLabel(settings::Speakers sp) {
    switch (sp) {
    case settings::Speakers::Stereo: return "Stereo (Pro Logic II encoded)";
    case settings::Speakers::Folded: return "Stereo (surround folded in)";
    case settings::Speakers::Surround51: return "5.1 surround";
    case settings::Speakers::Surround71: return "7.1 surround";
    default: {
        const int n = audio::outputChannels();
        return n == 8 ? "Automatic (7.1)" : n == 6 ? "Automatic (5.1)" : "Automatic (stereo, surround folded in)";
    }
    }
}

void pageAudio(settings::Settings& s) {
    heading("VOLUME");
    if (percentRow("Master volume", s.volume,
                   "Everything the game plays. Music, effects and speech have their own levels in the game's pause "
                   "menu (Sound Settings)."))
        s_changed = true;
    heading("OUTPUT");
    if (enumRow("Speakers", s.speakers, speakersLabel,
                "Surround folded in: the rear sounds join the front speakers in phase (TV speakers, headphones). "
                "Pro Logic II encoded: as the GameCube put it out, for a receiver's decoder - without one the rear "
                "sounds (ambience) come out hollow and too loud. 5.1 and 7.1 play it on speakers of their own (the "
                "game's sound setting must be STEREO, not MONO).")) {
        s_changed = true;
        audio::setSpeakers(int(s.speakers));
    }
    if (toggleRow("Sound in background", s.backgroundAudio,
                  "Keep playing sound while another window has the focus. Off: silent until you come back."))
        s_changed = true;
}

void infoRow(const char* text, const std::string& value, const char* help, ImU32 col);  // (below)

// The value column moved right to fit the widest of `n` labels (the cheats' names are long),
// leaving room for an ON/OFF switch; on a narrow window the longest labels end in "..." instead.
void fitLabelColumn(int n, const char* (*label)(int)) {
    float widest = 0.f;
    for (int i = 0; i < n; i++) widest = std::max(widest, ImGui::CalcTextSize(gameText(label(i))).x);
    const float want = 20.f * s_ui + widest + 48.f * s_ui;
    const float room = ImGui::GetContentRegionAvail().x - 150.f * s_ui - 24.f * s_ui;
    s_valueX = std::max(s_valueX, std::min(want, room));
}

// a netplay session is on (netplay.cpp; a tree without netplay has none)
bool netplayActive() {
#if __has_include("../netplay.h")
    return netplay::active();
#else
    return false;
#endif
}

void pageCheats(settings::Settings& s) {
    // a little more air between the rows than the other pages: a long list of switches
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.f * s_ui, 16.f * s_ui));
    struct PopSpacing { ~PopSpacing() { ImGui::PopStyleVar(); } } popSpacing;
    if (unlocks::count() > 0) fitLabelColumn(unlocks::count(), unlocks::name);
    // any_craft (hle_game_glre64.cpp anyCraftFrame; the USA release only: settings::kAnyCraftVerified),
    // above the passcodes in the launcher and in the game alike.
    // In a netplay session both machines run the host's values, fixed at the handshake (the hangar
    // code latches them), so the rows only show them there: a change could not take effect.
    const bool netLocked = netplayActive();
    const char* kAnyCraftHelp =
        "Every craft the hangar has a bay for can be flown in any mission that lets you choose your craft, "
        "passcode craft included. A mission may not be completable in an unsuitable craft (no tow cable, "
        "bombs or room to land); missions with no hangar, or a fixed craft, stay as they are. Switched off in "
        "a hangar, the added craft stay until the next one. Experimental.";
    const char* kSameCraftHelp =
        "In a co-op hangar both players may choose the same craft (two X-wings, two Falcons): a craft "
        "one player has taken stays open to the other. Single-player hangars are not changed. "
        "Experimental.";
    if (settings::kAnyCraftVerified && netLocked) {
        infoRow("Any craft in the hangar", s.anyCraft ? "ON (netplay: the host's)" : "OFF (netplay: the host's)",
                kAnyCraftHelp, kDim);
        infoRow("Both players, same craft", s.sameCraft ? "ON (netplay: the host's)" : "OFF (netplay: the host's)",
                kSameCraftHelp, kDim);
    } else if (settings::kAnyCraftVerified) {
        if (toggleRow("Any craft in the hangar", s.anyCraft, kAnyCraftHelp)) s_changed = true;
        if (toggleRow("Both players, same craft", s.sameCraft, kSameCraftHelp)) s_changed = true;
    }
    if (s_launcher && unlocks::recorded(0) >= 0) {
        // before the game has started: the record in the settings, put into the game's save
        // when it loads (as if the codes had been entered in Options > Passcodes)
        for (int i = 0; i < unlocks::count(); i++) {
            if (const char* h = unlocks::section(i)) heading(h);
            bool v = unlocks::recorded(i) == 1;
            if (toggleRow(unlocks::name(i), v, unlocks::help(i))) {
                unlocks::record(i, v);
                s_changed = true;
            }
        }
        return;
    }
    if (s_launcher) {  // (the game loads its save at boot, over anything set now)
        heading("PASSCODES");
        infoRow("Passcode unlocks", "IN THE GAME",
                "The passcode unlocks live in the game's save, which it loads once it has started: switch them in the "
                "in-game menu (F1 or the controller's Back).", kDim);
        return;
    }
    // the game's own unlocks: kept in its save like codes entered in Options > Passcodes. Rebel
    // Strike's are one plain list in alphabetical order (no heading).
    for (int i = 0; i < unlocks::count(); i++) {
        if (const char* h = unlocks::section(i)) heading(h);
        bool v = unlocks::state(i) == 1;
        if (toggleRow(unlocks::name(i), v, unlocks::help(i))) unlocks::set(i, v);
    }
}

// --- achievements: RetroAchievements (achievements.cpp) ---------------------------------------
// A text value: A / Enter starts typing (a keyboard; Steam Deck's on-screen keyboard comes up
// with SDL's text input), Enter or the controller's A ends it, Esc or B cancels.
bool s_textEditing = false;
int s_textRow = -1, s_textSection = -1, s_textFrames = 0;
char s_textBuf[256] = {};

bool textRow(const char* text, std::string& value, bool password, const char* help) {
    const bool sel = rowBegin(text, help);
    const int idx = s_row - 1;
    const float w = 380.f * s_ui, h = ImGui::GetFrameHeight();
    const bool editing = s_textEditing && s_textRow == idx && s_textSection == s_section;
    ImGui::PushID(text);
    bool changed = false;
    if (editing) {
        ImGui::SetNextItemWidth(w);
        if (s_textFrames++ == 0) ImGui::SetKeyboardFocusHere();
        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll |
                                          (password ? ImGuiInputTextFlags_Password : 0);
        const bool enter = ImGui::InputText("##text", s_textBuf, sizeof s_textBuf, flags);
        const bool lost = s_textFrames > 2 && !ImGui::IsItemActive();
        if (enter || s_padPress[NavAccept]) {
            value = s_textBuf;
            changed = true;
            s_textEditing = false;
        } else if (lost || s_padPress[NavBack] || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            s_textEditing = false;
        }
        if (!s_textEditing) memset(s_textBuf, 0, sizeof s_textBuf);
    } else {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::InvisibleButton("##textbox", ImVec2(w, h));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        valueFrame(dl, p, ImVec2(p.x + w, p.y + h), sel, ImGui::IsItemHovered());
        std::string shown = value.empty() ? std::string(sel ? "PRESS A / ENTER TO TYPE" : "-")
                                          : password ? std::string(std::min<size_t>(value.size(), 24), '*') : value;
        // a long value (a path) shows its end: "...\Rogue Leader (USA).rvz"
        const float room = w - 28.f * s_ui;
        if (ImGui::CalcTextSize(shown.c_str()).x > room) {
            size_t cut = 0;
            while (cut < shown.size() && ImGui::CalcTextSize(("..." + shown.substr(cut)).c_str()).x > room)
                do cut++;
                while (cut < shown.size() && (u8(shown[cut]) & 0xC0) == 0x80);  // (whole UTF-8 characters)
            shown = "..." + shown.substr(cut);
        }
        const ImVec2 ts = ImGui::CalcTextSize(shown.c_str());
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + 14.f * s_ui, p.y + (h - ts.y) * 0.5f),
                    value.empty() ? kDim : (sel ? kGold : kText), shown.c_str());
        if (clicked || (sel && s_in.accept)) {
            s_textEditing = true;
            s_textRow = idx;
            s_textSection = s_section;
            s_textFrames = 0;
            snprintf(s_textBuf, sizeof s_textBuf, "%s", value.c_str());
        }
    }
    ImGui::PopID();
    return changed;
}

// a row that only shows something
void infoRow(const char* text, const std::string& value, const char* help, ImU32 col = kText) {
    const bool sel = rowBegin(text, help);
    ImGui::PushStyleColor(ImGuiCol_Text, sel ? vec(kGold) : vec(col));
    ImGui::TextUnformatted(gameText(value.c_str()));
    ImGui::PopStyleColor();
}

std::string s_raUser, s_raPassword;  // typed into the login rows (the password is never stored)
bool s_raUserInit = false;
std::string s_raNote;                // the menu's own message (Dolphin's login)
bool s_confirmLogout = false;
int s_raDolphin = -1;                // Dolphin has a login: -1 not looked yet

void pageAchievements(settings::Settings& s) {
    const ra::Status st = ra::status();
    heading("RETROACHIEVEMENTS");
    if (toggleRow("Achievements", s.achievements,
                  "Earn achievements from retroachievements.org as you play, with your account there. Softcore: save "
                  "states, cheats and the options stay allowed (hardcore is not offered).")) {
        s_changed = true;
        ra::setEnabled(s.achievements);
    }
    if (!st.loggedIn) {
        if (!s_raUserInit) {
            s_raUser = s.raUser;
            s_raUserInit = true;
        }
        textRow("Username", s_raUser, false, "Your retroachievements.org user name.");
        textRow("Password", s_raPassword, true,
                "Only sent to log in: Red Two keeps the login token the server answers with, never the password.");
        if (buttonRow("Log in", st.busy ? "LOGGING IN..." : "LOG IN",
                      "Log in to retroachievements.org with the name and password above.") &&
            !st.busy) {
            if (s_raUser.empty() || s_raPassword.empty()) {
                s_raNote = "Type your user name and password first.";
            } else {
                if (!s.achievements) {
                    s.achievements = true;
                    s_changed = true;
                }
                s_raNote.clear();
                ra::login(s_raUser, s_raPassword);
                s_raPassword.clear();
            }
        }
        if (s_raDolphin < 0) s_raDolphin = ra::dolphinLoginAvailable() ? 1 : 0;
        if (s_raDolphin == 1 && buttonRow("Dolphin's login", "IMPORT",
                                          "Dolphin is logged in to RetroAchievements on this computer: use the same "
                                          "account (its login token from RetroAchievements.ini).")) {
            ra::importDolphinLogin(s_raNote);
            s_changed = false;  // (saved by the import)
        }
    } else {
        char b[160];
        snprintf(b, sizeof b, "%s  (%u points)", st.user.c_str(), st.score);
        infoRow("Account", b, "The retroachievements.org account unlocks go to (softcore points).");
        if (confirmRow("Log out", "LOG OUT", "PRESS AGAIN: LOG OUT", s_confirmLogout,
                       "Forget this account's login on this computer."))
            ra::logout();
    }
    if (toggleRow("Notifications", s.raNotifications, "Pop-ups for unlocks, leaderboards and the game's start."))
        s_changed = true;
    if (toggleRow("Encore mode", s.raEncore,
                  "Achievements you already have can trigger (and pop up) again. Takes effect when the game's "
                  "achievements load: at the next start or login."))
        s_changed = true;
    const std::string note = !s_raNote.empty() ? s_raNote : st.message;
    if (!note.empty()) infoRow("Status", note, note.c_str(), kAmber);

    heading("THIS GAME");
    if (!st.enabled) {
        infoRow("Achievements", "Off", "Switch achievements on above.", kDim);
        return;
    }
    if (!st.gameLoaded) {
        infoRow("Achievements", st.busy ? "Loading..." : st.loggedIn ? "-" : "Log in to see them", nullptr, kDim);
        return;
    }
    char sum[160];
    snprintf(sum, sizeof sum, "%u of %u unlocked, %u of %u points", st.unlocked, st.total, st.points, st.pointsTotal);
    infoRow("Progress", sum, st.game.c_str());
    for (const ra::Achievement& a : ra::achievements()) {
        static std::string help;
        help = a.description;
        const bool sel = rowBegin(a.title.c_str(), help.c_str());
        const float h = ImGui::GetFrameHeight();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (void* tex = ra::image(a.badgeUrl))
            dl->AddImage(ImTextureID(uintptr_t(tex)), p, ImVec2(p.x + h, p.y + h), ImVec2(0, 0), ImVec2(1, 1),
                         a.unlocked ? IM_COL32_WHITE : IM_COL32(150, 150, 150, 200));
        ImGui::Dummy(ImVec2(h, h));
        ImGui::SameLine();
        char v[96];
        if (a.unlocked) snprintf(v, sizeof v, "UNLOCKED  -  %u POINTS", a.points);
        else if (!a.progress.empty()) snprintf(v, sizeof v, "%s  -  %u POINTS", a.progress.c_str(), a.points);
        else snprintf(v, sizeof v, "%u POINTS", a.points);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, a.unlocked ? vec(kGold) : sel ? vec(kText) : vec(kDim));
        ImGui::TextUnformatted(v);
        ImGui::PopStyleColor();
    }
}

// --- mods: texture packs, codes, importing from Dolphin -------------------------------------
mods::DolphinScan s_dolphin;       // what Dolphin has for this game (the last scan's findings)
bool s_dolphinHave = false;        // a scan has finished
bool s_dolphinStale = true;        // scan again when the page shows next (menu opened, import done)
std::future<mods::DolphinScan> s_dolphinJob;
bool s_confirmSave = false;        // the save import asks for a second press

// Scanning Dolphin reads its folders, its texture packs file by file (and Red Two's copy of
// them): 1.4 s for the user's 6 GB pack, and on the game thread the game showed no frame
// meanwhile whenever the menu opened on the MODS page. A thread of its own scans now; the page
// shows the last scan's findings, or "looking", until it is done.
void dolphinScanPoll() {
    if (s_dolphinJob.valid() && s_dolphinJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        s_dolphin = s_dolphinJob.get();
        s_dolphinHave = true;
    }
    if (s_dolphinStale && !s_dolphinJob.valid()) {
        s_dolphinStale = false;
        s_dolphinJob = std::async(std::launch::async, [] {
            const u64 t0 = tbNow();
            mods::DolphinScan s;
            try {
                s = mods::scanDolphin();
            } catch (const std::exception& e) {
                logf("menu", "Dolphin scan failed: %s", e.what());
            }
            logf("menu", "Dolphin scan: %.0f ms, %s, %zu saves, %zu texture packs, %zu codes", double(tbNow() - t0) * 1000.0 / double(kTbClock),
                 s.found ? "found" : "not found", s.saves.size(), s.packs.size(), s.codes.size());
            return s;
        });
    }
}
std::string s_modsStatus;          // the last import's outcome

std::string gigabytes(uint64_t b) {
    char t[32];
    // (binary units, as Explorer shows them)
    snprintf(t, sizeof t, b >= (1ull << 30) ? "%.1f GB" : "%.0f MB", b >= (1ull << 30) ? double(b) / double(1ull << 30) : double(b) / double(1ull << 20));
    return t;
}

// a folder in the system's file manager. Linux paths start with '/', so file:// + the path (it was
// "file:///" + "/home/...": four slashes); every byte but unreserved ones and separators is
// percent-encoded ("Red Two", non-ASCII names, '#', '%').
void openFolder(const std::string& dir) {
#ifdef _WIN32
    std::string url = "file:///";
#else
    std::string url = "file://";
#endif
    static const char kHex[] = "0123456789ABCDEF";
    for (const unsigned char c : dir) {
        if (c == '\\') url += '/';
        else if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || c == ':') url += char(c);
        else {
            url += '%';
            url += kHex[c >> 4];
            url += kHex[c & 15];
        }
    }
    if (!SDL_OpenURL(url.c_str())) logf("menu", "cannot open %s: %s", url.c_str(), SDL_GetError());
    else logf("menu", "opened %s", url.c_str());
}

// text shortened with "..." to fit `w` pixels in the current font
std::string fitText(const std::string& text, float w) {
    if (ImGui::CalcTextSize(text.c_str()).x <= w) return text;
    std::string t = text;
    while (!t.empty() && ImGui::CalcTextSize((t + "...").c_str()).x > w) {
        t.pop_back();
        while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80) t.pop_back();  // (whole UTF-8 characters)
        if (!t.empty() && static_cast<unsigned char>(t.back()) >= 0xC0) t.pop_back();
    }
    return t + "...";
}

// --- choosing a texture pack folder ----------------------------------------------------------
// The MODS page's folder browser: a pack can stay where it was unpacked (~/Downloads, an SD card)
// instead of going into Red Two's own folder. It is part of the menu, driven like every page: a
// system file dialog or file manager does not show in the Steam Deck's Game Mode.
// A opens a folder (or picks "Use this folder"), X / Backspace goes up, B / Esc goes back.
struct BrowseEntry {
    std::string name, path;
    bool pack = false;  // named GSWE64 / GSW, or holding such a folder
    // the disc browser's image files: Rogue Leader (USA) or not, and what it is / why not
    bool file = false, ok = false;
    std::string help;
};
// what the browser picks: a texture pack folder (MODS) or the game disc image (DISPLAY's disc page)
enum class BrowseMode { Textures, Disc };
BrowseMode s_browseMode = BrowseMode::Textures;
int s_browseSection = 0;                 // the page it is shown on (Mods / Display)
bool s_browsing = false;
std::string s_browseDir;                 // the folder shown
std::string s_browseParent;              // its parent ("" at a root)
std::vector<BrowseEntry> s_browseList;   // its folders
std::vector<BrowseEntry> s_browsePlaces; // home, Downloads, SD cards / drives
std::string s_browseNote;                // what choosing it loads
std::string s_browseError;               // why it could not be listed
int s_browseReturnRow = 0;               // the page's row to go back to
bool s_browseLeft = false;               // left this frame: the page's rows were the browser's

std::filesystem::path u8path(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
std::string u8str(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}
// without a trailing separator, but for a root ("/", "C:\")
std::filesystem::path tidyPath(const std::string& dir) {
    std::filesystem::path p = u8path(dir).lexically_normal();
    if (!p.has_filename() && p != p.root_path()) p = p.parent_path();
    return p;
}

std::vector<BrowseEntry> browsePlaces() {
    namespace fs = std::filesystem;
    std::vector<BrowseEntry> out;
    std::vector<std::string> seen;  // canonical paths (an SD card can be reached through a link too)
    const auto add = [&](const std::string& name, const char* dir) {
        std::error_code ec;
        if (!dir || !*dir || !fs::is_directory(u8path(dir), ec)) return;
        const fs::path p = tidyPath(dir);
        const std::string key = u8str(fs::weakly_canonical(p, ec));
        for (const auto& s : seen)
            if (s == key) return;
        seen.push_back(key);
        out.push_back({name, u8str(p), false});
    };
    add("Home", SDL_GetUserFolder(SDL_FOLDER_HOME));
    add("Downloads", SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS));
    add("Desktop", SDL_GetUserFolder(SDL_FOLDER_DESKTOP));
#ifdef _WIN32
    for (char d = 'C'; d <= 'Z'; d++) {
        const char root[4] = {d, ':', '\\', 0};
        add(std::string("Drive ") + d + ":", root);
    }
#else
    // SD cards and USB drives: SteamOS (udisks) mounts them in /run/media/<user>/<label>
    const char* user = getenv("USER");
    for (const std::string base : {std::string("/run/media/") + (user ? user : ""), std::string("/run/media")}) {
        std::error_code ec;
        for (fs::directory_iterator it(u8path(base), fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            const std::string name = u8str(it->path().filename());
            if (!it->is_directory(e2) || name == "root" || (user && name == user)) continue;  // (users' mount folders)
            add("SD card / drive: " + name, u8str(it->path()).c_str());
        }
    }
#endif
    add("Red Two's folder", mods::userDir().c_str());
    return out;
}

void browseOpen(const std::string& dir) {
    namespace fs = std::filesystem;
    const fs::path p = tidyPath(dir);
    s_browseDir = u8str(p);
    s_browseParent = p.has_relative_path() ? u8str(p.parent_path()) : std::string();
    s_browseList.clear();
    s_browseError.clear();
    std::error_code ec;
    for (fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code e2;
        const std::string name = u8str(it->path().filename());
        if (name.empty() || name[0] == '.') continue;  // hidden
        const std::string path = u8str(it->path());
        if (!it->is_directory(e2)) {  // (links to folders count)
            // the disc browser: image files, each looked at (its header: which game it is)
            if (s_browseMode != BrowseMode::Disc || !it->is_regular_file(e2)) continue;
            std::string ext = u8str(it->path().extension());
            for (auto& ch : ext) ch = char(tolower(static_cast<unsigned char>(ch)));
            if (ext != ".iso" && ext != ".gcm" && ext != ".ciso" && ext != ".rvz" && ext != ".wia") continue;
            BrowseEntry e{name, path};
            e.file = true;
            std::string what;
            const std::string problem = discProblem(path, &what);
            e.ok = problem.empty();
            e.help = e.ok ? what : problem;
            s_browseList.push_back(std::move(e));
            continue;
        }
        if (s_browseMode == BrowseMode::Disc) {
            s_browseList.push_back({name, path});
            continue;
        }
        const auto kind = mods::textureFolderKind(path);
        s_browseList.push_back({name, path, kind == mods::FolderKind::Pack || kind == mods::FolderKind::HoldsPack});
    }
    if (ec) s_browseError = "Cannot read this folder: " + ec.message();
    // (disc images first: Rogue Leader before the rest)
    std::sort(s_browseList.begin(), s_browseList.end(), [](const BrowseEntry& a, const BrowseEntry& b) {
        if (a.file != b.file) return a.file;
        if (a.ok != b.ok) return a.ok;
        return SDL_strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    s_rowSel[s_browseSection] = 0;
    s_scrollToSel = true;
    if (s_browseMode == BrowseMode::Disc) return;
    std::string pack;
    switch (mods::textureFolderKind(s_browseDir, &pack)) {
    case mods::FolderKind::Pack: s_browseNote = "This is a texture pack folder: its textures load."; break;
    case mods::FolderKind::HoldsPack: s_browseNote = "Holds a texture pack: " + pack + " loads."; break;
    default:
        s_browseNote = std::string("No ") + game::kGame.id + " folder here: open your pack's folder, or use this one only if the pack's files are "
                       "inside it.";
        break;
    }
}

// the browser on a page (the folder given, else Downloads, else home)
void browseBegin(BrowseMode mode, int section, std::string start) {
    std::error_code ec;
    s_browseMode = mode;
    s_browseSection = section;
    s_browseReturnRow = s_rowSel[section];
    s_browsePlaces = browsePlaces();
    if (start.empty() || !std::filesystem::is_directory(u8path(start), ec)) {
        const char* dl = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
        const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME);
        start = dl && std::filesystem::is_directory(u8path(dl), ec) ? dl : home ? home : "/";
    }
    s_browsing = true;
    browseOpen(start);
}

void browseStart(const settings::Settings& s) { browseBegin(BrowseMode::Textures, Mods, s.texturesFolder); }

void browseClose() {
    if (!s_browsing) return;
    s_browsing = false;
    s_browseLeft = true;
    s_rowSel[s_browseSection] = s_browseReturnRow;
    s_scrollToSel = true;
}

// a full-width row: a name (shortened to fit) and a tag at the right; true when picked
bool folderRow(const char* text, const char* tag, const char* help, ImU32 tagCol = kText, bool literalHelp = false) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float rowW = ImGui::GetContentRegionAvail().x, h = ImGui::GetFrameHeight();
    const bool sel = rowBegin("", help, literalHelp);
    ImGui::SetCursorScreenPos(p);
    ImGui::PushID(text);
    const bool clicked = ImGui::InvisibleButton("##folder", ImVec2(rowW, h));
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float tagW = ImGui::CalcTextSize(tag).x, pad = 20.f * s_ui;
    const float ty = p.y + (h - ImGui::GetFontSize()) * 0.5f;
    const std::string label = fitText(text, rowW - tagW - 3.f * pad);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + pad, ty), sel ? kGold : kText, label.c_str());
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + rowW - tagW - pad, ty), sel ? kGold : tagCol, tag);
    return clicked || (sel && s_in.accept);
}

void browseChoose(settings::Settings& s) {
    s.texturesFolder = s_browseDir;
    s.customTextures = true;  // (a folder chosen: textures wanted)
    s_changed = true;
    browseClose();
    mods::setTexturesEnabled(true);  // (loads Red Two's folder and the chosen one again)
    size_t n = 0;
    for (const auto& p : mods::loadedPacks()) n += p.chosen ? p.textures : 0;
    s_modsStatus = n ? std::to_string(n) + " replacement textures loaded from " + s.texturesFolder
                     : "No replacement textures found in " + s.texturesFolder + ".";
    logf("menu", "texture folder chosen: %s (%zu textures)", s.texturesFolder.c_str(), n);
}

// --- the game disc (DISPLAY: the launcher's first page) ------------------------------------
// The disc image the game boots from: --disc, else the one chosen here before (setting
// disc_path), else one found next to the program or in the user folder (main.cpp). With none (or
// one that is not Rogue Leader, USA, revision 0) the launcher opens on the disc page and the game
// cannot start until one is chosen: a path typed or pasted, the system's file dialog, or the
// browser (folders and disc images; it works with a controller and in the Steam Deck's Game
// Mode, where no system dialog shows). In game a new choice applies from the next start.
std::string s_discPath;     // the disc in use (the launcher: the one the game will start with)
std::string s_discWhat;     // what it is (discProblem)
std::string s_discProblem;  // why s_discPath cannot be used ("" if it can)
std::string s_discNote;     // why the launcher asks (main.cpp: a chosen disc that went away, ...)
std::string s_discError;    // the last choice that was refused, and why
std::string s_discEdit;     // the path row's text
bool s_discPage = false;    // the disc page instead of DISPLAY's rows
bool s_discChanged = false; // chosen in game: for the next start
int s_discReturnRow = 0;

bool discReady() { return !s_discPath.empty() && s_discProblem.empty(); }

void discPageOpen() {
    if (s_discPage) return;
    s_discReturnRow = s_rowSel[Display];
    s_discPage = true;
    s_discError.clear();
    s_discEdit = s_discPath;
    s_rowSel[Display] = 0;
    s_scrollToSel = true;
    s_section = Display;
}

void discPageClose() {
    s_discPage = false;
    s_browseLeft = true;  // (DISPLAY's own rows again next frame)
    s_rowSel[Display] = s_discReturnRow;
    s_scrollToSel = true;
}

// a path the player chose: kept when it is the disc (and remembered for the next starts)
bool discChoose(const std::string& path) {
    std::string what;
    std::string p = path;
    while (!p.empty() && (p.back() == ' ' || p.back() == '"')) p.pop_back();  // (a pasted "quoted path")
    while (!p.empty() && (p.front() == ' ' || p.front() == '"')) p.erase(p.begin());
    const std::string problem = discProblem(p, &what);
    if (!problem.empty()) {
        s_discError = p + ": " + problem;
        logf("menu", "disc refused: %s", s_discError.c_str());
        return false;
    }
    s_discError.clear();
    const bool changed = p != s_discPath;
    s_discPath = p;
    s_discWhat = what;
    s_discProblem.clear();
    s_discNote.clear();
    s_discEdit = p;
    settings::get().discPath = p;
    settings::save();
    if (changed && !s_launcher) s_discChanged = true;
    logf("menu", "disc chosen: %s (%s)", p.c_str(), what.c_str());
    if (s_launcher) s_rowSel[Display] = 0;  // (Start game, at the top of the disc page)
    return true;
}

// the system's file dialog (SDL_ShowOpenFileDialog: Windows' own, a desktop portal on Linux):
// its answer comes on another thread
std::mutex s_dialogMutex;
bool s_dialogOpen = false, s_dialogDone = false, s_dialogFailed = false;
std::string s_dialogFile, s_dialogErrorText;

void discDialogOpen() {
    if (s_dialogOpen) return;
    static const SDL_DialogFileFilter filters[] = {{"GameCube disc images (.iso, .gcm, .ciso, .rvz, .wia)", "iso;gcm;ciso;rvz;wia"},
                                                   {"All files", "*"}};
    std::string start;
    if (!s_discPath.empty()) start = u8str(u8path(s_discPath).parent_path());
    if (start.empty()) {
        const char* dl = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
        start = dl ? dl : "";
    }
    s_dialogOpen = true;
    logf("menu", "disc: file dialog");
    SDL_ShowOpenFileDialog(
        [](void*, const char* const* files, int) {
            std::lock_guard lk(s_dialogMutex);
            s_dialogDone = true;
            s_dialogFailed = files == nullptr;
            if (!files) s_dialogErrorText = SDL_GetError();
            else s_dialogFile = files[0] ? files[0] : "";
        },
        nullptr, aurora_get_window(), filters, 2, start.empty() ? nullptr : start.c_str(), false);
}

void discDialogPoll() {
    std::string file;
    {
        std::lock_guard lk(s_dialogMutex);
        if (!s_dialogDone) return;
        s_dialogDone = s_dialogOpen = false;
        if (s_dialogFailed) {
            s_discError = "No file dialog here (" + s_dialogErrorText + "): use Find it below.";
            logf("menu", "disc: file dialog failed: %s", s_dialogErrorText.c_str());
            return;
        }
        file = s_dialogFile;
    }
    if (!file.empty()) discChoose(file);  // (empty: canceled)
}

// a disc drawn next to the status: gold when ready
void drawDiscIcon(ImDrawList* dl, ImVec2 c, float r, bool ready) {
    const ImU32 col = ready ? kGold : alpha(kDim, 160);
    dl->AddCircleFilled(c, r, ready ? IM_COL32(40, 34, 18, 255) : IM_COL32(20, 26, 40, 255), 48);
    for (int i = 1; i <= 3; i++) dl->AddCircle(c, r * (0.45f + 0.17f * float(i)), alpha(col, 40 + 25 * i), 48, 1.f);
    dl->PathArcTo(c, r * 0.82f, -2.4f, -1.3f, 16);
    dl->PathStroke(alpha(kText, ready ? 120 : 50), 0, 3.f * s_ui);  // (a highlight)
    dl->AddCircle(c, r, col, 48, 2.f * s_ui);
    dl->AddCircleFilled(c, r * 0.18f, IM_COL32(8, 12, 22, 255), 24);
    dl->AddCircle(c, r * 0.3f, alpha(col, 160), 24, 1.5f * s_ui);
}

void pageDisc() {
    discDialogPoll();
    const bool ready = discReady();
    heading("GAME DISC");
    // the status: a disc, READY / what is wrong, what it is and where
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x, h = 118.f * s_ui, r = 42.f * s_ui;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(10, 18, 34, 200), 6.f * s_ui);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), alpha(ready ? kGold : kAmber, ready ? 110 : 70), 6.f * s_ui, 0, 1.f);
        drawDiscIcon(dl, ImVec2(p.x + 20.f * s_ui + r, p.y + h * 0.5f), r, ready);
        const float tx = p.x + 40.f * s_ui + 2.f * r, tw = w - (tx - p.x) - 16.f * s_ui;
        const char* title = ready ? "READY" : s_discPath.empty() ? "NO DISC IMAGE YET" : "THIS IS NOT THE DISC";
        drawText(dl, s_fontBig ? s_fontBig : s_font, 30.f * s_ui, ImVec2(tx, p.y + 14.f * s_ui), ready ? kGold : kAmber,
                 title, 3.f * s_ui);
        const std::string line1 = ready ? s_discWhat
                                  : s_discPath.empty() ? std::string(gameText("Choose your Rogue Leader disc image below."))
                                                       : s_discProblem;
        const float px1 = ImGui::GetFontSize() * 0.8f, px2 = ImGui::GetFontSize() * 0.7f;
        dl->AddText(ImGui::GetFont(), px1, ImVec2(tx, p.y + 56.f * s_ui), kText,
                    fitText(line1.c_str(), tw * ImGui::GetFontSize() / px1).c_str());
        dl->AddText(ImGui::GetFont(), px2, ImVec2(tx, p.y + 84.f * s_ui), kDim,
                    fitText(s_discPath.c_str(), tw * ImGui::GetFontSize() / px2).c_str());
        ImGui::Dummy(ImVec2(w, h + 6.f * s_ui));
    }
    const std::string message = !s_discError.empty() ? s_discError
                                : s_discChanged     ? std::string(gameText("Red Two starts with this disc from the next start "
                                                                           "(Back to launcher restarts now)."))
                                                    : s_discNote;
    if (!message.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, vec(!s_discError.empty() ? kAmber : kHolo));
        ImGui::TextWrapped("%s", message.c_str());
        ImGui::PopStyleColor();
    }
    if (s_launcher && ready &&
        buttonRow("Start game", "LAUNCH", "Start Rogue Leader with this disc. The controller's START button does this "
                                          "from any page.", kAmber)) {
        logf("menu", "launcher: start (disc page)");
        s_launch = true;
    }
    if (textRow("Path", s_discEdit, false,
                "Type or paste the full path of your disc image (Ctrl+V), then Enter. Quotes around it are fine."))
        discChoose(s_discEdit);
    if (buttonRow("Choose the file", s_dialogOpen ? "OPEN..." : "BROWSE",
                  "Pick the image in your system's file dialog. On a Steam Deck in Game Mode use Find it below."))
        discDialogOpen();
    if (buttonRow("Find it", "OPEN", "Look through your folders here, with the controller or the keyboard: Rogue Leader "
                                     "images are marked."))
        browseBegin(BrowseMode::Disc, Display, s_discPath.empty() ? std::string() : u8str(u8path(s_discPath).parent_path()));
    if ((!s_launcher || ready) &&
        buttonRow(s_launcher ? "Other settings" : "Back", "DONE", "Back to the rest of this page (B / Esc too)."))
        discPageClose();
    ImGui::Dummy(ImVec2(0, 8.f * s_ui));
    ImGui::PushStyleColor(ImGuiCol_Text, vec(kDim));
    ImGui::TextWrapped("%s", gameText("Red Two plays from your own disc image of Star Wars: Rogue Squadron II - Rogue Leader for the "
                                      "GameCube (USA, GSWE64, revision 0): an .iso, .gcm, .ciso, .rvz or .wia file, as Dolphin uses them. "
                                      "Choose it once; Red Two remembers where it is."));
    ImGui::PopStyleColor();
}

bool discPageShown() { return s_discPage; }
bool discBrowserShown() { return s_browsing && s_browseMode == BrowseMode::Disc; }

// the GAME row's value: the image's file name (or what is wrong)
std::string discRowText() {
    if (s_discPath.empty()) return "CHOOSE";
    if (!s_discProblem.empty()) return "NOT USABLE: CHOOSE";
    const std::string name = u8str(u8path(s_discPath).filename());
    return fitText(name, 330.f * s_ui);
}

// main.cpp (through gx_bridge.cpp): the disc the game starts with, and why the launcher asks for one
void discSet(const std::string& path, const std::string& note) {
    s_discPath = path;
    s_discNote = note;
    s_discWhat.clear();
    s_discProblem = path.empty() ? std::string() : discProblem(path, &s_discWhat);
    s_discEdit = path;
}

// B / Esc inside the menu: out of the folder browser, then off the disc page (true: handled)
bool menuStepBack() {
    if (s_browsing) {
        browseClose();
        return true;
    }
    if (s_discPage && (!s_launcher || discReady())) {
        discPageClose();
        return true;
    }
    return false;
}

void pageBrowse(settings::Settings& s) {
    const bool disc = s_browseMode == BrowseMode::Disc;
    heading(disc ? "FIND YOUR DISC IMAGE" : "CHOOSE A TEXTURE PACK FOLDER");
    ImGui::PushStyleColor(ImGuiCol_Text, vec(kHolo));
    ImGui::TextWrapped("%s", s_browseDir.c_str());
    ImGui::PopStyleColor();
    std::string go;  // (opened after the rows: they read the list)
    if (!disc && folderRow("Use this folder", "SELECT", s_browseNote.c_str(), kAmber)) {
        browseChoose(s);
        return;
    }
    if (!s_browseParent.empty() && folderRow(".. (parent folder)", "UP", "Back up one folder (X / Backspace too).")) go = s_browseParent;
    size_t images = 0;
    for (const BrowseEntry& e : s_browseList) images += e.file;
    if (disc) {
        heading("DISC IMAGES");
        if (!images) ImGui::TextDisabled("No .iso, .gcm, .ciso, .rvz or .wia files here.");
        if (!s_discError.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, vec(kAmber));
            ImGui::TextWrapped("%s", s_discError.c_str());
            ImGui::PopStyleColor();
        }
    }
    for (size_t i = 0; i < s_browseList.size(); i++) {
        const BrowseEntry& e = s_browseList[i];
        if (!e.file) continue;
        ImGui::PushID(int(i));
        // (the help is discProblem's sentence or the disc's own name: renaming Rogue Leader in it
        // would turn the Rogue Leader warning into nonsense)
        static const std::string okTag = [] {  // the game's name in capitals ("REBEL STRIKE")
            std::string t = game::kGame.title;
            for (auto& ch : t) ch = char(toupper(static_cast<unsigned char>(ch)));
            return t;
        }();
        const bool picked =
            folderRow(e.name.c_str(), e.ok ? okTag.c_str() : "NOT THIS ONE", e.help.c_str(), e.ok ? kAmber : kDim, true);
        ImGui::PopID();
        if (picked && discChoose(e.path)) {
            browseClose();
            return;
        }
    }
    heading("FOLDERS");
    if (s_browseList.size() == images)
        ImGui::TextDisabled("%s", s_browseError.empty() ? "No folders here." : s_browseError.c_str());
    for (size_t i = 0; i < s_browseList.size(); i++) {
        const BrowseEntry& e = s_browseList[i];
        if (e.file) continue;
        ImGui::PushID(int(i));
        if (folderRow(e.name.c_str(), e.pack ? "TEXTURE PACK" : "OPEN",
                      e.pack ? "A Rogue Leader texture pack (GSWE64): open it, then Use this folder." : "Open this folder.",
                      e.pack ? kAmber : kDim))
            go = e.path;
        ImGui::PopID();
    }
    heading("PLACES");
    for (size_t i = 0; i < s_browsePlaces.size(); i++) {
        const BrowseEntry& e = s_browsePlaces[i];
        ImGui::PushID(int(1000 + i));
        if (folderRow(e.name.c_str(), "GO", e.path.c_str(), kDim)) go = e.path;
        ImGui::PopID();
    }
    if (s_in.clear && !s_browseParent.empty()) go = s_browseParent;
    if (!go.empty()) browseOpen(go);
}

// a texture pack copy finished (the menu may be closed by then): load what it brought
void modsPoll() {
    mods::CopyProgress& copy = mods::packCopy();
    if (!copy.done.exchange(false)) return;
    s_modsStatus = copy.message;
    if (!copy.failed) mods::reloadTextures();
    s_dolphinStale = true;  // (now up to date)
}

void pageMods(settings::Settings& s) {
    dolphinScanPoll();
    modsPoll();
    if (s_browsing && s_browseMode == BrowseMode::Textures) {
        pageBrowse(s);
        return;
    }
    const mods::CopyProgress& copy = mods::packCopy();
    // the last import's / folder choice's outcome (also when Dolphin is not there: the page ends early then)
    const auto status = [] {
        if (s_modsStatus.empty()) return;
        ImGui::Dummy(ImVec2(0, 4.f * s_ui));
        ImGui::PushStyleColor(ImGuiCol_Text, vec(kHolo));
        ImGui::TextWrapped("%s", s_modsStatus.c_str());
        ImGui::PopStyleColor();
    };

    heading("TEXTURE PACKS");
    {
        const auto& packs = mods::loadedPacks();
        std::string help;
        if (!s.customTextures)
            help = "Replacement textures in Dolphin's format: from Red Two's textures folder and the texture pack folder below.";
        else if (packs.empty()) help = "No texture pack loaded: choose your pack's folder below (Texture pack folder).";
        else help = std::to_string(mods::loadedTextureCount()) + " replacement textures loaded (Dolphin's format).";
        if (s.customTextures && !packs.empty())
            help += mods::texturesHidden() ? " HIDDEN by the texture pack hotkey: press it again to show them."
                                           : " The texture pack hotkey (" + hotkeys::label(settings::HkToggleTextures, true) + " / " +
                                                 hotkeys::label(settings::HkToggleTextures, false) +
                                                 ", Controls page) hides and shows them.";
        if (toggleRow("Custom textures", s.customTextures, help.c_str())) {
            s_changed = true;
            mods::setTexturesEnabled(s.customTextures);
        }
    }
    if (toggleRow("Prefetch textures", s.prefetchTextures,
                  s_launcher ? "Loads the texture packs into memory before the game starts (up to half the RAM, as "
                               "Dolphin): textures appear sharp the first time."
                             : "Loads the texture packs into memory before the game starts (up to half the RAM, as "
                               "Dolphin): textures appear sharp the first time. Takes effect at the next start.")) {
        s_changed = true;
        if (s_launcher) mods::reloadTextures();  // (the game has not started: this start gets it)
    }
    {  // a pack wherever it was unpacked
        const int row = s_row;
        std::string caption = "CHOOSE", help;
        if (s.texturesFolder.empty()) {
            help = "Pick the folder of a texture pack you downloaded, e.g. in Downloads: the one holding GSWE64, or "
                   "GSWE64 itself. No need to copy it anywhere.";
        } else {
            caption = fitText(tidyPath(s.texturesFolder).filename().empty() ? s.texturesFolder
                                                                             : u8str(tidyPath(s.texturesFolder).filename()),
                              360.f * s_ui);
            size_t n = 0;
            for (const auto& p : mods::loadedPacks()) n += p.chosen ? p.textures : 0;
            std::error_code ec;
            const bool there = std::filesystem::is_directory(u8path(s.texturesFolder), ec);
            help = s.texturesFolder + (!there ? ": NOT FOUND." : !s.customTextures ? "" : ": " + std::to_string(n) + " textures.") +
                   (s_usingPad ? " A: choose another, X: stop using it." : " Enter: choose another, Delete: stop using it.");
        }
        if (buttonRow("Texture pack folder", caption.c_str(), help.c_str(), s.texturesFolder.empty() ? kText : kAmber)) {
            browseStart(s);
            return;
        }
        if (s_rowSel[s_section] == row && s_in.clear && !s.texturesFolder.empty()) {
            logf("menu", "texture folder forgotten: %s", s.texturesFolder.c_str());
            s.texturesFolder.clear();
            s_changed = true;
            s_modsStatus.clear();
            mods::reloadTextures();
        }
    }
    if (buttonRow("Red Two's textures folder", "OPEN",
                  "Opens Red Two's own textures folder in the file manager (packs go in a GSWE64 folder inside, as in "
                  "Dolphin). Not shown in the Steam Deck's Game Mode: use Texture pack folder there.")) {
        const std::string dir = mods::texturesDir();  // (one string: begin and end of the same one)
        std::error_code ec;
        std::filesystem::create_directories(u8path(dir), ec);
        if (ec) logf("menu", "cannot create %s: %s", dir.c_str(), ec.message().c_str());
        openFolder(dir);
    }

    heading("CODES");
    const auto list = mods::codesSnapshot();
    if (list.empty())
        ImGui::TextDisabled("None yet: import Dolphin's below, or add Gecko / Action Replay codes to codes.ini.");
    for (size_t i = 0; i < list.size(); i++) {
        const mods::Code& c = list[i];
        ImGui::PushID(int(i));
        static const char* kinds[] = {"Gecko code", "Action Replay code", "Patch"};
        std::string help = std::string(kinds[int(c.kind)]) + (c.creator.empty() ? "" : " by " + c.creator) +
                           (c.notes.empty() ? "." : ": " + c.notes);
        if (c.supported) {
            bool v = c.enabled;
            if (toggleRow(c.name.c_str(), v, help.c_str())) mods::setCodeEnabled(i, v);
        } else {
            buttonRow(c.name.c_str(), "NOT SUPPORTED", c.why.c_str(), kDim);
        }
        ImGui::PopID();
    }

    heading("IMPORT FROM DOLPHIN");
    if (!s_dolphinHave) {
        ImGui::TextDisabled("Looking for Dolphin...");
        status();
        return;
    }
    if (!s_dolphin.found) {
        ImGui::TextDisabled("Dolphin was not found on this PC.");
        status();
        return;
    }
    {  // save
        const bool have = !s_dolphin.saves.empty();
        std::string help = "No Rogue Leader save in Dolphin's memory cards.";
        if (have) {
            const mods::DolphinSave& sv = s_dolphin.saves.front();
            help = "Saved " + sv.when + " in " + sv.where + ". Replaces Red Two's save (old card kept in saves\\backup), restarts.";
        }
        const int row = s_row;
        const bool pressed = buttonRow("Save data", !have ? "NONE FOUND" : s_confirmSave ? "PRESS AGAIN: REPLACE" : "IMPORT",
                                       help.c_str(), have ? (s_confirmSave ? kAmber : kText) : kDim);
        if (s_rowSel[s_section] != row) s_confirmSave = false;
        if (pressed && have) {
            if (!s_confirmSave) {
                s_confirmSave = true;
            } else {
                s_confirmSave = false;
                std::string msg;
                if (mods::importSave(s_dolphin.saves.front(), msg)) {
                    restartGame(s_launcher);  // (returns only if it could not start the new instance)
                    msg += " Restart Red Two to play with it.";
                }
                s_modsStatus = msg;
            }
        }
    }
    {  // texture packs
        const bool have = !s_dolphin.packs.empty();
        size_t files = 0;
        uint64_t bytes = 0;
        for (const auto& p : s_dolphin.packs) files += p.files, bytes += p.bytes;
        bool imported = have;
        for (const auto& p : s_dolphin.packs) imported &= p.imported;
        std::string caption = !have ? "NONE FOUND" : imported ? "UP TO DATE" : "IMPORT";
        if (copy.running) {
            const uint64_t t = copy.bytesTotal, d = copy.bytesDone;
            caption = "COPYING " + std::to_string(t ? int(d * 100 / t) : 0) + "%";
        }
        std::string help = "No Rogue Leader texture pack in Dolphin's Load\\Textures folder.";
        if (have)
            help = std::to_string(files) + " files (" + gigabytes(bytes) + ")" + (imported ? ", already copied from " : ", copied from ") +
                   s_dolphin.packs.front().path;
        if (buttonRow("Texture pack", caption.c_str(), help.c_str(), have ? (copy.running ? kAmber : kText) : kDim) && have &&
            !copy.running) {
            s_modsStatus.clear();
            mods::startPackImport(s_dolphin.packs);
        }
    }
    {  // codes
        const bool have = !s_dolphin.codes.empty();
        size_t on = 0;
        for (const auto& c : s_dolphin.codes) on += c.enabled;
        const size_t n = s_dolphin.codes.size();
        const std::string help = have ? std::to_string(n) + (n == 1 ? " code" : " codes") + " for this game in Dolphin (" +
                                            std::to_string(on) + " enabled there), kept on or off as they are there."
                                      : "Dolphin has no codes for Rogue Leader.";
        if (buttonRow("Codes", have ? "IMPORT" : "NONE FOUND", help.c_str(), have ? kText : kDim) && have) {
            std::string msg;
            mods::importCodes(s_dolphin, msg);
            s_modsStatus = msg;
        }
    }
    status();
}

// VR two-player (docs/VR_TWO_PLAYER_DESIGN.md, stage 6): the mode's rows on the VR part of the page,
// shown only with VR on. The mode itself, player 2's window and display and the picture's resolution
// are decided once at start (gx_bridge.cpp vr2pAtlas, vr2pBorderless, vr2pPlaceWindow,
// vr2pWindowPixels): a change is saved and marked NEXT START, and this session keeps running as it
// started - never half of the mode. Player 2's field of view applies at once (hle_game_glre64.cpp
// reads it at each camera update). An R2_VR_2P* variable set for the run decides instead of the row
// (the row's description says so).
void vrTwoPlayerRows() {
    settings::Settings& st = settings::get();
    // (what this session started with: the first draw of the menu comes after the start's decisions)
    static const bool startOn = vr2pAtlasOn();
    static const bool startWindowed = st.vrTwoPlayerWindowed;
    static const int startDisplay = st.vrTwoPlayerDisplay, startRes = st.vrTwoPlayerRes;
    const auto envNote = [](const char* name) {
        static std::string t;
        const char* e = getenv(name);
        t = e && *e ? std::string(" ") + name + "=" + e + " is set for this run and decides instead of this row." : std::string();
        return t;
    };
    {
        static std::string help;
        help = std::string("On: in the game's co-op missions player 1 plays in the headset and player 2 on the monitor, each "
                           "with their own whole view and HUD instead of the split screen. The VR settings above (head "
                           "tracking, eye height, the HUD panel) are player 1's only; both players hear the same sound. "
                           "Menus, the ship select, the pause screen and movies are shown to both. The monitor no longer "
                           "shows the headset's view in co-op play. ") +
               (st.vrTwoPlayer != startOn ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_VR_2P");
        const char* text = "Two players: headset + monitor";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int cur = st.vrTwoPlayer ? 1 : 0;
        const char* shown = cur ? (startOn ? "ON" : "ON (NEXT START)")
                                : vr2mFromCoop() ? "ON (TWO MONITORS)"  // (Dec 10: on from "Two players: two monitors")
                                : (startOn ? "OFF (NEXT START)" : "OFF");
        const int next = choiceStep(cur, 2, selector(text, shown, cur > 0, cur < 1, sel), sel);
        if (next != cur) {
            st.vrTwoPlayer = next == 1;
            s_changed = true;
        }
    }
    if (!st.vrTwoPlayer && !startOn) return;
    {
        static std::string help;
        help = std::string("Borderless: player 2's picture fills the display chosen below. Window: a plain window that can be "
                           "moved and sized (the picture follows its size). F11 switches either way at any time. ") +
               (st.vrTwoPlayerWindowed != startWindowed ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_VR_2P_WINDOWED");
        const char* text = "Player 2's window";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int cur = st.vrTwoPlayerWindowed ? 1 : 0;
        const bool later = st.vrTwoPlayerWindowed != startWindowed;
        const char* shown = cur ? (later ? "WINDOW (NEXT START)" : "WINDOW") : (later ? "BORDERLESS (NEXT START)" : "BORDERLESS");
        const int next = choiceStep(cur, 2, selector(text, shown, cur > 0, cur < 1, sel), sel);
        if (next != cur) {
            st.vrTwoPlayerWindowed = next == 1;
            s_changed = true;
        }
    }
    {
        int n = 0;
        SDL_DisplayID* ids = SDL_GetDisplays(&n);
        const int cur = std::clamp(st.vrTwoPlayerDisplay, 0, 16);
        char shown[160];
        if (cur == 0) {
            snprintf(shown, sizeof shown, "MAIN DISPLAY");
        } else if (ids && cur <= n) {
            const char* name = SDL_GetDisplayName(ids[cur - 1]);
            snprintf(shown, sizeof shown, "DISPLAY %d: %s", cur, name ? name : "?");
        } else {
            snprintf(shown, sizeof shown, "DISPLAY %d (NOT CONNECTED)", cur);
        }
        SDL_free(ids);
        if (cur != startDisplay) strncat(shown, " (NEXT START)", sizeof shown - strlen(shown) - 1);
        static std::string help;
        help = std::string("The display player 2's window opens on: the main display, or another one as the system numbers "
                           "them (with a single display there is only the main one). A display that is not connected at the "
                           "start leaves the window on the main display. ") +
               (cur != startDisplay ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.");
        const char* text = "Player 2's display";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int last = std::max(n, cur);  // (a display chosen earlier and now unplugged stays reachable)
        const int next = choiceStep(cur, last + 1, selector(text, shown, cur > 0, cur < last, sel), sel);
        if (next != cur) {
            st.vrTwoPlayerDisplay = next;
            s_changed = true;
        }
    }
    {
        // >>> vr2m: VR + two monitors (gx_bridge.cpp vr2mWanted; next start, as the rows above)
        static const bool startTwo = vr2mWanted();
        const int state = coop2m::vr2mState();
        static std::string help;
        help = std::string("EXPERIMENTAL. On, with a second display: player 2 plays on a borderless window of their own on "
                           "the display chosen above (MAIN DISPLAY: the first one that is not this window's), and this window "
                           "shows a copy of player 1's left eye for people watching (the whole eye, black bars at the sides). "
                           "Menus, the pause screen and movies show on both. With one display: as when off - player 2 in this "
                           "window. ") +
               (state == 1   ? "Now: on. "
                : state == 2 ? "Now: resting - no second display; player 2 in this window until one is plugged in. "
                             : "") +
               (st.vrTwoPlayerTwoMonitors != startTwo ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_VR_2M");
        const char* text = "Player 2 on a second monitor";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int cur = st.vrTwoPlayerTwoMonitors ? 1 : 0;
        const bool fromCoop = !cur && coopAsksVr2pOn() && startTwo;  // (Dec 10: on from "Two players: two monitors")
        const bool later = st.vrTwoPlayerTwoMonitors != startTwo && !fromCoop;
        const char* shown = fromCoop ? "ON (TWO MONITORS)"
                                     : cur ? (later ? "ON (NEXT START)" : "ON") : (later ? "OFF (NEXT START)" : "OFF");
        const int next = choiceStep(cur, 2, selector(text, shown, cur > 0, cur < 1, sel), sel);
        if (next != cur) {
            st.vrTwoPlayerTwoMonitors = next == 1;
            s_changed = true;
        }
        // <<< vr2m
    }
    {
        // the factor on the split screen's vertical field of view: 1.33 is one-player play's look
        static const int kFov[] = {100, 110, 120, 133, 145, 160};
        constexpr int nFov = int(std::size(kFov));
        int cur = 0;
        for (int i = 0; i < nFov; i++)
            if (std::abs(kFov[i] - st.vrTwoPlayerFov) < std::abs(kFov[cur] - st.vrTwoPlayerFov)) cur = i;
        char shown[64];
        snprintf(shown, sizeof shown, "%d%%%s", st.vrTwoPlayerFov,
                 st.vrTwoPlayerFov == 133 ? " (ONE-PLAYER LOOK)" : st.vrTwoPlayerFov == 100 ? " (SPLIT SCREEN'S)" : "");
        static std::string help;
        help = std::string("How much player 2 sees, in percent of the split screen's own view. 133% looks like one-player "
                           "play (the default); 100% is the split screen's tighter, zoomed-in view. Applies at once.") +
               envNote("R2_VR_2P_FOV");
        const char* text = "Player 2's field of view";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int next = choiceStep(cur, nFov, selector(text, shown, cur > 0, cur < nFov - 1, sel), sel);
        if (next != cur) {  // (a value typed into settings.ini between the steps snaps to the nearest one)
            st.vrTwoPlayerFov = kFov[next];
            s_changed = true;
        }
    }
    {
        static const int kRes[] = {25, 50, 75, 100};
        constexpr int nRes = int(std::size(kRes));
        int cur = 0;
        for (int i = 0; i < nRes; i++)
            if (std::abs(kRes[i] - st.vrTwoPlayerRes) < std::abs(kRes[cur] - st.vrTwoPlayerRes)) cur = i;
        char shown[64];
        snprintf(shown, sizeof shown, "%d%%%s", st.vrTwoPlayerRes, st.vrTwoPlayerRes != startRes ? " (NEXT START)" : "");
        static std::string help;
        help = std::string("Player 2's picture in percent of the window's pixels, stretched to the window. Lower is lighter on "
                           "the graphics card (and its memory) and softer to look at. ") +
               (st.vrTwoPlayerRes != startRes ? "TAKES EFFECT AT THE NEXT START." : "Takes effect at the next start.") +
               envNote("R2_VR_2P_RES");
        const char* text = "Player 2's resolution";
        const bool sel = rowBegin(text, help.c_str(), true);
        const int next = choiceStep(cur, nRes, selector(text, shown, cur > 0, cur < nRes - 1, sel), sel);
        if (next != cur) {
            st.vrTwoPlayerRes = kRes[next];
            s_changed = true;
        }
    }
}

void stickyBand(bool begin);
void pageControls() {
    stickyBand(true);
    const auto rows = controlRows();
    finishCapture(rows);
    if (s_pendingCapture >= 0 && !acceptHeld()) {
        startCapture(s_pendingCapture);
        s_pendingCapture = -1;
    }
    if (s_pendingHotkey >= 0 && !acceptHeld()) {
        hotkeys::captureStart(s_pendingHotkey, s_hotkeyPad);
        s_pendingHotkey = -1;
    } else if (hotkeys::capturing() &&
               (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        hotkeys::captureCancel();  // a click elsewhere
    }
    hotkeys::captureTick();
    if (s_hotkeyWasCapturing && !hotkeys::capturing()) s_navBackTb = tbNow() + kTbClock / 4;  // (its release is no menu press)
    s_hotkeyWasCapturing = hotkeys::capturing();
    settings::Settings& st = settings::get();
    heading("PLAYERS");
    {
        const auto p1Before = st.player1;
        if (enumRow("Player 1", st.player1, player1Label,
                    "What player 1 (the GameCube's port 1) plays with. Automatic (the default): the controller you use - "
                    "pressing a button on another one hands it over - and the keyboard too, unless player 2 has it. "
                    "Controller: a controller alone. Keyboard: the keyboard alone (player 2's next controller can then be "
                    "the first one).")) {
            if (st.player1 == settings::Player1::Keyboard && st.player2 == settings::Player2::Keyboard)
                st.player2 = settings::Player2::Controller;  // (one player has the keyboard)
            s_changed = true;
            if (st.player1 != p1Before && s_editPlayer == 0) editDeviceDefault();
        }
        infoRow("Player 1 uses", playerUses(0), "What player 1 is playing with now.",
                st.player1 != settings::Player1::Keyboard && !aurora::pad::port_controller(0) ? kDim : kText);
        const auto p2Before = st.player2;
        if (enumRow("Player 2", st.player2, player2Label,
                    "Who plays as player 2 (the GameCube's port 2), for the cooperative and versus modes. Next controller (the default): "
                    "the next controller connected that player 1 is not using. Keyboard: the keyboard becomes player 2's "
                    "(player 1 then plays with a controller). Off: one player.")) {
            if (st.player2 == settings::Player2::Keyboard && st.player1 == settings::Player1::Keyboard)
                st.player1 = settings::Player1::Auto;  // (one player has the keyboard)
            s_changed = true;
            if (st.player2 != p2Before && s_editPlayer == 1) editDeviceDefault();
        }
        if (st.player2 != settings::Player2::Off)
            infoRow("Player 2 uses", playerUses(1), "What player 2 is playing with now.",
                    settings::player2Effective() == settings::Player2::Controller && !aurora::pad::port_controller(1) ? kDim : kText);
        char caption[64];
        snprintf(caption, sizeof caption, "PLAYER %d   >  SWITCH TO PLAYER %d", s_editPlayer + 1, 2 - s_editPlayer);
        if (buttonRow("Controls shown for", caption,
                      "The settings below this row are one player's: press to show the other player's. The bar at the top "
                      "of the page says whose they are while you scroll (click it to switch too). The ones at the end, "
                      "under BOTH PLAYERS, are the same for both.",
                      kGold))
            switchEditPlayer();
    }
    s_editTopY = ImGui::GetCursorScreenPos().y;

    // --- the player's own settings ------------------------------------------------------
    const bool p2 = s_editPlayer == 1;
    settings::PadFeel& feel = p2 ? st.p2Feel : s_p1FeelScratch;
    if (!p2) feel = settings::padFeel(0);  // (player 1's live in Settings' own fields: copied back below)
    heading("CONTROL STICK");
    {
        if (percentRow("Sensitivity", feel.stickSensitivity,
                       "How much the control stick (your left stick) steers: below 100% finer aiming (full "
                       "deflection is never reached), above it full deflection comes sooner. The meter below "
                       "shows the result.",
                       25, 200, 5))
            s_changed = true;
        if (enumRow("Response", feel.stickCurve, stickCurveLabel,
                    "How fast the craft turns for how far the stick goes. Smooth: gentle near the center, building "
                    "up evenly to full speed. Linear: in proportion to the stick. GameCube: the game's own curve, "
                    "half speed up to 80% of the stick, then a jump to full."))
            s_changed = true;
        if (percentRow("Deadzone", feel.stickDeadzone,
                       "How far the control stick moves before anything happens (round, and the output grows from "
                       "zero at its edge). Raise it if the craft drifts with the stick let go.",
                       0, 50, 1))
            s_changed = true;
        stickMeter(true);
    }
    heading("C-STICK");
    {
        if (percentRow("C-stick sensitivity", feel.cStickSensitivity,
                       "How much the C-stick (your right stick) moves: below 100% it never reaches the edge, above "
                       "it the edge comes sooner. The meter below shows the result.",
                       25, 200, 5))
            s_changed = true;
        if (percentRow("C-stick deadzone", feel.cStickDeadzone,
                       "How far the C-stick moves before anything happens (round, and the output grows from zero at "
                       "its edge).",
                       0, 50, 1))
            s_changed = true;
        stickMeter(false);
    }
    heading("TRIGGERS");
    if (toggleRow("Trigger clicks on LB / RB", feel.bumperClicks,
                  "A GameCube trigger clicks at the end of its pull: full boost (wings closed, no firing) or full brake. "
                  "On: the triggers only throttle and brake, LB / RB click (as players set up in Dolphin), and Z moves "
                  "from RB to the right stick click. Changes the controller's bindings below."))
        s_changed = true;
    triggerMeter();
    if (p2) {  // (player 1's are the game's own: its Settings page in the pause menu, and the rows below)
        heading("FLIGHT ASSISTS");
        if (enumRow("Auto roll", st.p2AutoRoll, p2AssistLabel,
                    "Player 2's auto roll in two-player play: the wings roll back level once the stick is let go after a bank. Same as player 1: player 1's (the rows on player 1's page, "
                    "which the game's own Settings page shows). On / Off: player 2's own, whatever player 1 has. The "
                    "game's own rows can no longer change them. Fighters; applies at once."))
            s_changed = true;
        if (enumRow("Auto level", st.p2AutoLevel, p2AssistLabel,
                    "Player 2's auto level in two-player play: the game's AUTO LEVEL switch. "
                    "Same as player 1: player 1's (the rows on player 1's page). On / Off: player 2's own, whatever player "
                    "1 has. The game's own rows can no longer change them. Fighters; applies at once."))
            s_changed = true;
    } else if (!s_launcher && p1AssistSwitch(0) >= 0) {
        // player 1's: the game's own two switches (hle_game_glre64.cpp p1AssistFrame; the USA build only,
        // hidden elsewhere and in the launcher). Kept in the game's save, not in settings.ini.
        heading("FLIGHT ASSISTS");
        const char* kRollHelp =
            "Player 1's auto roll: the wings roll back level once the stick is let go after a bank. The game's own switch, kept in the game's save and written to the memory card at "
            "the game's next save. The game's Settings page (pause menu, Options) shows it but can no longer change it. "
            "In one-player play it is the only one. Player 2's are on player 2's page. Fighters; applies at once.";
        const char* kLevelHelp =
            "Player 1's auto level: the game's AUTO LEVEL switch, kept "
            "in the game's save; the game's Settings page shows it but can no longer change it. "
            "Player 2's are on player 2's page. Fighters; applies at once.";
        if (netplayActive()) {
            infoRow("Auto roll", p1AssistSwitch(0) == 1 ? "ON (netplay: in the game's pause menu)" : "OFF (netplay: in the game's pause menu)",
                    kRollHelp, kDim);
            infoRow("Auto level", p1AssistSwitch(1) == 1 ? "ON (netplay: in the game's pause menu)" : "OFF (netplay: in the game's pause menu)",
                    kLevelHelp, kDim);
        } else {
            bool roll = p1AssistSwitch(0) == 1, level = p1AssistSwitch(1) == 1;
            if (toggleRow("Auto roll", roll, kRollHelp)) setP1AssistSwitch(0, roll);
            if (toggleRow("Auto level", level, kLevelHelp)) setP1AssistSwitch(1, level);
        }
    }
    if (!p2) {
        st.stickDeadzone = feel.stickDeadzone;
        st.cStickDeadzone = feel.cStickDeadzone;
        st.stickSensitivity = feel.stickSensitivity;
        st.cStickSensitivity = feel.cStickSensitivity;
        st.stickCurve = feel.stickCurve;
        st.bumperClicks = feel.bumperClicks;
    }
    if (!p2 && gyro::enabled()) {  // (the gyro steers port 1's main stick: player 1's; hidden unless R2_GYRO=1: gyro.h)
        heading("GYRO AIMING");
        {
            const std::string pad = gyro::controllerName();
            std::string help = "Turn and tilt the controller to steer the craft in flight, on top of the stick (menus, the pause "
                               "screen and cutscenes are left alone). Player 1 only. ";
            help += pad.empty() ? "No controller with a gyro found (a Steam Deck, DualSense, DualShock 4 or Switch Pro "
                                  "Controller has one; Xbox controllers do not). Steam Input hides it: turn Steam Input off "
                                  "for Red Two (Properties > Controller)."
                                : "Gyro: " + pad + ".";
            if (enumRow("Gyro aiming", st.gyroMode, settings::gyroModeName, help.c_str())) s_changed = true;
        }
        {
            const bool sel = rowBegin("Gyro button", "The button for While held, Button toggles and Off while held, from those "
                                                     "the gyro's controller has. Touches keep the gyro on while a finger rests: "
                                                     "the Steam Deck's left stick touch (the stick you fly with), a DualSense's "
                                                     "or DualShock 4's touchpad.");
            // the buttons the controller has (all of them while none is found), in kButtons' order
            const u32 avail = gyro::availableButtons();
            const int eff = gyro::effectiveButton();  // the setting's, or what stands in for it
            int list[gyro::kButtonCount], n = 0, shown = -1;
            for (int i = 0; i < gyro::kButtonCount; i++)
                if (avail >> i & 1) {
                    if (i == eff) shown = n;
                    list[n++] = i;
                }
            const char* label = eff >= 0 ? gyro::kButtons[eff].label : st.gyroButton.c_str();  // (one set in settings.ini)
            const int cur = std::max(shown, 0);
            const int next = n ? choiceStep(cur, n, selector("gyrobutton", label, cur > 0, cur < n - 1, sel), sel) : cur;
            if (n && (next != cur || (shown < 0 && sel && (s_in.dx || s_in.accept)))) {
                st.gyroButton = gyro::kButtons[list[next]].sdlName;
                s_changed = true;
            }
        }
        if (gyroSpeedRow("Gyro turning", st.gyroSpeedX,
                         "How far the craft turns left / right for a turn of the controller: 100% as far as the controller "
                         "(up to the craft's own limit)."))
            s_changed = true;
        if (gyroSpeedRow("Gyro pitch", st.gyroSpeedY,
                         "How far the nose goes up / down for a tilt of the controller: 100% as far as the controller."))
            s_changed = true;
        if (toggleRow("Invert gyro pitch", st.gyroInvertY,
                      "Off: tilting the top of the controller toward you raises the nose. On: it lowers it."))
            s_changed = true;
    }
    heading("INPUT DEVICE");
    bool canKeys = false, canPad = false;
    playerDevices(s_editPlayer, canKeys, canPad);
    if (canKeys && canPad) {
        const bool sel = rowBegin("Remap", "Which of this player's devices the bindings below show and change.");
        const int step = selector("device", s_padDevice ? "CONTROLLER" : "KEYBOARD", s_padDevice, !s_padDevice, sel);
        if (step || (sel && (s_in.dx || s_in.accept)))
            s_padDevice = step ? step > 0 : (s_in.dx ? s_in.dx > 0 : !s_padDevice);
    } else {
        s_padDevice = canPad;
        infoRow("Remap", canPad ? "CONTROLLER" : canKeys ? "KEYBOARD" : "NONE",
                "This player's device: the bindings below are its. (The Player rows above choose it.)", canPad || canKeys ? kText : kDim);
    }
    const bool noDevice = !canKeys && !canPad;
    const bool noPad = !noDevice && s_padDevice && !aurora::pad::port_controller(u32(s_editPlayer));
    if (!noDevice &&
        buttonRow("Reset to defaults", "RESET", "Puts back the original bindings of this player's device shown.") && !noPad) {
        aurora::pad::reset_to_defaults(profileTarget());
        aurora::pad::save_profiles();
    }
    if (noDevice) {
        ImGui::TextDisabled("Player 2 is off (the Player 2 row above).");
    } else if (noPad) {
        ImGui::TextDisabled(p2 ? "No second controller connected." : "No controller connected.");
    } else {
        if (s_padDevice) {
            SDL_Gamepad* pad = targetGamepad();
            const char* name = pad ? SDL_GetGamepadName(pad) : nullptr;
            ImGui::TextDisabled("%s", name ? name : "Controller");
        }
        char gc[48];
        snprintf(gc, sizeof gc, "GAMECUBE CONTROLLER (PLAYER %d)", s_editPlayer + 1);
        heading(gc);
        for (int i = 0; i < int(rows.size()); i++) {
            const ControlRow& row = rows[size_t(i)];
            ImGui::PushID(i);
            const bool capturing = s_captureRow == i || s_pendingCapture == i;
            const std::string text = capturing ? std::string("PRESS A KEY OR BUTTON...") : bindingText(row);
            const bool idle = s_captureRow < 0 && s_pendingCapture < 0 && s_pendingHotkey < 0 && !hotkeys::capturing();
            const std::string help = std::string("Press ") + padName("A", "Cross") +
                                     " / Enter (or click), then the new key or button. " + padName("X", "Square") +
                                     " / Delete or a right-click clears it. " + padBackName(false) + " / Esc cancels.";
            const bool pressed = buttonRow(row.name, text.c_str(), help.c_str(), capturing ? kGold : kText);
            const bool sel = s_rowSel[s_section] == s_row - 1;
            if (pressed && idle) s_pendingCapture = i;  // listens once the click / A / Enter is released
            if (idle && (ImGui::IsItemClicked(ImGuiMouseButton_Right) || (sel && s_in.clear))) clearRow(row);
            ImGui::PopID();
        }
    }

    // --- both players -----------------------------------------------------------------
    ImGui::Dummy(ImVec2(0, 10.f * s_ui));
    s_sharedTopY = ImGui::GetCursorScreenPos().y;
    heading("BOTH PLAYERS");
    heading("AIMING");
    {
        if (toggleRow("Turret aim stays put", st.turretAimHold,
                      "Gun turrets and the AT-AT: the aim stays where you leave it instead of springing back to the "
                      "center when you let go of the stick (the stick moves the aim). Off: the game's own controls."))
            s_changed = true;
        if (percentRow("AT-ST vertical aim", st.atstAimVertical,
                       "How fast the AT-ST's aim moves up and down, in percent of the game's own speed (75% is a "
                       "little calmer). Applies in the cockpit and the chase view; left and right are unchanged. "
                       "100%: the game's own.",
                       25, 150, 5))
            s_changed = true;
    }
    // (only while a player's controller is a DualSense: without one, the rows below keep their places)
    if (ds5::anyConnected()) {
        heading("DUALSENSE");
        if (toggleRow("Adaptive triggers", st.adaptiveTriggers,
                      "A DualSense's L2 / R2 in flight: the throttle (R2) resists lightly, then firmer where the GameCube "
                      "trigger clicks (full boost); the brake (L2) has that firmer point alone; a trigger you bound fire "
                      "to shakes while firing. Off in menus, the pause screen and cutscenes. Each player's DualSense "
                      "follows that player. Only ever sent to a DualSense; Steam Input shows it as an Xbox controller, "
                      "and then nothing happens."))
            s_changed = true;
        if (enumRow("Trigger feel strength", st.adaptiveTriggerStrength, triggerFeelLabel,
                    "How firm the adaptive triggers are. Medium: the default."))
            s_changed = true;
    }
    heading("ON-SCREEN BUTTONS");
    {
        const bool sel = rowBegin("Button prompts", "The buttons the game shows in its prompts (the button each GameCube "
                                                    "button is bound to): Automatic shows PlayStation symbols with a "
                                                    "PlayStation controller and Xbox buttons otherwise; or the original GameCube ones.");
        static const char* const kNames[] = {"AUTOMATIC", "XBOX", "PLAYSTATION", "GAMECUBE"};
        constexpr int n = int(settings::ButtonPrompts::Count);
        static_assert(std::size(kNames) == n);
        const int cur = int(st.buttonPrompts);
        const int next = choiceStep(cur, n, selector("prompts", kNames[cur], cur > 0, cur < n - 1, sel), sel);
        if (next != cur) {
            st.buttonPrompts = settings::ButtonPrompts(next);
            s_changed = true;
            buttonIconsUpdate();
        }
    }
    heading("SAVE STATES");
    {
        const bool sel = rowBegin("State slot", "The slot the save state hotkeys use (the next / previous slot hotkeys "
                                                "change it too). States are kept in your Red Two folder, states.");
        const std::string info = state::slotInfo(st.stateSlot);
        char buf[64];
        snprintf(buf, sizeof buf, "SLOT %d   %s", st.stateSlot, info.empty() ? "EMPTY" : info.c_str());
        const int cur = st.stateSlot - 1;
        const int next = choiceStep(cur, state::kSlots, selector("slot", buf, cur > 0, cur < state::kSlots - 1, sel), sel);
        if (next != cur) {
            st.stateSlot = next + 1;
            s_changed = true;
        }
    }
    if (buttonRow("Save state now", "SAVE", "Saves the game as it is right now into the slot."))
        state::request(state::Op::Save, st.stateSlot);
    if (buttonRow("Load state now", "LOAD", "Puts the game back the way it was saved in the slot."))
        state::request(state::Op::Load, st.stateSlot);
    {  // both devices' hotkeys at a glance (the HOTKEYS rows below show and change one device's)
        const std::string padSave = hotkeys::label(settings::HkSaveState, true),
                          padLoad = hotkeys::label(settings::HkLoadState, true),
                          keySave = hotkeys::label(settings::HkSaveState, false),
                          keyLoad = hotkeys::label(settings::HkLoadState, false);
        ImGui::PushStyleColor(ImGuiCol_Text, vec(kHolo));
        ImGui::Text("   Controller: %s saves, %s loads        Keyboard: %s saves, %s loads", padSave.c_str(), padLoad.c_str(),
                    keySave.c_str(), keyLoad.c_str());
        ImGui::PopStyleColor();
    }
    heading("HOTKEYS");
    {
        const bool sel = rowBegin("Hotkeys for", "Which device's hotkeys the rows below show and change (any controller's, "
                                                 "or the keyboard's).");
        const int step = selector("hkdevice", s_hotkeyPad ? "CONTROLLER" : "KEYBOARD", s_hotkeyPad, !s_hotkeyPad, sel);
        if (step || (sel && (s_in.dx || s_in.accept)))
            s_hotkeyPad = step ? step > 0 : (s_in.dx ? s_in.dx > 0 : !s_hotkeyPad);
    }
    if (buttonRow("Reset hotkeys", "RESET", "Puts back the original hotkeys of the device shown."))
        hotkeys::resetDefaults(s_hotkeyPad);
    static const char* const kHotkeyNames[settings::HkCount] = {"Save state", "Load state", "Next slot", "Previous slot",
                                                                "Texture packs on / off", "Frame dump (as F10)",
                                                                "VR: reset seated position"};
    for (int a = 0; a < settings::HkCount; a++) {
        // (the VR recenter only with VR asked for: its binding stays saved, hotkeys.cpp live)
        if (a == settings::HkVrRecenter && !vr::xr::wanted()) continue;
        ImGui::PushID(100 + a);
        const bool capturing = hotkeys::captureAction() == a || s_pendingHotkey == a;
        const std::string text = capturing ? std::string("HOLD, THEN LET GO...")
                                           : hotkeys::label(a, s_hotkeyPad);
        const bool idle = !rebindingNow();
        const std::string padHelp = std::string("Press ") + padName("A", "Cross") +
                                    " (or click), then hold the buttons together - " + padBackName(false) + " + " + padName("RB", "R1") +
                                    " - and let go. " + padName("X", "Square") + " or a right-click clears it.";
        const bool pressed = buttonRow(kHotkeyNames[a], text.c_str(),
                                       s_hotkeyPad ? padHelp.c_str()
                                                   : "Press Enter (or click), then hold the keys together and let go. Delete "
                                                     "or a right-click clears it. Esc cancels.",
                                       capturing ? kGold : kText);
        const bool sel = s_rowSel[s_section] == s_row - 1;
        if (pressed && idle) s_pendingHotkey = a;  // listens once the click / A / Enter is released
        if (idle && (ImGui::IsItemClicked(ImGuiMouseButton_Right) || (sel && s_in.clear))) hotkeys::clear(a, s_hotkeyPad);
        ImGui::PopID();
    }
    if (vr::xr::wanted()) {  // (experimental: the headset's seat)
        heading("VR");
        if (percentRow("Eye height", settings::get().vrEyeHeight,
                       "Raises (or lowers) your view in the cockpit from where the seated position was last reset "
                       "(the \"VR: reset seated position\" hotkey above; it is also reset by itself when the headset "
                       "first gets the game's focus). The HUD and the cutscene screen stay where they are.",
                       -50, 50, 1, "%+d cm"))
            s_changed = true;
        if (toggleRow("HUD follows your head", settings::get().vrHudFollow,
                      "On: the HUD panel (radar, shields, weapons) stays where it is while you look around a little, "
                      "and once you look more than 20 degrees away from it, it glides back in front of you. Off: it "
                      "stays in front of the seat, like part of the cockpit."))
            s_changed = true;
        if (percentRow("HUD size", settings::get().vrHudSize,
                       "The HUD panel's width. At the default distance (150 cm), 160 cm wide fills about 56 degrees "
                       "of your view.",
                       50, 400, 10, "%d cm wide"))
            s_changed = true;
        if (percentRow("HUD distance", settings::get().vrHudDist,
                       "How far in front of your eyes the HUD panel floats. Closer also makes it look bigger; if it "
                       "seems to sit behind the cockpit's dashboard while drawn over it, try it closer.",
                       50, 500, 10, "%d cm"))
            s_changed = true;
        {  // In-engine cutscenes: 3D / flat screen
            bool& v = settings::get().vrCutscenes3D;
            const char* text = "In-engine cutscenes";
            const bool sel = rowBegin(text,
                                      "3D: the game's own cutscenes in a mission - deaths, the mission's end, scripted "
                                      "camera moves - are drawn around you in 3D, and you can look around in them. "
                                      "Flat screen: they are shown on the big screen in front of you, like the movies. "
                                      "Movies, menus, briefings and the pause screen are always on the screen.");
            const int cur = v ? 0 : 1;
            const int next = choiceStep(cur, 2, selector(text, v ? "3D" : "FLAT SCREEN", cur > 0, cur < 1, sel), sel);
            if (next != cur) {
                v = next == 0;
                s_changed = true;
            }
        }
        vrTwoPlayerRows();
    }
    stickyBand(false);
}

// The bar pinned at the top of CONTROLS once the PLAYERS rows are scrolled away: whose settings
// the page shows, or that they are both players' (the end of the page); a click on it switches
// the player. The rows it covers do not see the mouse: begin (before them) hides the pointer from
// them while it is on last frame's bar, end puts it back and draws the bar over them.
float s_bandBottom = 0.f;  // last frame's bar: its bottom on screen (0: none)
ImVec2 s_bandMouse;
bool s_bandHid = false;
void stickyBand(bool begin) {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 wp = ImGui::GetWindowPos();
    const float ww = ImGui::GetWindowWidth(), h = kStickyBandH * s_ui;
    if (begin) {
        const ImVec2 m = io.MousePos;
        if (s_bandBottom > 0.f && m.x >= wp.x && m.x < wp.x + ww && m.y >= wp.y && m.y < s_bandBottom) {
            s_bandMouse = m;
            io.MousePos = ImVec2(-FLT_MAX, -FLT_MAX);
            s_bandHid = true;
        }
        return;
    }
    if (s_bandHid) {
        io.MousePos = s_bandMouse;
        s_bandHid = false;
    }
    if (s_editTopY >= wp.y + 1.f) {  // the PLAYERS rows still show
        s_bandBottom = 0.f;
        return;
    }
    const bool shared = s_sharedTopY < wp.y + h;
    const ImVec2 a(wp.x, wp.y), b(wp.x + ww, wp.y + h);
    s_bandBottom = b.y;
    const bool hot = !shared && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, b);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, hot ? IM_COL32(20, 40, 72, 252) : IM_COL32(8, 16, 30, 250));
    dl->AddLine(ImVec2(a.x, b.y), b, alpha(kGold, 160), 1.5f * s_ui);
    char text[64], right[64] = "";
    if (shared) {
        snprintf(text, sizeof text, "SETTINGS FOR BOTH PLAYERS");
    } else {
        snprintf(text, sizeof text, "EDITING PLAYER %d CONTROLS", s_editPlayer + 1);
        snprintf(right, sizeof right, "CLICK: SWITCH TO PLAYER %d", 2 - s_editPlayer);
    }
    const float px = 21.f * s_ui, tr = 3.f * s_ui, y = a.y + (h - px) * 0.5f;
    drawText(dl, s_font, px, ImVec2(a.x + 20.f * s_ui, y), kGold, text, tr);
    if (right[0]) {
        const float rpx = 16.f * s_ui, rw = textWidth(s_font, rpx, right, 2.f * s_ui);
        drawText(dl, s_font, rpx, ImVec2(b.x - rw - 20.f * s_ui, a.y + (h - rpx) * 0.5f), hot ? kText : kDim, right, 2.f * s_ui);
    }
    if (hot && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) switchEditPlayer();
}

// --- FLIGHT STICK (experimental build: hotas.cpp) ------------------------------------------
// A HOTAS or flight stick that SDL does not take for a gamepad: which one, and each axis and
// button by number. Axis and button rows listen for the stick (A / Enter, then move the axis or
// press the button) or step through the numbers with left / right.
enum HotasAxisRow { HaPitch, HaRoll, HaYaw, HaThrottle, HaCX, HaCY, HaCount };
const char* const kAxisText[HaCount] = {"Pitch (nose up / down)", "Roll (bank left / right)", "Yaw (twist / pedals)", "Throttle",
                                        "C-stick left / right", "C-stick up / down"};
constexpr int kHotasCapAxis = 100;  // s_hotasCapture: kHotasCapAxis + HotasAxisRow, else a settings::HotasButton
int s_hotasCaptureRow = -1;  // (s_hotasCapture: above readPads)
int s_hotasRowOf[settings::kHotasButtonCount + 8] = {};  // the page's row of each button (and kHotasCapAxis rows at the end): the self-test
u64 s_hotasCaptureTb = 0;
hotas::View s_hotasView, s_hotasBase;  // the latest reading; the one when the capture started

int& hotasAxisSetting(settings::Settings& s, int r) {
    switch (r) {
    case HaPitch: return s.hotasPitch;
    case HaRoll: return s.hotasRoll;
    case HaYaw: return s.hotasYaw;
    case HaThrottle: return s.hotasThrottle;
    case HaCX: return s.hotasCStickX;
    default: return s.hotasCStickY;
    }
}
int hotasAxisInUse(const hotas::View& v, int r) {
    const int a[HaCount] = {v.pitch, v.roll, v.yaw, v.throttle, v.cX, v.cY};
    return a[r];
}

// the values an axis or button row steps through: (auto,) none, 0..n-1
int hotasStep(int cur, bool hasAuto, int n, int step) {
    std::vector<int> list;
    if (hasAuto) list.push_back(settings::kHotasAuto);
    list.push_back(settings::kHotasNone);
    for (int i = 0; i < n; i++) list.push_back(i);
    int at = 0;
    for (int i = 0; i < int(list.size()); i++)
        if (list[size_t(i)] == cur) at = i;
    return list[size_t(std::clamp(at + step, 0, int(list.size()) - 1))];
}

// While the page listens, every change the stick reports goes to the log (menu): each button
// down / up, the hat, an axis moved well away, with the device and whether it was taken and why
// not (the tester's VelocityOne took "button 17" for every press: one try with these lines shows
// what the stick reported). Only while listening, and only with R2_STICK_CAPTURE_LOG=1 (off by
// default, as 0.3.2's other watches).
bool stickCaptureLog() {
    static const bool on = [] {
        const char* e = getenv("R2_STICK_CAPTURE_LOG");
        return e && *e == '1';
    }();
    return on;
}
unsigned long long s_hotasCapSeen = 0;  // the buttons down at the last look
// every button down at any time since the capture began (those held when it began too): when
// several go down in the same frame, one never down before is taken over these. This helps with
// a button the stick raises now and then on its own; it does NOT help with a device that raises
// a button (the tester's 17) together with every press: on the first press both are new and the
// lowest number still wins (that would need the capture to learn such buttons first).
unsigned long long s_hotasCapEver = 0;
// the button a capture takes from this reading: one that went from up to down since it began
// (s_hotasBase.pressed holds those down when it began, until let go), preferring one never down
// since it began (not with R2_STICK_NAV_LATCH=0: the lowest only, as before), then the lowest
// number; -1 none
int hotasCaptureButton(const hotas::View& v) {
    const unsigned long long fresh = v.pressed & ~s_hotasBase.pressed;
    if (!fresh) return -1;
    const unsigned long long newer = stickNavLatch() ? fresh & ~s_hotasCapEver : 0;
    return std::countr_zero(newer ? newer : fresh);
}
u8 s_hotasCapHat = 0;
unsigned s_hotasCapAxes = 0;  // the axes already logged as moved (bit n: axis n)

std::string hotasButtonList(unsigned long long m) {
    std::string t;
    for (int b = 0; b < 64; b++)
        if (m >> b & 1) t += " " + std::to_string(b);
    return t.empty() ? std::string(" none") : t;
}

const char* hotasCaptureWhat(int what) {
    static char buf[64];
    if (what >= kHotasCapAxis) snprintf(buf, sizeof buf, "an axis for %s", kAxisText[std::clamp(what - kHotasCapAxis, 0, HaCount - 1)]);
    else snprintf(buf, sizeof buf, "a button for GameCube %s", settings::hotasButtonKey(what));
    return buf;
}

// this frame's reading against the last one, while listening (see s_hotasCapSeen); before the
// capture takes anything, so a press it takes is logged with "taken"
void hotasCaptureLog(const hotas::View& v) {
    const bool wantAxis = s_hotasCapture >= kHotasCapAxis;
    const char* dev = v.name.empty() ? "no stick" : v.name.c_str();
    if (!stickCaptureLog()) return;
    const int first = hotasCaptureButton(v);  // the one the capture takes
    const unsigned long long changed = v.pressed ^ s_hotasCapSeen;
    for (int b = 0; b < 64; b++) {
        if (!(changed >> b & 1)) continue;
        const bool down = v.pressed >> b & 1;
        const char* why = !down                        ? "let go"
                          : wantAxis                   ? "not taken: listening for an axis"
                          : b == first                 ? "taken"
                          : (s_hotasBase.pressed >> b & 1) ? "not taken: held when listening started (let go and press again)"
                                                       : "not taken: another went down at the same time (one never down since listening started goes first, then the lowest)";
        logf("menu", "flight stick listening: %s button %d %s: %s", dev, b, down ? "down" : "up", why);
    }
    s_hotasCapSeen = v.pressed;
    if (v.hat != s_hotasCapHat)
        logf("menu", "flight stick listening: %s hat %u -> %u: not taken (the hat is set with the Hat switch row)", dev, s_hotasCapHat, v.hat);
    s_hotasCapHat = v.hat;
    for (int i = 0; i < std::min(v.axes, 16) && i < 32; i++) {
        const float d = v.axis[i] - s_hotasBase.axis[i];
        if (s_hotasCapAxes >> i & 1 || std::fabs(d) <= 0.5f) continue;
        s_hotasCapAxes |= 1u << i;
        logf("menu", "flight stick listening: %s axis %d moved %+.2f -> %+.2f: %s", dev, i, s_hotasBase.axis[i], v.axis[i],
             wantAxis ? "taken (the first one past 0.5)" : "not taken: listening for a button");
    }
}

void hotasCaptureStart(int what, int row, const char* how) {
    s_hotasCapture = what;
    s_hotasCaptureRow = row;
    s_hotasCaptureTb = tbNow();
    s_hotasBase = s_hotasView;
    s_hotasCapSeen = s_hotasView.pressed;
    s_hotasCapHat = s_hotasView.hat;
    s_hotasCapAxes = 0;
    s_hotasCapEver = s_hotasView.pressed;
    if (stickCaptureLog())
        logf("menu", "flight stick: listening for %s (%s) on %s (%d buttons, %d hats, %d axes); held now: buttons%s, hat %u",
             hotasCaptureWhat(what), how, s_hotasView.name.empty() ? "no stick" : s_hotasView.name.c_str(), s_hotasView.buttons,
             s_hotasView.hats, s_hotasView.axes, hotasButtonList(s_hotasView.pressed).c_str(), s_hotasView.hat);
    if (s_hotasView.buttons > 64 && stickCaptureLog()) logf("menu", "flight stick: %d buttons; those past 63 are never seen", s_hotasView.buttons);
}
// why: logged (the capture ended without taking anything); null when it took an input (logged there)
void hotasCaptureCancel(const char* why = nullptr) {
    if (s_hotasCapture >= 0 && why && stickCaptureLog()) logf("menu", "flight stick: stopped listening for %s: %s", hotasCaptureWhat(s_hotasCapture), why);
    // (what is held now moves the menu only once let go: s_hotasNavLatch)
    // and a moment (as after a CONTROLS rebind) before anything moves the menu again
    if (s_hotasCapture >= 0 && stickNavLatch()) {
        s_hotasNavLatch |= s_hotasView.pressed, s_hotasNavHatLatch |= s_hotasView.hat;
        s_navBackTb = tbNow() + kTbClock / 4;
    }
    s_hotasCapture = s_hotasCaptureRow = -1;
}

// A gamepad picked as the device: its stick also moves the menu's selection. While the page
// listens, and after an axis was bound until the axes are back where they were (at most 10 s),
// the menu's directions are ignored (the stick's travel would step the value or leave the row).
u64 s_hotasHoldUntil = 0;
bool hotasNavHold() {
    if (s_section != FlightStick) return false;
    if (s_hotasCapture >= 0) return true;
    if (!s_hotasHoldUntil) return false;
    bool back = tbNow() > s_hotasHoldUntil || s_hotasView.name != s_hotasBase.name;
    if (!back) {
        back = true;
        for (int i = 0; i < std::min(s_hotasView.axes, 16); i++)
            if (std::fabs(s_hotasView.axis[i] - s_hotasBase.axis[i]) > 0.35f) back = false;
    }
    if (back) s_hotasHoldUntil = 0;
    return !back;
}

// a row whose value is a stick axis or button: the selector, A listens, X / Delete clears
// (none). Returns true when the setting changed.
bool hotasNumberRow(const char* text, int& value, bool hasAuto, int resolved, int count, const char* unit, float live,
                    bool showLive, int captureId, const char* listening, const char* help) {
    const int row = s_row;
    s_hotasRowOf[captureId >= kHotasCapAxis ? settings::kHotasButtonCount + captureId - kHotasCapAxis : captureId] = row;
    const bool sel = rowBegin(text, help);
    const bool capturing = s_hotasCapture == captureId;
    if (capturing && !sel) hotasCaptureCancel("the selection left the row");
    char buf[96];
    if (capturing) snprintf(buf, sizeof buf, "%s", listening);
    else if (value == settings::kHotasNone) snprintf(buf, sizeof buf, "NONE");
    else if (value == settings::kHotasAuto && resolved < 0) snprintf(buf, sizeof buf, "AUTO: NONE");
    else {
        const int n = value == settings::kHotasAuto ? resolved : value;
        int len = snprintf(buf, sizeof buf, "%s%s %d", value == settings::kHotasAuto ? "AUTO: " : "", unit, n);
        if (showLive && len > 0 && len < int(sizeof buf)) snprintf(buf + len, sizeof buf - size_t(len), "   %+.2f", live);
    }
    const int lo = hasAuto ? settings::kHotasAuto : settings::kHotasNone;
    constexpr int kClickListen = 100;  // a click on the value (not the arrows): listen, as A / Enter does
    int click = selector(text, buf, value > lo, value < std::max(count, 1) - 1 || count == 0, sel, kClickListen);
    const bool clickListen = click == kClickListen;
    if (clickListen) click = 0;
    int step = click + (sel ? s_in.dx : 0);
    bool changed = false;
    if (step && !capturing) {
        const int nv = hotasStep(value, hasAuto, count > 0 ? count : 16, step);
        if (nv != value) value = nv, changed = true;
    }
    if ((sel && s_in.accept) || clickListen) {
        if (capturing) hotasCaptureCancel(clickListen ? "clicked again" : "A / Enter pressed again");
        else hotasCaptureStart(captureId, row, clickListen ? "a click on the value" : s_stickAccept ? "the stick's A button" : "A / Enter");
    }
    if (sel && s_in.clear && value != settings::kHotasNone) {
        hotasCaptureCancel("cleared with X / Delete");
        value = settings::kHotasNone;
        changed = true;
    }
    return changed;
}

// every axis of the stick as a bar from -1 to 1, named by what it does; then what the game gets
void hotasAxisMeter(const hotas::View& v) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    if (v.name.empty()) {
        dl->AddText(ImVec2(p0.x + 18.f * s_ui, p0.y), kDim,
                    settings::get().hotasDevice.empty() ? "No flight stick found - plug one in, or pick a device above."
                                                        : "The device chosen is not connected - plug it in, or pick another above.");
        ImGui::Dummy(ImVec2(0.f, ImGui::GetFrameHeight()));
        return;
    }
    const float h = ImGui::GetFontSize() * 1.25f, gap = 4.f * s_ui, w = 380.f * s_ui;
    const int n = std::min(v.axes, 16);
    for (int i = 0; i < n; i++) {
        const ImVec2 p(p0.x, p0.y + float(i) * (h + gap));
        const float cy = p.y + h * 0.5f;
        std::string label = "Axis " + std::to_string(i);
        const char* roles[HaCount] = {"pitch", "roll", "yaw", "throttle", "C-stick X", "C-stick Y"};
        bool used = false;
        for (int r = 0; r < HaCount; r++)
            if (hotasAxisInUse(v, r) == i) label += used ? std::string(", ") + roles[r] : std::string("  (") + roles[r], used = true;
        if (used) label += ")";
        dl->AddText(ImVec2(p.x + 18.f * s_ui, cy - ImGui::GetFontSize() * 0.5f), used ? kText : kDim, label.c_str());
        const float x0 = p.x + s_valueX + 14.f * s_ui, x1 = p.x + s_valueX + w - 14.f * s_ui, mid = (x0 + x1) * 0.5f;
        const float th = 10.f * s_ui, val = std::clamp(v.axis[i], -1.f, 1.f), fx = mid + (x1 - x0) * 0.5f * val;
        dl->AddRectFilled(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), IM_COL32(30, 52, 86, 255), th * 0.3f);
        if (std::fabs(val) > 0.005f)
            dl->AddRectFilled(ImVec2(std::min(mid, fx), cy - th * 0.5f), ImVec2(std::max(mid, fx), cy + th * 0.5f),
                              used ? kGold : alpha(kHolo, 170), th * 0.3f);
        dl->AddLine(ImVec2(mid, cy - th), ImVec2(mid, cy + th), alpha(kText, 120), 1.f);
        dl->AddRect(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), alpha(kGold, 90), th * 0.3f, 0, 1.f);
        char buf[16];
        snprintf(buf, sizeof buf, "%+.2f", val);
        dl->AddText(ImVec2(p.x + s_valueX + w + 10.f * s_ui, cy - ImGui::GetFontSize() * 0.5f), kDim, buf);
    }
    const float y = p0.y + float(n) * (h + gap) + gap;
    char buf[160];
    if (v.lever >= 0.f)
        snprintf(buf, sizeof buf, "To the game: stick %+.2f left / right, %+.2f up / down   speed %3.0f%% (lowest to normal)   boost %s",
                 v.outX, v.outY, v.lever * 100.f, v.boost > 0.f ? "ON" : "off");
    else
        snprintf(buf, sizeof buf, "To the game: stick %+.2f left / right, %+.2f up / down   boost %3.0f%%   brake %3.0f%%", v.outX, v.outY,
                 v.boost * 100.f, v.brake * 100.f);
    dl->AddText(ImVec2(p0.x + 18.f * s_ui, y), settings::get().hotas ? kHolo : kDim, buf);
    ImGui::Dummy(ImVec2(0.f, float(n) * (h + gap) + gap + ImGui::GetFontSize() * 1.4f));
}

// --- input profiles (settings.cpp hotasProfile*): user/profiles/<name>.ini ---
std::vector<settings::HotasProfile> s_hotasProfiles;  // (read again after a change, else every 2 s)
u64 s_hotasProfilesTb = 0;
std::string s_hotasProfileNote;  // what the profile rows did last (shown under them)
std::string s_hotasNewName;      // "Save as..." typed
bool s_confirmProfileDelete = false;

const std::vector<settings::HotasProfile>& hotasProfileList(bool fresh = false) {
    if (fresh || !s_hotasProfilesTb || tbNow() - s_hotasProfilesTb > 2 * kTbClock) {
        s_hotasProfiles = settings::hotasProfiles();
        s_hotasProfilesTb = tbNow();
    }
    return s_hotasProfiles;
}

std::string lowerText(std::string a) {
    std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return a;
}
// how well a profile fits a device: 2 its saved device is part of the name, 1 it is Automatic
// and the device a flight stick (not a gamepad), 0 not
int hotasProfileFit(const settings::HotasProfile& p, const hotas::Device& d) {
    if (p.device.empty()) return d.gamepad ? 0 : 1;
    return lowerText(d.name).find(lowerText(p.device)) != std::string::npos ? 2 : 0;
}

void hotasProfileApplied(const char* what) {
    settings::save();
    hotas::configure();
    s_hotasProfileNote = what;
    hotasProfileList(true);
}

// a device connected: the profile saved for it loads (hotas_auto_profile). At the start (the
// devices there in the first seconds) the profile last used stays if its device is there. The
// settings changed since the profile's last Save are never thrown away: then it only says so.
void hotasProfilePoll() {
    settings::Settings& s = settings::get();
    std::vector<hotas::Device> fresh;
    bool initial = false;
    bool stickHere = false;  // a flight stick (a joystick that is not a gamepad) is connected
    {
        input::JoystickAccess joy;
        if (!joy) return;
        hotas::pollDevices();
        s_stickConnected = hotas::flightStickConnected();  // (the FLIGHT STICK tab: sectionShown)
        if (!hotas::takeNewDevices(fresh, initial)) return;
        stickHere = s_stickConnected;
    }
    if (!s.hotas) return;  // (with the flight stick off, a device connecting loads nothing)
    // A gamepad connecting (or waking up) beside a flight stick never takes over: its profile would
    // point the flight stick setup at the gamepad (a playtest: the Xbox controller took the HOTAS's place).
    // The gamepad still plays as a controller through Aurora.
    if (stickHere)
        fresh.erase(std::remove_if(fresh.begin(), fresh.end(), [](const hotas::Device& d) { return d.gamepad; }), fresh.end());
    if (fresh.empty()) return;
    if (!s.hotasAutoProfile || !settings::hotasProfilesAvailable()) return;
    const auto& list = hotasProfileList(true);
    if (initial && !s.hotasProfile.empty())
        for (const auto& p : list)
            if (p.name == s.hotasProfile)
                for (const auto& d : fresh)
                    if (hotasProfileFit(p, d)) return;  // (its device is here: it stays)
    // the best fit for the first device that has one (flight sticks come first)
    const settings::HotasProfile* best = nullptr;
    const hotas::Device* dev = nullptr;
    for (const auto& d : fresh) {
        int fit = 0;
        for (const auto& p : list)
            if (const int f = hotasProfileFit(p, d); f > fit) fit = f, best = &p;
        if (best) {
            dev = &d;
            break;
        }
    }
    if (!best || best->name == s.hotasProfile) return;
    char note[256];
    if (settings::hotasProfileModified()) {
        snprintf(note, sizeof note, "%s connected: profile '%s' not loaded (this setup has unsaved changes)", dev->name.c_str(),
                 best->name.c_str());
        logf("menu", "flight stick: %s", note);
        s_hotasProfileNote = note;
        return;
    }
    if (!settings::hotasProfileLoad(best->name)) return;
    snprintf(note, sizeof note, "%s: flight stick profile '%s' loaded", dev->name.c_str(), best->name.c_str());
    hotasProfileApplied(note);
    if (!s_launcher) toast(note);
}

// the PROFILE rows at the top of the FLIGHT STICK page
void hotasProfileRows(settings::Settings& s) {
    heading("PROFILE");
    if (!settings::hotasProfilesAvailable()) {
        infoRow("Profile", "Not saved in automated runs", "Profiles live in the user folder (profiles\\<name>.ini).", kDim);
        return;
    }
    const auto& list = hotasProfileList();
    const bool modified = settings::hotasProfileModified();
    {
        const bool sel = rowBegin("Profile", "A saved input setup: left / right loads another (the changes since this one's last "
                                             "Save are lost - save first). Each holds the device and every setting on this page.");
        int cur = -1;
        for (int i = 0; i < int(list.size()); i++)
            if (list[size_t(i)].name == s.hotasProfile) cur = i;
        std::string label = s.hotasProfile.empty() ? std::string("NONE") : fitText(s.hotasProfile, 250.f * s_ui);
        if (cur < 0 && !s.hotasProfile.empty()) label += " (DELETED)";
        else if (modified) label += " (CHANGED)";
        const int n = int(list.size());
        const int step = selector("hotasprofile", label.c_str(), n > 0 && cur != 0, n > 0 && cur < n - 1, sel) + (sel ? s_in.dx : 0);
        int to = cur;
        if (step && n > 0) to = cur < 0 ? (step > 0 ? 0 : n - 1) : std::clamp(cur + step, 0, n - 1);
        if (sel && s_in.accept && n > 0) to = (cur + 1) % n;  // (A goes round)
        {
            if (to != cur && to >= 0) {
                const std::string name = list[size_t(to)].name;
                if (settings::hotasProfileLoad(name)) hotasProfileApplied(("Loaded '" + name + "'").c_str());
            }
        }
    }
    {
        const bool can = !s.hotasProfile.empty();
        const std::string caption = can ? "SAVE TO '" + fitText(s.hotasProfile, 240.f * s_ui) + "'" : std::string("NO PROFILE: SAVE AS BELOW");
        if (buttonRow("Save", caption.c_str(), "Saves this page's settings into the profile above.", can && modified ? kGold : kText) &&
            can) {
            const std::string name = s.hotasProfile;
            hotasProfileApplied(settings::hotasProfileSave(name) ? ("Saved '" + name + "'").c_str() : "Could not save the profile");
        }
    }
    if (textRow("Save as...", s_hotasNewName, false,
                "Type a name (A / Enter, then Enter): this page's settings are saved as a new profile (or over the one of that name).")) {
        const std::string name = settings::hotasProfileFileName(s_hotasNewName);
        s_hotasNewName.clear();
        if (name.empty()) s_hotasProfileNote = "That name cannot be a profile's";
        else hotasProfileApplied(settings::hotasProfileSave(name) ? ("Saved as '" + name + "'").c_str() : "Could not save the profile");
    }
    {  // (always a row: the rows below keep their places when a profile loads)
        const bool can = !s.hotasProfile.empty();
        const std::string caption = can ? "DELETE '" + fitText(s.hotasProfile, 240.f * s_ui) + "'" : std::string("NO PROFILE");
        if (!can) s_confirmProfileDelete = false;
        if (confirmRow("Delete", caption.c_str(), "PRESS AGAIN: DELETE IT", s_confirmProfileDelete,
                       "Deletes the profile above (its file). This page's settings stay as they are.") &&
            can) {
            const std::string name = s.hotasProfile;
            hotasProfileApplied(settings::hotasProfileDelete(name) ? ("Deleted '" + name + "'").c_str() : "Could not delete the profile");
        }
    }
    if (toggleRow("Load a device's profile", s.hotasAutoProfile,
                  "When a device connects (or is there at the start), the profile saved for it loads: one whose device is "
                  "part of its name, or an Automatic one for a flight stick. Unsaved changes are never replaced."))
        s_changed = true;
    if (!s_hotasProfileNote.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, vec(kHolo));
        ImGui::Text("   %s", s_hotasProfileNote.c_str());
        ImGui::PopStyleColor();
    }
}

void pageFlightStick(settings::Settings& s) {
    s_hotasPageTb = tbNow();
    // Off: the switch alone (the stick is neither opened nor read; its setup rows once it is on)
    if (!s.hotas) {
        hotasCaptureCancel();
        heading("FLIGHT STICK");
        if (toggleRow("Use a flight stick", s.hotas,
                      "Fly with a HOTAS or flight stick: pitch, roll and yaw on axes of their own, the throttle lever "
                      "boosts and brakes, its buttons are the GameCube's. A controller still works alongside it. Off: "
                      "a connected stick does nothing. Experimental."))
            s_changed = true;
        return;
    }
    if (input::JoystickAccess joy; joy) hotas::view(s_hotasView);  // (else the last reading: a device scan)
    const hotas::View& v = s_hotasView;
    // a capture: the first axis moved well away from where it was, or the first button pressed
    if (s_hotasCapture >= 0) {
        hotasCaptureLog(v);
        // Esc stops listening and does nothing else (the menu stays open; menuEvent skips keys while
        // it listens): in the headset or without a mouse there is no other way short of the 10 s
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && stickNavLatch()) {
            hotasCaptureCancel("Esc");
        } else if (tbNow() - s_hotasCaptureTb > 10 * kTbClock) {
            hotasCaptureCancel("nothing taken in 10 s");
        } else if (v.name != s_hotasBase.name) {
            const std::string why = "the device changed ('" + s_hotasBase.name + "' -> '" + v.name + "')";
            hotasCaptureCancel(why.c_str());
        } else if (s_hotasCapture >= kHotasCapAxis) {
            for (int i = 0; i < std::min(v.axes, 16); i++)
                if (std::fabs(v.axis[i] - s_hotasBase.axis[i]) > 0.5f) {
                    hotasAxisSetting(s, s_hotasCapture - kHotasCapAxis) = i;
                    logf("menu", "flight stick: axis %d for %s", i, kAxisText[s_hotasCapture - kHotasCapAxis]);
                    hotasCaptureCancel();
                    s_hotasHoldUntil = tbNow() + 10 * kTbClock;
                    s_changed = true;
                    break;
                }
        } else if (const int b = hotasCaptureButton(v); b >= 0) {
            s.hotasButtons[s_hotasCapture] = b;
            logf("menu", "flight stick: GameCube %s is stick button %d", settings::hotasButtonKey(s_hotasCapture), b);
            hotasCaptureCancel();
            s_changed = true;
        } else {
            s_hotasBase.pressed &= v.pressed;  // (a button held when it started counts once let go and pressed)
        }
        s_hotasCapEver |= v.pressed;
    }
    hotasProfileRows(s);
    heading("FLIGHT STICK");
    {
        std::string help = "Fly with a HOTAS or flight stick (a joystick that is not a gamepad): pitch, roll and yaw on axes of "
                           "their own, the throttle lever boosts and brakes, its buttons are the GameCube's. A controller "
                           "still works alongside it. Experimental.";
        if (toggleRow("Use a flight stick", s.hotas, help.c_str())) s_changed = true;
    }
    {
        const bool sel = rowBegin("Device", "Which stick: Automatic takes the first joystick that is not a gamepad. The list "
                                            "shows the ones connected now, gamepads too: pick a controller to set it up here (its "
                                            "axes are read as a joystick's; it still works in the menus).");
        std::vector<std::string> list = {""};
        std::vector<bool> pad = {false};
        for (const auto& d : v.devices) list.push_back(d.name), pad.push_back(d.gamepad);
        int cur = -1;
        for (int i = 0; i < int(list.size()); i++)
            if (list[size_t(i)] == s.hotasDevice) cur = i;
        if (cur < 0) {  // (one not connected now, or part of a name: a profile's "Xbox")
            bool padName = false;
            for (const auto& d : v.devices)
                if (d.gamepad && lowerText(d.name).find(lowerText(s.hotasDevice)) != std::string::npos) padName = true;
            list.push_back(s.hotasDevice), pad.push_back(padName), cur = int(list.size()) - 1;
        }
        const std::string label = s.hotasDevice.empty() ? std::string("AUTOMATIC")
                                                        : fitText(s.hotasDevice, (pad[size_t(cur)] ? 210.f : 300.f) * s_ui) +
                                                              (pad[size_t(cur)] ? " (gamepad)" : "");
        const int n = int(list.size());
        const int next = choiceStep(cur, n, selector("hotasdevice", label.c_str(), cur > 0, cur < n - 1, sel), sel);
        if (next != cur) {
            s.hotasDevice = list[size_t(next)];
            s_changed = true;
        }
    }
    {
        char buf[160];
        if (v.name.empty())
            snprintf(buf, sizeof buf, "%s", !s.hotasDevice.empty() ? "None matches the device chosen" : "No flight stick found");
        else
            snprintf(buf, sizeof buf, "%s%s (%d axes, %d buttons, %d hat%s)", v.name.c_str(), v.gamepad ? " (gamepad)" : "", v.axes,
                     v.buttons, v.hats, v.hats == 1 ? "" : "s");
        infoRow("In use", buf, "The stick this page reads (its axes and buttons move below), and the one you fly with when it is on.",
                v.name.empty() ? kDim : kText);
    }
    {
        const bool sel = rowBegin("Plays as", "The GameCube port the stick plays on: player 1 is port 1. A controller on the same "
                                              "port still works (for the menus, say).");
        char buf[16];
        snprintf(buf, sizeof buf, "PORT %d", s.hotasPort);
        const int cur = s.hotasPort - 1;
        const int next = choiceStep(cur, 4, selector("hotasport", buf, cur > 0, cur < 3, sel), sel);
        if (next != cur) {
            s.hotasPort = next + 1;
            s_changed = true;
        }
    }
    heading("AXES");
    const char* listenAxis = "MOVE THE AXIS...";
    const char* axisHelp = " Press A / Enter, then move the axis all the way (or step with left / right; Esc stops). X / Delete: none.";
    static const char* const kAxisHelp[HaCount] = {
        "The stick's forward and back: the main stick's up and down.",
        "The stick's left and right: the main stick's left and right, which turns the craft (the game banks it by itself). "
        "Auto: axis 0, the stick's X.",
        "The twist or the rudder pedals: added to roll (the craft turns with either). Auto: the twist (axis 3) on a stick "
        "with 4 or more axes, else none (the stick's left and right if roll has none).",
        "The throttle lever: the fighter's speed, boost and brake (see Throttle lever below). Auto: axis 2.",
        "An axis for the C-stick's left and right (the camera on foot, the targeting computer...).",
        "An axis for the C-stick's up and down."};
    for (int r = 0; r < HaCount; r++) {
        const int resolved = hotasAxisInUse(v, r);
        const std::string help = std::string(kAxisHelp[r]) + axisHelp;
        if (hotasNumberRow(kAxisText[r], hotasAxisSetting(s, r), r == HaRoll || r == HaYaw || r == HaThrottle, resolved, v.axes, "AXIS",
                           resolved >= 0 && resolved < 16 ? v.axis[resolved] : 0.f, !v.name.empty(), kHotasCapAxis + r, listenAxis,
                           help.c_str()))
            s_changed = true;
        if (r == HaYaw) {
            if (toggleRow("Invert pitch", s.hotasInvertPitch, "Off: pushing the stick forward lowers the nose (as in a plane). On: it raises it."))
                s_changed = true;
            if (toggleRow("Invert roll", s.hotasInvertRoll, "Swaps left and right on the roll axis.")) s_changed = true;
            if (toggleRow("Invert yaw", s.hotasInvertYaw, "Swaps left and right on the yaw axis.")) s_changed = true;
            const bool sel = rowBegin("Flight sim controls (separate roll)",
                                      "EXPERIMENTAL. Off: roll and yaw both turn the craft (it banks by itself). On: roll rolls the "
                                      "craft without turning (all the way round, and it stays where you leave it), yaw turns "
                                      "without banking, pull back while banked to turn. Fighters only; not in online games.");
            const int cur = s.hotasFlightSim ? 1 : 0;
            const int next = choiceStep(cur, 2, selector("hotasflightsim", cur ? "ON (EXPERIMENTAL)" : "OFF",
                                                         cur > 0, cur < 1, sel), sel);
            if (next != cur) {
                s.hotasFlightSim = next == 1;
                s_changed = true;
            }
            if (s.hotasFlightSim) {
                // Roll speed: degrees a second at full roll (flight sim controls only)
                static const int kRates[] = {60, 90, 120, 150, 180, 210, 240, 270, 300, 360, 400};
                constexpr int kN = int(sizeof kRates / sizeof kRates[0]);
                int ri = 0;
                while (ri + 1 < kN && kRates[ri] < s.hotasRollRate) ri++;
                const bool rsel = rowBegin("Roll speed", "How fast the craft rolls at full roll, in degrees a second (flight "
                                                         "sim controls). 180 by default; the game's own bank is far slower.");
                char rt[32];
                snprintf(rt, sizeof rt, "%d DEG/S", kRates[ri]);
                const int rn = choiceStep(ri, kN, selector("hotasrollrate", rt, ri > 0, ri < kN - 1, rsel), rsel);
                if (rn != ri) {
                    s.hotasRollRate = kRates[rn];
                    s_changed = true;
                }
                // Pitch and yaw speed: percent of the game's own rates (flight sim controls only)
                auto pctRow = [&](const char* label, const char* id, const char* help, int& v) {
                    int i = std::clamp((v - 50 + 5) / 10, 0, 15);  // 50..200 in steps of 10
                    const bool psel = rowBegin(label, help);
                    char t[32];
                    snprintf(t, sizeof t, "%d%%", 50 + i * 10);
                    const int n = choiceStep(i, 16, selector(id, t, i > 0, i < 15, psel), psel);
                    if (n != i) {
                        v = 50 + n * 10;
                        s_changed = true;
                    }
                };
                pctRow("Pitch speed", "hotaspitchrate", "How fast the nose pulls up or down, in percent of the game's own "
                       "rate (flight sim controls). 130% by default.", s.hotasPitchRate);
                pctRow("Yaw speed", "hotasyawrate", "How fast the craft yaws (twist / pedals), in percent of the game's own "
                       "rate (flight sim controls). 80% by default.", s.hotasYawRate);
            }
        }
        if (r == HaThrottle) {
            const bool sel = rowBegin("Throttle lever", "Speed lever: back is the fighter's lowest speed (full brake), forward its "
                                                        "normal speed, smooth in between; the top of the travel (the boost zone) boosts. "
                                                        "Split: forward of the middle boosts, behind it brakes, the middle is the normal "
                                                        "speed. Boost only: the whole travel boosts, idle at the back.");
            // (the page's order: speed lever, split, boost only)
            static const int kOrder[3] = {settings::kHotasThrottleSpeed, settings::kHotasThrottleSplit, settings::kHotasThrottleBoost};
            static const char* const kText[3] = {"SPEED LEVER", "SPLIT: BOOST / BRAKE", "BOOST ONLY"};
            int cur = 0;
            while (cur < 2 && kOrder[cur] != s.hotasThrottleMode) cur++;
            const int next = choiceStep(cur, 3, selector("hotasthrottle", kText[cur], cur > 0, cur < 2, sel), sel);
            if (next != cur) {
                s.hotasThrottleMode = kOrder[next];
                s_changed = true;
            }
            if (s.hotasThrottleMode == settings::kHotasThrottleSpeed &&
                percentRow("Boost zone", s.hotasBoostZone,
                           "Speed lever: how much of the lever's travel, at the top, boosts (the game's own boost, as the R "
                           "trigger). 10% by default; 0: no boost from the lever (a button can still be R).",
                           0, 50, 1))
                s_changed = true;
            if (toggleRow("Invert throttle", s.hotasInvertThrottle, "For a lever that reads backwards: pushing it forward brakes."))
                s_changed = true;
        }
    }
    if (percentRow("Deadzone", s.hotasDeadzone,
                   "How far each axis moves from its center before anything happens (the stick has its own; the controller's "
                   "deadzone does not apply to it).",
                   0, 50, 1))
        s_changed = true;
    {
        // fine control: the response of pitch, roll and yaw (hotas.cpp shapeAxis)
        const bool sel = rowBegin("Response", "How pitch, roll and yaw follow your hand. Smooth (default): small moves of the stick "
                                              "make small changes, for fine aiming; the full throw is still full. Fine: small moves "
                                              "do less still. Linear: the stick as it reads.");
        static const char* const kText[settings::kHotasCurves] = {"LINEAR", "SMOOTH", "FINE"};
        const int cur = std::clamp(s.hotasCurve, 0, int(settings::kHotasCurves) - 1);
        const int next = choiceStep(cur, settings::kHotasCurves, selector("hotascurve", kText[cur], cur > 0, cur < settings::kHotasCurves - 1, sel), sel);
        if (next != cur) {
            s.hotasCurve = next;
            s_changed = true;
        }
    }
    if (percentRow("Sensitivity", s.hotasSensitivity,
                   "How much small stick moves do (pitch, roll and yaw). 100% by default; lower is finer near the center, higher "
                   "livelier. The full throw always reaches full.",
                   50, 150, 10))
        s_changed = true;
    {
        // a gun turret aimed with the stick (hle_game_glre64.cpp hle_TurretAim, stick_hold.h)
        const bool sel = rowBegin("Turret aim", "A gun turret, aimed with the stick. Follows (default): the gun follows the stick "
                                                "while you hold it and keeps its aim when you let go (the spring is not followed); "
                                                "ease the stick back slowly to bring the gun back. Stays: each push moves the gun "
                                                "and it stays; push the other way to bring it back. Centers: the game's own turret, "
                                                "back to the center when you let go. (The controller's turrets are set on the "
                                                "CONTROLS page.)");
        static const char* const kText[settings::kHotasTurretAims] = {"CENTERS", "FOLLOWS", "STAYS"};
        const int cur = std::clamp(s.hotasTurretAim, 0, int(settings::kHotasTurretAims) - 1);
        const int next = choiceStep(cur, settings::kHotasTurretAims,
                                    selector("hotasturret", kText[cur], cur > 0, cur < settings::kHotasTurretAims - 1, sel), sel);
        if (next != cur) {
            s.hotasTurretAim = next;
            s_changed = true;
        }
    }
    hotasAxisMeter(v);
    heading("BUTTONS");
    {
        // the first hat: the D-pad, the C-stick (pushed all the way, diagonals too) or nothing
        const bool sel = rowBegin("Hat switch is", "The stick's first hat switch (the small 8-way switch on top): the D-pad (wingman "
                                                   "commands), the C-stick (the camera on foot, the targeting computer...), or nothing.");
        static const char* const kText[3] = {"D-PAD", "C-STICK", "NOTHING"};
        const int cur = s.hotasHatCStick ? 1 : s.hotasHatDpad ? 0 : 2;
        const int next = choiceStep(cur, 3, selector("hotashat", kText[cur], cur > 0, cur < 2, sel), sel);
        if (next != cur) {
            s.hotasHatDpad = next == 0;
            s.hotasHatCStick = next == 1;
            s_changed = true;
        }
    }
    static const char* const kButtonText[settings::kHotasButtonCount] = {"A", "B", "X", "Y", "Z", "L (full brake)", "R (full boost)",
                                                                         "START", "D-pad up", "D-pad down", "D-pad left", "D-pad right",
                                                                         "F10 (frame dump)",
                                                                         "C-stick up", "C-stick down", "C-stick left", "C-stick right",
                                                                         "VR: reset seated position"};
    for (int b = 0; b < settings::kHotasButtonCount; b++) {
        ImGui::PushID(200 + b);
        if (hotasNumberRow(kButtonText[b], s.hotasButtons[b], true, v.buttonFor[b], v.buttons, "BUTTON", 0.f, false, b,
                           "PRESS A STICK BUTTON...",
                           "Press A / Enter, then the stick's button (or step with left / right; Esc stops). X / Delete: none. Auto: stick "
                           "buttons 0 to 7 are A, B, X, Y, Z, L, R, START."))
            s_changed = true;
        ImGui::PopID();
    }
    {
        std::string down;
        for (int i = 0; i < 64; i++)
            if (v.pressed >> i & 1) down += (down.empty() ? "" : "  ") + std::to_string(i);
        if (v.hat) down += std::string(down.empty() ? "" : "  ") + "hat";
        ImGui::PushStyleColor(ImGuiCol_Text, vec(v.name.empty() ? kDim : kHolo));
        ImGui::Text("   Stick buttons down: %s", down.empty() ? "none" : down.c_str());
        ImGui::PopStyleColor();
    }
}

// ---------------------------------------------------------------------------------------
// the window
// ---------------------------------------------------------------------------------------
void switchSection(int i) {
    if (i == s_section) return;
    browseClose();
    s_section = i;
    s_scrollToSel = true;
    s_confirmQuit = false;
    s_confirmReset = false;
    s_confirmLauncher = false;
    s_confirmProfileDelete = false;
    s_textEditing = false;
    s_pendingCapture = -1;
    s_pendingHotkey = -1;
    hotkeys::captureCancel();
    hotasCaptureCancel();
}

// the controller's Back: down now, and whether another button went down meanwhile (menuEvent)
bool s_backDown = false, s_backChord = false;
// a short message at the top of the screen (save states)
std::string s_toast;
u64 s_toastTb = 0;

// a small key cap: the button that does something here
void keyCap(ImDrawList* dl, ImVec2 c, const char* text, bool lit) {
    const float px = 17.f * s_ui;
    const float tw = textWidth(s_font, px, text, 1.f * s_ui);
    const ImVec2 half(std::max(tw * 0.5f + 10.f * s_ui, 20.f * s_ui), 15.f * s_ui);
    const ImVec2 a(c.x - half.x, c.y - half.y), b(c.x + half.x, c.y + half.y);
    dl->AddRectFilled(a, b, lit ? alpha(kAmber, 200) : IM_COL32(10, 22, 44, 220), 6.f * s_ui);
    dl->AddRect(a, b, lit ? kGold : alpha(kGold, 140), 6.f * s_ui, 0, 1.5f * s_ui);
    drawText(dl, s_font, px, ImVec2(c.x - tw * 0.5f, c.y - px * 0.55f), lit ? IM_COL32(20, 12, 0, 255) : kGold, text, 1.f * s_ui);
}

// the tabs: across the top, LB / RB (Q / E) caps at the ends
void tabBar() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float h = 54.f * s_ui, capW = 64.f * s_ui, gap = 10.f * s_ui;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float tabsX = p.x + capW + gap, tabsW = avail - 2.f * (capW + gap);
    int shown = 0;
    for (int i = 0; i < SectionCount; i++) shown += sectionShown(i);
    const float tw = (tabsW - gap * float(shown - 1)) / float(shown);
    for (int i = 0, k = -1; i < SectionCount; i++) {
        if (!sectionShown(i)) continue;
        k++;
        const ImVec2 a(tabsX + float(k) * (tw + gap), p.y), b(a.x + tw, p.y + h);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##tab", ImVec2(tw, h)) && s_captureRow < 0) switchSection(i);
        const bool hot = ImGui::IsItemHovered();
        ImGui::PopID();
        const bool on = s_section == i;
        panel(dl, a, b, 12.f * s_ui, on ? IM_COL32(74, 48, 10, 235) : IM_COL32(10, 22, 44, hot ? 230 : 170),
              on ? IM_COL32(30, 18, 4, 235) : IM_COL32(4, 10, 22, 200),
              on ? kAmber : (hot ? alpha(kHolo, 200) : alpha(kGold, 60)), 1.f * s_ui);
        if (on) dl->AddRectFilled(ImVec2(a.x + 14.f * s_ui, b.y - 4.f * s_ui), ImVec2(b.x - 14.f * s_ui, b.y), kAmber);
        // (smaller where a name does not fit: seven tabs on a narrow screen)
        float px = 22.f * s_ui, tr = 4.f * s_ui;
        const float fit = tw - 16.f * s_ui, full = textWidth(s_font, px, kSectionNames[i], tr);
        if (full > fit) px *= fit / full, tr *= fit / full;
        const float w = textWidth(s_font, px, kSectionNames[i], tr);
        drawText(dl, s_font, px, ImVec2(a.x + (tw - w) * 0.5f, a.y + h * 0.5f - px * 0.55f),
                 on ? kGold : (hot ? kText : kDim), kSectionNames[i], tr, on ? alpha(kAmber, 40) : 0);
    }
    const float cy = p.y + h * 0.5f;
    keyCap(dl, ImVec2(p.x + capW * 0.5f, cy), s_usingPad ? padName("LB", "L1") : "Q",
           s_navKey[NavPrevTab].held || ImGui::IsKeyDown(ImGuiKey_Q));
    keyCap(dl, ImVec2(p.x + avail - capW * 0.5f, cy), s_usingPad ? padName("RB", "R1") : "E",
           s_navKey[NavNextTab].held || ImGui::IsKeyDown(ImGuiKey_E));
    const float ruleY = p.y + h + 12.f * s_ui;
    dl->AddLine(ImVec2(p.x, ruleY), ImVec2(p.x + avail, ruleY), alpha(kGold, 60), 1.f);
    ImGui::SetCursorScreenPos(ImVec2(p.x, ruleY + 14.f * s_ui));
}

// returns false when the menu closed
bool drawMenu(settings::Settings& s, float t) {
    // input first: B closes, LB / RB switch tabs, up / down move the selection
    const bool rebinding = rebindingNow();
    pollNav(!rebinding && !s_textEditing);  // (typing: the text field takes the keys)
    if (hotasNavHold())  // (a gamepad's stick being bound on the FLIGHT STICK page)
        for (int k : {NavUp, NavDown, NavLeft, NavRight}) s_nav[k] = s_navFirst[k] = false;
    if (s_nav[NavBack]) {
        // (the folder browser, then the disc page: back a step; the in-game menu otherwise closes)
        if (!menuStepBack() && !s_launcher) return false;
        s_nav[NavBack] = false;
    }
    if (s_launcher && s_nav[NavStart] && !s_textEditing) {
        logf("menu", "launcher: controller START");
        if (discReady()) s_launch = true;
        else discPageOpen();
    }
    if (s_nav[NavPrevTab]) switchSection(nextSection(s_section, -1));
    if (s_nav[NavNextTab]) switchSection(nextSection(s_section, +1));
    {
        const int count = s_rowCount[s_section];
        int& sel = s_rowSel[s_section];
        if (count > 0 && (s_nav[NavUp] || s_nav[NavDown])) {
            sel = (sel + (s_nav[NavUp] ? count - 1 : 1)) % count;
            s_scrollToSel = true;
        }
    }
    s_in = {};
    s_in.dx = (s_nav[NavRight] ? 1 : 0) - (s_nav[NavLeft] ? 1 : 0);
    s_in.dxFirst = (s_navFirst[NavRight] ? 1 : 0) - (s_navFirst[NavLeft] ? 1 : 0);
    s_in.accept = s_nav[NavAccept];
    s_in.clear = s_nav[NavClear];

    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 disp = io.DisplaySize;
    s_ui = std::clamp(disp.y / 1080.f, 0.6f, 3.f);
    ImDrawList* bg = ImGui::GetBackgroundDrawList();

    // the game behind: dimmed, stars over it (the launcher: nothing behind yet)
    bg->AddRectFilled(ImVec2(0, 0), disp, IM_COL32(0, 3, 10, s_launcher ? 255 : 205));
    starfield(bg, disp, t);

    const float w = std::min(disp.x * 0.86f, disp.y * 1.45f), h = disp.y * 0.86f;
    const ImVec2 a((disp.x - w) * 0.5f, (disp.y - h) * 0.5f), b(a.x + w, a.y + h);
    panel(bg, a, b, 34.f * s_ui, kPanelTop, kPanelBottom, alpha(kGold, 200), 1.5f * s_ui);
    {
        const float m = 16.f * s_ui;  // (the edge's glow and the brackets reach past the panel)
        s_panelShownA = ImVec2(std::max(0.f, a.x - m), std::max(0.f, a.y - m));
        s_panelShownB = ImVec2(std::min(disp.x, b.x + m), std::min(disp.y, b.y + m));
    }
    brackets(bg, a, b, 46.f * s_ui, kAmber, 2.f * s_ui);
    for (float y = a.y + 2.f; y < b.y; y += 4.f * s_ui)
        bg->AddLine(ImVec2(a.x + 2.f, y), ImVec2(b.x - 2.f, y), IM_COL32(120, 190, 255, 9), 1.f);
    // a slow scan line
    const float scanY = a.y + std::fmod(t * 0.12f, 1.f) * h;
    bg->AddRectFilledMultiColor(ImVec2(a.x, scanY - 18.f * s_ui), ImVec2(b.x, scanY), IM_COL32(110, 205, 255, 0),
                                IM_COL32(110, 205, 255, 0), IM_COL32(110, 205, 255, 22), IM_COL32(110, 205, 255, 22));

    // header
    const float pad = 44.f * s_ui;
    const float titlePx = 50.f * s_ui;
    const float titleY = a.y + pad * 0.55f;
    static const std::string appTitle = [] {
        std::string t = game::kGame.app;
        for (char& ch : t) ch = char(toupper(static_cast<unsigned char>(ch)));
        return t;
    }();
    drawText(bg, s_fontBig, titlePx, ImVec2(a.x + pad, titleY), kGold, appTitle.c_str(), 10.f * s_ui, alpha(kAmber, 50));
    drawText(bg, s_font, 18.f * s_ui, ImVec2(a.x + pad + 2.f, titleY + titlePx * 1.02f), kHolo,
             s_launcher ? kSeries "  //  PRE-FLIGHT CHECK" : kSeries "  //  FLIGHT SYSTEMS CONFIGURATION",
             3.f * s_ui);
    const float blink = 0.5f + 0.5f * std::sin(t * 3.f);
    const ImVec2 lamp(b.x - pad - 8.f * s_ui, titleY + titlePx * 0.45f);
    bg->AddCircleFilled(lamp, 6.f * s_ui, alpha(kAmber, int(120 + 135 * blink)));
    bg->AddCircle(lamp, 11.f * s_ui, alpha(kAmber, 90), 24, 1.f);
    const char* status = s_launcher ? "AWAITING LAUNCH" : "SYSTEMS ONLINE";
    const float statusPx = 17.f * s_ui;
    drawText(bg, s_font, statusPx, ImVec2(lamp.x - 22.f * s_ui - textWidth(s_font, statusPx, status, 2.f * s_ui), lamp.y - 9.f * s_ui),
             kDim, status, 2.f * s_ui);
    {
        const update::Status us = update::status();
        const bool news = us.phase == update::Phase::Available || us.phase == update::Phase::Ready;
        const std::string ver = news ? "UPDATE " + us.latest + " AVAILABLE" : std::string("VERSION ") + update::version();
        const float vpx = 14.f * s_ui;
        drawText(bg, s_font, vpx, ImVec2(lamp.x - 22.f * s_ui - textWidth(s_font, vpx, ver.c_str(), 2.f * s_ui), lamp.y + 12.f * s_ui),
                 news ? kAmber : alpha(kDim, 150), ver.c_str(), 2.f * s_ui);
    }
    const float headerBottom = titleY + titlePx * 1.02f + 30.f * s_ui;

    // footer: the selected row's description, then the buttons
    const float footY = b.y - pad * 0.8f;
    const float helpY = footY - 40.f * s_ui;
    bg->AddLine(ImVec2(a.x + pad, helpY - 12.f * s_ui), ImVec2(b.x - pad, helpY - 12.f * s_ui), alpha(kGold, 50), 1.f);
    // (a PlayStation controller's buttons by their names: cross, circle, square, L1 / R1, ...)
    const std::string accept = padName("A", "CROSS"), back = padName("B", "CIRCLE"), clear = padName("X", "SQUARE");
    std::string hint = s_usingPad ? std::string(padName("LB / RB", "L1 / R1")) + "  TABS      D-PAD / STICK  MOVE, CHANGE      " + accept + "  SELECT"
                                  : "Q / E  TABS      ARROWS  MOVE, CHANGE      ENTER  SELECT";
    if (s_section == Controls || s_section == FlightStick) hint += s_usingPad ? "      " + clear + "  CLEAR" : "      DEL  CLEAR";
    if (s_launcher) hint += s_usingPad ? std::string("      ") + padStartName() + "  LAUNCH" : "";
    else hint += s_usingPad ? "      " + back + " / " + padBackName() + "  CLOSE" : "      ESC / F1  CLOSE";
    if (s_browsing && s_section == s_browseSection)
        hint = s_usingPad ? "D-PAD / STICK  MOVE      " + accept + "  OPEN, SELECT      " + clear + "  PARENT FOLDER      " + back + "  BACK"
                          : "ARROWS  MOVE      ENTER  OPEN, SELECT      BACKSPACE  PARENT FOLDER      ESC  BACK";
    drawText(bg, s_font, 16.f * s_ui, ImVec2(a.x + pad, footY), kDim, hint.c_str(), 2.f * s_ui);

    // the interactive part: an invisible window over the panel body
    const float top = headerBottom;
    ImGui::SetNextWindowPos(ImVec2(a.x + pad, top), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w - 2.f * pad, helpY - 24.f * s_ui - top), ImGuiCond_Always);
    if (s_focus) ImGui::SetNextWindowFocus();
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoScrollWithMouse;
    s_help = nullptr;
    if (ImGui::Begin("##redtwo_menu", nullptr, flags)) {
        // (a child's font scale multiplies its parent's: this window keeps 1, the page sets it)
        if (s_font) ImGui::PushFont(s_font);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.f * s_ui, 7.f * s_ui));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.f * s_ui, 10.f * s_ui));

        tabBar();

        ImGui::BeginChild("##page", ImVec2(0.f, 0.f), ImGuiChildFlags_None);
        bodyFont(23.f * s_ui);
        s_valueX = std::min(380.f * s_ui, ImGui::GetContentRegionAvail().x * 0.42f);
        s_changed = s_display = false;
        s_row = 0;
        switch (s_section) {
        case Display: pageDisplay(s); break;
        case Gameplay: pageGameplay(s); break;
        case Audio: pageAudio(s); break;
        case Controls: pageControls(); break;
        case Cheats: pageCheats(s); break;
        case Achievements: pageAchievements(s); break;
        case Mods: pageMods(s); break;
        case FlightStick: pageFlightStick(s); break;
        }
        ImGui::Dummy(ImVec2(0, 8.f * s_ui));
        if (!s_browseLeft) {  // (left the folder browser mid-page: keep the MODS row to return to)
            s_rowCount[s_section] = s_row;
            if (s_row > 0) s_rowSel[s_section] = std::clamp(s_rowSel[s_section], 0, s_row - 1);
        }
        s_browseLeft = false;
        ImGui::EndChild();

        ImGui::PopStyleVar(2);
        if (s_font) ImGui::PopFont();
        if (s_changed) {
            settings::save();
            hotas::configure();  // (the input thread's copy)
        }
        if (s_display) applyDisplaySettings();
    }
    ImGui::End();
    if (s_help) {
        // one line, smaller where it is long; two lines (split at the space nearest the middle)
        // where it would get too small
        const float avail = w - 2.f * pad, tr = 0.5f * s_ui;
        float px = 19.f * s_ui;
        const float full = textWidth(s_font, px, s_help, tr);
        if (full <= avail || px * avail / full >= 15.f * s_ui) {
            if (full > avail) px *= avail / full;
            drawText(bg, s_font, px, ImVec2(a.x + pad, helpY), alpha(kHolo, 220), s_help, tr);
        } else {
            const std::string text = s_help;
            size_t split = std::string::npos;
            for (size_t i = 0; i < text.size(); i++)
                if (text[i] == ' ' && (split == std::string::npos || std::abs(int(i) - int(text.size() / 2)) <
                                                                         std::abs(int(split) - int(text.size() / 2))))
                    split = i;
            const std::string l1 = text.substr(0, split), l2 = split == std::string::npos ? "" : text.substr(split + 1);
            px = 17.f * s_ui;
            const float wide = std::max(textWidth(s_font, px, l1.c_str(), tr), textWidth(s_font, px, l2.c_str(), tr));
            if (wide > avail) px *= avail / wide;
            drawText(bg, s_font, px, ImVec2(a.x + pad, helpY - px * 0.55f), alpha(kHolo, 220), l1.c_str(), tr);
            drawText(bg, s_font, px, ImVec2(a.x + pad, helpY + px * 0.6f), alpha(kHolo, 220), l2.c_str(), tr);
        }
    }
    s_focus = false;
    if (s_captureRow < 0 && s_navBackTb && tbNow() >= s_navBackTb) s_navBackTb = 0;
    return true;
}

// R2_MENU_BIND_TEST=1 (with R2_MENU=1 R2_MENU_SECTION=3, automated runs only: their bindings
// live in build/test_cache): rebinds A and STICK UP on the keyboard through synthetic key
// presses, logs the results, then resets the keyboard profile.
void pushKey(SDL_Scancode sc) {
    for (int down = 1; down >= 0; down--) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.timestamp = SDL_GetTicksNS();
        e.key.windowID = aurora_get_window() ? SDL_GetWindowID(aurora_get_window()) : 0;
        e.key.scancode = sc;
        e.key.key = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
        e.key.down = down != 0;
        SDL_PushEvent(&e);
    }
}
// R2_MENU_TEXT_TEST=1 (with R2_MENU=1 R2_MENU_SECTION=5 R2_MENU_ROW=1 and R2_INPUT set): types
// into the achievements page's user name row through synthetic key and text events
void pushText(const char* text) {
    SDL_Event e{};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.timestamp = SDL_GetTicksNS();
    e.text.windowID = aurora_get_window() ? SDL_GetWindowID(aurora_get_window()) : 0;
    e.text.text = SDL_strdup(text);  // (SDL keeps it for the event's lifetime; a test, leaked)
    SDL_PushEvent(&e);
}
void textSelfTest() {
    static const bool on = envFlag("R2_MENU_TEXT_TEST") && getenv("R2_INPUT");
    if (!on) return;
    static int k = 0;
    switch (++k) {
    case 30: logf("menu", "text test: user '%s', editing %d", s_raUser.c_str(), s_textEditing); pushKey(SDL_SCANCODE_RETURN); break;
    case 40: logf("menu", "text test: editing %d after Enter", s_textEditing); pushText("Wedge"); break;
    case 50: pushText("Antilles"); break;
    case 60: pushKey(SDL_SCANCODE_RETURN); break;
    case 70: logf("menu", "text test: user '%s', editing %d", s_raUser.c_str(), s_textEditing); pushKey(SDL_SCANCODE_RETURN); break;
    case 80: pushText("x"); break;
    case 90: pushKey(SDL_SCANCODE_ESCAPE); break;
    case 100: logf("menu", "text test: after Esc: user '%s', editing %d, menu open %d", s_raUser.c_str(), s_textEditing, s_open); break;
    }
}

// R2_MENU_HOTAS_TEST=1 (with R2_HOTAS_TEST's virtual stick pressing button 5 around its poll 150
// and moving axis 4 around poll 300): the FLIGHT STICK page listens for GameCube A, then for the
// yaw axis, and logs what it bound
void hotasSelfTest() {
    static const bool on = envFlag("R2_MENU_HOTAS_TEST");
    if (!on) return;
    static int k = 0;
    settings::Settings& st = settings::get();
    auto listen = [&](int what, int rowIndex) {
        switchSection(FlightStick);
        s_rowSel[FlightStick] = s_hotasRowOf[rowIndex];
        s_scrollToSel = true;
        hotasCaptureStart(what, s_hotasRowOf[rowIndex], "the self-test");
    };
    switch (++k) {
    case 20: switchSection(FlightStick); break;
    case 60:
        logf("menu", "hotas test: before: A = %d, yaw = %d", st.hotasButtons[settings::HbA], st.hotasYaw);
        listen(settings::HbA, settings::HbA);
        break;
    case 250: logf("menu", "hotas test: after pressing stick button 5: A = %d, listening %d", st.hotasButtons[settings::HbA], s_hotasCapture); break;
    case 260: listen(kHotasCapAxis + int(HaYaw), int(settings::kHotasButtonCount) + int(HaYaw)); break;
    case 420: logf("menu", "hotas test: after moving axis 4: yaw = %d, listening %d", st.hotasYaw, s_hotasCapture); break;
    default: break;
    }
}

// R2_MENU_HOTAS_PROFILE_TEST=1 (a user folder; R2_HOTAS_TEST's stick): saves the setup with roll
// on axis 4 as "Test Stick", loads "Xbox Controller", then "Test Stick" again, logging each
void hotasProfileSelfTest() {
    static const bool on = envFlag("R2_MENU_HOTAS_PROFILE_TEST");
    if (!on) return;
    static int k = 0;
    settings::Settings& st = settings::get();
    auto show = [&](const char* when) {
        logf("menu", "profile test %s: profile '%s' (modified %d), device '%s', roll %d, pitch %d, yaw %d, throttle %d; %zu profiles",
             when, st.hotasProfile.c_str(), settings::hotasProfileModified(), st.hotasDevice.c_str(), st.hotasRoll, st.hotasPitch,
             st.hotasYaw, st.hotasThrottle, hotasProfileList(true).size());
    };
    switch (++k) {
    case 400: show("at the start"); break;
    case 410:
        st.hotasRoll = 4;
        show("roll set to 4");
        hotasProfileApplied(settings::hotasProfileSave("Test Stick") ? "Saved 'Test Stick'" : "save failed");
        show("saved as Test Stick");
        break;
    case 420: settings::hotasProfileLoad("Xbox Controller"), hotasProfileApplied("Loaded 'Xbox Controller'"), show("Xbox Controller loaded"); break;
    case 430: settings::hotasProfileLoad("Test Stick"), hotasProfileApplied("Loaded 'Test Stick'"), show("Test Stick loaded"); break;
    default: break;
    }
}

void bindSelfTest() {
    textSelfTest();
    hotasSelfTest();
    hotasProfileSelfTest();
    static const bool on = envFlag("R2_MENU_BIND_TEST") && getenv("R2_INPUT");
    if (!on) return;
    static int k = 0;
    const auto rows = controlRows();
    auto show = [&](const char* when) {
        logf("menu", "bind test %s: A = %s, STICK UP = %s, STICK DOWN = %s", when, bindingText(rows[0]).c_str(),
             bindingText(rows[12]).c_str(), bindingText(rows[13]).c_str());
    };
    switch (++k) {
    case 30: s_padDevice = false; show("before"); startCapture(0); break;
    case 40: pushKey(SDL_SCANCODE_K); break;
    case 60: show("after A=K"); startCapture(12); break;
    case 70: pushKey(SDL_SCANCODE_I); break;
    case 90: show("after STICK UP=I"); startCapture(1); break;
    case 100: pushKey(SDL_SCANCODE_ESCAPE); break;
    case 120: show("after Esc (B unchanged)"); logf("menu", "bind test: B = %s, menu open %d", bindingText(rows[1]).c_str(), s_open); break;
    case 130:
        aurora::pad::reset_to_defaults(profileTarget());
        aurora::pad::save_profiles();
        show("after reset");
        break;
    default: break;
    }
}

// R2_MENU_PAD_TEST=1 (with R2_MENU=1, automated runs): an SDL virtual gamepad - the same path
// as a real controller - switches tabs, moves, changes the volume, toggles, then closes the
// menu with B; the log shows where each step got to.
void padSelfTest() {
    if (!padTest()) return;
    static SDL_Joystick* joy = nullptr;
    static int k = 0;
    if (!joy) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "Red Two test pad";
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        joy = id ? SDL_OpenJoystick(id) : nullptr;
        logf("menu", "pad test: virtual gamepad %u %s", unsigned(id), joy ? "attached" : SDL_GetError());
        if (!joy) return;
    }
    const settings::Settings& s = settings::get();
    auto show = [&](const char* step) {
        logf("menu", "pad test %-22s: open %d tab %s row %d volume %d background %d", step, s_open, kSectionNames[s_section],
             s_rowSel[s_section], s.volume, s.backgroundAudio);
    };
    auto press = [&](int at, SDL_GamepadButton b) {
        if (k == at) SDL_SetJoystickVirtualButton(joy, b, true);
        if (k == at + 4) SDL_SetJoystickVirtualButton(joy, b, false);
    };
    auto stick = [&](int at, SDL_GamepadAxis a, Sint16 v) {
        if (k == at) SDL_SetJoystickVirtualAxis(joy, a, v);
        if (k == at + 4) SDL_SetJoystickVirtualAxis(joy, a, 0);
    };
    k++;
    press(40, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);   // Display -> Gameplay
    press(60, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);   // -> Audio
    press(80, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);    // -> Gameplay
    press(100, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);  // -> Audio
    stick(120, SDL_GAMEPAD_AXIS_LEFTY, 32767);      // stick down: row 1
    press(140, SDL_GAMEPAD_BUTTON_DPAD_UP);         // row 0, master volume
    press(160, SDL_GAMEPAD_BUTTON_DPAD_LEFT);       // 95
    stick(180, SDL_GAMEPAD_AXIS_LEFTX, -32768);     // 90
    press(200, SDL_GAMEPAD_BUTTON_DPAD_DOWN);       // row 1
    press(220, SDL_GAMEPAD_BUTTON_SOUTH);           // A: sound in background off
    press(260, SDL_GAMEPAD_BUTTON_EAST);            // B: close (the launcher stays)
    static bool launcherStart = false;               // the launcher (R2_LAUNCHER=1): START starts the game
    if (k == 300 && s_launcher) SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_START, launcherStart = true);
    if (k == 304 && launcherStart) SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_START, false);
    switch (k) {
    case 30: show("start"); break;
    case 55: show("RB"); break;
    case 75: show("RB"); break;
    case 95: show("LB"); break;
    case 115: show("RB"); break;
    case 135: show("stick down"); break;
    case 155: show("d-pad up"); break;
    case 175: show("d-pad left"); break;
    case 195: show("stick left"); break;
    case 215: show("d-pad down"); break;
    case 235: show("A"); break;
    case 275: show("B"); break;
    case 310: if (launcherStart) logf("menu", "pad test START: launcher %s", s_launcher ? "still open" : "closed, game started"); break;
    default: break;
    }
}

void setOpen(bool open) {
    if (!open) cancelCapture();
    if (!open) hotasCaptureCancel();
    if (!open) browseClose();
    if (!open && s_discPage) discPageClose();
    if (open) s_dolphinStale = true;  // Dolphin's files may have changed meanwhile
    s_confirmSave = false;
    s_confirmQuit = false;
    s_confirmReset = false;
    s_confirmLauncher = false;
    s_confirmLogout = false;
    s_textEditing = false;
    if (open) s_raDolphin = -1;  // (Dolphin may have logged in meanwhile)
    if (open) s_padPsPressed = false;  // (the hints name port 1's controller's buttons until a press)
    s_open = open;
    s_focus = open;
    s_navFresh = true;
    s_scrollToSel = open;
}

}  // namespace

// ---------------------------------------------------------------------------------------
// interface
// ---------------------------------------------------------------------------------------
bool menuOpen() { return s_open; }
bool launcherShowing() { return s_launcher; }

void launcherOpen() {
    s_launcher = true;
    s_launch = false;
    s_section = Display;
    s_rowSel[Display] = 0;  // Start game: Enter / A right away
    s_usingPad = SDL_HasGamepad();  // (button hints; the first input decides after that)
    s_padDevice = s_usingPad && aurora::pad::port_controller(0) != 0;  // (the Controls page's device)
    setOpen(true);
    if (!discReady()) discPageOpen();  // (no disc yet: that first)
}

void launcherSetDisc(const std::string& path, const std::string& note) { discSet(path, note); }
std::string launcherDisc() { return s_discPath; }

static void applyDisplayAspect();  // (below)

// one frame of the launcher, inside an ImGui frame; true: the player started the game
bool launcherFrame() {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return false;
    modsPoll();
    updatePoll();
    hotasProfilePoll();
    const float t = float(double(SDL_GetTicks()) / 1000.0);
    // R2_MENU_SECTION=<n> (screenshots): the launcher turns to that page 1 s after it opened
    // (its opening puts DISPLAY up first)
    static const u64 sectionTb = tbNow();
    if (static const char* sec = getenv("R2_MENU_SECTION"); sec && double(tbNow() - sectionTb) / double(kTbClock) >= 1.0) {
        switchSection(std::clamp(atoi(sec), 0, int(SectionCount) - 1));
        sec = nullptr;
        if (const char* pl = getenv("R2_MENU_PLAYER")) s_editPlayer = std::clamp(atoi(pl), 1, 2) - 1;  // R2_MENU_PLAYER=2
        // R2_MENU_ROW=<n>: and that row selected (scrolled into view)
        static bool rowDone = false;
        if (const char* row = getenv("R2_MENU_ROW"); row && !rowDone) {
            rowDone = true;
            s_rowSel[s_section] = std::max(0, atoi(row));
            s_scrollToSel = true;
        }
    }
    // The launcher keeps the aspect limit too: it followed the window past it (a 48:9 window made
    // wider) until the game started, as only the game's frames applied it (menuDraw).
    applyDisplayAspect();
    drawMenu(settings::get(), t);
    if (s_open) bindSelfTest();
    padSelfTest();
    // R2_LAUNCHER_AUTO=<seconds> (tests): start the game that long after the launcher opened
    static const char* autoEnv = getenv("R2_LAUNCHER_AUTO");
    static const u64 openedTb = tbNow();
    // R2_LAUNCHER_DISC=<path> (tests): that path entered on the disc page 1 s after it opened
    static const char* discEnv = getenv("R2_LAUNCHER_DISC");
    static bool discDone = false;
    if (discEnv && !discDone && double(tbNow() - openedTb) / double(kTbClock) >= 1.0) {
        discDone = true;
        logf("menu", "launcher: R2_LAUNCHER_DISC %s: %s", discEnv, discChoose(discEnv) ? "taken" : "refused");
    }
    // R2_LAUNCHER_BROWSE=<folder> (screenshots): the disc browser on that folder
    static const char* browseEnv = getenv("R2_LAUNCHER_BROWSE");
    static bool browseDone = false;
    if (browseEnv && !browseDone) {
        browseDone = true;
        discPageOpen();
        browseBegin(BrowseMode::Disc, Display, browseEnv);
    }
    if (autoEnv && double(tbNow() - openedTb) / double(kTbClock) >= atof(autoEnv)) {
        logf("menu", "launcher: R2_LAUNCHER_AUTO start");
        s_launch = true;
    }
    if (s_launch && !discReady()) {  // (no game without its disc)
        s_launch = false;
        discPageOpen();
    }
    if (!s_launch) return false;
    s_launcher = s_launch = false;
    setOpen(false);
    return true;
}

void setHudAnchoring(bool on) {
    static bool last = false;
    if (on != last) {
        GpBracket own;  // (AuroraSetHudAnchoring drains Aurora's FIFO)
        gpAssertOwner("setHudAnchoring");
        AuroraSetHudAnchoring(last = on);
    }
}

// Perspective aspects the game's cameras were widened to (hle_CameraSetup): Aurora shows those
// projections as they are. The latest 8; Aurora hears of each new one once.
// The aspects cameras were widened to (Aurora leaves such projections alone). Deferred ones reach
// Aurora at the next frame boundary (menuDraw): AuroraSetWidenedAspects drains the GX FIFO, which
// in the middle of the game's frame (Rebel Strike's camera update) processed a command only half
// written ("invalid alpha comp 16711935").
static std::mutex s_widenedMutex;
static float s_widenedList[8] = {};
static u32 s_widenedCount = 0, s_widenedNext = 0;
static bool s_widenedPending = false;
static std::atomic<u32> s_widenedGen{0};  // bumped by each change (the GX bridge sends the list in order with the draws)

u32 widenedAspects(float* out, u32& count) {
    std::lock_guard lock(s_widenedMutex);
    count = s_widenedCount;
    for (u32 i = 0; i < s_widenedCount; i++) out[i] = s_widenedList[i];
    return s_widenedGen.load(std::memory_order_relaxed);
}

u32 widenedAspectsGen() { return s_widenedGen.load(std::memory_order_relaxed); }

void noteWidenedAspect(float aspect, bool deferred) {
    // Not deferred: AuroraSetWidenedAspects drains Aurora's FIFO. The bracket is outside the mutex:
    // the GP thread takes the mutex itself (widenedAspectsInOrder), and the outermost gpResume may
    // run the GP (level 2: a handoff).
    if (!deferred) gpStop();
    bool known = false;
    {
        std::lock_guard lock(s_widenedMutex);
        for (u32 i = 0; i < s_widenedCount && !known; i++) known = std::abs(s_widenedList[i] - aspect) < 0.0005f;
        if (!known) {
            s_widenedList[s_widenedNext] = aspect;
            s_widenedNext = (s_widenedNext + 1) % 8;
            s_widenedCount = std::min<u32>(s_widenedCount + 1, 8);
            s_widenedPending = deferred;
            s_widenedGen.fetch_add(1, std::memory_order_relaxed);
            if (!deferred) {
                gpAssertOwner("noteWidenedAspect");
                AuroraSetWidenedAspects(s_widenedList, s_widenedCount);
            }
        }
    }
    if (!deferred) gpResume();
    if (known) return;
    // (VR widens the culling with the head every frame: the tester's third session logged 28,000 of these
    // lines. At most 4 a second then, with how many were left out.)
    static auto windowAt = std::chrono::steady_clock::now();
    static int inWindow = 0, skipped = 0;
    const auto now = std::chrono::steady_clock::now();
    if (now - windowAt > std::chrono::seconds(1)) windowAt = now, inWindow = 0;
    if (++inWindow > 4) {
        skipped++;
        return;
    }
    if (skipped) {
        logf("wide", "widened camera aspect %.4f%s (%d more not logged)", aspect, deferred ? " (from the next frame)" : "", skipped);
        skipped = 0;
        return;
    }
    logf("wide", "widened camera aspect %.4f%s", aspect, deferred ? " (from the next frame)" : "");
}

static void applyWidenedAspects() {
    std::lock_guard lock(s_widenedMutex);
    if (!s_widenedPending) return;
    s_widenedPending = false;
    AuroraSetWidenedAspects(s_widenedList, s_widenedCount);
}

void menuImGuiInit(const void*) {
    ImGuiIO& io = ImGui::GetIO();
    // the menu does its own navigation (above); ImGui's would move a second cursor
    io.ConfigFlags &= ~(ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard);
    // Windows' Bahnschrift; on Linux one shipped next to the program (the AppImage's
    // share/red-two/font.ttf, a condensed DejaVu) or the system's DejaVu / Noto
    std::vector<std::string> fonts;
    if (const char* f = getenv("R2_FONT")) fonts.push_back(f);
#if defined(_WIN32)
    fonts.push_back("C:\\Windows\\Fonts\\bahnschrift.ttf");
#elif defined(__ANDROID__)
    for (const char* f : {"/system/fonts/RobotoCondensed-Regular.ttf", "/system/fonts/Roboto-Regular.ttf",
                          "/system/fonts/NotoSans-Regular.ttf", "/system/fonts/DroidSans.ttf"})
        fonts.push_back(f);
#else
    if (const char* base = SDL_GetBasePath()) {
        fonts.push_back(std::string(base) + "../share/red-two/font.ttf");
        fonts.push_back(std::string(base) + "font.ttf");
    }
    for (const char* f : {"/usr/share/fonts/TTF/DejaVuSansCondensed.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansCondensed.ttf",
                          "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                          "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"})
        fonts.push_back(f);
#endif
    for (const std::string& path : fonts) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) continue;
        fclose(f);
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        s_font = io.Fonts->AddFontFromFileTTF(path.c_str(), kFontPx, &cfg);
        s_fontBig = io.Fonts->AddFontFromFileTTF(path.c_str(), kBigPx, &cfg);
        if (s_font && s_fontBig) {
            vr::xr::toastFont(path.c_str());  // (the toast in the headset is drawn with it too)
            break;
        }
    }
    if (!s_font) s_font = s_fontBig = io.Fonts->AddFontDefault();
    applyStyle();
}

void applyRenderScale();  // (below: "Window size" follows the window)
static void spanEvent(const SDL_Event& e);  // (below: fullscreen across three screens)

void menuEvent(const void* p) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(p);
    if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) applyRenderScale();
    spanEvent(e);
    if (rebindingNow()) return;  // rebinding takes these
    // (a flight stick SDL takes for a gamepad: its Back opens nothing - hotas::stickGamepad)
    if ((e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) && hotas::stickGamepad(e.gbutton.which)) return;
    if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && hotas::stickGamepad(e.gaxis.which)) return;
    if (s_launcher) {  // no opening or closing: Esc only leaves the folder browser / the disc page
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_ESCAPE && !s_textEditing) menuStepBack();
        return;
    }
    if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {
        if (e.key.key == SDLK_F1 || e.key.key == SDLK_AC_BACK) {  // (AC_BACK: Android's back button / gesture)
            logf("menu", "F1: %s", s_open ? "close" : "open");
            s_usingPad = false;
            if (!s_open) s_padDevice = false;  // Controls shows the keyboard's
            setOpen(!s_open);
        } else if (e.key.key == SDLK_ESCAPE && s_open && !s_textEditing) {
            if (!menuStepBack()) {  // (the folder browser / the disc page: back a step)
                logf("menu", "Esc: close");
                setOpen(false);
            }
        }
    } else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        // Back toggles the menu when it is let go with nothing else pressed meanwhile: Back + RB
        // and the other hotkeys hold it too
        if (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) {
            s_backDown = true;
            s_backChord = false;
        } else if (s_backDown) {
            s_backChord = true;
        }
    } else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && s_backDown && e.gaxis.value > 16000 &&
               (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
        s_backChord = true;
    } else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_UP && e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) {
        const bool toggle = s_backDown && !s_backChord && (!automatedRun() || getenv("R2_HOTKEY_TEST"));
        s_backDown = false;
        if (toggle) {
            logf("menu", "controller Back: %s", s_open ? "close" : "open");
            s_usingPad = true;
            if (!s_open) s_padDevice = aurora::pad::port_controller(0) != 0;  // Controls shows the controller's
            setOpen(!s_open);
        }
    }
}

void toast(const std::string& text) {
    gpAssertMain("toast");
    s_toast = text;
    s_toastTb = tbNow();
    vr::xr::toast(text.c_str());  // (and in the headset, with VR: R2_VR_TOAST=0 turns that off)
}

// The aspect Aurora renders at: the setting's, or the window's (-1) up to settings::maxAspect()
// (52:9 for "Match window", 21:9 with R2_MATCH_WINDOW_21X9=1; 48:9 for the three-screen choice; or
// R2_MAX_ASPECT) - a wider window gets a frame of that aspect with bars at the sides.
static float s_appliedAspect = 0.f;
static float s_scaleAspect = 0.f;  // the aspect the render scale was last held for (applyRenderScale)

static float displayAspect() {
    // R2_VR_EYE_RES (vr/openxr.h): the render target whose display copy is both eyes side by side
    // at the headset's size, whatever the setting or the window
    if (float scale = 0.f, aspect = 0.f; vr::xr::eyeRenderTarget(scale, aspect)) return aspect;
    const float a = settings::aspectValue(settings::aspectInUse());  // (two monitors: aspectInUse)
    const float most = settings::maxAspect();
    if (a > 0.f) return std::min(a, most);
    int w = 0, h = 0;
    if (SDL_Window* win = aurora_get_window()) SDL_GetWindowSizeInPixels(win, &w, &h);
    return w > 0 && h > 0 && float(w) / float(h) > most ? most : -1.f;
}

static float frameAspect();
static void applyDisplayAspect() {
    // a frame aspect the scale was not held for (the setting or the window changed): the scale again
    if (std::fabs(frameAspect() - s_scaleAspect) > 0.01f) applyRenderScale();
    {
        // VR two-player stage 2 (R2_VR_2P=1, gx_bridge.cpp): player 2's band is the window's size
        int w = 0, h = 0;
        if (SDL_Window* win = aurora_get_window()) SDL_GetWindowSizeInPixels(win, &w, &h);
        vr2pWindowPixels(w, h);
    }
    const float a = displayAspect();
    if (a == s_appliedAspect) return;  // (AuroraSetDisplayAspect drains the GX worker)
    s_appliedAspect = a;
    AuroraSetDisplayAspect(a);
}

// ubershaders (Aurora patch 0021): R2_UBER=0/1/2 (off, hybrid, every draw: testing) overrides
int uberShaderMode() {
    static const char* uberEnv = getenv("R2_UBER");
    return uberEnv ? atoi(uberEnv) : settings::get().ubershaders ? 1 : 0;
}

// "Window size" renders at the whole multiple of the GameCube's 480 lines nearest the window's
// height (at least 1), and the picture is scaled to the window from there. At a fractional
// scale (2149x1612: 3.36) the off-screen passes the game copies into textures came out a pixel
// short at their edges: Rebel Strike's water ripple map, tiled across the water, showed a line
// along every tile's edge.
float windowRenderScale() {
    int w = 0, h = 0;
    if (SDL_Window* win = aurora_get_window()) SDL_GetWindowSizeInPixels(win, &w, &h);
    if (h <= 0) return 0.f;  // (no window yet: Aurora's own window-size scale)
    return float(std::max(1, int(std::lround(float(h) / 480.f))));
}

// The render scale is held to a pixel budget: a 3840x720 window at 48:9 with "2160p (4K)" (4.5)
// rendered 11520x2160 with msaa 4 - three times 4K's pixels, 400 MB per multisampled target - and
// ran out of memory (a playtest, Dec 3: three crashes). The budget is the widest the release renders at
// 4K, 5120x2160 (21:9), so nothing up to 21:9 changes; wider frames get the largest whole scale
// within it (48:9: 3, 7680x1440, still twice the window's own pixels). R2_EFB_PIXELS=<n> sets the
// budget, 0 turns it off.
static float frameAspect() {
    const float a = settings::aspectValue(settings::aspectInUse());  // (two monitors: aspectInUse)
    const float most = settings::maxAspect();
    if (a > 0.f) return std::min(a, most);
    int w = 0, h = 0;
    if (SDL_Window* win = aurora_get_window()) SDL_GetWindowSizeInPixels(win, &w, &h);
    if (w <= 0 || h <= 0) return 4.f / 3.f;
    return std::clamp(float(w) / float(h), 4.f / 3.f, most);  // (narrower: the 4:3 frame's own width)
}

static float budgetScale(float scale, float aspect) {
    static const double budget = [] {
        const char* e = getenv("R2_EFB_PIXELS");
        return e ? atof(e) : 5120.0 * 2160.0;
    }();
    const double lines = 480.0, width = lines * aspect;
    double most = 16384.0 / width;  // the widest texture a GPU takes
    if (budget > 0.0) most = std::min(most, std::sqrt(budget / (lines * width)));
    // whole steps (a fractional scale leaves lines at the edges of copied effects: windowRenderScale)
    if (scale <= 0.f || scale <= most + 1e-3) return scale;
    return float(std::max(1.0, std::floor(most + 1e-3)));
}

void applyRenderScale() {
    const settings::Settings& s = settings::get();
    const float wanted = s.resolution == settings::Resolution::Window ? windowRenderScale() : settings::resolutionScale(s.resolution);
    s_scaleAspect = frameAspect();
    // R2_VR_EYE_RES (vr/openxr.h): the eye's height in the lines the display copy takes (of Aurora's
    // logical frame buffer: this runtime never configures the VI, so 640x480), whatever the
    // resolution setting (and the R2_EFB_PIXELS budget, which is for the flat window)
    uint32_t ew = 0, eh = 0;
    float eyeScale = wanted, eyeAspect = 0.f;
    const bool eyeRes = vr::xr::eyeRenderTarget(eyeScale, eyeAspect) && vr::xr::eyeResolution(ew, eh);
    const float scale = eyeRes ? eyeScale : budgetScale(wanted, s_scaleAspect);
    static float applied = -1.f;
    if (scale == applied) return;
    applied = scale;
    VISetFrameBufferScale(scale);
    if (eyeRes)
        logf("gfx", "render scale %g (R2_VR_EYE_RES: each eye %ux%u, the render target %.0f lines; the resolution setting waits)", scale,
             ew, eh, double(scale) * 480.0);
    else if (scale != wanted)
        logf("gfx", "render scale %g (%s held to %g at aspect %.3f: R2_EFB_PIXELS)", scale,
             settings::resolutionName(s.resolution), wanted, s_scaleAspect);
    else
        logf("gfx", "render scale %g (%s)", scale, settings::resolutionName(s.resolution));
}

// Fullscreen for three screens (the 48:9 choice; a playtest, Dec 3). SDL's fullscreen is borderless at
// the display's desktop mode (Aurora sets no fullscreen mode, so the display mode never changes):
// with NVIDIA Surround or AMD Eyefinity the three monitors are one wide display and it covers all
// three. Without them the system reports three displays and fullscreen filled one. So with the
// 48:9 choice, on a display not wider than 4:1, fullscreen is a borderless window over the
// displays in a row with the window's: those that touch end to end and share some of its height,
// three of them (the window's display in the middle where it can be), as tall as all three cover.
// It is on top of other windows (the taskbar) while it has the focus, not after Alt+Tab. Fewer
// than three in the row: the usual fullscreen on one display, logged. R2_FAKE_SPAN=<w>x<h> (tests
// on one screen): a borderless window of that size at (0,0) instead, through the same code, its
// middle screen the middle third or R2_FAKE_SPAN_MIDDLE=<x>,<w>.
enum class WinMode { Windowed, Fullscreen, Spanned };
static WinMode s_winMode = WinMode::Windowed;
static SDL_Rect s_spanRect{};      // the spanning window's bounds (desktop coordinates)
static SDL_Rect s_spanMiddle{};    // its middle display's, within the window (x from its left edge)
static SDL_Rect s_windowedRect{};  // the window before it spanned, to go back to
static bool s_windowedKnown = false;
// spanMiddleCenter (read by the game's thread for its movie frames)
static std::atomic<float> s_spanMiddleAt{0.f};

float spanMiddleCenter() { return s_spanMiddleAt.load(std::memory_order_relaxed); }

bool fullscreenSpans() { return settings::get().aspect == settings::Aspect::R48_9; }

static bool fakeSpan(SDL_Rect& r, SDL_Rect& middle) {
    static const char* e = getenv("R2_FAKE_SPAN");
    int w = 0, h = 0;
    if (!e || sscanf(e, "%dx%d", &w, &h) != 2 || w < 320 || h < 240) return false;
    r = {0, 0, w, h};
    int mx = w / 3, mw = w - 2 * (w / 3);
    if (const char* m = getenv("R2_FAKE_SPAN_MIDDLE")) {
        int x = 0, mwid = 0;
        if (sscanf(m, "%d,%d", &x, &mwid) == 2 && x >= 0 && mwid > 0 && x + mwid <= w) mx = x, mw = mwid;
    }
    middle = {mx, 0, mw, h};
    return true;
}

// The bounds to span (r) and its middle display's (within r), or false with the reason in why.
static bool spanBounds(SDL_Window* win, SDL_Rect& r, SDL_Rect& middle, std::string& why) {
    const SDL_DisplayID here = SDL_GetDisplayForWindow(win);
    SDL_Rect hb{};
    if (!here || !SDL_GetDisplayBounds(here, &hb) || hb.w <= 0 || hb.h <= 0) {
        why = "the window's display is unknown";
        return false;
    }
    char line[160];
    if (hb.w > 4 * hb.h) {  // one display wider than 4:1: Surround / Eyefinity (or a 32:9 panel)
        snprintf(line, sizeof line, "display %dx%d at (%d,%d) is wider than 4:1 (one display for all screens: Surround / Eyefinity)",
                 hb.w, hb.h, hb.x, hb.y);
        why = line;
        return false;
    }
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    std::vector<SDL_Rect> all;
    std::string list;
    for (int i = 0; ids && i < n; i++) {
        SDL_Rect b{};
        if (!SDL_GetDisplayBounds(ids[i], &b)) continue;
        all.push_back(b);
        snprintf(line, sizeof line, "%s%dx%d at (%d,%d)", list.empty() ? "" : ", ", b.w, b.h, b.x, b.y);
        list += line;
    }
    SDL_free(ids);
    static std::string logged;  // (once per arrangement: this runs at every display setting change)
    if (list != logged) {
        logged = list;
        logf("gfx", "displays: %s; the window's: %dx%d at (%d,%d)", list.c_str(), hb.w, hb.h, hb.x, hb.y);
    }
    // the row: from the window's display outward, while a display touches the row's end (a few
    // pixels of gap allowed) and shares some of that end's height
    const auto same = [](const SDL_Rect& a, const SDL_Rect& b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; };
    const auto sharesHeight = [](const SDL_Rect& a, const SDL_Rect& b) { return a.y < b.y + b.h && b.y < a.y + a.h; };
    constexpr int kGap = 8;
    std::vector<SDL_Rect> row{hb};
    for (bool grew = true; grew;) {
        grew = false;
        for (const SDL_Rect& b : all) {
            if (std::any_of(row.begin(), row.end(), [&](const SDL_Rect& x) { return same(x, b); })) continue;
            if (sharesHeight(b, row.front()) && std::abs(b.x + b.w - row.front().x) <= kGap) {
                row.insert(row.begin(), b);
                grew = true;
            } else if (sharesHeight(b, row.back()) && std::abs(row.back().x + row.back().w - b.x) <= kGap) {
                row.push_back(b);
                grew = true;
            }
        }
    }
    if (row.size() < 3) {
        snprintf(line, sizeof line, "%d display%s in a row with the window's (three needed)", int(row.size()),
                 row.size() == 1 ? "" : "s");
        why = line;
        return false;
    }
    // three of them, the window's display in the middle where it can be
    size_t at = 0;
    while (at < row.size() && !same(row[at], hb)) at++;
    const size_t first = std::min(at > 0 ? at - 1 : 0, row.size() - 3);
    const SDL_Rect &a = row[first], &m = row[first + 1], &c = row[first + 2];
    // as tall as all three cover (screens of different heights: no part of the picture off them)
    const int top = std::max({a.y, m.y, c.y});
    const int bottom = std::min({a.y + a.h, m.y + m.h, c.y + c.h});
    if (bottom - top < 240) {
        why = "the displays in the row share too little of their height";
        return false;
    }
    r = {a.x, top, c.x + c.w - a.x, bottom - top};
    middle = {m.x - a.x, 0, m.w, r.h};
    if (a.h != m.h || c.h != m.h || a.w != m.w || c.w != m.w)
        logf("gfx", "spanning: the three displays differ (%dx%d, %dx%d, %dx%d): the picture is as tall as all three cover",
             a.w, a.h, m.w, m.h, c.w, c.h);
    return true;
}

bool isFullscreen() {
    SDL_Window* win = aurora_get_window();
    return s_winMode == WinMode::Spanned || (win && (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0);
}

void setFullscreen(bool on) {
    SDL_Window* win = aurora_get_window();
    if (!win) return;
    // (SDL's fullscreen may have been left some other way: the flag says what it is)
    const bool sdlFull = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;
    if (s_winMode != WinMode::Spanned) s_winMode = sdlFull ? WinMode::Fullscreen : WinMode::Windowed;
    WinMode want = on ? WinMode::Fullscreen : WinMode::Windowed;
    SDL_Rect r{}, middle{};
    std::string why;
    if (on && fullscreenSpans()) {
        if (fakeSpan(r, middle)) {
            want = WinMode::Spanned;
            why = "R2_FAKE_SPAN";
        } else if (spanBounds(win, r, middle, why)) {
            want = WinMode::Spanned;
            why.clear();
        }
    }
    if (want == s_winMode && (want != WinMode::Spanned || (r.x == s_spanRect.x && r.y == s_spanRect.y &&
                                                         r.w == s_spanRect.w && r.h == s_spanRect.h)))
        return;
    if (s_winMode == WinMode::Spanned) {  // back to the window it was (also before SDL's fullscreen: its display)
        SDL_SetWindowAlwaysOnTop(win, false);
        SDL_SetWindowBordered(win, true);
        SDL_SetWindowResizable(win, true);
        if (s_windowedKnown) {
            SDL_SetWindowSize(win, s_windowedRect.w, s_windowedRect.h);
            SDL_SetWindowPosition(win, s_windowedRect.x, s_windowedRect.y);
        }
        SDL_SyncWindow(win);
        s_spanRect = s_spanMiddle = SDL_Rect{};
        s_spanMiddleAt.store(0.f, std::memory_order_relaxed);
    }
    if (want == WinMode::Spanned) {
        if (sdlFull) {
            SDL_SetWindowFullscreen(win, false);
            SDL_SyncWindow(win);
        }
        if (s_winMode != WinMode::Spanned) {
            SDL_RestoreWindow(win);  // (a maximized window keeps its size)
            SDL_SyncWindow(win);
            s_windowedKnown = SDL_GetWindowPosition(win, &s_windowedRect.x, &s_windowedRect.y) &&
                              SDL_GetWindowSize(win, &s_windowedRect.w, &s_windowedRect.h);
        }
        SDL_SetWindowBordered(win, false);
        SDL_SetWindowResizable(win, false);
        SDL_SetWindowPosition(win, r.x, r.y);
        SDL_SetWindowSize(win, r.w, r.h);
        SDL_SetWindowAlwaysOnTop(win, (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) != 0);
        SDL_SyncWindow(win);
        s_spanRect = r;
        s_spanMiddle = middle;
        const float at = (float(middle.x) + float(middle.w) * 0.5f) / float(r.w);
        s_spanMiddleAt.store(std::fabs(at - 0.5f) < 0.002f ? 0.f : at, std::memory_order_relaxed);
        logf("gfx", "fullscreen: spanning %s: %dx%d at (%d,%d), the middle screen %d..%d", why.empty() ? "3 displays" : why.c_str(),
             r.w, r.h, r.x, r.y, middle.x, middle.x + middle.w);
    } else {
        SDL_SetWindowFullscreen(win, want == WinMode::Fullscreen);
        SDL_SyncWindow(win);
        if (want == WinMode::Fullscreen && fullscreenSpans())
            logf("gfx", "fullscreen on one display (not spanning): %s", why.c_str());
        else
            logf("gfx", "%s", want == WinMode::Fullscreen ? "fullscreen" : "windowed");
    }
    s_winMode = want;
}

// The spanning window on top while it has the focus (over the taskbar), not after Alt+Tab; the
// span again when the displays change (one added, removed or moved)
static void spanEvent(const SDL_Event& e) {
    if (s_winMode != WinMode::Spanned) return;
    SDL_Window* win = aurora_get_window();
    if (!win) return;
    if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) SDL_SetWindowAlwaysOnTop(win, true);
    else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) SDL_SetWindowAlwaysOnTop(win, false);
    else if (e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED || e.type == SDL_EVENT_DISPLAY_MOVED ||
             e.type == SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED) {
        logf("gfx", "displays changed: the span again");
        setFullscreen(true);
    }
}

void applyDisplaySettings() {
    GpBracket own;  // (Aurora setters; usually already inside a main job or the bracketed pollEvents)
    gpAssertOwner("applyDisplaySettings");
    const settings::Settings& s = settings::get();
    applyRenderScale();
    applyDisplayAspect();
    AuroraSetUberShaders(uberShaderMode());
    AuroraSetForcedAnisotropy(u16(s.anisotropy));  // (Aurora patch 0030)
    // widescreen: letterboxed cinematics fill the screen (4:3 keeps the original bars).
    // R2_NO_LETTERBOX_FILL=1 keeps the bars in widescreen too (testing the cuts into cinematics)
    static const bool noFill = envFlag("R2_NO_LETTERBOX_FILL");
    AuroraSetLetterboxFill(!noFill && settings::aspectInUse() != settings::Aspect::R4_3);  // (two monitors: aspectInUse)
    // (also the aspect: the 48:9 choice spans the screens, the others fill one)
    setFullscreen(s.fullscreen || vr2pBorderlessHeld());  // (VR two-player: borderless by default)
    viSetRate(settings::playRate());
}

// Before the game starts, every pipeline in the cache is built (gx_bridge.cpp precompileShaders);
// frames of its own show how far it got.
void drawShaderProgress(u32 done, u32 total, u64 texDone, u64 texTotal, u64 texBytes) {
    if (!GImGui || !GImGui->WithinFrameScope) return;  // (no UI frame before the first XFB exists)
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float ui = std::clamp(disp.y / 1080.f, 0.6f, 3.f);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), disp, IM_COL32(0, 0, 0, 255));
    const float cx = disp.x * 0.5f, cy = disp.y * 0.5f;
    const bool textures = texTotal != 0;
    const char* title = textures ? "PREPARING SHADERS AND TEXTURES" : "PREPARING SHADERS";
    const float tpx = 38.f * ui, track = 5.f * ui;
    const float top = textures ? cy - 120.f * ui : cy - 80.f * ui;
    drawText(dl, s_fontBig, tpx, ImVec2(cx - textWidth(s_fontBig, tpx, title, track) * 0.5f, top), kGold, title, track);
    const float w = std::min(disp.x * 0.5f, 720.f * ui), h = 8.f * ui;
    const float px = 22.f * ui;
    // one bar with its caption under it
    const auto bar = [&](float y, float f, const char* caption) {
        const ImVec2 a(cx - w * 0.5f, y - h * 0.5f), b(cx + w * 0.5f, y + h * 0.5f);
        dl->AddRectFilled(a, b, IM_COL32(30, 52, 86, 255), h * 0.5f);
        f = std::clamp(f, 0.f, 1.f);
        if (f > 0.f) dl->AddRectFilled(a, ImVec2(a.x + w * f, b.y), kAmber, h * 0.5f);
        drawText(dl, s_font, px, ImVec2(cx - textWidth(s_font, px, caption) * 0.5f, b.y + 14.f * ui), kText, caption);
        return b.y;
    };
    char line[96];
    snprintf(line, sizeof line, "Shaders  %u / %u", done, total);
    float y = textures ? cy - 40.f * ui : cy;
    float below = bar(y, total ? float(done) / float(total) : 1.f, line);
    if (textures) {
        snprintf(line, sizeof line, "Textures  %llu / %llu  (%.1f GiB)", (unsigned long long)texDone,
                 (unsigned long long)texTotal, double(texBytes) / double(1ull << 30));
        below = bar(cy + 50.f * ui, float(texDone) / float(texTotal), line);
    }
    const char* note = textures ? "Shaders the game has used on this PC compile and the texture pack loads into memory."
                                : "Every shader the game has used on this PC is compiled before it starts.";
    const char* note2 = "Shaders take long only after a graphics driver update.";
    const float npx = 19.f * ui;
    drawText(dl, s_font, npx, ImVec2(cx - textWidth(s_font, npx, note) * 0.5f, below + 66.f * ui), kDim, note);
    drawText(dl, s_font, npx, ImVec2(cx - textWidth(s_font, npx, note2) * 0.5f, below + 92.f * ui), kDim, note2);
}

void menuDraw() {
    // widescreen: the game's cameras take the aspect the frame is rendered at (so they also cull
    // for it); 4:3 restores the original
    // R2_VR_EYE_RES: the picture's size follows the headset's session (on while it runs), the
    // eyes' frustum (known with the first eyes) and the game's display copy (its columns and lines,
    // front end and missions: vr::xr::noteDisplayCopy), not the window's events
    static const bool eyeResAsked = getenv("R2_VR_EYE_RES") != nullptr;
    if (eyeResAsked) applyRenderScale();
    applyDisplayAspect();  // match window: a resize may cross the 52:9 limit
    applyWidenedAspects();  // (noteWidenedAspect's deferred ones)
    // The lock-on reticle on foot: four 2D triangles under an identity orthographic projection,
    // moved by their position matrix to where the game projected the target with its widened
    // camera (hle_ViewportAspect). As 4:3 2D Aurora moved them toward the middle by 1 / k (well
    // inside a probe droid near the screen's edge); as projected sprites they stay on the target
    // with their 4:3 shape. R2_NO_PROJECTED_SPRITES=1 turns it off (A/B).
    static const bool projectedSprites = [] {
        const char* e = getenv("R2_NO_PROJECTED_SPRITES");
        const bool on = !(e && *e == '1');
        AuroraSetProjectedSprites(on);
        return on;
    }();
    (void)projectedSprites;
    {
        u32 w = 0, h = 0;
        AuroraGetRenderSize(&w, &h);
        if (s_appliedAspect > 0.f) setGameAspect(s_appliedAspect);
        else if (w && h) setGameAspect(std::min(double(w) / double(h), double(settings::maxAspect())));
    }
    settings::Settings& s = settings::get();
    modsPoll();
    updatePoll();
    hotasProfilePoll();  // (flight stick: a device's input profile when it connects)
    // button prompts follow the bindings (a controller connected, a rebind): checked twice a second
    {
        static u64 lastIconsTb = 0;
        const u64 now = tbNow();
        if (now - lastIconsTb >= kTbClock / 2) {
            // (reads controller names from SDL: not while the input thread updates the controllers)
            if (input::JoystickAccess joy; joy) {
                lastIconsTb = now;
                buttonIconsUpdate();
            }
        }
    }
    // volume: (volume / 100)^2 roughly follows loudness; silent in the background if asked
    {
        SDL_Window* win = aurora_get_window();
        const bool focused = !win || (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) != 0;
        const float v = float(std::clamp(s.volume, 0, 100)) / 100.f;
        // (VR two-player: the headset's player hears the game whatever the window's focus - player 2's
        // window minimized or another program in front must not silence player 1)
        audio::setGain(!s.backgroundAudio && !focused && !vr2pAtlasOn() ? 0.f : v * v);
    }
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    static bool testOpen = envFlag("R2_MENU");  // screenshots of the menu in automated runs
    if (testOpen) {
        testOpen = false;
        setOpen(true);
        if (const char* sec = getenv("R2_MENU_SECTION")) s_section = std::clamp(atoi(sec), 0, int(SectionCount) - 1);
        if (const char* row = getenv("R2_MENU_ROW")) s_rowSel[s_section] = std::max(0, atoi(row));
        if (const char* pl = getenv("R2_MENU_PLAYER")) s_editPlayer = std::clamp(atoi(pl), 1, 2) - 1;  // (CONTROLS: whose)
        s_usingPad = envFlag("R2_MENU_PAD");
        s_padDevice = envFlag("R2_MENU_PAD");  // (the Controls page shows the controller)
        // R2_MENU_PAD=ps: a PlayStation controller's button names in the hints (automated runs
        // read no controllers in the menu)
        if (const char* v = getenv("R2_MENU_PAD"); v && !strcmp(v, "ps")) {
            s_padType = SDL_GAMEPAD_TYPE_PS5;
            s_padPsPressed = true;
        }
    }
    // R2_MENU_AT=<a>,<b> (a test, automated runs): the menu opened at retrace a and closed at b, so a
    // scripted run can show it mid-game (co-op on two monitors: the F1 menu on both displays while
    // the game is paused). The pads are idle while it is open, as with F1.
    static const std::pair<u32, u32> menuAt = [] {
        unsigned a = 0, b = 0;
        const char* e = getenv("R2_MENU_AT");
        if (e && sscanf(e, "%u,%u", &a, &b) >= 1 && a)
            logf("menu", "R2_MENU_AT (a test): the menu opens at retrace %u, closes at %u", a, b);
        else
            a = b = 0;
        return std::pair<u32, u32>{a, b};
    }();
    if (menuAt.first) [[unlikely]] {
        static int step = 0;
        const u32 r = viRetraceCount();
        if (step == 0 && r >= menuAt.first) {
            step = 1;
            setOpen(true);
            logf("menu", "R2_MENU_AT: opened at retrace %u", r);
        } else if (step == 1 && menuAt.second && r >= menuAt.second) {
            step = 2;
            setOpen(false);
            logf("menu", "R2_MENU_AT: closed at retrace %u", r);
        }
    }

    // presented frames per second (half-second window)
    s_fpsFrames++;
    const u64 now = tbNow();
    if (now - s_fpsTb >= kTbClock / 2) {
        s_fps = s_fpsTb ? float(double(s_fpsFrames) * double(kTbClock) / double(now - s_fpsTb)) : 0.f;
        s_fpsFrames = 0;
        s_fpsTb = now;
    }
    const ImGuiIO& io = ImGui::GetIO();
    const float ui = std::clamp(io.DisplaySize.y / 1080.f, 0.6f, 3.f);
    const float t = float(double(SDL_GetTicks()) / 1000.0);
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    if (s.showFps && !s_open) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.0f FPS", s_fps);
        const float px = 20.f * ui;
        const ImVec2 at(14.f * ui, 12.f * ui);
        const float tw = textWidth(s_font, px, buf, 2.f * ui);
        panel(fg, ImVec2(at.x - 8.f * ui, at.y - 5.f * ui), ImVec2(at.x + tw + 10.f * ui, at.y + px + 5.f * ui), 6.f * ui,
              IM_COL32(6, 14, 30, 170), IM_COL32(2, 6, 14, 190), alpha(kGold, 140), 1.f);
        drawText(fg, s_font, px, at, kGold, buf, 2.f * ui);
    }
    // The mission timer (settings mission_timer / R2_MISSION_TIMER=1; hle_game.cpp missionTimerFrame
    // decides when it shows and reads the game's mission clock): small, slightly see-through text with a
    // faint shadow and no box, at the top-left corner of the game's picture - inside bars (4:3, a window
    // wider than the aspect), and at the 4:3 HUD's corner when "HUD at screen edges" is off, as the
    // game's own HUD then is. Its size follows the picture's height. Below the frame rate when that is
    // shown. Window only: in VR the headset's eyes never get this overlay (the flat window copy does).
    if (float secs = 0.f; !s_open && missionTimerShown(&secs)) {
        const ImVec2 d = io.DisplaySize;
        const float a = s_appliedAspect > 0.f ? s_appliedAspect : d.y > 0.f ? d.x / d.y : 4.f / 3.f;
        const float picW = std::min(d.x, d.y * a), picH = picW / a;
        float x0 = (d.x - picW) * 0.5f;
        const float y0 = (d.y - picH) * 0.5f;
        if (!s.hudEdges && a > 4.f / 3.f + 0.01f) x0 += (picW - picH * 4.f / 3.f) * 0.5f;  // (the 4:3 HUD's corner)
        const float k = std::clamp(picH / 1080.f, 0.5f, 3.f);
        const float px = 19.f * k, margin = 14.f * k;
        float y = y0 + margin * 0.8f;
        if (s.showFps) y = std::max(y, 12.f * ui + 20.f * ui + 10.f * k);  // (under the frame rate's panel)
        char buf[24];
        const long whole = long(secs);
        if (whole >= 3600) snprintf(buf, sizeof buf, "%ld:%02ld:%02ld", whole / 3600, (whole / 60) % 60, whole % 60);
        else snprintf(buf, sizeof buf, "%ld:%02ld", whole / 60, whole % 60);
        const ImVec2 at(x0 + margin, y);
        const float sh = std::max(1.f, 1.5f * k);
        drawText(fg, s_font, px, ImVec2(at.x + sh, at.y + sh), IM_COL32(0, 0, 0, 110), buf, 1.f * k);
        drawText(fg, s_font, px, at, alpha(kText, 175), buf, 1.f * k);
        // R2_TIMER_LOG=1: where it is drawn, once for each new place or size (the frame dumps hold the
        // game's picture only, not this overlay: the log says where the timer sits in the window)
        static const bool logOn = envFlag("R2_TIMER_LOG");
        static ImVec4 logged(-1.f, -1.f, -1.f, -1.f);
        if (logOn && (logged.x != at.x || logged.y != at.y || logged.z != px || logged.w != d.x)) {
            logged = ImVec4(at.x, at.y, px, d.x);
            logf("timer", "drawn at %.0f,%.0f, %.0f px tall (%s), window %.0fx%.0f, the picture %.0fx%.0f at %.0f,%.0f (aspect %.3f%s)",
                 double(at.x), double(at.y), double(px), buf, double(d.x), double(d.y), double(picW), double(picH),
                 double((d.x - picW) * 0.5f), double(y0), double(a), !s.hudEdges ? ", HUD at screen edges off: the 4:3 HUD's corner" : "");
        }
    }
    // save state messages: 2.5 s at the top, fading out
    if (!s_toast.empty()) {
        const double age = double(now - s_toastTb) / double(kTbClock);
        if (age < 2.5) {
            const float a = age < 2.0 ? 1.f : float((2.5 - age) / 0.5);
            const float px = 24.f * ui;
            const float tw = textWidth(s_font, px, s_toast.c_str(), 3.f * ui);
            const ImVec2 c(io.DisplaySize.x * 0.5f, 64.f * ui);
            const ImVec2 pa(c.x - tw * 0.5f - 22.f * ui, c.y - px * 0.5f - 12.f * ui),
                pb(c.x + tw * 0.5f + 22.f * ui, c.y + px * 0.5f + 12.f * ui);
            panel(fg, pa, pb, 10.f * ui, alpha(IM_COL32(8, 18, 38, 255), int(225 * a)), alpha(IM_COL32(2, 6, 14, 255), int(235 * a)),
                  alpha(kGold, int(200 * a)), 1.5f * ui);
            drawText(fg, s_font, px, ImVec2(c.x - tw * 0.5f, c.y - px * 0.55f), alpha(kGold, int(255 * a)), s_toast.c_str(),
                     3.f * ui);
        } else {
            s_toast.clear();
        }
    }
    // RetroAchievements pop-ups: top right, stacked, 5 s each (only the first few at a time)
    {
        auto& list = ra::popups();
        const double secs = double(now) / double(kTbClock);
        constexpr double kShow = 5.0;
        float y = 18.f * ui;
        int shown = 0;
        for (auto it = list.begin(); it != list.end() && shown < 3; shown++) {
            if (it->shownAt < 0) it->shownAt = secs;
            const double age = secs - it->shownAt;
            if (age > kShow) {
                it = list.erase(it);
                continue;
            }
            const float a = float(std::min({1.0, age / 0.25, (kShow - age) / 0.5}));
            const float px = 19.f * ui, tpx = 16.f * ui, badge = 64.f * ui, padIn = 12.f * ui;
            // the text: a title line, then the text's lines (split at '\n')
            std::vector<std::string> lines;
            for (size_t p0 = 0; p0 <= it->text.size();) {
                const size_t nl = it->text.find('\n', p0);
                lines.push_back(it->text.substr(p0, nl == std::string::npos ? std::string::npos : nl - p0));
                if (nl == std::string::npos) break;
                p0 = nl + 1;
            }
            float tw = textWidth(s_font, tpx, it->title.c_str(), 2.f * ui);
            for (const auto& l : lines) tw = std::max(tw, textWidth(s_font, px, l.c_str(), 0.f));
            void* tex = ra::image(it->badgeUrl);
            const float textX = it->badgeUrl.empty() ? padIn : padIn * 2.f + badge;
            const float w = std::min(textX + tw + padIn * 1.5f, io.DisplaySize.x * 0.6f);
            const float h = std::max(badge, tpx + 6.f * ui + float(lines.size()) * (px + 4.f * ui)) + padIn * 2.f;
            const float slide = (1.f - std::min(1.f, float(age / 0.25))) * 40.f * ui;
            const ImVec2 pa(io.DisplaySize.x - w - 18.f * ui + slide, y), pb(pa.x + w, y + h);
            panel(fg, pa, pb, 10.f * ui, alpha(IM_COL32(8, 18, 38, 255), int(230 * a)), alpha(IM_COL32(2, 6, 14, 255), int(240 * a)),
                  alpha(kGold, int(200 * a)), 1.5f * ui);
            if (tex)
                fg->AddImage(ImTextureID(uintptr_t(tex)), ImVec2(pa.x + padIn, pa.y + padIn),
                             ImVec2(pa.x + padIn + badge, pa.y + padIn + badge), ImVec2(0, 0), ImVec2(1, 1), alpha(IM_COL32_WHITE, int(255 * a)));
            float ty = pa.y + padIn;
            drawText(fg, s_font, tpx, ImVec2(pa.x + textX, ty), alpha(kAmber, int(255 * a)), it->title.c_str(), 2.f * ui);
            ty += tpx + 6.f * ui;
            for (size_t i = 0; i < lines.size(); i++) {
                drawText(fg, s_font, px, ImVec2(pa.x + textX, ty), alpha(i == 0 ? kGold : kText, int(255 * a)), lines[i].c_str(), 0.f);
                ty += px + 4.f * ui;
            }
            y = pb.y + 10.f * ui;
            ++it;
        }
    }
    vr::xr::skipIndicator(cinematicHoldProgress(), cinematicSkip());  // (and in the headset, with VR: R2_VR_SKIPBAR=0 turns that off)
    if (const float hold = cinematicHoldProgress(); hold > 0.f) {  // B held in a cutscene (hle_game.cpp)
        const char* text = "HOLD B TO SKIP";
        const float px = 22.f * ui;
        const float tw = textWidth(s_font, px, text, 6.f * ui);
        // (a movie shown at 16:9 in the middle of a wider window: at its corner, not the window's;
        // spanning three screens of different widths, the middle screen's middle: spanMiddleCenter)
        float right = io.DisplaySize.x;
        if (const float above = movieCenterAbove(); above > 0.f && io.DisplaySize.x > above * io.DisplaySize.y) {
            const float movieW = io.DisplaySize.y * 16.f / 9.f, at = spanMiddleCenter();
            const float mid = at > 0.f ? std::clamp(at * io.DisplaySize.x, movieW * 0.5f, io.DisplaySize.x - movieW * 0.5f)
                                       : io.DisplaySize.x * 0.5f;
            right = mid + movieW * 0.5f;
        }
        const ImVec2 at(right - tw - 40.f * ui, io.DisplaySize.y - px - 46.f * ui);
        drawText(fg, s_font, px, at, alpha(kGold, 230), text, 6.f * ui, alpha(kAmber, 40));
        const float y = at.y + px + 8.f * ui;
        fg->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + tw, y + 3.f * ui), alpha(kGold, 60));
        fg->AddRectFilled(ImVec2(at.x, y), ImVec2(at.x + tw * hold, y + 3.f * ui), kAmber);
    }
    if (cinematicSkip()) {
        const char* text = "SKIPPING";
        const float px = 34.f * ui;
        const float tw = textWidth(s_font, px, text, 8.f * ui);
        const ImVec2 c(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
        const float pulse = 0.6f + 0.4f * std::sin(t * 6.f);
        drawText(fg, s_font, px, ImVec2(c.x - tw * 0.5f, c.y - px * 0.5f), alpha(kGold, int(255 * pulse)), text, 8.f * ui,
                 alpha(kAmber, 40));
        const float bw = tw * 1.2f, y = c.y + px * 0.9f;
        fg->AddRectFilled(ImVec2(c.x - bw * 0.5f, y), ImVec2(c.x + bw * 0.5f, y + 2.f * ui), alpha(kGold, 60));
        const float x = c.x - bw * 0.5f + std::fmod(t * 0.8f, 1.f) * bw * 0.8f;
        fg->AddRectFilled(ImVec2(x, y), ImVec2(x + bw * 0.2f, y + 2.f * ui), kAmber);
    }
    if (s_open && !drawMenu(s, t)) {
        logf("menu", "controller B: close");
        setOpen(false);
    }
    // VR: the menu's panel in the headset too, on a quad in front of the head (vr/openxr.h menuFrame;
    // R2_VR_MENU=0 or settings.ini vr_menu=0: the window only). The window keeps its menu as drawn
    // above, once, over the game dimmed by the panel's backdrop.
    if (vr::xr::wanted()) {
        const ImVec2 d = io.DisplaySize;
        const bool open = s_open && d.x >= 1.f && d.y >= 1.f;
        vr::xr::menuFrame(open, open ? s_panelShownA.x / d.x : 0.f, open ? s_panelShownA.y / d.y : 0.f,
                          open ? s_panelShownB.x / d.x : 1.f, open ? s_panelShownB.y / d.y : 1.f);
    }
    if (s_open) bindSelfTest();
    padSelfTest();
}

}  // namespace rt::gfx
