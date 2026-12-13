// Renders the game's GX command stream with Aurora.
//
// Aurora decodes raw BP/CP/XF registers and draws itself, but it takes memory references
// (vertex arrays, textures, palettes, EFB copy destinations) as host pointers through its own
// GX_AURORA sub-commands, as a source port's GX calls would send them. The game's stream has
// the hardware form instead: physical addresses in CP 0xA0-0xAF, BP TX_SETIMAGE3, the TLUT
// load registers and the copy registers. This bridge forwards the stream and translates those:
//   * vertex arrays: sized from the indices the draws actually use (Aurora uploads whole arrays)
//   * textures: one LOAD_TEXOBJ per changed texture map before a draw, from the raw registers
//     (Aurora caches textures by content hash, so memory the game rewrites shows up)
//   * palettes: TMEM TLUT loads are remembered and bound to Aurora TLUT slots at draw time
//   * EFB copies: source rect, destination size/format/address; display copies end the frame
// Display lists are inlined by the CP model (hw/gx_fifo.cpp), so CALL_DL never arrives here.
#include "gx_bridge.h"
#include "coop2m_window.h"  // (co-op on two monitors: the second window)

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <aurora/gfx.hpp>
#include <dolphin/gx/GXStruct.h>
#include <aurora/texture.hpp>
#include <aurora/vr_hooks.hpp>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <xxhash.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXCommandList.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <initializer_list>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <vector>

#include "../../../extern/aurora/lib/gx/fifo.hpp"
#include "../../../extern/aurora/lib/r3_perf.hpp"

#ifdef _WIN32
// user32 SetWindowPos without pulling <windows.h> into this file (its macros clash with GX names).
extern "C" __declspec(dllimport) int __stdcall SetWindowPos(void*, void*, int, int, int, int, unsigned);
extern "C" __declspec(dllimport) long long __stdcall GetWindowLongPtrW(void*, int);
extern "C" __declspec(dllimport) long long __stdcall SetWindowLongPtrW(void*, int, long long);
extern "C" __declspec(dllimport) int __stdcall GetSystemMetrics(int);
extern "C" __declspec(dllimport) int __stdcall ShowWindow(void*, int);
#endif
#include "../achievements.h"
#include "../vr/head_pose.h"
#include "../vr/layers.h"
#include "../vr/openxr.h"
#include "../game.h"
#include "../hw/gx_fifo.h"
#include "../hw/musyx_dsp.h"
#include "../hotkeys.h"
#include "../mods.h"
#include "tex_dump.h"
#include "../runtime.h"
#include "../savestate.h"
#include "../settings.h"

namespace rt::gfx {
namespace fifo = aurora::gx::fifo;

namespace {

bool s_enabled = false;
bool s_inFrame = false;
u64 s_lastFrameTb = 0;
u64 s_frames = 0;
FILE* s_dump = nullptr;
u64 s_dumpFrame = ~0ull;
u64 s_dumpCount = 1;  // R2_GX_DUMP=<first>[,<count>]
// R2_GX_DUMP=v<w>x<h>@<x>,<y>[,<count>]: the dump starts with the first viewport of that size at
// that EFB place (the game's own numbers, 3 pixels either way), in the middle of its frame, and
// runs <count> frames (4 if not given). For passes the game draws once (Rebel Strike's on-foot
// lightmaps, built as gameplay starts), which F10 or a time can't catch.
bool s_dumpVpArmed = false;
float s_dumpVp[4] = {};  // w, h, x, y
bool s_dumpVpStarted = false;
u64 s_vblanks = 0;    // retraces seen (R2_GX_SKIP windows)
u32 s_frameDraws = 0;  // draws so far in this presented frame (R2_GX_SKIP i<from>-<to>)
bool s_movieInFrame = false;  // a movie quad was drawn in this frame (movieCenterFrame)
std::atomic<float> s_movieCenterAbove{0.f};  // movieCenterFrame: the window aspect frames are centered above (0: not now; menuDraw reads it)
std::atomic<u32> s_lastFrameDraws{0};  // the last presented frame's (lastFrameDraws)
bool s_topCopied = false;  // this frame already has a display copy at the XFB's first line
// The last XFB shown, which also holds a texture copy of its picture (see the display copies):
// a CPU-made snapshot of an XFB is drawn from it instead (see prepareTextures).
u32 s_shownXfb = 0, s_shownXfbW = 0, s_shownXfbLines = 0;
std::unordered_map<u32, u32> s_xfbTex;  // XFB address -> its texture copy's image0 (w, h, RGB565)
// The CPU-made snapshot's stand-in (prepareTextures): the XFB whose copy is drawn for it, kept for
// as long as the snapshot is drawn, and a second, soft copy of each XFB for a cinematic skip's fade
u32 s_snapSrc = 0;
u64 s_snapFrame = 0;        // the last frame that drew the snapshot
bool s_snapSoft = false;    // this snapshot fades a skipped cinematic: the soft copy
u64 s_skipFrame = ~0ull;    // the last frame a cinematic skip dropped draws in
u64 s_startFrame = ~0ull;   // the last frame player 1 held Start in (a pause menu: an abort's fade stays sharp)
u64 s_yFrame = ~0ull;       // the last frame player 1 held Y in (the targeting computer's button: vrTargetingDraw)
std::unordered_map<u32, std::vector<u8>> s_softKeys;  // XFB address -> the soft copy's key memory
bool snapLocked(u32 xfb) { return s_snapSrc == xfb && s_frames <= s_snapFrame + 2; }

// Aurora's frames ended while a VR hook sees them: the hook's frameEncode runs once for each
// aurora_end_frame, in order, on the render thread, so the n-th one counted here is the n-th one it
// gets (R2_STEREO_CHECK reads back the picture of one chosen frame: vrViewEncode)
std::atomic<u64> s_auroraFrames{0};
void auroraEndFrame() {
    if (aurora::vr::hooks().frameEncode) s_auroraFrames.fetch_add(1, std::memory_order_relaxed);
    aurora_end_frame();
}
// R2_STEREO_CHECK (stereoCheck*, with the VR view dump below): off unless asked for
bool s_checkOn = false;
bool s_checkHashing = false;  // the game's GX commands of this frame are kept (stereoCheckRecord)
u64 s_checkHash = 0;            // every byte of them
std::vector<u8> s_checkCmds;    // the commands, back to back
std::vector<u32> s_checkOffs;   // where each one starts in s_checkCmds
void stereoCheckRecord(const u8* p, u32 len) {
    s_checkHash = XXH3_64bits_withSeed(p, len, s_checkHash);
    s_checkOffs.push_back(u32(s_checkCmds.size()));
    s_checkCmds.insert(s_checkCmds.end(), p, p + len);
}
void stereoCheckBeginFrame();
void stereoCheckBeforeEnd();
void stereoCheckAfterEnd();

// --- raw state shadowed from the stream ---
u32 s_bpMask = 0xFFFFFF;
u32 s_bp[256] = {};
u32 s_vcdLo = 0, s_vcdHi = 0, s_vatA[8] = {}, s_vatB[8] = {}, s_vatC[8] = {};
u32 s_cpMtxA = 0;         // CP 0x30: position matrix index (draws without per-vertex indices)
float s_xfMtx[256] = {};  // XF 0x000-0x0FF: position/texture matrices (where sprites are, drawExtentX)
// Everything the stream set, for a save state: after a load it is replayed (bridgeAfterLoad)
std::bitset<256> s_bpValid;   // BP registers written so far
u32 s_cp[256] = {};           // CP registers as written
std::bitset<256> s_cpValid;
constexpr u32 kXfShadow = 0x1058;  // XF memory (matrices, lights) and registers
u32 s_xfMem[kXfShadow] = {};
u16 s_xfBlock[kXfShadow] = {};     // XF loads by start address: their length (Aurora takes blocks)

struct Array {
    u32 base = 0;       // physical
    u32 stride = 0;
    u32 sentSize = 0;   // size Aurora has; 0 = not sent since the base changed
};
Array s_arrays[16];

struct TexMap {
    bool dirty = true;
    u64 frame = ~0ull;  // frame the map was last sent
};
TexMap s_tex[8];

struct TlutLoad {
    u32 addr = 0, entries = 0;
};
std::unordered_map<u32, TlutLoad> s_tlutLoads;  // TMEM offset -> last load
struct TlutSlot {
    u32 tmem = ~0u, fmt = 0, addr = 0, entries = 0, id = 0;
};
TlutSlot s_tlutSlots[16];
u32 s_tlutNext = 0;
std::unordered_map<u64, u32> s_tlutIds;  // content key -> Aurora TLUT object id
u32 s_nextTlutId = 1;

inline u32 be16(const u8* p) { return (u32(p[0]) << 8) | p[1]; }
inline u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }

void aur(u16 sub) {
    fifo::write_u8(GX_AURORA);
    fifo::write_u16(sub);
}

// ---------------------------------------------------------------------------------------
// frames
// ---------------------------------------------------------------------------------------
u64 s_lastPollTb = 0;

void pollEvents() {
    GpBracket own;  // (level 2: SDL events reach the menu, settings, F10, the window)
    gpAssertOwner("pollEvents");
    s_lastPollTb = tbNow();
    const AuroraEvent* e = aurora_update();
    for (; e && e->type != AURORA_NONE; ++e) {
        // (co-op on two monitors: the second window's own events stay with it - coop2m_window.cpp)
        if (e->type == AURORA_SDL_EVENT && coop2m::on() && coop2m::event(e->sdl)) [[unlikely]] continue;
        if (e->type == AURORA_EXIT) {
            logf("gfx", "window closed");
            if (coop2m::on()) coop2m::close();  // (the second window's target, then that window)
            quitToDesktop();
        }
        if (e->type == AURORA_SDL_EVENT) {
            menuEvent(&e->sdl);
            touchEvent(&e->sdl);
            audio::deviceEvent(&e->sdl);
        }
        // F10: dump the next two frames' GX commands to the user folder's logs (gx_frame_<n>.txt),
        // for a picture that comes out wrong, where the dump shows every draw and its state
        if (e->type == AURORA_SDL_EVENT && e->sdl.type == SDL_EVENT_KEY_DOWN && !e->sdl.key.repeat &&
            e->sdl.key.key == SDLK_F10)
            requestFrameDump();
        // F11 or Alt+Enter: toggle fullscreen
        if (e->type == AURORA_SDL_EVENT && e->sdl.type == SDL_EVENT_KEY_DOWN && !e->sdl.key.repeat &&
            (e->sdl.key.key == SDLK_F11 || (e->sdl.key.key == SDLK_RETURN && (e->sdl.key.mod & SDL_KMOD_ALT)))) {
            // (the 48:9 choice: across the screens in a row, as the setting does)
            if (aurora_get_window()) {
                vr2pBorderlessRelease();  // (VR two-player: the borderless start is the player's to change)
                const bool full = isFullscreen();
                setFullscreen(!full);
                settings::get().fullscreen = !full;
                settings::save();
            }
        }
    }
}

// Every pipeline in the cache - each one the game has drawn with on this PC - is built before
// the game starts (the player's choice: nothing seen before pops in while its shader compiles;
// Aurora skips a draw until its pipeline exists). Aurora queues them all when it initializes
// (rebuild_pipeline_cache, in the order the game first used them); with Dawn's blob cache that
// takes ~2 s, after a graphics driver update each one compiles again (~25 ms on Aurora's one
// worker: ~55 s for 2,100; patch 0020's 8 workers: ~10 s). The texture packs' prefetch (mods.cpp,
// setting prefetch_textures) runs meanwhile and is waited for too. The setting
// precompile_shaders off (Display page) or R2_NO_PRECOMPILE=1 starts the game at once: the
// queue is still built, on the workers while the game runs, and a draw whose pipeline is not
// built yet is skipped (or drawn by the ubershader, if that is on) until it is.
void precompileShaders() {
    const AuroraStats* st = aurora_get_stats();
    if (!st) return;
    if (envFlag("R2_NO_PRECOMPILE") || !settings::get().precompileShaders) {
        logf("gfx", "shaders not precompiled (setting): %u from the cache compile while the game runs",
             st->createdPipelines + st->queuedPipelines);
        return;
    }
    const u64 t0 = tbNow();
    u32 total = 0;
    bool waited = false;
    for (;;) {
        const u32 queued = st->queuedPipelines;
        const auto tex = aurora::texture::prefetch_status();
        if (queued == 0 && tex.done >= tex.total) break;
        waited = true;
        const u32 done = st->createdPipelines;
        total = std::max(total, done + queued);
        pollEvents();
        if (aurora_begin_frame()) {
            drawShaderProgress(done, total, tex.done, tex.total, tex.bytes);
            auroraEndFrame();
        }
        SDL_Delay(16);
    }
    if (!waited) return;
    const auto tex = aurora::texture::prefetch_status();
    logf("gfx", "before the game started (%.1f s): %u pipelines built, %llu textures prefetched (%.1f GiB%s)",
         double(tbNow() - t0) / double(kTbClock), st->createdPipelines, (unsigned long long)tex.total,
         double(tex.bytes) / double(1ull << 30), tex.budgetFull ? ", memory budget reached" : "");
}

// A session that crashed may have left a pipeline the graphics driver can't build in the cache:
// Aurora builds every cached pipeline at startup, so every start after it crashed too (a player
// on an AMD integrated GPU: "it just flashes and never loads", until the game was reinstalled).
// A marker file lives in the cache folder while the game runs and is removed when it quits
// normally (markSessionClean, from quit(0)); found at startup, the last session crashed, and the
// pipeline and Dawn caches are moved aside (into crashed_cache\) so this start builds afresh.
static std::string s_sessionMarker;

void guardCacheAgainstCrashes(std::string dir) {
    if (envFlag("R2_HEADLESS") || envFlag("R2_BACKGROUND") || getenv("R2_INPUT")) return;  // (tests: their own cache)
    if (dir.empty()) {  // Aurora's own folder (as aurora.cpp picks it)
        char* p = SDL_GetPrefPath(nullptr, game::kGame.app);
        if (!p) return;
        dir = p;
        SDL_free(p);
    }
    if (!dir.empty() && dir.back() != '/' && dir.back() != '\\') dir += '/';
    namespace fs = std::filesystem;
    std::error_code ec;
    s_sessionMarker = dir + "session_running";
    if (fs::exists(s_sessionMarker, ec)) {
        const std::string aside = dir + "crashed_cache/";
        fs::create_directories(aside, ec);
        int moved = 0;
        for (const char* f : {"pipeline_cache.db", "pipeline_cache.db-wal", "pipeline_cache.db-shm", "dawn_cache.db",
                              "dawn_cache.db-wal", "dawn_cache.db-shm"}) {
            if (!fs::exists(dir + f, ec)) continue;
            fs::remove(aside + f, ec);
            fs::rename(dir + f, aside + f, ec);
            if (!ec) moved++;
        }
        logf("gfx", "the last session did not end normally: the shader caches were moved to %s (%d files) and are "
             "built again", aside.c_str(), moved);
    }
    if (FILE* f = fopen(s_sessionMarker.c_str(), "w")) {
        fputs("Red Three is running (removed when it quits normally)\n", f);
        fclose(f);
    }
}

void sessionClean() {
    if (s_sessionMarker.empty()) return;
    std::error_code ec;
    std::filesystem::remove(s_sessionMarker, ec);
}

// The launcher: the settings menu (menu.cpp, in a launcher mode) before the game boots, so
// everything - display, texture packs, shader preparation, controls, achievements - can be set
// before anything of the game runs. On by default (settings::launcher, the first page's "Show
// launcher at start"); R2_LAUNCHER=1/0 overrides (a restart sets it: a reset goes straight into
// the game, "Back to launcher" here), then automated runs skip it, then --launcher /
// --no-launcher, then the setting. Aurora is up meanwhile: its workers build the cached
// pipelines and prefetch textures while the player looks at the settings.
bool launcherWanted(int argc, char** argv) {
    if (const char* e = getenv("R2_LAUNCHER"); e && *e) return *e == '1';
    if (envFlag("R2_BACKGROUND") || envFlag("R2_HEADLESS") || getenv("R2_INPUT") || envFlag("R2_MENU")) return false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--launcher")) return true;
        if (!strcmp(argv[i], "--no-launcher")) return false;
    }
    return settings::get().launcher;
}

void runLauncher() {
    logf("gfx", "launcher open");
    const u64 t0 = tbNow();
    launcherOpen();
    for (;;) {
        pollEvents();  // (closing the window quits)
        ra::idle();    // a login from the ACHIEVEMENTS page
        bool start = false;
        if (aurora_begin_frame()) {
            start = launcherFrame();
            auroraEndFrame();
        }
        if (start) break;
        SDL_Delay(8);
    }
    logf("gfx", "launcher: game started after %.1f s; settings: %s", double(tbNow() - t0) / double(kTbClock),
         settings::summary().c_str());
}

void testQuad();
bool s_testClear = false;  // R2_GFX_TEST: clear each frame to magenta (is presentation working?)
bool s_xfb = true;         // R2_NO_XFB: present the EFB instead of the emulated XFB
bool s_copyLog = false;  // R2_COPY_LOG: every display copy and where it lands

// What onCommand reads of the VI and the cinematic skip: at R2_PERF_GPTHREAD=2 and up the
// snapshot the game thread took at the kick (the bridge runs on the GP thread), else live.
ViSnap viNow() {
    if (const ViSnap* s = gpViSnapshot()) return *s;
    ViSnap v;
    viSnapshot(v);
    return v;
}
bool skipNow() {
    const ViSnap* s = gpViSnapshot();
    return s ? s->skip : cinematicSkip();
}

// Aurora renders on its own thread (GX_PROCESSING_THREAD); gpSync waits until it has caught
// up with every command sent. The game sees the GPU's progress only through draw done, draw
// sync tokens and the CP's status and pointers: syncing there keeps memory the game reuses
// afterwards (vertex arrays, textures) from being read late. R2_GX_THREAD=0 renders inline.
bool s_gxThread = false;
// VR test (vr-head-pose-unverified): R2_HEAD_TEST=<yaw>,<pitch>,<roll>,<x>,<y>,<z> sends one head
// pose before the first draw (Aurora patch 0052-head-pose); R2_EYE_TEST=l|r an eye offset,
// R2_EYE_FOV=<l>,<r>,<u>,<d> its frustum, R2_VR_SCALE the game's units a metre.
static void headTestOnce() {
    static const char* headTest = getenv("R2_HEAD_TEST");
    static bool sent = false;
    if (!headTest || sent || getenv("R2_STEREO_TEST")) return;  // (with stereo: stereoTestFrame)
    sent = true;
    float v[6] = {};
    sscanf(headTest, "%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    const float d = 0.01745329f;
    const float scale = getenv("R2_VR_SCALE") ? float(atof(getenv("R2_VR_SCALE"))) : 1.f;
    const float ipd = getenv("R2_VR_IPD") ? float(atof(getenv("R2_VR_IPD"))) : 0.063f;
    const char* eye = getenv("R2_EYE_TEST");
    const float eyeX = !eye ? 0.f : (*eye == 'l' ? -0.5f : 0.5f) * ipd;
    const auto m = vr::viewFromHead(vr::fromAngles(v[0] * d, v[1] * d, v[2] * d, v[3], v[4], v[5]), scale, eyeX);
    std::array<float, 4> tan{};
    if (const char* f = getenv("R2_EYE_FOV")) {
        vr::Fov fov;
        if (sscanf(f, "%f,%f,%f,%f", &fov.left, &fov.right, &fov.up, &fov.down) == 4) {
            fov.left *= d, fov.right *= d, fov.up *= d, fov.down *= d;
            tan = vr::tangents(fov);
        }
    }
    aur(GX_AURORA_SET_HEAD_POSE);
    for (const float f : m) fifo::write_f32(f);
    for (const float f : tan) fifo::write_f32(f);
    logf("gfx", "VR test: head yaw %g pitch %g roll %g at %g,%g,%g m, eye offset %g m, %g units a metre", v[0], v[1], v[2],
         v[3], v[4], v[5], eyeX, scale);
}

// The game-thread state the VR frame setup reads (vrFrame, stereoTestFrame, vrLayersFrame): the
// cinematic, movie and HUD flags and the chase view's scale (hle_game_glre64.cpp, set at each
// retrace) and the game camera's cuts (cameraCuts: it reads the game's camera in guest memory).
// With R2_PERF_GPTHREAD (on by default on Windows since 0.3.2) the bridge - and with it the VR
// frame setup - runs on the GP thread beside the game thread, which writes those flags and whose
// pager may unmap the camera's page between cameraCuts' check and its read. So they are taken
// once a frame in the frame's main job (beginFrameOnMain: the game thread, while the GP thread
// waits for it; gpOnMain's handoff orders the writes before the bridge reads them), and the VR
// code reads this copy. At level 3 the game thread may be a frame ahead of the frame being drawn
// by then (the same as the VI snapshot's kick); the layers' choices have 2-20 frames of
// hysteresis, the cut count only recenters a cinematic's view (R2_VR_CUTSCENE_CAM). Without the
// GP thread the job runs inline, at the same point as before. Only with VR or the stereo test.
struct VrGameSample {
    bool cinematic = false, movie = false, hudPanels = false;
    float chaseScale = 1.f;
    u32 cuts = 0;
    VrCullDiag cull;  // (vrCullDiagNow: what the culling did with the scene's camera; formatted for F10's dump only)
};
VrGameSample s_vrGame;

// VR layers (docs/VR_DESIGN.md step 4, vr/layers.h; Aurora's GX_AURORA_SET_VR_LAYERS): while the
// frame is drawn for two eyes (R2_STEREO_TEST, or a headset), the HUD goes on a panel in front of
// the seat and cutscenes, movies and menus on a flat screen. Nothing of it is sent otherwise.
bool s_vrStereo = false;       // both eyes are being drawn (stereoTestFrame, vrFrame)
float s_vrScale = 1.f;         // the game's units in a metre, as the eyes were sent
u32 s_vrHudPieces = 0;         // HUD pieces drawn this frame (hle_HudElementDraw / hle_HudPanels)
u32 s_vrSceneDraws = 0;        // the scene's perspective draws this frame (full-size viewport, not the HUD's 3D)
bool s_vrHud3DSent = false;
u8 s_vrModeSent = 0;
float s_vrSceneTanX = 0.f, s_vrSceneTanY = 0.f;  // the scene camera's tangents (vrHudDraw; vrTargetingDraw)
float s_vrPictureAspect = 0.f;                   // the picture's shape as shown (vrLayersFrame)
std::array<float, 4> s_vrEyeTan[2] = {};         // each eye's frustum as sent (left, right, up, down tangents; zeros: none given)
std::array<float, 12> s_vrEyeView[2] = {};       // each eye's view as sent: the game's view space to the eye's (vrTargetingDraw)
bool s_vrInEngine = false;                       // the last frame was an in-engine cinematic drawn in 3D (vrLayersFrame; R2_VR_CUTSCENE_CAM)

// VR two-player stage 4 (R2_VR_2P=1): the layers' arguments as last sent (vrLayersFrame), so a
// co-op frame can be switched between play and the screen at its first picture draw (vr2pFrameDecide)
std::array<float, 12> s_vrLayersArgs = {};
void vrLayersSend(u8 mode) {
    aur(GX_AURORA_SET_VR_LAYERS);
    fifo::write_u8(mode);
    for (const float f : s_vrLayersArgs) fifo::write_f32(f);
}
u8 s_vrModeChosen = 0;  // (stage 4: vrLayersFrame's own choice this frame, before a co-op frame's switch)
bool vr2pAtlas();       // (VR two-player: below)
bool vr2pCoopNow();
u64 s_start2Frame = ~0ull;  // (stage 4: the last frame player 2 held Start in: a co-op pause)

// vrInPlay / vrOnScreen for every thread: both eyes drawn and play (bit 0: the VR layers' play, or
// no layers), or the VR screen (bit 1). Written by the bridge's thread once a frame (ensureFrame);
// read by the game thread's camera hooks, which with R2_PERF_GPTHREAD run beside it.
std::atomic<u8> s_vrPub{0};
void vrPublish() {
    const u8 v = u8((s_vrStereo && (s_vrModeSent == 1 || !vr::layers().on) ? 1 : 0) | (s_vrStereo && s_vrModeSent == 2 ? 2 : 0));
    if (s_vrPub.load(std::memory_order_relaxed) != v) s_vrPub.store(v, std::memory_order_relaxed);
}

// Rebel Strike is in play (not a cutscene, movie, menu, briefing or the pause screen) while its
// HUD's panels are on (hudEdgesFrame: off in the front end, whose menus draw pieces through the
// same function) and it draws the HUD's pieces or the scene in 3D: when the game pauses both stop
// (the pause screen's background is a copy of the last frame, drawn flat), though the panels'
// flag stays set. The HUD alone was not enough: a death (the camera watching the craft go down,
// the HUD gone) went to the flat screen after 20 frames (the tester's first headset session); the world
// is still drawn in 3D then, so it stays in the eyes. 20 frames without either end play. A movie
// is the screen at once; an in-engine cinematic (letterboxed, a real-time cutscene:
// hle_game_glre64.cpp) is too with "In-engine cutscenes: flat screen", and otherwise stays in 3D.
static void vrLayersFrame() {
    const auto& l = vr::layers();
    const u32 pieces = s_vrHudPieces, scene = s_vrSceneDraws;
    s_vrHudPieces = 0, s_vrSceneDraws = 0;
    if (!s_vrStereo || !l.on) {
        s_vrInEngine = false;
        if (s_vrModeSent != 0) {
            s_vrModeSent = 0;
            s_vrModeChosen = 0;
            aur(GX_AURORA_SET_VR_LAYERS);
            fifo::write_u8(0);
            for (int i = 0; i < 12; i++) fifo::write_f32(0.f);
        }
        return;
    }
    static u32 sinceHud = 1000, sinceScene = 1000;
    sinceHud = pieces ? 0 : std::min(sinceHud + 1, 1000u);
    // The scene in 3D: enough perspective draws into the full picture that it is the world, not a
    // model on a menu. 8 were enough for a stray model, not for the pause screen: its Rebel crest is
    // a 3D model of 66 draws (Guns of Dubrillion headless, the frame's dump), so a paused mission
    // stayed in play, both eyes drawn - and the pause screen is drawn in two passes, whose second
    // the eyes' frustums draw unshifted: the crest twice in each eye, the second stretched below
    // (the tester's fourth session, his F10 of 2765 s). The world draws hundreds to thousands (a death,
    // an in-engine cutscene: 1,600-28,000 in his log; play itself has the HUD's pieces too).
    // R2_VR_SCENE_DRAWS=<n> sets the count (200); 8 is the old one.
    static const u32 kSceneDraws = [] {
        const char* e = getenv("R2_VR_SCENE_DRAWS");
        return e && *e ? u32(std::max(1, atoi(e))) : 200u;
    }();
    sinceScene = scene >= kSceneDraws ? 0 : std::min(sinceScene + 1, 1000u);
    // An in-engine cinematic in a mission (letterboxed: a death, the mission's end, a scripted camera;
    // or a real-time cutscene) draws the world in 3D: with "In-engine cutscenes: 3D" (the default)
    // it stays in the eyes, around the player, like play - stereo, turned with the head, culled where
    // the head looks. The letterbox is the VI showing fewer lines: the eye images are cut from the
    // picture the game drew, so there are no bars in them. A movie (pre-rendered), the front end
    // (the HUD's panels off: its hangar and opening scenes too), briefings, results and the pause
    // screen (a flat copy of the last frame) still go on the screen. A frame of the cinematic must
    // draw the scene itself (within 2 frames): a letterboxed movie's first frames, before it is
    // told from a cinematic, draw one textured quad.
    // R2_VR_CUTSCENE_SCREEN=1 (vr/layers.h): every in-engine cinematic on the screen too, as with
    // "In-engine cutscenes: flat screen", whatever that setting says - the head no longer moves a
    // view the game's camera already cuts and sweeps (session 5: "super wonky")
    const bool cinematic = s_vrGame.cinematic;
    // (VR two-player, stage 4: in a co-op session every in-engine cinematic is on the screen, for
    // both players: one picture, flat, in the headset and the window - the design's first version)
    const bool inEngine = cinematic && !s_vrGame.movie && l.cutscenes3D && !l.cutsceneScreen && sinceScene <= 2 && !vr2pCoopNow();
    // The pause screen at once (the tester's sixth session, Dec 3: "the pause menu renders improperly for a
    // second" in the headset). Play ends 20 frames after the HUD's pieces and the scene stop, so the
    // pause screen's first 20 frames were drawn for two eyes: its background, a 2D copy of the stereo
    // frame that does not fill the picture (the two-pass pause screen: x -1..1, y 0..2), drawn once
    // across both eyes, and its crest, until the screen took over (his log: that copy at 98.70 s,
    // `VR layers: screen` at 99.02 s, 3D scene 20 frames ago (66 draws)). Now: player 1 pressed
    // Start in the last half second and the frame drew neither the HUD's pieces nor the scene - the
    // pause screen - and the next frame is the screen (the pause screen's first frame is still drawn
    // as play). A death or a moment in the targeting computer still draws the scene (hundreds of
    // draws); unpausing draws it again and is play at once. R2_VR_PAUSE_AT_ONCE=0: after 20 frames,
    // as before.
    static const bool pauseAtOnce = [] {
        const char* e = getenv("R2_VR_PAUSE_AT_ONCE");
        return !(e && *e == '0');
    }();
    // (VR two-player: either player's Start pauses the game for both - in a co-op session only, so
    // a second pad's Start in a one-player mission changes nothing)
    const bool start2Seen = vr2pCoopNow() && s_start2Frame != ~0ull && s_frames <= s_start2Frame + 30;
    const bool startSeen = (s_startFrame != ~0ull && s_frames <= s_startFrame + 30) || start2Seen;
    if (pauseAtOnce && startSeen && pieces == 0 && scene < kSceneDraws && s_vrGame.hudPanels && !cinematic) {
        if (sinceHud < 20 || sinceScene < 20) {
            static int logs = 0;
            if (logs < 3 && ++logs)
                logf("vr", "VR layers: the pause screen at once (Start pressed, no HUD pieces, %u scene draws; R2_VR_PAUSE_AT_ONCE=0: after 20 frames)%s",
                     scene, logs == 3 ? " (last report)" : "");
        }
        sinceHud = sinceScene = 20;  // (as if both had stopped 20 frames ago: the screen, until either is back)
    }
    const bool play = (sinceHud < 20 || sinceScene < 20) && s_vrGame.hudPanels && (!cinematic || inEngine);
    const bool screen = l.screen == 1 || (l.screen == -1 && !play);
    const u8 mode = screen ? 2 : 1;
    static bool wasInEngine = false;
    const bool inEngineNow = mode == 1 && cinematic;
    // (VR two-player: in a co-op session the frame's final mode is logged at its end - vr2pLayersLog -
    // since its first picture draw may still switch it)
    if ((mode != s_vrModeSent || inEngineNow != wasInEngine) && !vr2pCoopNow())
        logf("vr", "VR layers: %s (HUD pieces %u frames ago, 3D scene %u frames ago (%u draws), panels %s%s)",
             mode == 2 ? "screen (cutscene, movie or menu)"
             : inEngineNow ? "in-engine cutscene in 3D (HUD panel as in play)"
                           : "play: HUD on its panel",
             sinceHud, sinceScene, scene, s_vrGame.hudPanels ? "on" : "off",
             !cinematic                                       ? ""
             : s_vrGame.movie                                   ? ", a movie is shown"
             : inEngine                                       ? ", an in-engine cinematic"
             : l.cutsceneScreen && sinceScene <= 2 && mode == 2 ? ", an in-engine cinematic on the screen (R2_VR_CUTSCENE_SCREEN)"
                                                              : ", a cinematic is shown");
    wasInEngine = inEngineNow;
    s_vrInEngine = inEngineNow;
    s_vrModeSent = mode;
    s_vrModeChosen = mode;
    const float k = s_vrScale;
    // The HUD panel: in front of the head, following it lazily (vr::LazyFollow: still while the head
    // looks within the dead zone of it, then easing back in front of it), or fixed to the seat.
    static vr::LazyFollow follow;
    static auto lastAt = std::chrono::steady_clock::now();
    static bool wasFollowing = false;
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(0.25f, std::chrono::duration<float>(now - lastAt).count());
    lastAt = now;
    vr::Pose head;
    float headYaw = 0.f, headPitch = 0.f;
    const bool haveHead = vr::xr::latestHead(head);
    if (haveHead) vr::lookAngles(head, headYaw, headPitch);
    headPitch = std::clamp(headPitch, -1.05f, 1.05f);  // (60 degrees: the panel never lies flat above or below)
    if (!l.hudFollow || !haveHead) {
        follow.reset(0.f, 0.f);
        wasFollowing = false;
    } else {
        if (!wasFollowing || mode != 1) follow.reset(headYaw, headPitch);  // (at once in front of the head as play starts)
        else follow.step(headYaw, headPitch, dt, l.hudDeadZone * 0.01745329f);
        wasFollowing = mode == 1;
    }
    const float py = follow.yaw, pp = follow.pitch;
    // the panel's center: (0, hudY, -hudDist) turned by its yaw (right) and pitch (up)
    const float cy = std::cos(py), sy = std::sin(py), cp = std::cos(pp), sp = std::sin(pp);
    const float lz = -l.hudDist, ly = l.hudY;
    const float y1 = ly * cp - lz * sp, z1 = ly * sp + lz * cp;  // pitch (about +x)
    const float x2 = -z1 * sy, z2 = z1 * cy;                     // yaw (to the right: about +y by -yaw)
    static int followLogs = 0;
    static bool loggedMoving = false;
    if (l.hudFollow && haveHead && follow.moving != loggedMoving && followLogs < 40) {
        followLogs++;
        loggedMoving = follow.moving;
        logf("vr", "HUD panel %s (head %.0f, %.0f degrees; panel %.0f, %.0f)", follow.moving ? "follows the head" : "settled",
             headYaw * 57.29578, headPitch * 57.29578, py * 57.29578, pp * 57.29578);
    }
    std::array<float, 12>& args = s_vrLayersArgs;  // (sent below, after the picture's shape: vrLayersSend)
    args[0] = x2 * k, args[1] = y1 * k, args[2] = z2 * k;
    args[3] = 0.5f * l.hudWidth * k;
    args[4] = l.sightDist * k;
    args[5] = 0.f, args[6] = l.screenY * k, args[7] = -l.screenDist * k;
    args[8] = 0.5f * l.screenWidth * k;
    // the picture's shape as shown: the aspect setting's, or the window's (as tileCopies); with
    // R2_VR_EYE_RES the render target's (menu.cpp displayAspect: the display copy widened by the VI
    // and stretched to the frame buffer's height), whatever the two say
    float aspect = settings::aspectValue(settings::aspectInUse());  // (two monitors: aspectInUse)
    if (float scale = 0.f, a = 0.f; vr::xr::eyeRenderTarget(scale, a)) {
        aspect = a;
    } else if (aspect <= 0.f) {
        u32 w = 0, h = 0;
        AuroraGetRenderSize(&w, &h);
        aspect = h ? float(w) / float(h) : 0.f;
    }
    args[9] = aspect;
    args[10] = py, args[11] = pp;  // the panel's turn (it faces the head)
    vrLayersSend(mode);
    s_vrPictureAspect = aspect;
}

// VR stereo test: R2_STEREO_TEST=<ipd metres>[,<units a metre>[,<yaw>]] draws every frame side by side,
// left eye in the left half (Aurora's GX_AURORA_SET_STEREO). R2_EYE_FOV=<l>,<r>,<u>,<d> (degrees)
// gives each eye its own frustum; without it each eye keeps the game's projection, squeezed into its
// half (half side-by-side, as 3D televisions take it).
// R2_HEAD_TEST=<yaw>,<pitch>,<roll>[,<x>,<y>,<z>] (degrees, meters) with it: the head turned so, as a
// headset's would be - both eyes, the culling where the head looks (vr::xr::testViews) and the HUD
// panel's follow; R2_HEAD_TEST_AT=<seconds> (emulated) holds the head straight ahead until then, so
// a run shows the turn (the panel easing after it).
static void stereoTestFrame() {
    static const char* test = getenv("R2_STEREO_TEST");
    if (!test) return;
    const float d = 0.01745329f;
    struct Cfg {
        float ipd = 0.063f, scale = 1.f, yaw = 0.f;
        std::array<float, 4> tan{};
        vr::Fov fov{-45.f * 0.01745329f, 45.f * 0.01745329f, 45.f * 0.01745329f, -45.f * 0.01745329f};
        bool head = false;
        float v[6] = {};
        double at = 0.0;
        bool mirror = false;  // R2_EYE_FOV_MIRROR=1: the right eye's frustum is the left's mirrored, as a headset's
        float rate = 0.f;     // R2_HEAD_TEST_RATE=<degrees a second>: the head keeps turning (yaw) from the turn on
        double turnFor = 1e9; // R2_HEAD_TEST_FOR=<seconds>: for so long, then holds still
    };
    static const Cfg cfg = [d] {
        Cfg c;
        sscanf(test, "%f,%f,%f", &c.ipd, &c.scale, &c.yaw);
        if (const char* f = getenv("R2_EYE_FOV")) {
            vr::Fov fov;
            if (sscanf(f, "%f,%f,%f,%f", &fov.left, &fov.right, &fov.up, &fov.down) == 4) {
                fov.left *= d, fov.right *= d, fov.up *= d, fov.down *= d;
                c.tan = vr::tangents(fov);
                c.fov = fov;
            }
        }
        if (const char* h = getenv("R2_HEAD_TEST"); h && *h) c.head = sscanf(h, "%f,%f,%f,%f,%f,%f", &c.v[0], &c.v[1], &c.v[2], &c.v[3], &c.v[4], &c.v[5]) >= 1;
        if (const char* a = getenv("R2_HEAD_TEST_AT"); a && *a) c.at = atof(a);
        c.mirror = envFlag("R2_EYE_FOV_MIRROR");
        if (const char* r = getenv("R2_HEAD_TEST_RATE"); r && *r && c.head) c.rate = float(atof(r));
        if (const char* f = getenv("R2_HEAD_TEST_FOR"); f && *f) c.turnFor = atof(f);
        logf("gfx", "VR stereo test: eyes %g m apart, %g units a meter, head yaw %g%s", c.ipd, c.scale, c.yaw,
             c.head ? " (R2_HEAD_TEST: the head's pose below)" : "");
        if (c.rate != 0.f)
            logf("gfx", "VR test: from the turn on the head keeps turning %g degrees a second (game time) for %g s", c.rate, c.turnFor);
        return c;
    }();
    static const u64 startTb = tbNow();
    const double since = double(tbNow() - startTb) / double(kTbClock);
    const bool turned = cfg.head && since >= cfg.at;
    // (R2_HEAD_TEST_RATE: the yaw goes on turning; a new pose is sent each frame it changes)
    const float yawNow = turned ? cfg.v[0] + cfg.rate * float(std::min(since - cfg.at, cfg.turnFor)) : cfg.yaw;
    const vr::Pose head = turned ? vr::fromAngles(yawNow * d, cfg.v[1] * d, cfg.v[2] * d, cfg.v[3], cfg.v[4], cfg.v[5])
                                 : vr::fromAngles(cfg.yaw * d, 0.f, 0.f);
    // the eyes as a headset would give them (seated space, meters): for the culling and the HUD panel's follow
    vr::xr::Views views;
    const auto r = vr::rotation(head);
    for (int eye = 0; eye < 2; ++eye) {
        const float ex = (eye == 0 ? -0.5f : 0.5f) * cfg.ipd;
        views.pose[eye] = head;
        views.pose[eye].x = head.x + r[0] * ex, views.pose[eye].y = head.y + r[3] * ex, views.pose[eye].z = head.z + r[6] * ex;
        views.fov[eye] = cfg.fov;
        if (eye == 1 && cfg.mirror) views.fov[eye].left = -cfg.fov.right, views.fov[eye].right = -cfg.fov.left;
    }
    // R2_VR_CUTSCENE_CAM: in an in-engine cinematic the eyes as a headset's would be drawn (vrFrame:
    // beginFrame does it), sent again whenever they change
    const bool cine = vr::xr::cutsceneCamMode() > 0;
    if (cine) {
        vr::xr::cutsceneFrame(s_vrInEngine, s_vrGame.cuts);
        vr::xr::cutsceneAdjust(views);
    }
    // (R2_VR_CHASE_SCALE: the world scale times its factor in the chase view; hle_game_glre64.cpp, chaseFrame)
    const float scale = cfg.scale * s_vrGame.chaseScale;
    static float sentScale = 0.f;
    std::array<float, 12> view[2];
    for (int eye = 0; eye < 2; ++eye)
        view[eye] = cine ? vr::viewFromHead(views.pose[eye], scale) : vr::viewFromHead(head, scale, (eye == 0 ? -0.5f : 0.5f) * cfg.ipd);
    static std::array<float, 12> sentView[2] = {};
    static int sent = -1;
    static float sentYaw = 0.f;
    if (sent != int(turned) || (turned && cfg.rate != 0.f && yawNow != sentYaw) || scale != sentScale ||
        (cine && (view[0] != sentView[0] || view[1] != sentView[1]))) {
        const bool transition = sent != int(turned);
        if (scale != sentScale && sentScale != 0.f) logf("gfx", "VR test: world scale %g units a meter (chase view factor %g)", scale, s_vrGame.chaseScale);
        sentScale = scale;
        sentYaw = yawNow;
        sent = int(turned);
        sentView[0] = view[0], sentView[1] = view[1];
        aur(GX_AURORA_SET_STEREO);
        fifo::write_u32(1);
        for (int eye = 0; eye < 2; ++eye) {
            const auto& m = view[eye];
            for (const float f : m) fifo::write_f32(f);
            s_vrEyeView[eye] = m;
            const auto t = eye == 1 && cfg.mirror ? std::array<float, 4>{-cfg.tan[1], -cfg.tan[0], cfg.tan[2], cfg.tan[3]} : cfg.tan;
            for (const float f : t) fifo::write_f32(f);
            s_vrEyeTan[eye] = t;
        }
        if (cfg.head && transition)
            logf("gfx", "VR test: head %s yaw %g pitch %g roll %g at %g,%g,%g m", turned ? "turned:" : "straight ahead until the turn;",
                 turned ? cfg.v[0] : cfg.yaw, turned ? cfg.v[1] : 0.f, turned ? cfg.v[2] : 0.f, cfg.v[3], cfg.v[4], cfg.v[5]);
    }
    s_vrStereo = true;
    s_vrScale = scale;
    vr::xr::testViews(views);
}

// VR through OpenXR (vr/openxr.cpp; settings.ini vr=1 or R2_VR=1; UNTESTED): each frame the
// headset's eyes - their poses in the seated space and their frustums - go to Aurora's stereo
// (both eyes side by side, as R2_STEREO_TEST); the eyes' separation comes with the poses (the
// headset's IPD), turned into the game's units by the world scale.
static void vrFrame() {
    if (!vr::xr::wanted()) return;
    static bool stereoOn = false;
    vr::xr::Views v;
    // (R2_VR_CUTSCENE_CAM: the last frame's in-engine cinematic and the game camera's cuts so far, for
    // beginFrame's cutsceneAdjust)
    if (vr::xr::cutsceneCamMode() > 0) vr::xr::cutsceneFrame(s_vrInEngine, s_vrGame.cuts);
    if (vr::xr::beginFrame(v)) {
        // (R2_VR_CHASE_SCALE: the world scale times its factor in the chase view; hle_game_glre64.cpp, chaseFrame)
        const float scale = vr::xr::unitsPerMetre() * s_vrGame.chaseScale;
        static float loggedScale = 0.f;
        if (stereoOn && scale != loggedScale) logf("vr", "world scale %g units a metre (chase view factor %g)", scale, s_vrGame.chaseScale);
        loggedScale = scale;
        aur(GX_AURORA_SET_STEREO);
        fifo::write_u32(1);
        for (int eye = 0; eye < 2; ++eye) {
            const auto m = vr::viewFromHead(v.pose[eye], scale);
            for (const float f : m) fifo::write_f32(f);
            s_vrEyeView[eye] = m;
            for (const float f : vr::tangents(v.fov[eye])) fifo::write_f32(f);
            s_vrEyeTan[eye] = vr::tangents(v.fov[eye]);
        }
        if (!stereoOn) {
            logf("vr", "stereo on: eyes %.1f mm apart, %g units a metre, left eye frustum %.1f %.1f %.1f %.1f degrees",
                 1000.0 * std::hypot(v.pose[1].x - v.pose[0].x, v.pose[1].y - v.pose[0].y, v.pose[1].z - v.pose[0].z),
                 scale, v.fov[0].left * 57.29578, v.fov[0].right * 57.29578, v.fov[0].up * 57.29578,
                 v.fov[0].down * 57.29578);
        }
        stereoOn = true;
        s_vrStereo = true;
        s_vrScale = scale;
    } else if (stereoOn && !vr::xr::active()) {
        aur(GX_AURORA_SET_STEREO);  // the headset went away: the window's single view again
        fifo::write_u32(0);
        const auto identity = vr::viewFromHead(vr::Pose{}, 1.f);
        for (int eye = 0; eye < 2; ++eye) {
            for (const float f : identity) fifo::write_f32(f);
            for (int i = 0; i < 4; ++i) fifo::write_f32(0.f);
        }
        stereoOn = false;
        s_vrStereo = false;
        logf("vr", "stereo off (the headset's session is not running)");
    }
}

void gpSync() {
    gpAssertOwner("gpSync");
    if (!(s_gxThread && s_inFrame)) return;
    const u64 t0 = gpTick();
    fifo::drain();
    gpPerfSync(gpTick() - t0);
}

// Free look (experimental; the first step towards VR): hold the right mouse button and move the
// mouse to look around the cockpit while the craft flies on; a middle click looks ahead again.
// The renderer turns the scene's 3D draws (Aurora patch 0130). R2_FREELOOK_TEST=<yaw>,<pitch>
// (degrees) holds a fixed look (tests).
// On the 0.3.2 line it is opt-in (R2_FREELOOK=1, or R2_FREELOOK_TEST): with it off nothing differs
// from 0.3.2 (the right mouse button stays the game's). The mouse is read in the frame's main job
// (beginFrameOnMain: SDL on the main thread), the look sent from the bridge's thread.
bool freeLookOn() {
    static const bool on = envFlag("R2_FREELOOK") || getenv("R2_FREELOOK_TEST");
    return on;
}
struct FreeLookMouse {
    float x = 0.f, y = 0.f;
    SDL_MouseButtonFlags buttons = 0;
    bool menu = false;
};
FreeLookMouse s_freeLookMouse;  // (main job -> the bridge's thread: ordered by gpOnMain's handoff)
void freeLookFrame() {
    if (!freeLookOn()) return;
    static float yaw = 0.f, pitch = 0.f, sentYaw = 0.f, sentPitch = 0.f;
    static bool test = false;
    static bool once = [] {
        if (const char* t = getenv("R2_FREELOOK_TEST")) {
            float y = 0, p = 0;
            if (sscanf(t, "%f,%f", &y, &p) >= 1) yaw = y * 0.01745329f, pitch = p * 0.01745329f, test = true;
        }
        return true;
    }();
    (void)once;
    if (!test) {
        static float lastX = 0.f, lastY = 0.f;
        static bool held = false;
        const FreeLookMouse& ms = s_freeLookMouse;
        const float x = ms.x, y = ms.y;
        const SDL_MouseButtonFlags b = ms.buttons;
        if ((b & SDL_BUTTON_RMASK) && !ms.menu) {
            if (held) {
                yaw += (x - lastX) * 0.0035f;
                pitch -= (y - lastY) * 0.0035f;
                yaw = std::clamp(yaw, -2.6f, 2.6f);    // about 150 degrees each way
                pitch = std::clamp(pitch, -1.4f, 1.4f);  // about 80 degrees up and down
            }
            held = true;
            lastX = x, lastY = y;
        } else {
            held = false;
        }
        if (b & SDL_BUTTON_MMASK) yaw = pitch = 0.f;
    }
    if (yaw != sentYaw || pitch != sentPitch) {
        sentYaw = yaw, sentPitch = pitch;
        aur(GX_AURORA_SET_FREE_LOOK);
        fifo::write_f32(yaw);
        fifo::write_f32(pitch);
    }
}

bool vrSampling() {
    static const bool on = vr::xr::wanted() || getenv("R2_STEREO_TEST") != nullptr;
    return on;
}
void vrSampleOnMain() {
    VrGameSample g;
    g.cinematic = cinematicShown();
    g.movie = movieShown();
    g.hudPanels = hudPanelsOn();
    g.chaseScale = vrChaseScale();
    g.cuts = vr::xr::cutsceneCamMode() > 0 ? cameraCuts() : 0;
    g.cull = vrCullDiagNow();
    s_vrGame = g;
}

// The main thread's part of a frame's start (SDL events, the window). With R2_PERF_GPTHREAD the
// bridge runs on the GP thread and this runs as a main job (gpOnMain); the FIFO writes after it
// stay on the caller (the VR frame setup's too: below).
void beginFrameOnMain() {
    pollEvents();
    // (VR two-player stage 5: how long the game's frame start waited for a frame slot - the render thread)
    const bool pacing2p = vr2pAtlas();
    const auto begin0 = pacing2p ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto c2mBegin = coop2m::on() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};  // (co-op on two monitors)
    s_inFrame = aurora_begin_frame();
    if (coop2m::on() && s_inFrame) [[unlikely]] coop2m::frameBegin(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - c2mBegin).count());
    if (pacing2p && s_inFrame) vr2pPacingBegin(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin0).count());
    if (!s_inFrame) return;
    if (freeLookOn()) {
        FreeLookMouse& ms = s_freeLookMouse;
        ms.buttons = SDL_GetMouseState(&ms.x, &ms.y);
        ms.menu = gfx::menuOpen();
    }
    if (vrSampling()) vrSampleOnMain();
}
void ensureFrame() {
    if (s_inFrame) return;
    if (s_checkOn) [[unlikely]] stereoCheckBeginFrame();
    namespace perf = aurora::r3perf;
    perf::Timer beginTimer{perf::BeginFrameNs};
    gpOnMain(beginFrameOnMain);
    if (s_inFrame) freeLookFrame();
    if (s_inFrame) {
        perf::Timer vrTimer{perf::VrFrameNs};
        vrFrame();
    }
    if (s_inFrame) stereoTestFrame();
    if (s_inFrame) vrLayersFrame();
    if (s_inFrame) vrPublish();
    if (s_inFrame && s_testClear) {
        aur(GX_AURORA_CLEAR);
        fifo::write_u8(0x0F);  // whole target, color, alpha, depth
        for (int i = 0; i < 4; i++) fifo::write_u32(0);
        fifo::write_u8(255); fifo::write_u8(0); fifo::write_u8(255); fifo::write_u8(255);
        fifo::write_u32(0xFFFFFF);
        testQuad();
    }
}

// A green quad drawn purely with raw hardware registers, as the game's own GX code would.
void testQuad() {
    auto bp = [](u32 v) { fifo::write_u8(0x61); fifo::write_u32(v); };
    auto cp = [](u8 r, u32 v) { fifo::write_u8(0x08); fifo::write_u8(r); fifo::write_u32(v); };
    auto xf = [](u16 a, std::initializer_list<u32> vals) {
        fifo::write_u8(0x10);
        fifo::write_u32((u32(vals.size() - 1) << 16) | a);
        for (u32 v : vals) fifo::write_u32(v);
    };
    auto f = [](float x) { u32 u; memcpy(&u, &x, 4); return u; };
    cp(0x50, 0x2200);      // POS, CLR0 direct
    cp(0x60, 0);
    cp(0x70, 0x40016009);  // POS XYZ f32, CLR0 RGBA8
    xf(0x1008, {1});       // one color
    xf(0x1009, {1});
    xf(0x100E, {1});       // color0: vertex color, no lighting
    xf(0x1010, {1});
    xf(0x103F, {0});
    bp(0x00000010);        // genmode: 1 color, 0 texgens, 1 stage, no culling
    bp(0xC008FFFA);        // TEV color = RASC
    bp(0xC108FFD0);        // TEV alpha = RASA
    bp(0x2800003F);        // stage 0: no texture, color0
    bp(0x41000018);        // color+alpha update, no blending
    bp(0x40000000);        // no Z
    bp(0xF33F0000);        // alpha test always
    xf(0x0000, {f(1), 0, 0, 0, 0, f(1), 0, 0, 0, 0, f(1), 0});
    cp(0x30, 0);
    xf(0x1018, {0});
    xf(0x101A, {f(320), f(-240), f(16777215), f(660), f(580), f(16777215)});
    xf(0x1020, {f(2.f / 640), f(-1), f(-2.f / 480), f(1), 0, f(-0.5f), 1});
    bp(0x20154154);
    bp(0x213D3333);
    bp(0x590D5B56);  // scissor offset 340 in Aurora's (negated) convention
    fifo::write_u8(0x80);  // quads, format 0
    fifo::write_u16(4);
    const float vtx[4][2] = {{100, 100}, {540, 100}, {540, 380}, {100, 380}};
    for (auto& v : vtx) {
        fifo::write_u32(f(v[0]));
        fifo::write_u32(f(v[1]));
        fifo::write_u32(0);
        fifo::write_u32(0x00FF00FF);
    }
    fifo::finish_draw();
}

// R2_FRAME_LOG: every 10 s, presented frame intervals against the retrace period (how many
// overran it) and the time Aurora's end of frame (submit, present) took.
void frameLog(u64 endStart, u64 endDone) {
    // R2_FRAME_LOG=1: every 10 s; =<n> (2 or more): every n seconds
    static const int secs = getenv("R2_FRAME_LOG") ? std::max(1, atoi(getenv("R2_FRAME_LOG"))) : 0;
    if (!secs) return;
    static u64 last = 0, windowStart = 0, frames = 0, over = 0, maxInterval = 0, endSum = 0, endMax = 0, drawsSum = 0,
               drawsMax = 0;
    // Aurora's per-frame buffers, largest frame (its stats describe the last frame it finished)
    static u32 vertMax = 0, idxMax = 0, uniMax = 0, storMax = 0;
    const u64 period = u64(double(kTbClock) / viRate());
    if (last) {
        const u64 interval = endDone - last;
        if (interval > period + period / 2) over++;
        maxInterval = std::max(maxInterval, interval);
    }
    last = endDone;
    if (!windowStart) windowStart = endDone;
    frames++;
    endSum += endDone - endStart;
    endMax = std::max(endMax, endDone - endStart);
    drawsSum += s_frameDraws;
    drawsMax = std::max<u64>(drawsMax, s_frameDraws);
    if (const AuroraStats* st = aurora_get_stats()) {
        vertMax = std::max(vertMax, st->lastVertSize);
        idxMax = std::max(idxMax, st->lastIndexSize);
        uniMax = std::max(uniMax, st->lastUniformSize);
        storMax = std::max(storMax, st->lastStorageSize);
    }
    if (endDone - windowStart >= u64(secs == 1 ? 10 : secs) * kTbClock) {
        auto ms = [](u64 tb) { return double(tb) * 1000.0 / double(kTbClock); };
        logf("frame", "%llu frames (%.1f fps), %llu over 1.5 periods, longest %.2f ms; end of frame avg %.2f max %.2f ms; "
             "%llu draws/frame (max %llu); largest frame: verts %u KiB, indices %u KiB, uniforms %u KiB, storage %u KiB",
             (unsigned long long)frames, double(frames) * double(kTbClock) / double(endDone - windowStart),
             (unsigned long long)over, ms(maxInterval), ms(endSum) / double(frames), ms(endMax),
             (unsigned long long)(drawsSum / frames), (unsigned long long)drawsMax, vertMax >> 10, idxMax >> 10,
             uniMax >> 10, storMax >> 10);
        windowStart = endDone;
        frames = over = maxInterval = endSum = endMax = drawsSum = drawsMax = 0;
        vertMax = idxMax = uniMax = storMax = 0;
    }
}

void tileFrameEnd();

// ---------------------------------------------------------------------------------------
// pictures with the frame dumps
// ---------------------------------------------------------------------------------------
// With each frame dump (F10, R2_GX_DUMP) the picture is saved next to it: gx_frame_<n>.png. The
// EFB is read back at each display copy of the picture (Rebel Strike copies it in two halves,
// rendered one after the other in the same EFB rows), the copied rows cut out of each and put
// together where the copies land in the XFB. The whole EFB of each copy is saved too
// (gx_frame_<n>_efb<i>.png: the widescreen sides, the scratch areas). With R2_GX_SKIP (a
// draw switched off) the picture shows what that draw added.
struct PicturePart {
    AuroraReadbackStream stream = 0;
    u64 key = 0;
    u32 w = 0, h = 0;                  // the EFB as read back
    u32 srcTop = 0, rows = 0, line = 0;  // logical: the copied rows and where they land
    bool done = false;
};
struct Picture {
    u64 frame = 0, started = 0;
    u32 lines = 0, copyW = 0;
    std::vector<PicturePart> parts;
    std::vector<std::vector<u8>> pixels;
    bool complete = false;
    u32 bandW = 0, bandH = 0;  // VR two-player stage 2: player 2's band under the picture (a routed frame)
    u32 rowsBelow = 0;         // (coop2m stage 2: the band's rows under the picture in any frame - allocated in and out of play)
    // (coop2m stage 4: the picture's own columns. The render target is max(picture, band) wide, so with a band
    // wider than the picture - a main window narrower than player 2's display: the stage 3 run's 2176x1632
    // window over a 3840 band - the read back holds the picture in its left part and black beside it;
    // _p1.png / _screen.png are cut to the picture. 0: the read back's width)
    u32 picW = 0;
};
bool vr2pPictureBand(u32& w, u32& h);  // (below: stage 2, a routed frame's band)
bool paletteFrameCopyDraw();           // (below: a draw of the targeting computer's picture)
bool coop2mBoth();                     // (below: two monitors, R2_COOP_2M=1)
std::vector<Picture> s_pictures;
AuroraReadbackStream s_pictureStreams[4] = {};
u64 s_pictureKey = 1;

bool pictureWanted() {
    if (!s_pictures.empty() && !s_pictures.back().complete) return true;  // the rest of an open picture
    return s_frames >= s_dumpFrame && s_frames < s_dumpFrame + s_dumpCount;
}

void pictureCopy(u32 line, u32 lines, u32 srcTop, u32 rows, u32 copyW) {
    if (!pictureWanted()) return;
    if (line == 0 || s_pictures.empty() || s_pictures.back().complete) {
        if (s_pictures.size() >= 8) return;
        s_pictures.push_back({s_frames, s_frames, lines, copyW, {}, {}, false});
    }
    Picture& pic = s_pictures.back();
    if (u32 bw = 0, bh = 0; vr2pPictureBand(bw, bh)) pic.bandW = bw, pic.bandH = bh;
    // (coop2m stage 2: out of play too the EFB read back holds the band's rows under the picture)
    if (u32 bw = 0, bh = 0; coop2mBoth() && (AuroraGetViewBand(&bw, &bh), bh)) {
        pic.rowsBelow = bh;
        u32 pw = 0, ph = 0;  // (coop2m stage 4: the picture's columns - the render size is the picture's, as the band's log line says)
        AuroraGetRenderSize(&pw, &ph);
        pic.picW = pw;
    }
    // one capture in flight per stream: a stream keeps only its newest result
    AuroraReadbackStream* free = nullptr;
    for (auto& st : s_pictureStreams) {
        if (!st) st = AuroraReadbackCreateStream();
        bool busy = false;
        for (const Picture& p : s_pictures)
            for (const PicturePart& part : p.parts) busy |= part.stream == st && !part.done;
        if (!busy) { free = &st; break; }
    }
    if (free) {
        PicturePart part;
        part.stream = *free;
        part.key = s_pictureKey++;
        part.srcTop = srcTop;
        part.rows = rows;
        part.line = line;
        if (AuroraReadbackCaptureColor(part.stream, part.key, &part.w, &part.h) && part.w && part.h) {
            pic.parts.push_back(part);
            pic.pixels.emplace_back();
        }
    }
    if (line + rows >= lines) pic.complete = true;
}

void savePicture(Picture pic);  // (below: on its own thread)

void picturePoll() {
    for (size_t i = 0; i < s_pictures.size();) {
        Picture& pic = s_pictures[i];
        bool all = true;
        for (size_t j = 0; j < pic.parts.size(); j++) {
            PicturePart& part = pic.parts[j];
            if (part.done) continue;
            pic.pixels[j].resize(size_t(part.w) * part.h * 4);
            AuroraReadbackDest d{part.key, pic.pixels[j].data(), part.w * part.h * 4, GX_FALSE};
            if (AuroraReadbackGet(part.stream, &d, 1) && d.found) part.done = true;
            else all = false;
        }
        const bool stale = s_frames > pic.started + 30;  // results that never came: save what did
        if (!((pic.complete && all) || stale)) { i++; continue; }
        // Encoding and writing the PNGs takes over a second at 4K (a playtest's F10s held the game still
        // for 1.3 s, read as a hitch in the scene): done on a thread of its own from a copy that
        // owns the pixels.
        std::thread(savePicture, std::move(pic)).detach();
        s_pictures.erase(s_pictures.begin() + i);
    }
}

void savePicture(Picture pic) {
    {
        const std::filesystem::path dir = std::filesystem::path(mods::userDir()) / "logs";
        const std::string base = (dir / ("gx_frame_" + std::to_string(pic.frame))).string();
        // the picture: each part's rows (Aurora's logical frame buffer: 480 rows, no VIConfigure here)
        // (VR two-player stage 2: the EFB read back is the picture and player 2's band under it; the
        // picture's rows are the EFB's less the band's)
        const auto picH = [&pic](const PicturePart& part) {
            const u32 below = std::max(pic.bandH, pic.rowsBelow);  // (coop2m stage 2: rowsBelow)
            return below && part.h > below ? part.h - below : part.h;
        };
        u32 outW = 0, outH = 0;
        for (const PicturePart& part : pic.parts)
            if (part.done) {
                outW = std::max(outW, part.w);
                outH = std::max<u32>(outH, u32(double(pic.lines) * picH(part) / 480.0 + 0.5));
            }
        if (pic.picW && pic.picW < outW) outW = pic.picW;  // (coop2m stage 4: the picture's columns only)
        if (outW && outH) {
            std::vector<u8> out(size_t(outW) * outH * 4, 0);
            for (size_t i2 = 0; i2 < out.size(); i2 += 4) out[i2 + 3] = 255;
            for (size_t j = 0; j < pic.parts.size(); j++) {
                const PicturePart& part = pic.parts[j];
                if (!part.done) continue;
                const double sy = picH(part) / 480.0;
                const u32 from = u32(part.srcTop * sy + 0.5), n = u32(part.rows * sy + 0.5), to = u32(part.line * sy + 0.5);
                for (u32 r = 0; r < n && from + r < picH(part) && to + r < outH; r++)
                    std::memcpy(&out[size_t(to + r) * outW * 4], &pic.pixels[j][size_t(from + r) * part.w * 4],
                                size_t(std::min(outW, part.w)) * 4);
                for (size_t k = 3; k < pic.pixels[j].size(); k += 4) pic.pixels[j][k] = 255;  // (EFB alpha)
                texdump::writePng(base + "_efb" + std::to_string(j) + ".png", part.w, part.h, pic.pixels[j].data());
            }
            for (size_t k = 3; k < out.size(); k += 4) out[k] = 255;
            texdump::writePng(base + ".png", outW, outH, out.data());
            // and as the screen shows it (gx_frame_<n>_screen.png): stretched to the render
            // target's shape, as the presentation does - a letterboxed cinematic's lines fill the
            // height (letterbox fill), so what the opened-up picture shows at its top and bottom
            // can be checked from a headless run (whose aspect is 4:3 unless R2_SET="aspect=1")
            u32 targetW = 0, targetH = 0;
            for (const PicturePart& part : pic.parts)
                if (part.done) targetW = pic.picW && pic.picW < part.w ? pic.picW : part.w, targetH = picH(part);  // (coop2m stage 4: picW)
            // VR two-player stage 2: in a routed frame the window shows player 2's band (Aurora patch
            // 0152): _screen.png is the band as the last copy's EFB holds it (complete by the display
            // copies), and the picture above (gx_frame_<n>.png) is the eyes'
            const PicturePart* last = nullptr;
            size_t lastIndex = 0;
            for (size_t j = 0; j < pic.parts.size(); j++)
                if (pic.parts[j].done) last = &pic.parts[j], lastIndex = j;
            // (coop2m stage 2, R2_COOP_2M=1: the band is player 2's whole picture, gx_frame_<n>_p2.png - or
            // _band.png when the second window's own read back saves _p2.png as presented, stage 3; the
            // picture above it is player 1's, saved as the window shows it below, and as _p1.png)
            const bool coop = coop2mBoth();
            if (pic.bandH && last && last->h >= picH(*last) + pic.bandH && last->w >= pic.bandW) {
                const u32 top = picH(*last);
                std::vector<u8> band(size_t(pic.bandW) * pic.bandH * 4);
                for (u32 y = 0; y < pic.bandH; y++)
                    std::memcpy(&band[size_t(y) * pic.bandW * 4], &pic.pixels[lastIndex][(size_t(top + y) * last->w) * 4], size_t(pic.bandW) * 4);
                for (size_t k = 3; k < band.size(); k += 4) band[k] = 255;
                if (coop) {
                    const char* name = coop2m::savesP2() ? "_band.png" : "_p2.png";
                    texdump::writePng(base + name, pic.bandW, pic.bandH, band.data());
                    logf("coop2m", "frame %llu: player 2's band (%ux%u, as drawn) saved as gx_frame_%llu%s", (unsigned long long)pic.frame,
                         pic.bandW, pic.bandH, (unsigned long long)pic.frame, name);
                } else {
                    texdump::writePng(base + "_screen.png", pic.bandW, pic.bandH, band.data());
                    logf("vr2p", "atlas: frame %llu's window picture (player 2's band, %ux%u) saved as gx_frame_%llu_screen.png",
                         (unsigned long long)pic.frame, pic.bandW, pic.bandH, (unsigned long long)pic.frame);
                    targetW = 0;  // (not the eyes' stretched picture as well)
                }
            }
            // (the copy's width too: Rebel Strike's missions copy 512 of the 640 columns, which the
            // VI widens to the full screen)
            const u32 shownW = pic.copyW && pic.copyW < 640 ? std::max(1u, u32(double(outW) * pic.copyW / 640.0 + 0.5)) : outW;
            const u32 screenH = targetW ? u32(double(outW) * targetH / targetW + 0.5) : 0;
            if (screenH && (screenH != outH || shownW != outW)) {
                std::vector<u8> screen(size_t(outW) * screenH * 4);
                for (u32 y = 0; y < screenH; y++) {
                    const u8* row = &out[size_t(std::min(outH - 1, u32(u64(y) * outH / screenH))) * outW * 4];
                    for (u32 x = 0; x < outW; x++)
                        std::memcpy(&screen[(size_t(y) * outW + x) * 4], row + size_t(u64(x) * shownW / outW) * 4, 4);
                }
                texdump::writePng(base + "_screen.png", outW, screenH, screen.data());
                if (coop) texdump::writePng(base + "_p1.png", outW, screenH, screen.data());  // (coop2m stage 2)
            } else if (coop) {
                texdump::writePng(base + "_p1.png", outW, outH, out.data());  // (coop2m stage 2: the picture is as shown)
            }
            if (coop)
                logf("coop2m", "frame %llu: player 1's picture as the main window shows it saved as gx_frame_%llu_p1.png%s",
                     (unsigned long long)pic.frame, (unsigned long long)pic.frame,
                     pic.bandH ? "" : " (not a routed frame: the game's own picture; no band drawn)");
            logf("gfx", "picture of frame %llu saved (%zu parts)", (unsigned long long)pic.frame, pic.parts.size());
        }
    }
}

// R2_VR_VIEW_DUMP=1 (tests, no headset): with each frame dump (R2_GX_DUMP, F10) the picture as a
// headset gets it - both eyes side by side after the VR layers and the VR screen, the picture
// OpenXR's eye images are cut from - is saved too (gx_frame_<n>_vr.png). The EFB dumps show the
// eyes as drawn; on the VR screen only this one shows the screen. Read back on the render thread
// (it waits for the copy: tests only).
std::atomic<u64> s_vrViewWanted{~0ull};  // the frame to save (game thread -> render thread)
struct VrViewPending {
    wgpu::Buffer buffer;
    u32 w = 0, h = 0, pitch = 0;
    u64 frame = 0;
    bool bgra = false;
    bool forCheck = false;  // R2_STEREO_CHECK's picture (kept in memory, not saved)
    // VR two-player stage 2: the window's picture (player 2's band) exactly as Aurora presents it
    // (aurora::vr::window_picture), saved beside as gx_frame_<n>_window.png
    wgpu::Buffer window;
    u32 ww = 0, wh = 0, wpitch = 0;
    bool wbgra = false;
};
bool readPixels(const wgpu::Device& device, wgpu::Buffer& buffer, u32 w, u32 h, u32 pitch, bool bgra, std::vector<u8>& rgba);
VrViewPending s_vrViewPending;  // (render thread)
// R2_STEREO_CHECK (stereoCheck* below): the picture of one Aurora frame, read back the same way
std::atomic<u64> s_checkWantSeq{0};  // that frame's number in s_auroraFrames' count (0: none)
u64 s_encodeSeq = 0;                 // (render thread) frames vrViewEncode has seen
struct CheckPicture {
    std::vector<u8> rgba;
    u32 w = 0, h = 0;
    bool done = false, failed = false;
};
std::mutex s_checkMu;
CheckPicture s_checkPic;  // (under s_checkMu)
void checkPictureFailed() {
    std::lock_guard lk(s_checkMu);
    s_checkPic = {};
    s_checkPic.failed = true;
}

void vrViewEncode(const wgpu::Device& device, const wgpu::CommandEncoder& encoder, const wgpu::Texture& picture,
                  uint32_t w, uint32_t h) {
    const u64 seq = ++s_encodeSeq;
    const bool forCheck = s_checkWantSeq.load(std::memory_order_acquire) == seq;
    const u64 frame = forCheck ? 0 : s_vrViewWanted.exchange(~0ull);
    if (!forCheck && frame == ~0ull) return;
    const auto f = picture ? picture.GetFormat() : wgpu::TextureFormat::Undefined;
    if (!picture || !w || !h || !(picture.GetUsage() & wgpu::TextureUsage::CopySrc) ||
        (f != wgpu::TextureFormat::RGBA8Unorm && f != wgpu::TextureFormat::BGRA8Unorm)) {
        if (forCheck) checkPictureFailed();
        return;
    }
    VrViewPending p;
    p.w = w, p.h = h, p.pitch = (w * 4 + 255) & ~255u, p.frame = frame, p.bgra = f == wgpu::TextureFormat::BGRA8Unorm;
    p.forCheck = forCheck;
    const wgpu::BufferDescriptor bd{.label = "VR view dump", .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
                                    .size = u64(p.pitch) * h};
    p.buffer = device.CreateBuffer(&bd);
    const wgpu::TexelCopyTextureInfo src{.texture = picture};
    const wgpu::TexelCopyBufferInfo dst{.layout = {.offset = 0, .bytesPerRow = p.pitch, .rowsPerImage = h}, .buffer = p.buffer};
    const wgpu::Extent3D size{w, h, 1};
    encoder.CopyTextureToBuffer(&src, &dst, &size);
    if (const wgpu::Texture win = aurora::vr::window_picture(); !forCheck && win && (win.GetUsage() & wgpu::TextureUsage::CopySrc) &&
                                                               (win.GetFormat() == wgpu::TextureFormat::RGBA8Unorm ||
                                                                win.GetFormat() == wgpu::TextureFormat::BGRA8Unorm)) {
        p.ww = win.GetWidth(), p.wh = win.GetHeight(), p.wpitch = (p.ww * 4 + 255) & ~255u;
        p.wbgra = win.GetFormat() == wgpu::TextureFormat::BGRA8Unorm;
        const wgpu::BufferDescriptor wd{.label = "VR two-player window dump",
                                        .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = u64(p.wpitch) * p.wh};
        p.window = device.CreateBuffer(&wd);
        const wgpu::TexelCopyTextureInfo wsrc{.texture = win};
        const wgpu::TexelCopyBufferInfo wdst{.layout = {.offset = 0, .bytesPerRow = p.wpitch, .rowsPerImage = p.wh}, .buffer = p.window};
        const wgpu::Extent3D wsize{p.ww, p.wh, 1};
        encoder.CopyTextureToBuffer(&wsrc, &wdst, &wsize);
    }
    s_vrViewPending = std::move(p);
}

// (render thread, tests) a buffer copied from a picture this frame, mapped (waiting up to 10 s) and
// turned into RGBA rows
bool readPixels(const wgpu::Device& device, wgpu::Buffer& buffer, u32 w, u32 h, u32 pitch, bool bgra, std::vector<u8>& rgba) {
    std::atomic<int> state{0};
    buffer.MapAsync(wgpu::MapMode::Read, 0, u64(pitch) * h, wgpu::CallbackMode::AllowSpontaneous,
                    [&state](wgpu::MapAsyncStatus st, wgpu::StringView) { state = st == wgpu::MapAsyncStatus::Success ? 1 : 2; });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (state == 0 && std::chrono::steady_clock::now() < until) {
        device.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (state != 1) return false;
    const u8* d = static_cast<const u8*>(buffer.GetConstMappedRange(0, u64(pitch) * h));
    rgba.assign(size_t(w) * h * 4, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* px = d + size_t(y) * pitch + x * 4;
            u8* o = &rgba[(size_t(y) * w + x) * 4];
            o[0] = bgra ? px[2] : px[0], o[1] = px[1], o[2] = bgra ? px[0] : px[2], o[3] = 255;
        }
    buffer.Unmap();
    return true;
}

void vrViewSubmitted(const wgpu::Device& device) {
    if (!s_vrViewPending.buffer) return;
    VrViewPending p = std::move(s_vrViewPending);
    s_vrViewPending = {};
    std::atomic<int> state{0};  // 1 mapped, 2 failed
    p.buffer.MapAsync(wgpu::MapMode::Read, 0, u64(p.pitch) * p.h, wgpu::CallbackMode::AllowSpontaneous,
                      [&state](wgpu::MapAsyncStatus st, wgpu::StringView) { state = st == wgpu::MapAsyncStatus::Success ? 1 : 2; });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (state == 0 && std::chrono::steady_clock::now() < until) {
        device.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (state != 1) {
        if (p.forCheck) {
            checkPictureFailed();
            logf("vr", "stereo check: the picture's read back failed");
            return;
        }
        logf("vr", "VR view dump of frame %llu: the read back failed", (unsigned long long)p.frame);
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
    if (p.forCheck) {
        std::lock_guard lk(s_checkMu);
        s_checkPic.rgba = std::move(rgba);
        s_checkPic.w = p.w, s_checkPic.h = p.h, s_checkPic.done = true, s_checkPic.failed = false;
        return;
    }
    const std::string path =
        (std::filesystem::path(mods::userDir()) / "logs" / ("gx_frame_" + std::to_string(p.frame) + "_vr.png")).string();
    texdump::writePng(path, p.w, p.h, rgba.data());
    logf("vr", "VR view of frame %llu saved (%ux%u): %s", (unsigned long long)p.frame, p.w, p.h, path.c_str());
    if (std::vector<u8> win; p.window && readPixels(device, p.window, p.ww, p.wh, p.wpitch, p.wbgra, win)) {
        const std::string wpath =
            (std::filesystem::path(mods::userDir()) / "logs" / ("gx_frame_" + std::to_string(p.frame) + "_window.png")).string();
        texdump::writePng(wpath, p.ww, p.wh, win.data());
        // (stage 4, Aurora patch 0153: on a screen frame it is the game's flat picture, the XFB's size -
        // shown with the XFB's widening, as without VR)
        const bool band = p.ww != p.w || p.wh != p.h;  // (the flat copy is the XFB's own size: _vr.png's)
        logf("vr2p", "atlas: the window's picture of frame %llu as presented (%s, %ux%u): %s", (unsigned long long)p.frame,
             band ? "player 2's band" : "the game's flat picture: a screen frame", p.ww, p.wh, wpath.c_str());
    }
}

// ---------------------------------------------------------------------------------------
// R2_STEREO_CHECK: R2_PERF_STEREO's eyes against the old path's, the same frame, one process
// ---------------------------------------------------------------------------------------
// Debugging only (off by default; nothing of it runs without the variable). Both paths take the
// game's GX commands once and split each scene draw into two eyes inside Aurora; R2_PERF_STEREO
// changes only how Aurora records the split draws (Aurora patches 0138-0141: the right eye's
// commands held until a run ends, its uniform block made from the left eye's, unchanged draws
// merged in both eyes). Runs in separate processes could not prove it frame for frame (the game took
// other courses from the same saved moment), and one frame's commands cannot simply be replayed:
// they point into guest memory (vertex arrays, textures) that the game reuses within the frame. So
// the check makes the game draw the same frame again: at each check point it saves a state into
// its own slot (savestate.h kCheckSlot, no message on screen), then loads it three times - the
// old path, R2_PERF_STEREO (as R2_PERF_STEREO=1 would set it; each switch's own 0 or 1 still
// counts, for bisecting), the old path again - and reads back the same frame each time: the
// picture a headset gets (both eyes side by side after the VR layers, as R2_VR_VIEW_DUMP), the
// <after>-th whole frame after the load (the frame the load lands in is part old, and the path is
// switched only between frames: AuroraSetStereoPathOverride, Aurora patch 0095). The old path's
// two pictures are the control: when they are identical, the old path drew that frame the same way
// twice. The game's GX commands of the three frames are kept and compared too, which says whether
// the game sent the same frame each time (see "The commands" below).
// One line per check point:
//   stereo check frame N: eye0 maxdiff X, diffpx Y; eye1 maxdiff X, diffpx Y (...) -> PASS (exact) /
//   PASS within tolerance (...) / FAIL / NOT COMPARABLE (why)
// (maxdiff: the largest difference of a color channel, 0-255; diffpx: pixels with any difference;
// eye0 the left half of the picture, eye1 the right).
// The verdict, in order (stereoCheckVerdict): NOT COMPARABLE when the pictures' sizes differ, the
// control's two pictures differ at all, the draw counts differ, or the commands differ as
// R2_STEREO_CHECK_GATE says; else PASS (exact) when off and on are identical, PASS within tolerance
// when each eye's maxdiff and diffpx are within R2_STEREO_CHECK_TOL; else FAIL only when the game
// sent the same frame in the on load: its commands with picture data (the values, below) the same
// byte for byte as the off load's, or as the control load's (whose picture is then the off load's
// pixel for pixel, so the comparison is still one frame against itself). Otherwise NOT COMPARABLE
// ("the game sent a different frame in the on load: N of M commands with picture data differ
// (control: K)", K the same count off/control), and the point is tried again. R2_PERF_STEREO only
// changes how the host draws, so it cannot change what the game sends: a frame that differs there
// is the game's own course after the load (its clock), and the pictures then prove nothing about the
// stereo path. This only ever turns a FAIL into NOT COMPARABLE: the PASS conditions are unchanged.
// Anything but PASS (exact) saves the pictures to the logs folder (stereo_check_<N>_off.png,
// _on.png, _control.png, _diff.png: red where off and on differ); R2_STEREO_CHECK_PNG=1 saves them
// for every check.
// The commands. Hashing every byte of them (the first version) made every point NOT COMPARABLE,
// even with all three pictures identical: what the game sends is not the same byte for byte after
// each load. The game's state is loaded back whole, but not what it learns from outside it after
// the load: the time base and retraces go on from the saved moment at the host's pace (cpu.cpp;
// each load's frames take their own time), the EFB depth peeks behind the glow occlusion (efbPeekZ) answer from Aurora's
// read backs of frames drawn before the load (s_peekLast is not in a state), and the GP token /
// draw-done writes, NOP padding and guest addresses (copy destinations, texture and TLUT
// addresses, vertex array bases) carry no picture of their own. So a command is now taken apart:
//   - its kind: BP/CP register, XF address, draw (primitive and vertex format), and its length (a
//     draw's vertex count); NOPs, vertex cache invalidates and the PE sync writes (BP 45/47/48)
//     are left out of the kinds. Same kinds in the same order: "structure same".
//   - its values: every byte of the rest, but for the fields that hold no picture (the sync
//     writes, NOPs, BP 4B copy destination, BP 64 TLUT address, BP 94-97 / B4-B7 texture
//     addresses, CP A0-AF array bases). Same: "values same".
// When the commands differ, a second line names the commands that do (per pair: off/control and
// off/on, the kinds that differ with counts, * on the fields left out of the values, and the first
// differing command's bytes), so the run's log says what the game changed between loads.
// R2_STEREO_CHECK_GATE: what must be the same in all three for a point to count: structure (the
// default: the control picture proves the old path repeatable, the structure and the draw counts
// that the game sent the same draws; values that differ are reported, and keep a point from a FAIL
// as above), values (structure and values), raw (every byte, as before).
// A difference in the game's frame cannot make a false PASS: a PASS needs off and on to be the same
// picture. A FAIL needs the on load's commands with picture data to be the same as well (what
// they point to in guest memory, vertex arrays and textures, is not compared; the draw counts are).
// R2_STEREO_CHECK_TOL=<level>,<px>: a PASS within tolerance allows each eye a maxdiff up to <level>
// and diffpx up to <px> (default 0,0: exact only; <level> alone: any number of pixels).
// R2_STEREO_CHECK=t<s>[;t<s>...] at those seconds of the log's time, =<frame>[;<frame>...]
// at those presented frames, =1 every R2_STEREO_CHECK_EVERY seconds (default 20) from then on.
// R2_STEREO_CHECK_AFTER=<n>: the frame read back, counted after the load (default 2).
// R2_STEREO_CHECK_TRIES=<n>: tries for a point whose frames are not comparable (default 2).
// Needs the stereo test (R2_STEREO_TEST) without a headset (the check uses the VR view hook), and
// steady input over the check: a scripted press (R2_INPUT) or a head turn (R2_HEAD_TEST_RATE) that
// changes during it differs between the three loads (their clocks are the host's) - the control
// then shows NOT COMPARABLE. While a point is checked the game is loaded back about 3 times: its
// sound and pace stutter.
struct StereoCheck {
    enum Phase { Idle, Saving, Loading, Running, Capturing } phase = Idle;
    std::vector<u64> atTb, atFrame;  // check points still to come (stereoCheckNow; presented frames)
    u64 everyTb = 0, nextTb = 0;      // =1: every so long
    u32 after = 2, tries = 2;
    u32 tolLevel = 0, tolPx = 0;  // R2_STEREO_CHECK_TOL
    enum Gate { GateStructure, GateValues, GateRaw } gate = GateStructure;
    bool png = false;
    u64 point = 0;           // the presented frame the point's state was saved at
    u32 tryNo = 0;
    int run = 0;             // 0 the old path, 1 R2_PERF_STEREO, 2 the old path again (the control)
    u64 waited = 0;          // frames in this phase
    bool savedSeen = false;  // (bridgeSaveState)
    bool loadedSeen = false; // (bridgeAfterLoad)
    u32 sinceLoad = 0;       // whole frames begun since the load's own frame
    int pendingPath = -1, appliedPath = -1;  // AuroraSetStereoPathOverride, set between frames
    struct Run {
        std::vector<u8> rgba;
        u32 w = 0, h = 0, draws = 0;
        u64 hash = 0, frame = 0;
        std::vector<u8> cmds;   // the game's commands of the frame (s_checkCmds)
        std::vector<u32> offs;
    } runs[3];
};
StereoCheck s_check;

// the check points' clock: the log's time, as R2_GX_DUMP's t<seconds> (with R2_DETERMINISTIC the
// guest clock starts an hour in: the host's clock since start, which the log's time follows closely)
u64 stereoCheckNow() { return deterministic() ? tbHostNow() : tbNow(); }

const char* stereoCheckPath(int path) { return path < 0 ? "as the environment says" : path == 0 ? "old path" : "R2_PERF_STEREO"; }

// at init (R2_STEREO_CHECK): true when the check is asked for
bool stereoCheckInit() {
    const char* e = getenv("R2_STEREO_CHECK");
    if (!e || !*e || (*e == '0' && !e[1])) return false;
    StereoCheck& c = s_check;
    auto num = [](const char* name, u32 dflt) {
        const char* v = getenv(name);
        return v && *v ? u32(std::max(0, atoi(v))) : dflt;
    };
    c.after = std::max(1u, num("R2_STEREO_CHECK_AFTER", 2));
    c.tries = std::max(1u, num("R2_STEREO_CHECK_TRIES", 2));
    if (const char* t = getenv("R2_STEREO_CHECK_TOL"); t && *t) {
        char* end = nullptr;
        c.tolLevel = u32(std::max(0L, strtol(t, &end, 10)));
        c.tolPx = ~0u;  // (a level alone: any number of pixels)
        if (end && (*end == ',' || *end == ';')) c.tolPx = u32(std::max(0L, strtol(end + 1, nullptr, 10)));
    }
    if (const char* g = getenv("R2_STEREO_CHECK_GATE"); g && *g) {
        if (!strcmp(g, "values")) c.gate = StereoCheck::GateValues;
        else if (!strcmp(g, "raw")) c.gate = StereoCheck::GateRaw;
        else if (strcmp(g, "structure")) logf("vr", "R2_STEREO_CHECK_GATE=%s: structure, values or raw; structure it is", g);
    }
    c.png = envFlag("R2_STEREO_CHECK_PNG");
    if (e[0] == '1' && !e[1]) {
        const u32 every = std::max(5u, num("R2_STEREO_CHECK_EVERY", 20));
        c.everyTb = u64(every) * kTbClock;
        c.nextTb = stereoCheckNow() + c.everyTb;
    } else {
        const char* q = e;
        while (*q) {
            char* end = nullptr;
            if (*q == 't') {
                const double sec = strtod(q + 1, &end);
                if (end == q + 1) break;
                c.atTb.push_back(u64(sec * double(kTbClock)));
            } else {
                const u64 f = strtoull(q, &end, 10);
                if (end == q) break;
                c.atFrame.push_back(f);
            }
            q = end;
            while (*q == ';' || *q == ',') q++;
        }
        std::sort(c.atTb.begin(), c.atTb.end());
        std::sort(c.atFrame.begin(), c.atFrame.end());
        if (c.atTb.empty() && c.atFrame.empty()) {
            logf("vr", "R2_STEREO_CHECK=%s: no check point read (t<seconds>;... or <frame>;... or 1)", e);
            return false;
        }
    }
    char tolPx[16];
    snprintf(tolPx, sizeof tolPx, c.tolPx == ~0u ? "any" : "%u", c.tolPx);
    logf("vr", "R2_STEREO_CHECK: R2_PERF_STEREO's eyes against the old path's, the same frame drawn 3 times "
         "from a save state (frame %u after each load; %u tries a point; tolerance %u levels on %s px an eye; "
         "commands must match in: %s)", c.after, c.tries, c.tolLevel, tolPx,
         c.gate == StereoCheck::GateRaw ? "every byte" : c.gate == StereoCheck::GateValues ? "structure and values" : "structure");
    return true;
}

bool stereoCheckDue() {
    StereoCheck& c = s_check;
    if (!c.atFrame.empty() && s_frames >= c.atFrame.front()) {
        c.atFrame.erase(c.atFrame.begin());
        return true;
    }
    const u64 now = stereoCheckNow();
    if (!c.atTb.empty() && now >= c.atTb.front()) {
        c.atTb.erase(c.atTb.begin());
        return true;
    }
    if (c.everyTb && now >= c.nextTb) {
        c.nextTb = now + c.everyTb;
        return true;
    }
    return false;
}

void stereoCheckSave() {
    StereoCheck& c = s_check;
    c.phase = StereoCheck::Saving;
    c.savedSeen = false;
    c.waited = 0;
    c.point = s_frames;
    state::request(state::Op::Save, state::kCheckSlot);
}

void stereoCheckLoad() {
    StereoCheck& c = s_check;
    c.phase = StereoCheck::Loading;
    c.loadedSeen = false;
    c.waited = 0;
    s_checkHashing = false;
    state::request(state::Op::Load, state::kCheckSlot);
}

void stereoCheckEnd() {
    StereoCheck& c = s_check;
    c.phase = StereoCheck::Idle;
    c.pendingPath = -1;  // (the next frame on: as the environment says)
    s_checkHashing = false;
    s_checkCmds = {};
    s_checkOffs = {};
    s_checkWantSeq.store(0, std::memory_order_release);
    for (auto& r : c.runs) r = {};
}

// between frames (ensureFrame): the path for the frame about to begin, and its command hash
void stereoCheckBeginFrame() {
    StereoCheck& c = s_check;
    if (c.pendingPath != c.appliedPath) {
        AuroraSetStereoPathOverride(c.pendingPath);
        c.appliedPath = c.pendingPath;
        logf("vr", "stereo check: frame %llu on drawn with %s", (unsigned long long)s_frames, stereoCheckPath(c.pendingPath));
    }
    s_checkHash = 0;
    s_checkCmds.clear();
    s_checkOffs.clear();
}

// before the frame ends (endFrame): on the frame to compare, ask the render thread for its picture
void stereoCheckBeforeEnd() {
    StereoCheck& c = s_check;
    if (c.phase != StereoCheck::Running || c.sinceLoad != c.after) return;
    auto& r = c.runs[c.run];
    r.hash = s_checkHash;
    r.cmds = std::move(s_checkCmds);
    r.offs = std::move(s_checkOffs);
    s_checkCmds = {};
    s_checkOffs = {};
    r.draws = s_frameDraws;
    r.frame = s_frames;
    {
        std::lock_guard lk(s_checkMu);
        s_checkPic = {};
    }
    // (auroraEndFrame counts this frame next: it is that one in vrViewEncode's count)
    s_checkWantSeq.store(s_auroraFrames.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    c.phase = StereoCheck::Capturing;
    c.waited = 0;
}

struct EyeDiff {
    u32 maxDiff = 0, pixels = 0;
};
// a against b, per eye (eye 0: columns [0, w/2), eye 1: [w/2, w); the eyes as openxr.cpp cuts them)
void stereoCheckDiff(const StereoCheck::Run& a, const StereoCheck::Run& b, EyeDiff out[2], std::vector<u8>* mark) {
    const u32 half = a.w / 2;
    for (u32 y = 0; y < a.h; y++)
        for (u32 x = 0; x < a.w; x++) {
            const size_t i = (size_t(y) * a.w + x) * 4;
            u32 d = 0;
            for (int ch = 0; ch < 3; ch++) d = std::max<u32>(d, u32(std::abs(int(a.rgba[i + ch]) - int(b.rgba[i + ch]))));
            if (!d) continue;
            EyeDiff& e = out[x < half ? 0 : 1];
            e.maxDiff = std::max(e.maxDiff, d);
            e.pixels++;
            if (mark) {
                u8* m = &(*mark)[i];
                m[0] = 255, m[1] = 0, m[2] = 0;  // (red: off and on differ here)
            }
        }
}

// The game's commands of the three frames, taken apart (see "The commands" above). A command's
// kind: its class in the high 16 bits, its register / XF address / opcode in the low.
enum : u32 { kCmdDraw = 1, kCmdCp, kCmdXf, kCmdXfIndexed, kCmdBp, kCmdNop, kCmdOther };
u32 checkCmdKey(const u8* p, u32 len) {
    const u8 op = p[0];
    if (op >= 0x80 && op < 0xC0) return kCmdDraw << 16 | op;  // (primitive and vertex format)
    switch (op) {
    case 0x08: if (len >= 6) return kCmdCp << 16 | p[1]; break;
    case 0x10: if (len >= 5) return kCmdXf << 16 | be16(p + 3); break;
    case 0x20: case 0x28: case 0x30: case 0x38: return kCmdXfIndexed << 16 | op;
    case 0x61: if (len >= 5) return kCmdBp << 16 | p[1]; break;
    case 0x00: case 0x48: return kCmdNop << 16 | op;
    default: break;
    }
    return kCmdOther << 16 | op;
}
// left out of the structure (and the values): NOPs, vertex cache invalidates, the PE's draw done
// and token writes (synchronization, no picture)
bool checkCmdSync(u32 key) {
    const u32 cls = key >> 16, sub = key & 0xFFFF;
    return cls == kCmdNop || (cls == kCmdBp && (sub == 0x45 || sub == 0x47 || sub == 0x48));
}
// left out of the values: those, and the fields that hold a guest address (the picture comparison
// covers what is there): BP 4B the copy's destination, 64 the TLUT's source, 94-97 / B4-B7 the
// textures', CP A0-AF the vertex arrays' bases
bool checkCmdNoPicture(u32 key) {
    if (checkCmdSync(key)) return true;
    const u32 cls = key >> 16, sub = key & 0xFFFF;
    if (cls == kCmdBp) return sub == 0x4B || sub == 0x64 || (sub >= 0x94 && sub <= 0x97) || (sub >= 0xB4 && sub <= 0xB7);
    if (cls == kCmdCp) return sub >= 0xA0 && sub <= 0xAF;
    return false;
}
std::string checkCmdName(u32 key) {
    const u32 cls = key >> 16, sub = key & 0xFFFF;
    char b[40];
    switch (cls) {
    case kCmdDraw: snprintf(b, sizeof b, "draw %02X", sub); break;
    case kCmdCp: snprintf(b, sizeof b, "CP %02X", sub); break;
    case kCmdXf: snprintf(b, sizeof b, "XF %04X", sub); break;
    case kCmdXfIndexed: snprintf(b, sizeof b, "XF indexed %02X", sub); break;
    case kCmdBp: snprintf(b, sizeof b, "BP %02X", sub); break;
    case kCmdNop: snprintf(b, sizeof b, "%s", sub ? "vertex cache invalidate" : "NOP"); break;
    default: snprintf(b, sizeof b, "op %02X", sub); break;
    }
    return std::string(b) + (checkCmdNoPicture(key) ? "*" : "");
}

u32 checkCmdLen(const StereoCheck::Run& r, size_t i) {
    return u32((i + 1 < r.offs.size() ? r.offs[i + 1] : r.cmds.size()) - r.offs[i]);
}

struct CmdSummary {
    std::vector<u32> keys;  // each command's kind
    std::vector<u32> st;    // the commands of the structure (indices)
    size_t pictures = 0;    // the commands of the values (their number)
    u64 structure = 0, values = 0;
};
CmdSummary checkCmdSummary(const StereoCheck::Run& r) {
    CmdSummary s;
    const size_t n = r.offs.size();
    s.keys.resize(n);
    for (size_t i = 0; i < n; i++) {
        const u8* p = r.cmds.data() + r.offs[i];
        const u32 len = checkCmdLen(r, i), key = checkCmdKey(p, len);
        s.keys[i] = key;
        if (checkCmdSync(key)) continue;
        s.st.push_back(u32(i));
        const u64 item = u64(key) << 32 | len;  // (a draw's length: its vertex count)
        s.structure = XXH3_64bits_withSeed(&item, sizeof item, s.structure);
        if (checkCmdNoPicture(key)) continue;
        s.pictures++;
        s.values = XXH3_64bits_withSeed(p, len, s.values);
    }
    return s;
}

// two frames' commands: what is the same, and what differs (for the commands line)
struct CmdPair {
    bool raw = false, structure = false, values = false;
    // sameFrame: the same structure, and every command of the values the same byte for byte (the
    // values' hash and then each command; or every byte of the frame hashed the same): the game sent
    // the same frame, as far as its commands tell. pictureDiffer: the commands of the values that
    // differ (when the structure is the same)
    bool sameFrame = false;
    size_t pictureDiffer = 0;
    std::string detail;
};
std::string checkCmdBytes(const u8* p, u32 len, u32 from) {
    std::string out;
    char b[8];
    if (from) {
        snprintf(b, sizeof b, "+%u ", from);
        out += b;
    }
    for (u32 i = from; i < len && i < from + 12; i++) {
        snprintf(b, sizeof b, "%02X%s", p[i], (i + 1 - from) % 4 || i + 1 == len ? "" : " ");
        out += b;
    }
    if (len > from + 12) out += "...";
    return out;
}
CmdPair checkCmdPair(const StereoCheck::Run& a, const CmdSummary& sa, const StereoCheck::Run& b, const CmdSummary& sb) {
    CmdPair r;
    r.raw = a.hash == b.hash && a.offs.size() == b.offs.size() && a.cmds.size() == b.cmds.size();
    r.structure = sa.structure == sb.structure && sa.st.size() == sb.st.size();
    r.values = r.structure && sa.values == sb.values;
    if (r.raw) {
        r.sameFrame = true;
        return r;
    }
    char line[256];
    // line the two frames up command for command: all of them when their kinds match one for one,
    // else the structure's
    std::vector<u32> all;
    const std::vector<u32>*ia = &sa.st, *ib = &sb.st;
    if (sa.keys == sb.keys) {
        all.resize(sa.keys.size());
        for (size_t i = 0; i < all.size(); i++) all[i] = u32(i);
        ia = ib = &all;
    } else if (!r.structure) {
        const size_t n = std::min(sa.st.size(), sb.st.size());
        size_t i = 0;
        while (i < n && sa.keys[sa.st[i]] == sb.keys[sb.st[i]] && checkCmdLen(a, sa.st[i]) == checkCmdLen(b, sb.st[i])) i++;
        if (i < n)
            snprintf(line, sizeof line, "%zu/%zu commands, kinds differ from command %zu of the structure: %s (%u bytes) vs %s (%u bytes)",
                     sa.st.size(), sb.st.size(), i, checkCmdName(sa.keys[sa.st[i]]).c_str(), checkCmdLen(a, sa.st[i]),
                     checkCmdName(sb.keys[sb.st[i]]).c_str(), checkCmdLen(b, sb.st[i]));
        else
            snprintf(line, sizeof line, "%zu/%zu commands, the same kinds up to the shorter's end", sa.st.size(), sb.st.size());
        r.detail = line;
        return r;
    }
    std::unordered_map<u32, u32> differ;  // kind -> commands of it that differ
    size_t firstAny = ~size_t(0), firstPicture = ~size_t(0), count = 0;
    for (size_t i = 0; i < ia->size(); i++) {
        const u32 x = (*ia)[i], y = (*ib)[i];
        const u32 lx = checkCmdLen(a, x), ly = checkCmdLen(b, y);
        if (lx == ly && !memcmp(a.cmds.data() + a.offs[x], b.cmds.data() + b.offs[y], lx)) continue;
        const u32 key = sa.keys[x];
        differ[key]++;
        count++;
        if (!checkCmdNoPicture(key)) r.pictureDiffer++;
        if (firstAny == ~size_t(0)) firstAny = i;
        if (firstPicture == ~size_t(0) && !checkCmdNoPicture(key)) firstPicture = i;
    }
    r.sameFrame = r.values && r.pictureDiffer == 0;
    std::vector<std::pair<u32, u32>> kinds(differ.begin(), differ.end());
    std::sort(kinds.begin(), kinds.end(), [](const auto& l, const auto& m) { return l.second != m.second ? l.second > m.second : l.first < m.first; });
    if (ia != &all)
        r.detail = "NOPs, vertex cache invalidates or PE sync writes differ in number or place; of the rest, ";
    snprintf(line, sizeof line, "%zu of %zu commands differ%s", count, ia->size(), count ? ":" : "");
    r.detail += line;
    for (size_t i = 0; i < kinds.size() && i < 8; i++) {
        snprintf(line, sizeof line, "%s %s x%u", i ? "," : "", checkCmdName(kinds[i].first).c_str(), kinds[i].second);
        r.detail += line;
    }
    if (kinds.size() > 8) {
        snprintf(line, sizeof line, ", %zu more kinds", kinds.size() - 8);
        r.detail += line;
    }
    const size_t first = firstPicture != ~size_t(0) ? firstPicture : firstAny;
    if (first != ~size_t(0)) {
        const u32 x = (*ia)[first], y = (*ib)[first];
        const u32 lx = checkCmdLen(a, x), ly = checkCmdLen(b, y);
        const u8 *px = a.cmds.data() + a.offs[x], *py = b.cmds.data() + b.offs[y];
        u32 at = 0;
        while (at < lx && at < ly && px[at] == py[at]) at++;
        at &= ~3u;
        snprintf(line, sizeof line, "; first%s: command %zu, %s: ", firstPicture != ~size_t(0) ? "" : " (all *)", first,
                 checkCmdName(sa.keys[x]).c_str());
        r.detail += line + checkCmdBytes(px, lx, at) + " vs " + checkCmdBytes(py, ly, at);
    }
    return r;
}

// A point's verdict from what was measured (in this order; see "The verdict" above).
enum class CheckVerdict { NotComparable, PassExact, PassTolerance, Fail };
enum class CheckWhy { None, Sizes, Control, Draws, Commands, GameFrame };
struct CheckFacts {
    bool dims = false;          // the three pictures have the same size
    bool cleanControl = false;  // off and control: identical pictures
    bool sameDraws = false;     // the same draw count in all three
    bool sameCmds = false;      // the commands the same in all three as R2_STEREO_CHECK_GATE says
    bool exact = false;         // off and on: identical pictures
    bool tolPass = false;       // off and on: each eye within R2_STEREO_CHECK_TOL
    bool sameFrame = false;     // the on load's game frame the same as the off or the control load's
};
CheckVerdict stereoCheckVerdict(const CheckFacts& f, CheckWhy* why) {
    *why = CheckWhy::None;
    if (!f.dims) return *why = CheckWhy::Sizes, CheckVerdict::NotComparable;
    if (!f.cleanControl) return *why = CheckWhy::Control, CheckVerdict::NotComparable;
    if (!f.sameDraws) return *why = CheckWhy::Draws, CheckVerdict::NotComparable;
    if (!f.sameCmds) return *why = CheckWhy::Commands, CheckVerdict::NotComparable;
    if (f.exact) return CheckVerdict::PassExact;
    if (f.tolPass) return CheckVerdict::PassTolerance;
    // (a FAIL only when the game's frame was the same: else the difference may be the game's)
    if (!f.sameFrame) return *why = CheckWhy::GameFrame, CheckVerdict::NotComparable;
    return CheckVerdict::Fail;
}

void stereoCheckCompare() {
    StereoCheck& c = s_check;
    const StereoCheck::Run &a = c.runs[0], &b = c.runs[1], &k = c.runs[2];
    const bool dims = a.w && a.h && a.w == b.w && a.h == b.h && a.w == k.w && a.h == k.h;
    EyeDiff d[2], ctl[2];
    std::vector<u8> mark;
    if (dims) {
        mark = a.rgba;  // the old path's picture, dimmed, red where the paths differ
        for (size_t i = 0; i < mark.size(); i += 4) mark[i] /= 3, mark[i + 1] /= 3, mark[i + 2] /= 3, mark[i + 3] = 255;
        stereoCheckDiff(a, b, d, &mark);
        stereoCheckDiff(a, k, ctl, nullptr);
    }
    const CmdSummary s0 = checkCmdSummary(a), s1 = checkCmdSummary(b), s2 = checkCmdSummary(k);
    const CmdPair on = checkCmdPair(a, s0, b, s1), control = checkCmdPair(a, s0, k, s2);
    CheckFacts f;
    f.dims = dims;
    f.cleanControl = dims && ctl[0].pixels == 0 && ctl[1].pixels == 0;
    f.sameDraws = a.draws == b.draws && a.draws == k.draws;
    f.sameCmds = c.gate == StereoCheck::GateRaw      ? on.raw && control.raw
                 : c.gate == StereoCheck::GateValues ? on.values && control.values
                                                     : on.structure && control.structure;
    f.exact = d[0].pixels == 0 && d[1].pixels == 0;
    const auto within = [&](const EyeDiff& e) { return e.maxDiff <= c.tolLevel && e.pixels <= c.tolPx; };
    f.tolPass = within(d[0]) && within(d[1]);
    // the on load's frame against the off load's, else the control's (the control's picture is the
    // off load's pixel for pixel, so off against on is then control against on: the same frame)
    const char* sameAs = on.sameFrame ? "off" : nullptr;
    if (!sameAs && f.cleanControl && f.sameDraws && f.sameCmds && !f.exact && !f.tolPass &&
        checkCmdPair(b, s1, k, s2).sameFrame)
        sameAs = "control";
    f.sameFrame = sameAs != nullptr;
    CheckWhy whyCode;
    const CheckVerdict v = stereoCheckVerdict(f, &whyCode);
    const bool comparable = v != CheckVerdict::NotComparable;
    char tolText[96];
    if (c.tolPx == ~0u) snprintf(tolText, sizeof tolText, "PASS within tolerance (<=%u levels, any px)", c.tolLevel);
    else snprintf(tolText, sizeof tolText, "PASS within tolerance (<=%u levels, <=%u px an eye)", c.tolLevel, c.tolPx);
    const char* verdict = v == CheckVerdict::NotComparable ? "NOT COMPARABLE"
                          : v == CheckVerdict::PassExact   ? "PASS (exact)"
                          : v == CheckVerdict::PassTolerance ? tolText
                                                             : "FAIL";
    char gameFrame[192];
    snprintf(gameFrame, sizeof gameFrame,
             " (the game sent a different frame in the on load: %zu of %zu commands with picture data differ (control: %zu))",
             on.pictureDiffer, s0.pictures, control.pictureDiffer);
    char failNote[128];
    snprintf(failNote, sizeof failNote, " (the game sent the same frame in the on load as in the %s load)", sameAs ? sameAs : "?");
    const char* why = whyCode == CheckWhy::Sizes     ? " (the pictures' sizes differ)"
                      : whyCode == CheckWhy::Control ? " (the old path's two pictures differ)"
                      : whyCode == CheckWhy::Draws   ? " (the game drew another frame: draw counts differ)"
                      : whyCode == CheckWhy::Commands
                          ? (c.gate == StereoCheck::GateRaw      ? " (the game drew another frame: its commands differ; R2_STEREO_CHECK_GATE=raw)"
                             : c.gate == StereoCheck::GateValues ? " (the game drew another frame: its commands' values differ)"
                                                                 : " (the game drew another frame: its commands differ in kind or order)")
                      : whyCode == CheckWhy::GameFrame ? gameFrame
                      : v == CheckVerdict::Fail        ? failNote
                                                       : "";
    // per part of the commands: same in both pairs, or which pair differs
    const auto same = [](bool onSame, bool ctlSame) {
        return onSame && ctlSame ? "same" : onSame ? "differ off/control" : ctlSame ? "differ off/on" : "differ in both";
    };
    logf("vr",
         "stereo check frame %llu: eye0 maxdiff %u, diffpx %u; eye1 maxdiff %u, diffpx %u (old path vs R2_PERF_STEREO; "
         "control, old vs old: eye0 maxdiff %u, diffpx %u; eye1 maxdiff %u, diffpx %u; game commands: structure %s, values %s, "
         "raw %s; draws %u/%u/%u; %ux%u, frame %u after the load, try %u) -> %s%s",
         (unsigned long long)c.point, d[0].maxDiff, d[0].pixels, d[1].maxDiff, d[1].pixels, ctl[0].maxDiff, ctl[0].pixels,
         ctl[1].maxDiff, ctl[1].pixels, same(on.structure, control.structure), same(on.values, control.values),
         same(on.raw, control.raw), a.draws, b.draws, k.draws, a.w, a.h, c.after, c.tryNo + 1, verdict, why);
    if (!on.raw || !control.raw)
        logf("vr", "stereo check frame %llu commands (%zu/%zu/%zu; * = no picture in it, left out of the values): off/control: %s; off/on: %s",
             (unsigned long long)c.point, a.offs.size(), b.offs.size(), k.offs.size(),
             control.raw ? "every byte the same" : control.detail.c_str(), on.raw ? "every byte the same" : on.detail.c_str());
    if (dims && (c.png || v != CheckVerdict::PassExact)) {
        // (encoded on a thread of its own, as savePicture: seconds at 4K)
        const std::string base =
            (std::filesystem::path(mods::userDir()) / "logs" / ("stereo_check_" + std::to_string(c.point))).string();
        std::thread([base, w = a.w, h = a.h, off = std::move(c.runs[0].rgba), on = std::move(c.runs[1].rgba),
                     ctlPic = std::move(c.runs[2].rgba), mark = std::move(mark)] {
            texdump::writePng(base + "_off.png", w, h, off.data());
            texdump::writePng(base + "_on.png", w, h, on.data());
            texdump::writePng(base + "_control.png", w, h, ctlPic.data());
            texdump::writePng(base + "_diff.png", w, h, mark.data());
        }).detach();
    }
    if (!comparable && c.tryNo + 1 < c.tries) {
        c.tryNo++;
        for (auto& r : c.runs) r = {};
        c.pendingPath = -1;
        stereoCheckSave();  // (again from here: a new saved moment)
        return;
    }
    stereoCheckEnd();
}

// after the frame ended (endFrame): the steps of a check point
void stereoCheckAfterEnd() {
    StereoCheck& c = s_check;
    switch (c.phase) {
    case StereoCheck::Idle:
        if (!stereoCheckDue()) return;
        if (!s_vrStereo) {
            logf("vr", "stereo check at frame %llu skipped: the frame is not drawn for two eyes (R2_STEREO_TEST)",
                 (unsigned long long)s_frames);
            return;
        }
        c.tryNo = 0;
        stereoCheckSave();
        return;
    case StereoCheck::Saving:
        if (c.savedSeen) {
            c.run = 0;
            stereoCheckLoad();
        } else if (++c.waited > 600) {
            logf("vr", "stereo check at frame %llu: no state saved in 600 frames (a cinematic skip?); point dropped",
                 (unsigned long long)c.point);
            stereoCheckEnd();
        }
        return;
    case StereoCheck::Loading:
        if (c.loadedSeen) {
            // this frame held the load; the next ones are drawn with the run's path from their start
            c.phase = StereoCheck::Running;
            c.sinceLoad = 1;
            c.pendingPath = c.run == 1 ? 1 : 0;
            s_checkHashing = true;
        } else if (++c.waited > 600) {
            logf("vr", "stereo check at frame %llu: the state did not load in 600 frames; point dropped", (unsigned long long)c.point);
            stereoCheckEnd();
        }
        return;
    case StereoCheck::Running:
        c.sinceLoad++;
        return;
    case StereoCheck::Capturing: {
        CheckPicture pic;
        {
            std::lock_guard lk(s_checkMu);
            if (s_checkPic.done || s_checkPic.failed) pic = std::move(s_checkPic), s_checkPic = {};
        }
        if (!pic.done) {
            if (pic.failed || ++c.waited > 120) {
                logf("vr", "stereo check at frame %llu: the picture was not read back (the picture must be RGBA8 with "
                     "copies allowed, as R2_VR_VIEW_DUMP's); point dropped", (unsigned long long)c.point);
                stereoCheckEnd();
            }
            return;
        }
        s_checkWantSeq.store(0, std::memory_order_release);
        auto& r = c.runs[c.run];
        r.rgba = std::move(pic.rgba);
        r.w = pic.w, r.h = pic.h;
        if (++c.run < 3) {
            stereoCheckLoad();
            return;
        }
        stereoCheckCompare();
        return;
    }
    }
}

// R2_PERF_SPLIT=<frames> (measurement; 1 means 300): every that many frames, where the game thread's
// time went per frame (game code, the bridge's GX command execution and the waits inside it) and how
// busy Aurora's FIFO worker and render worker were, with counts of the per-draw work
// (extern/aurora/lib/r3_perf.hpp). Thread CPU times: Linux only (0 elsewhere).
void perfSplitFrame() {
    namespace perf = aurora::r3perf;
    if (!perf::g_on) return;
    static const u64 every = [] {
        const long n = atol(getenv("R2_PERF_SPLIT"));
        return u64(n > 1 ? n : 300);
    }();
    static const u64 selfClock = r3_perf_self_clock();
    struct Snap {
        u64 wall = 0, cpu = 0, idle = 0, fifoCpu = 0, rwCpu = 0, draws = 0;
        u64 c[perf::Count] = {};
    };
    static Snap last;
    static u64 frames = 0, draws = 0;
    static bool started = false;
    draws += s_frameDraws;
    if (started && ++frames < every) return;
    Snap now;
    now.wall = perf::now_ns();
    now.cpu = r3_perf_thread_cpu_ns(selfClock);
    now.idle = g_idleTb;
    for (u32 i = 0; i < perf::Count; i++) now.c[i] = perf::g_counters[i].load(std::memory_order_relaxed);
    now.fifoCpu = r3_perf_thread_cpu_ns(now.c[perf::FifoClockId]);
    now.rwCpu = r3_perf_thread_cpu_ns(now.c[perf::RwClockId]);
    if (started) {
        const double n = double(frames);
        auto ms = [&](u64 a, u64 b) { return double(a - b) / 1e6 / n; };
        auto cms = [&](perf::Counter k) { return double(now.c[k] - last.c[k]) / 1e6 / n; };
        auto per = [&](perf::Counter k) { return double(now.c[k] - last.c[k]) / n; };
        const double wall = ms(now.wall, last.wall);
        const double idle = double(now.idle - last.idle) * 1000.0 / double(kTbClock) / n;
        const double exec = cms(perf::GameExecNs);
        logf("perfsplit",
             "%llu frames, %s: game thread per frame %.2f ms (cpu %.2f): idle %.2f, game code %.2f, GX execution %.2f "
             "[textures %.2f, begin frame %.2f (VR %.2f; frame slot %.2f, staging %.2f), end frame %.2f, drain waits %.2f "
             "(%.1f drains), rest %.2f]; FIFO worker busy %.2f cpu %.2f (render queue full %.2f); render worker busy %.2f "
             "cpu %.2f; other threads waiting on the render queue %.2f; per frame: %.0f draws, %.0f split for two eyes, "
             "%.0f recorded, %.0f merged, %.0f uniform builds (%.0f KiB), %.0f pipeline lookups, %.0f bind group builds, "
             "%.0f viewport/scissor",
             (unsigned long long)frames, s_vrStereo ? "stereo" : "flat", wall, ms(now.cpu, last.cpu), idle,
             wall - idle - exec, exec, cms(perf::PrepTexNs), cms(perf::BeginFrameNs), cms(perf::VrFrameNs),
             cms(perf::SlotWaitNs), cms(perf::StagingWaitNs), cms(perf::EndFrameNs), cms(perf::DrainWaitNs),
             per(perf::DrainCalls),
             exec - cms(perf::PrepTexNs) - cms(perf::BeginFrameNs) - cms(perf::EndFrameNs) - cms(perf::DrainWaitNs),
             cms(perf::FifoBusyNs), ms(now.fifoCpu, last.fifoCpu), cms(perf::RwFullWaitFifoNs), cms(perf::RwBusyNs),
             ms(now.rwCpu, last.rwCpu), cms(perf::RwFullWaitOtherNs), double(draws) / n, per(perf::StereoDraws),
             per(perf::PushedDraws), per(perf::MergedDraws), per(perf::UniformBuilds), per(perf::UniformBytes) / 1024.0,
             per(perf::PipelineLookups), per(perf::BindGroupBuilds), per(perf::ViewportScissor));
    }
    started = true;
    last = now;
    frames = 0;
    draws = 0;
}

// A frame's end is all main-thread work (menu, touch, the present, the perf line, pictures, the
// pad's Start, menu tiling): a main job with R2_PERF_GPTHREAD (gpOnMain).
void endFrameOnMain() {
    menuDraw();
    touchDraw();
    const u64 endStart = tbNow();
    mods::textureFrame(false);  // (Aurora's replacement counters reset at the end of a frame)
    {
        aurora::r3perf::Timer endTimer{aurora::r3perf::EndFrameNs};
        auroraEndFrame();
    }
    mods::textureFrame(true);
    const u64 endDone = tbNow();
    if (vr2pAtlas()) [[unlikely]] vr2pPacingFrame(s64((endDone - endStart) * 1'000'000'000ull / kTbClock));  // (stage 5: both cadences)
    if (coop2m::on()) [[unlikely]] coop2m::frameEnd(s_frames, s64((endDone - endStart) * 1'000'000'000ull / kTbClock));  // (co-op on two monitors)
    perfSplitFrame();
    frameLog(endStart, endDone);
    diagFramePresented(s_frameDraws, endDone - endStart);  // session log: perf lines, stall reports (profiler.cpp)
    tileFrameEnd();
    s_inFrame = false;
    s_frames++;
    if (padState(0).buttons & 0x1000) s_startFrame = s_frames;  // (PAD_BUTTON_START)
    if (vr2pAtlas() && (padState(1).buttons & 0x1000)) s_start2Frame = s_frames;  // (VR two-player: player 2 pauses too)
    if (padState(0).buttons & 0x0800) s_yFrame = s_frames;      // (PAD_BUTTON_Y)
    if (!s_pictures.empty()) [[unlikely]] picturePoll();
    // Rebel Strike's menu screens (results, Mission Failed...) lay the same kind of panel mosaic
    // over 4:3 as Rogue Leader's. Its missions have no state hook here, but tiling only acts on
    // a run of kTileRun ascending CMPR panels: in every mission, cutscene and intro capture the
    // longest run was 2 (the menu mosaics: 30). Not in letterboxed frames (cinematics).
    {
        const u32 lines = viXfbLines();
        setMenuTiling(settings::get().tileMenus && (lines == 0 || lines >= 440));
    }
    // R2_DRAWS_LOG=<from>,<to> (tests; seconds of game time): each frame's draw count in that window
    {
        static double from = -1.0, to = -1.0;
        static const bool on = [] {
            const char* e = getenv("R2_DRAWS_LOG");
            return e && sscanf(e, "%lf,%lf", &from, &to) == 2;
        }();
        static const u64 t0 = tbNow();
        if (on) [[unlikely]] {
            const double t = double(tbNow() - t0) / double(kTbClock);
            if (t >= from && t <= to) logf("draws", "frame %llu at %.3f s: %u draws", (unsigned long long)s_frames, t, s_frameDraws);
        }
    }
    s_lastFrameDraws.store(s_frameDraws, std::memory_order_relaxed);
    s_frameDraws = 0;
    s_movieInFrame = false;
    s_topCopied = false;
    s_lastFrameTb = tbNow();
}
bool vr2pLog();       // (VR two-player stage 0, below)
bool vr2pOn();
void vr2pFrameEnd();
bool crossLog();      // (command cross, below)
void crossFrameEnd();
void endFrame() {
    if (!s_inFrame) return;
    if (crossLog()) [[unlikely]] crossFrameEnd();
    if (vr2pOn()) [[unlikely]] vr2pFrameEnd();
    {
        static const bool vrView = envFlag("R2_VR_VIEW_DUMP");
        if (vrView && s_frames >= s_dumpFrame && s_frames < s_dumpFrame + s_dumpCount) s_vrViewWanted = s_frames;
        // (co-op on two monitors: the second window's picture saved too, gx_frame_<n>_p2.png)
        if (coop2m::on() && s_frames >= s_dumpFrame && s_frames < s_dumpFrame + s_dumpCount) [[unlikely]] coop2m::wantPicture(s_frames);
    }
    // (R2_STEREO_CHECK, a headless test: the bridge's side of the frame's end, around the main job)
    if (s_checkOn) [[unlikely]] stereoCheckBeforeEnd();
    gpOnMain(endFrameOnMain);
    if (s_checkOn) [[unlikely]] stereoCheckAfterEnd();
}

// ---------------------------------------------------------------------------------------
// vertex arrays
// ---------------------------------------------------------------------------------------
u64 s_arraySends = 0, s_arrayBytes = 0;  // statistics (stats())

void sendArray(u32 n, u32 need) {
    Array& a = s_arrays[n];
    if (!a.base) return;
    if (a.sentSize && need <= a.sentSize) return;
    u32 size = a.sentSize ? a.sentSize : 256;
    while (size < need) size *= 2;
    const u32 maxSize = kMem1Mapped - (a.base & 0x01FFFFFF);
    if (size > maxSize) size = maxSize;
    u8* host = physPtr(a.base, size);
    if (!host) return;
    aur(u16(GX_AURORA_LOAD_ARRAYBASE | n));
    fifo::write_u64(reinterpret_cast<u64>(host));
    fifo::write_u32(size);
    fifo::write_u8(0);  // big-endian data
    a.sentSize = size;
    s_arraySends++;
    s_arrayBytes += size;
}

u32 compSize(u32 fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : fmt == 4 ? 4 : 0; }
u32 colSize(u32 fmt) {
    static const u32 k[8] = {2, 3, 4, 2, 3, 4, 0, 0};
    return k[fmt & 7];
}

// Walk the vertices of a draw: grow each indexed array to cover the largest index used.
void prepareArrays(const u8* p) {
    const u32 fmt = p[0] & 7;
    const u32 count = be16(p + 1);
    const u32 lo = s_vcdLo, hi = s_vcdHi, A = s_vatA[fmt], B = s_vatB[fmt], C = s_vatC[fmt];
    struct Ref {
        u32 array, offset, bytes, count;  // count: indices per vertex for this attribute
    } refs[12];
    u32 nrefs = 0, off = 0;
    for (int i = 0; i < 9; i++)
        if (lo & (1u << i)) off += 1;
    auto attr = [&](u32 type, u32 array, u32 directBytes, u32 idxPerVtx) {
        if (type == 1) off += directBytes;
        else if (type >= 2) {
            const u32 b = type == 2 ? 1 : 2;
            refs[nrefs++] = {array, off, b, idxPerVtx};
            off += b * idxPerVtx;
        }
    };
    attr((lo >> 9) & 3, 0, compSize((A >> 1) & 7) * ((A & 1) ? 3 : 2), 1);
    const bool nbt = (A >> 9) & 1;
    attr((lo >> 11) & 3, 1, compSize((A >> 10) & 7) * (nbt ? 9 : 3), (nbt && (A >> 31)) ? 3 : 1);
    attr((lo >> 13) & 3, 2, colSize((A >> 14) & 7), 1);
    attr((lo >> 15) & 3, 3, colSize((A >> 18) & 7), 1);
    const u32 texCnt[8] = {(A >> 21) & 1, B & 1, (B >> 9) & 1, (B >> 18) & 1, (B >> 27) & 1, (C >> 5) & 1, (C >> 14) & 1, (C >> 23) & 1};
    const u32 texFmt[8] = {(A >> 22) & 7, (B >> 1) & 7, (B >> 10) & 7, (B >> 19) & 7, (B >> 28) & 7, (C >> 6) & 7, (C >> 15) & 7, (C >> 24) & 7};
    for (u32 t = 0; t < 8; t++) attr((hi >> (2 * t)) & 3, 4 + t, compSize(texFmt[t]) * (texCnt[t] ? 2 : 1), 1);
    // 8-bit indices (the common case) cannot pass 255: size those arrays for 256 entries at
    // once instead of scanning every draw's indices. 16-bit ones are scanned unless the array
    // already went up big enough for any index.
    u32 n = 0;
    for (u32 r = 0; r < nrefs; r++) {
        const Array& a = s_arrays[refs[r].array];
        const u32 stride = a.stride ? a.stride : 16;
        if (a.sentSize && a.sentSize >= (refs[r].bytes == 1 ? 256u : 65536u) * stride + 16) continue;
        refs[n++] = refs[r];
    }
    nrefs = n;
    if (!nrefs) return;
    // one tight loop per index (attribute outer, vertices inner: no per-vertex branching)
    const u32 vsize = off;
    for (u32 r = 0; r < nrefs; r++) {
        u32 maxIdx = 0;
        for (u32 k = 0; k < refs[r].count; k++) {
            const u8* q = p + 3 + refs[r].offset + k * refs[r].bytes;
            if (refs[r].bytes == 1) {
                for (u32 i = 0; i < count; i++, q += vsize) maxIdx = std::max<u32>(maxIdx, q[0]);
            } else {
                for (u32 i = 0; i < count; i++, q += vsize) maxIdx = std::max<u32>(maxIdx, u32(q[0]) << 8 | q[1]);
            }
        }
        const Array& a = s_arrays[refs[r].array];
        const u32 stride = a.stride ? a.stride : 16;
        sendArray(refs[r].array, (maxIdx + 1) * stride + 16);
    }
}

// ---------------------------------------------------------------------------------------
// textures and palettes
// ---------------------------------------------------------------------------------------
u32 texRegBase(u32 map) { return map < 4 ? 0x80 + map : 0xA0 + (map - 4); }
bool isPalette(u32 fmt) { return fmt == 8 || fmt == 9 || fmt == 10; }

u64 hashBytes(const u8* p, u32 n) {
    u64 h = 1469598103934665603ull;  // FNV-1a (palettes are at most 512 bytes)
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// Bind the palette the texture names (TX_SETTLUT: TMEM offset + format) to an Aurora slot.
u32 bindTlut(u32 tlutReg) {
    const u32 tmem = tlutReg & 0x3FF, fmt = (tlutReg >> 10) & 3;
    auto it = s_tlutLoads.find(tmem);
    if (it == s_tlutLoads.end()) return 0;
    const TlutLoad& ld = it->second;
    const u32 bytes = ld.entries * 2;
    const u8* src = physPtr(ld.addr, bytes);
    if (!src) return 0;
    const u64 key = hashBytes(src, bytes) ^ (u64(fmt) << 60) ^ (u64(ld.entries) << 40);
    u32& id = s_tlutIds[key];
    if (!id) id = s_nextTlutId++;
    u32 slot = 0;
    for (; slot < 16; slot++)
        if (s_tlutSlots[slot].tmem == tmem && s_tlutSlots[slot].fmt == fmt) break;
    if (slot == 16) slot = (s_tlutNext++) % 16;
    TlutSlot& s = s_tlutSlots[slot];
    if (s.tmem != tmem || s.fmt != fmt || s.id != id || s.addr != ld.addr || s.entries != ld.entries) {
        s = {tmem, fmt, ld.addr, ld.entries, id};
        aur(GX_AURORA_LOAD_TLUT);
        fifo::write_u8(u8(slot));
        fifo::write_u64(reinterpret_cast<u64>(src));
        fifo::write_u32(fmt);
        fifo::write_u16(u16(ld.entries));
        fifo::write_u32(id);
        fifo::write_u32(0);
    }
    return slot;
}

// Texture identity for Aurora's cache: one object id per (address, size, format, mips), and a
// version that changes when the texture's bytes do (hashed at most once per frame).
struct TexInfo {
    u32 id = 0, version = 0;
    u64 hash = 0, frame = ~0ull;
    u64 hashTb = 0;  // when the contents were last hashed
};
std::unordered_map<u64, TexInfo> s_texInfo;
u32 s_nextTexId = 1;
// bits a texel takes in memory: texture formats (GX_TF_*) and EFB copy formats (copyFormat)
u32 texelBits(u32 fmt) {
    switch (fmt) {
    case 0x00: case 0x08: case 0x0E: case 0x20: case 0x30: return 4;  // I4 C4 CMPR, R4 Z4
    case 0x01: case 0x02: case 0x09: case 0x11: case 0x22: case 0x27: case 0x28: case 0x29: case 0x2A: case 0x39:
    case 0x3A: return 8;  // I8 IA4 C8, Z8 RA4 A8 R8 G8 B8 Z8M Z8L
    case 0x06: case 0x16: case 0x26: return 32;  // RGBA8, Z24X8 YUVA8
    default: return 16;
    }
}

// EFB copy destinations. Their contents live on the GPU (Aurora's copy textures, keyed by the
// destination's host pointer), not in guest memory, and Aurora samples the copy for any texture
// at that address - also after the game put other textures there: the Millennium Falcon's
// cockpit (The Asteroid Field) drew scraps of a rendered frame, or nothing, after the space slug
// cinematic. What the memory held at the copy is hashed; a texture read from there once it
// changed, with another size or texel depth than the copy, is what the game loaded there: the
// copy is dropped and the address is an ordinary texture again (Dolphin's texture cache drops
// its EFB copies the same way). Memory changes alone are not enough: guest memory does not
// hold what the hardware's copies would have written there (display copies never reach it),
// and leaving SELECT GAME the game draws a 640x452 texture at the second XFB's address, where
// it made a 640x450 copy at boot before filling memory with junk (that junk showed, full
// screen). Display copy destinations therefore always keep their copy.
struct CopyDest {
    u32 bytes = 0;         // the largest copy made there, in memory
    u32 w = 0, h = 0, bits = 0;  // the last copy: texels and bits a texel
    u32 fmt = 0;           // its copy format (copyFormat)
    u64 hash = 0;          // of those bytes in guest memory, at the last copy
    u64 checked = ~0ull;   // frame of the last comparison
    bool widePicture = false;  // the last copy: a pass drawn with a camera the game widened (widePassCopied)
};
std::unordered_map<u32, CopyDest> s_copyDests;
bool widePassCopied(u32 left, u32 top, u32 w, u32 h, bool clear);  // (below, with screenSpace2D)
std::unordered_set<u32> s_dispDests;  // display copy (XFB) destinations: their memory says nothing

u32 textureBytes(u32 fmt, u32 w, u32 h, u32 levels) {
    u32 bw = 4, bh = 4, bytes = 32;
    switch (fmt) {
    case 0: case 8: case 14: bw = 8; bh = 8; break;  // I4 C4 CMPR
    case 1: case 2: case 9: bw = 8; bh = 4; break;   // I8 IA4 C8
    case 6: bytes = 64; break;                        // RGBA8
    default: break;                                   // 4x4 blocks of 32 bytes
    }
    u32 total = 0;
    for (u32 l = 0; l < levels; l++) {
        total += ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return total;
}

void textureIdentity(u32 addr, u32 image0, bool mips, u32 levels, const u8* host, u32& id, u32& version) {
    id = version = 0;
    if (s_copyDests.count(addr)) return;  // render target: let Aurora resolve it every time
    const u32 fmt = (image0 >> 20) & 0xF, w = (image0 & 0x3FF) + 1, h = ((image0 >> 10) & 0x3FF) + 1;
    const u32 bytes = textureBytes(fmt, w, h, levels);
    if (!physPtr(addr, bytes)) return;
    const u64 key = (u64(addr) << 32) ^ (u64(image0) << 1) ^ (mips ? 1 : 0) ^ (u64(levels) << 56);
    TexInfo& t = s_texInfo[key];
    if (!t.id) t.id = s_nextTexId++;
    // Rehashed once a frame, but no more than 60 times a second: at 144 fps hashing every frame
    // was ~9% of the time, and the game changes texture memory at its own pace (movies 30 fps).
    if (t.frame != s_frames && (!t.hashTb || tbNow() - t.hashTb >= kTbClock / 60)) {
        t.hashTb = tbNow();
        const u64 hsh = XXH3_64bits(host, bytes);
        if (hsh != t.hash) {
            t.hash = hsh;
            t.version++;
        }
        t.frame = s_frames;
    }
    id = t.id;
    version = t.version;
}

void prepareTextures() {
    for (u32 m = 0; m < 8; m++) {
        TexMap& t = s_tex[m];
        const u32 base = texRegBase(m);
        const u32 image3 = s_bp[base + 0x14];
        const u32 tlutReg = s_bp[base + 0x18];
        const u32 image0 = s_bp[base + 0x08];
        const u32 fmt = (image0 >> 20) & 0xF;
        // re-sent when the registers change, once a frame (contents may change behind
        // unchanged registers: movies, render targets), and for palettes
        if (!t.dirty && t.frame == s_frames && !isPalette(fmt)) continue;
        t.dirty = false;
        t.frame = s_frames;
        const u32 addr = (image3 & 0x1FFFFF) << 5;
        if (!addr) continue;
        const u32 w = (image0 & 0x3FF) + 1, h = ((image0 >> 10) & 0x3FF) + 1;
        u8* host = physPtr(addr, 32);
        if (!host) continue;
        if (const auto it = s_copyDests.find(addr); it != s_copyDests.end() && it->second.checked != s_frames) {
            it->second.checked = s_frames;
            const u8* mem = physPtr(addr, it->second.bytes);
            const u64 hsh = mem ? XXH3_64bits(mem, it->second.bytes) : it->second.hash;
            if (hsh != it->second.hash) {  // see CopyDest
                CopyDest& c = it->second;
                const bool same = (w == c.w && h == c.h && texelBits(fmt) == c.bits) || s_dispDests.count(addr);
                static u32 logs = 0;
                if (logs < 50 && ++logs)
                    logf("gfx", "texture at %08X (%ux%u, %u bits): memory changed since an EFB copy (%ux%u, %u bits) went there: %s",
                         addr, w, h, texelBits(fmt), c.w, c.h, c.bits, same ? "still the copy" : "copy dropped");
                if (same) {
                    c.hash = hsh;
                } else {
                    s_copyDests.erase(it);
                    aur(GX_AURORA_DESTROY_COPY_TEX);
                    fifo::write_u64(reinterpret_cast<u64>(host));
                }
            }
        }
        const u32 mode0 = s_bp[base + 0x00], mode1 = s_bp[base + 0x04];
        const u32 minFilter = (mode0 >> 5) & 7;
        const bool mips = (minFilter == 1 || minFilter == 2 || minFilter == 5 || minFilter == 6) && ((mode1 >> 8) & 0xFF) > 0;
        const u32 tlut = isPalette(fmt) ? bindTlut(tlutReg) : 0;
        static const bool logTex = envFlag("R2_TEX_LOG");
        if (logTex) {
            // with Dolphin's replacement name (tex1_<w>x<h>[_m]_<XXH64 of level 0>[_<palette>]_<fmt>)
            const u32 bytes0 = textureBytes(fmt, w, h, 1);
            const u8* all = physPtr(addr, bytes0);
            const u64 h64 = all ? XXH64(all, bytes0, 0) : 0;
            logf("tex", "map %u: %08X %ux%u fmt %u tlut %u mips %d mode0 %06X mode1 %06X: tex1_%ux%u%s_%016llx%s_%u", m, addr,
                 w, h, fmt, tlut, int(mips), mode0, mode1, w, h, mips ? "_m" : "", (unsigned long long)h64,
                 isPalette(fmt) ? "_<tlut>" : "", fmt);
        }
        {  // prompts baked into textures (button_icons.cpp; it only looks at a few sizes)
            const u32 bytes0 = textureBytes(fmt, w, h, 1);
            buttonIconsNoteTexture(fmt, w, h, physPtr(addr, bytes0), bytes0);
        }
        if (texdump::directory() && !s_copyDests.count(addr)) {  // R2_TEX_DUMP (tex_dump.cpp)
            const u8* all = physPtr(addr, textureBytes(fmt, w, h, 1));
            const u8* pal = nullptr;
            u32 entries = 0, palFmt = 0;
            if (isPalette(fmt)) {
                const auto it = s_tlutLoads.find(tlutReg & 0x3FF);
                if (it != s_tlutLoads.end()) {
                    entries = it->second.entries;
                    pal = physPtr(it->second.addr, entries * 2);
                    palFmt = (tlutReg >> 10) & 3;
                }
            }
            texdump::dump(fmt, w, h, mips, all, palFmt, pal, entries);
        }
        // A CPU-made snapshot of the picture: skipping the intro early, Rebel Strike converts the
        // shown XFB (YUV in memory) to an RGB565 texture with the CPU (7F395998, written out by
        // locked-cache DMA) and fades it out. XFBs never reach guest memory here, so it converts
        // zeros: a solid green picture. An XFB-sized RGB565 texture that is nearly one colour (no
        // real picture is) is drawn from the last shown XFB's texture copy instead. R2_NO_XFB_TEXTURE: off.
        // The XFB itself drawn as a texture (skipping the intro cutscene): its memory is whatever
        // the game left there, so it is drawn from the texture copy made with its picture.
        bool grab = false;
        static const bool noXfbTexture = envFlag("R2_NO_XFB_TEXTURE");
        if (!noXfbTexture && !s_copyDests.count(addr)) {
            if (const auto it = s_xfbTex.find(addr); it != s_xfbTex.end() && (image0 & 0xFFFFFF) == it->second) {
                grab = true;
                static u32 logs = 0;
                if (logs < 20 && ++logs) logf("gfx", "the XFB at %08X drawn as a texture: from its picture's copy", addr);
            }
        }
        if (!grab && !noXfbTexture && fmt == 4 && s_shownXfb && w == s_shownXfbW && h == s_shownXfbLines && !s_copyDests.count(addr)) {
            // nearly all pure green: converted zeros give 0420, and converted 0420 words left in
            // the other XFB's memory give 0320 (an XFB re-laid at 304 lines for a cinematic starts
            // at line 304 of the 450-line one, so one snapshot can hold both, split there). Only
            // those two count (a dark picture can be all green-and-black). A few hundred odd texels are allowed.
            const u32 bytes = w * h * 2;
            const u8* p = physPtr(addr, bytes);
            if (p && (p[0] | p[1])) {
                u32 odd = 0;  // texels other than 0420 and 0320 (RGB565, big-endian)
                for (u32 i = 0; i < bytes && odd <= bytes / 200; i += 2) odd += p[i + 1] != 0x20 || (p[i] != 0x04 && p[i] != 0x03);
                if (odd <= bytes / 200) {
                    // The snapshot is one picture, taken once: its stand-in stays the XFB that was
                    // shown when it was first drawn, and that XFB's copy is left as it is while
                    // the snapshot is in use (the display-copy code below). Following the last
                    // shown XFB instead fed every faded frame back into the next one: the fade
                    // ran too fast, whatever was drawn over it (a menu) was baked in, and the
                    // soft copy was softened again every frame.
                    if (!s_snapSrc || s_frames > s_snapFrame + 2) {
                        s_snapSrc = s_shownXfb;
                        // soft only for the fade of a skipped cinematic (not a pause or an abort)
                        static const bool sharp = envFlag("R2_SHARP_SNAPSHOT");
                        // Rebel Strike skips by itself (no skip state here), and an abort from the
                        // pause menu fades the same kind of snapshot: Start within the last 30 s
                        // (the pause menu was opened) keeps it sharp.
                        const bool skipSeen = s_skipFrame != ~0ull && s_frames <= s_skipFrame + 3;
                        const bool paused = s_startFrame != ~0ull && s_frames <= s_startFrame + 1800;
                        s_snapSoft = !sharp && (skipSeen || !paused);
                        static u32 logs = 0;
                        if (logs < 20 && ++logs)
                            logf("gfx", "texture at %08X (%ux%u RGB565) is converted zeros (green, %02X%02X first): a snapshot of an XFB; drawn from %08X's %scopy",
                                 addr, w, h, p[0], p[1], s_snapSrc, s_snapSoft ? "soft " : "");
                    }
                    s_snapFrame = s_frames;
                    u8* x = nullptr;
                    if (s_snapSoft)
                        if (const auto it = s_softKeys.find(s_snapSrc); it != s_softKeys.end()) x = it->second.data();
                    if (!x) x = physPtr(s_snapSrc, 32);
                    if (x) {
                        host = x;
                        grab = true;
                    }
                }
            }
        }
        aur(GX_AURORA_LOAD_TEXOBJ);
        fifo::write_u8(u8(m));
        fifo::write_u64(reinterpret_cast<u64>(host));
        fifo::write_u32(w);
        fifo::write_u32(h);
        fifo::write_u32(fmt);
        fifo::write_u32(tlut);
        fifo::write_u8(mips ? 1 : 0);
        u32 id, version;
        const u32 levels = mips ? ((mode1 >> 8) & 0xFF) / 16 + 1 : 1;
        textureIdentity(addr, image0, mips, levels, host, id, version);
        if (grab) id = version = 0;  // a render target: Aurora resolves the copy
        fifo::write_u32(id);
        fifo::write_u32(version);
    }
}

// ---------------------------------------------------------------------------------------
// EFB copies
// ---------------------------------------------------------------------------------------
// Inverse of GXSetTexCopyDst's encoding: format bits 3-6, intensity (bits 15-16 = 3), and a
// depth copy when the PE pixel format is Z24.
u32 copyFormat(u32 cp) {
    const u32 f = ((cp >> 4) & 7) | (((cp >> 3) & 1) << 3);
    const bool intensity = ((cp >> 15) & 3) == 3;
    const bool depth = (s_bp[0x43] & 7) == 3;
    if (depth) {
        switch (f) {
        case 0: return 0x30;            // GX_CTF_Z4
        case 1: case 8: return 0x11;    // GX_TF_Z8
        case 6: return 0x16;            // GX_TF_Z24X8
        case 9: return 0x39;            // GX_CTF_Z8M
        case 10: return 0x3A;           // GX_CTF_Z8L
        case 11: case 3: return 0x13;   // GX_TF_Z16
        case 12: return 0x3C;           // GX_CTF_Z16L
        default: return 0x16;
        }
    }
    if (intensity) {
        switch (f) {
        case 0: return 0;     // GX_TF_I4
        case 1: return 1;     // GX_TF_I8
        case 2: return 2;     // GX_TF_IA4
        case 3: return 3;     // GX_TF_IA8
        case 6: return 0x26;  // GX_CTF_YUVA8
        default: return 1;
        }
    }
    switch (f) {
    case 0: return 0x20;           // GX_CTF_R4
    case 1: case 8: return 0x28;   // GX_CTF_R8
    case 2: return 0x22;           // GX_CTF_RA4
    case 3: return 0x23;           // GX_CTF_RA8
    case 4: return 4;              // GX_TF_RGB565
    case 5: return 5;              // GX_TF_RGB5A3
    case 6: return 6;              // GX_TF_RGBA8
    case 7: return 0x27;           // GX_CTF_A8
    case 9: return 0x29;           // GX_CTF_G8
    case 10: return 0x2A;          // GX_CTF_B8
    case 11: return 0x2B;          // GX_CTF_RG8
    case 12: return 0x2C;          // GX_CTF_GB8
    default: return 6;
    }
}

// bytes an EFB copy of w x h texels takes in memory, by its texture format (copyFormat)
u32 copyBytes(u32 fmt, u32 w, u32 h) {
    const u32 bits = texelBits(fmt);
    const u32 bw = bits <= 8 ? 8 : 4, bh = bits == 4 ? 8 : 4, bytes = bits == 32 ? 64 : 32;
    return ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;
}

// VR two-player stage 1 (R2_VR_2P=window, below): player 2's half sent as the frame
bool vr2pVpFrameBegin(u32 (&saved)[2]);
void vr2pVpFrameEnd(const u32 (&saved)[2]);
u32 vr2pScissorTop(u32 top, u32 bottom);
u32 vr2pScissorBottom(u32 top, u32 bottom);  // (stage 2)
bool vr2pCopySource(u32 w, u32& top, u32& h);
void vr2pSendOwner(u8 owner);                       // (stage 2: GX_AURORA_SET_VIEW_OWNER)
void vr2pCopyOwner(u32 left, u32 top, u32 w, u32 h);  // (stage 2: a texture copy's owner)
void coop2mLoneBand();                                // (coop2m-6: player 2's band black while they respawn)

bool crossWanted();               // (command cross: below)
void crossCopySeen(u32 dest);
void prepareCopy(u32 cp) {
    const u32 tl = s_bp[0x49], wh = s_bp[0x4A];
    const u32 left = tl & 0x3FF, top = (tl >> 10) & 0x3FF;
    const u32 w = (wh & 0x3FF) + 1, h = ((wh >> 10) & 0x3FF) + 1;
    if (cp & (1u << 14)) {  // to the XFB
        s_dispDests.insert((s_bp[0x4B] & 0xFFFFFF) << 5);  // (see CopyDest)
        coop2mLoneBand();  // (coop2m-6, R2_COOP_2M_RESPAWN=1: before owner 0, below)
        vr2pSendOwner(0);  // (VR two-player stage 2: the display copy takes the picture, the eyes)
        aur(GX_AURORA_LOAD_DISP_COPY_SRC);
        fifo::write_u32(left);
        fifo::write_u32(top);
        fifo::write_u32(w);
        fifo::write_u32(h);
        return;
    }
    const bool half = (cp >> 9) & 1;
    const u32 dw = half ? (w + 1) / 2 : w, dh = half ? (h + 1) / 2 : h;
    const u32 dest = (s_bp[0x4B] & 0xFFFFFF) << 5;
    u8* host = physPtr(dest, 32);
    if (crossWanted()) crossCopySeen(dest);  // (command cross: a halo's texture)
    {
        CopyDest& d = s_copyDests[dest];
        const u32 fmt = copyFormat(cp);
        d.w = dw;
        d.h = dh;
        d.bits = texelBits(fmt);
        d.fmt = fmt;
        d.bytes = std::max(d.bytes, copyBytes(fmt, dw, dh));
        const u8* mem = physPtr(dest, d.bytes);
        if (!mem) mem = physPtr(dest, d.bytes = copyBytes(fmt, dw, dh));
        d.hash = mem ? XXH3_64bits(mem, d.bytes) : 0;
        d.checked = s_frames;
        d.widePicture = widePassCopied(left, top, w, h, (cp >> 11) & 1);
    }
    // R2_VR_2P=window: a copy of player 2's half takes the frame (where its view was drawn); its
    // size stays the game's (the copy is scaled into it; save states read it back at that size)
    vr2pCopyOwner(left, top, w, h);  // (stage 2: player 2's copies are taken from their band)
    u32 srcTop = top, srcH = h;
    const bool p2Frame = vr2pCopySource(w, srcTop, srcH);
    if (p2Frame && s_dump) fprintf(s_dump, "  SENT copy source rows %u-%u (a player's half as the frame)\n", srcTop, srcTop + srcH);
    aur(GX_AURORA_LOAD_COPY_SRC);
    fifo::write_u32(left);
    fifo::write_u32(srcTop);
    fifo::write_u32(w);
    fifo::write_u32(srcH);
    aur(GX_AURORA_LOAD_COPY_DST);
    fifo::write_u32(dw);
    fifo::write_u32(dh);
    fifo::write_u32(copyFormat(cp));
    fifo::write_u8(half ? 1 : 0);
    aur(GX_AURORA_LOAD_COPY_DEST);
    fifo::write_u64(reinterpret_cast<u64>(host));
}

// ---------------------------------------------------------------------------------------
// the stream
// ---------------------------------------------------------------------------------------
// R2_GX_DUMP=<frame>[,<count>]: write every command of those presented frames to
// build/gx_frame_<frame>.txt
u64 s_dumpAtTb = 0;   // R2_GX_DUMP=t<seconds>[;t<seconds>...][,<count>]: frames after those times
std::vector<u64> s_dumpTimes;
// R2_GX_DUMP=r<retrace>[;r<retrace>...][,<count>]: the frames presented once that many retraces have
// passed (the same game moment in every run and on every machine, also with R2_BENCH_UNCAP)
bool s_dumpByRetrace = false;
u64 s_dumpLast = ~0ull;
// indexed XF loads seen in the dump: their memory is printed again when the dump closes, to
// compare what the GP read with what the CPU had written by the end of the frame
struct DumpedLoad {
    u32 addr, words;
};
std::vector<DumpedLoad> s_dumpLoads;

// owner: R2_VR_2P_LOG only, the draw's owner and kind (viewOwner) at the end of its DRAW line
void dumpCommand(const u8* p, u32 len, const char* owner = nullptr) {
    const u8 op = p[0];
    if (op >= 0x80 && op < 0xC0) {
        const u32 n = be16(p + 1), vs = n ? (len - 3) / n : 0;
        fprintf(s_dump, "DRAW #%u prim %02X fmt %u count %u vsize %u vcd %08X/%08X vat %08X %08X %08X:", s_frameDraws, op & 0xF8, op & 7, n,
                vs, s_vcdLo, s_vcdHi, s_vatA[op & 7], s_vatB[op & 7], s_vatC[op & 7]);
        for (u32 i = 3; i < len && i < 3 + 4 * vs && i < 67; i++) fprintf(s_dump, " %02X", p[i]);
        if (owner) fprintf(s_dump, " | %s", owner);
        fputc('\n', s_dump);
        // Indexed positions: the array and the raw data behind the first indices (offline decoding).
        const u32 posType = (s_vcdLo >> 9) & 3;
        if (posType >= 2 && n && vs) {
            const u32 off = (s_vcdLo & 1) + u32(__builtin_popcount((s_vcdLo >> 1) & 0xFF));
            const Array& a = s_arrays[0];
            fprintf(s_dump, "  POS array %08X stride %u:", a.base, a.stride);
            for (u32 v = 0; v < n && v < 6; v++) {
                const u8* vp = p + 3 + v * vs + off;
                const u32 idx = posType == 2 ? vp[0] : be16(vp);
                fprintf(s_dump, " [%u]", idx);
                const u32 bytes = a.stride && a.stride < 12 ? a.stride : 12;
                if (const u8* d = physPtr(a.base + idx * a.stride, bytes))
                    for (u32 b = 0; b < bytes; b++) fprintf(s_dump, "%02X", d[b]);
            }
            fputc('\n', s_dump);
        }
    } else if (op == 0x61) {
        fprintf(s_dump, "BP %02X = %06X\n", p[1], be32(p + 1) & 0xFFFFFF);
    } else if (op == 0x08) {
        fprintf(s_dump, "CP %02X = %08X\n", p[1], be32(p + 2));
    } else if (op == 0x10) {
        const u32 h = be32(p + 1), cnt = (h >> 16) + 1, addr = h & 0xFFFF;
        fprintf(s_dump, "XF %04X x%u:", addr, cnt);
        for (u32 i = 0; i < cnt && i < 16; i++) {
            const u32 w = be32(p + 5 + 4 * i);
            float f;
            memcpy(&f, &w, 4);
            fprintf(s_dump, " %08X(%g)", w, f);
        }
        fputc('\n', s_dump);
    } else if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) {
        const u32 idx = be16(p + 1), cnt = (be16(p + 3) >> 12) + 1;
        const Array& a = s_arrays[12 + (op - 0x20) / 8];
        fprintf(s_dump, "LOAD_INDX %c idx %u len %u dst %03X from %08X:", 'A' + (op - 0x20) / 8, idx, cnt, be16(p + 3) & 0xFFF,
                a.base + idx * a.stride);
        if (const u8* d = physPtr(a.base + idx * a.stride, cnt * 4))
            for (u32 i = 0; i < cnt; i++) fprintf(s_dump, " %08X", be32(d + 4 * i));
        fputc('\n', s_dump);
        s_dumpLoads.push_back({a.base + idx * a.stride, cnt});
    } else {
        fprintf(s_dump, "OP %02X len %u\n", op, len);
    }
}

// --- scissor box offset ------------------------------------------------------------------
// GXSetScissorBoxOffset moves rendering in the EFB (EFB = screen - offset). Aurora only moves
// its scissor, so while an offset is active the bridge re-sends the projection with the same
// shift folded into its translation terms (the viewport itself must stay inside the target).
u32 s_xfVp[6] = {};    // XF 0x101A..0x101F: viewport scale x/y/z, origin x/y/z
bool s_vpKnown = false;
u32 s_xfProj[7] = {};  // XF 0x1020..0x1026: projection p0..p5, type
bool s_projKnown = false;
s32 s_boxOffX = 0, s_boxOffY = 0;

float asFloat(u32 b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}
u32 asBits(float f) {
    u32 b;
    memcpy(&b, &f, 4);
    return b;
}

bool s_boxBiasSent = false;

// A BP write that is complete on its own (no pending mask from the game's stream).
void bpFull(u32 v) {
    if (s_dump) fprintf(s_dump, "  SENT BP %02X = %06X\n", v >> 24, v & 0xFFFFFF);
    fifo::write_u8(0x61);
    fifo::write_u32(0xFEFFFFFFu);
    fifo::write_u8(0x61);
    fifo::write_u32(v);
}

void sendScissor() {
    const u32 s0 = s_bp[0x20], s1 = s_bp[0x21];
    auto adj = [](u32 r, s32 off) { return u32(std::clamp(s32(r) - off, 0, 2047)); };
    const u32 tp = adj(vr2pScissorTop(s0 & 0x7FF, s1 & 0x7FF), s_boxOffY), lf = adj((s0 >> 12) & 0x7FF, s_boxOffX);
    const u32 bm = adj(vr2pScissorBottom(s0 & 0x7FF, s1 & 0x7FF), s_boxOffY), rt = adj((s1 >> 12) & 0x7FF, s_boxOffX);
    bpFull(0x20000000u | (lf << 12) | tp);
    bpFull(0x21000000u | (rt << 12) | bm);
}

// The scissor box offset moves everything drawn by -offset in the EFB. Per axis, the bridge moves
// the viewport (clamped to the EFB) and makes up the rest in the projection: ndc' = a ndc + b,
// so every pixel lands where the hardware puts it and nothing in the EFB is clipped that the
// hardware would draw. Moving the projection alone clips at the viewport's edges: Rebel
// Strike's co-op ship select draws player 2's hangar into a 224-line viewport under a 226 offset
// (all of it fell outside: the half stayed black), and its water's ripple map, drawn every frame
// into a 256x256 viewport at the EFB's corner under the game's usual offset of 2, lost its last
// two rows and columns - a line along every water tile's edge, where the map repeats.
// Viewport origins: the game's (the SDK's GXSetViewport) are EFB + 342, Aurora reads them as
// EFB + 340 (its own GXSetViewport writes that), so every viewport goes to Aurora 2 lower.
constexpr float kGameVpBias = 342.f, kAuroraVpBias = 340.f;
struct AxisMap {
    float origin, scale;  // the viewport sent (Aurora's XF units)
    float a, b;           // ndc' = a ndc + b
};
// The box offset is read the old way (2 * field - 340, Aurora's scissor bias -340, the offset of 2
// in the projection) except for Rebel Strike's water ripple map, which needs the exact placement:
// drawn every frame into a 256x256 viewport at the EFB's corner and tiled across the water, its
// first two rows and columns went undrawn the old way (a line along every water tile's edge).
// Drawn everywhere, the exact placement makes the hangar's shadows flicker (not understood yet).
// R2_BOXBIAS=342: the exact placement for every viewport (for that investigation).
bool legacyBoxBias() {
    static const bool exact = getenv("R2_BOXBIAS") && atoi(getenv("R2_BOXBIAS")) == 342;
    return !exact;
}
bool rippleMapViewport() {
    const float sx = asFloat(s_xfVp[0]), sy = asFloat(s_xfVp[1]), ox = asFloat(s_xfVp[3]), oy = asFloat(s_xfVp[4]);
    return sx == 128.f && sy == -128.f && ox == kGameVpBias + 128.f && oy == kGameVpBias + 128.f;
}
AxisMap axisMap(int axis) {
    const float s = asFloat(s_xfVp[axis]), o = asFloat(s_xfVp[3 + axis]);
    const s32 readOff = axis ? s_boxOffY : s_boxOffX;
    if (legacyBoxBias() && !rippleMapViewport()) {
        // a large offset (a split screen's second half: 226 lines) goes into the viewport where
        // the moved viewport stays on the EFB - in the projection alone it is clipped at the
        // viewport's edges (player 2's half black). The usual 2 stays in the projection.
        if (std::abs(readOff) > 8 && s != 0.f) {
            const float size = axis ? 528.f : 640.f, moved = o - float(readOff), c = moved - kAuroraVpBias, half = std::abs(s);
            if (c - half >= -0.5f && c + half <= size + 0.5f) return {moved, s, 1.f, 0.f};
        }
        if (!readOff || s == 0.f) return {o, s, 1.f, 0.f};
        // Full-width passes (the frame, a letterboxed cinematic's 512 x 264, and shadow or glow
        // passes drawn at the frame's size) go where the hardware draws them: the viewport moved
        // by the offset onto the game's own rectangle, the projection left exactly as the game set
        // it. With the offset in the projection alone their first two rows and columns were
        // clipped away: a black band along the picture's top and left edges (16 pixels wide at
        // 4K), and a full-size map the level clamps kept a dark edge. Widened instead (to 514 x
        // 452) their projection became 0.996, and Aurora's rules for the lock-on reticle
        // (projected sprites) and for engine glows and lens flares (screen sprites) check for
        // exactly 1: the reticle slid toward the middle.
        if (2.f * std::abs(asFloat(s_xfVp[0])) >= 400.f && std::abs(readOff) <= 4) {
            const float size = axis ? 528.f : 640.f, moved = o - float(readOff), c = moved - kAuroraVpBias, half = std::abs(s);
            if (c - half >= -0.5f && c + half <= size + 0.5f) return {moved, s, 1.f, 0.f};
        }
        // Otherwise only render-to-texture passes are widened (an axis narrower than the frame's
        // 512 x 450, and the usual small offset - the lightmap's strips and tiles are 8-144 wide).
        if (2.f * std::abs(s) >= 400.f || std::abs(readOff) > 4) return {o, s, 1.f, -float(readOff) / s};
        // A split screen's half (512 x 224) is the frame too, not a pass: its rows widened to 226
        // scaled the projection's y by 112 / 113, so Aurora no longer knew the game's widened
        // camera (its aspect off by 0.9%, the match allows 0.2%) and widened it a second time.
        // The scene showed k * k wide, culled where the game's view ended (black wedges at the
        // sides), and the game's full-screen triangles (x -1..3: the clouds' haze, the AT-ST
        // cockpit's shading) shrank to start at x = -1 / k, the 4:3 picture's left edge (Raid on
        // Bespin, Walker Rampage: a line 15% in on a 1.9:1 display). Its 2D's identity projection
        // (y 0.991) also missed the exact-1 rules for screen sprites and the projected reticle.
        if (2.f * std::abs(asFloat(s_xfVp[1 - axis])) >= 400.f) return {o, s, 1.f, -float(readOff) / s};
        // The usual 2 in the projection alone moves the picture 2 pixels up and left inside a
        // viewport that stays where it was, so its first two rows and columns were clipped away.
        // Rebel Strike's on-foot lightmaps (a 128x32 texture built once per area in EFB scratch
        // space from 8-pixel strips and blurs, then projected over the level) kept a black first
        // row and column; the lightmap clamps, so everything past its top or left edge was lit
        // by nothing and drawn RGB 0 (a third of the picture in the Yavin temple). The viewport
        // is widened over those rows and columns (never narrowed: the hangar's shadows
        // flickered with the exact placement), the projection scaled to match.
        const float size = axis ? 528.f : 640.f, half = std::abs(s);
        const float shown = o - kAuroraVpBias, content = shown - float(readOff);  // centres, EFB
        const float lo = std::min(shown - half, std::max(content - half, 0.f));
        const float hi = std::max(shown + half, std::min(content + half, size));
        const float c2 = 0.5f * (lo + hi), s2 = std::copysign(0.5f * (hi - lo), s);
        return {c2 + kAuroraVpBias, s2, s / s2, (content - c2) / s2};
    }
    const s32 off = readOff + (legacyBoxBias() ? 340 - 342 : 0);  // the true offset (the SDK's 342)
    const float efbCenter = o - kGameVpBias;
    if (!off || s == 0.f) return {efbCenter + kAuroraVpBias, s, 1.f, 0.f};
    const float size = axis ? 528.f : 640.f;
    const float cm = efbCenter - float(off), half = std::abs(s);  // the moved viewport, EFB coordinates
    const float lo = std::max(cm - half, 0.f), hi = std::min(cm + half, size);
    if (hi - lo < 1.f) return {efbCenter + kAuroraVpBias, s, 1.f, -float(off) / s};  // none of it on the EFB
    const float c2 = 0.5f * (lo + hi), s2 = std::copysign(0.5f * (hi - lo), s);
    return {c2 + kAuroraVpBias, s2, s / s2, (cm - c2) / s2};
}

void sendViewport() {
    u32 p2Saved[2];
    const bool p2Frame = vr2pVpFrameBegin(p2Saved);  // (R2_VR_2P=window: player 2's half as the frame)
    u32 vp[6];
    memcpy(vp, s_xfVp, sizeof vp);
    for (int axis = 0; axis < 2; axis++) {
        const AxisMap m = axisMap(axis);
        vp[axis] = asBits(m.scale);
        vp[3 + axis] = asBits(m.origin);
    }
    if (p2Frame) vr2pVpFrameEnd(p2Saved);
    if (s_dump)
        fprintf(s_dump, "  SENT viewport scale %g %g origin %g %g (Aurora EFB rect x %g-%g y %g-%g)\n", asFloat(vp[0]),
                asFloat(vp[1]), asFloat(vp[3]), asFloat(vp[4]), asFloat(vp[3]) - 340.f - std::abs(asFloat(vp[0])),
                asFloat(vp[3]) - 340.f + std::abs(asFloat(vp[0])), asFloat(vp[4]) - 340.f - std::abs(asFloat(vp[1])),
                asFloat(vp[4]) - 340.f + std::abs(asFloat(vp[1])));
    if (s_dumpVpArmed && !s_dump) [[unlikely]] {
        const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
        const float x = asFloat(s_xfVp[3]) - kGameVpBias - 0.5f * w, y = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
        if (std::abs(w - s_dumpVp[0]) <= 3.f && std::abs(h - s_dumpVp[1]) <= 3.f && std::abs(x - s_dumpVp[2]) <= 3.f &&
            std::abs(y - s_dumpVp[3]) <= 3.f) {
            s_dumpVpArmed = false;
            s_dumpFrame = s_frames;  // from the next command on (onCommand)
            s_dumpVpStarted = true;
            logf("gfx", "R2_GX_DUMP: viewport %gx%g at (%g, %g) set: dumping from here, %llu frames", w, h, x, y,
                 (unsigned long long)s_dumpCount);
        }
    }
    fifo::write_u8(0x10);
    fifo::write_u32((5u << 16) | 0x101A);
    for (u32 w : vp) fifo::write_u32(w);
}

// shiftX: orthographic draws moved by that much (NDC); mirror: orthographic draws reflected
// about x = axis (NDC): x' = 2 axis - x.
void sendProjection(float shiftX = 0.f, bool mirror = false, float axis = 0.f) {
    if (!s_projKnown) return;
    u32 p2Saved[2];
    const bool p2Frame = vr2pVpFrameBegin(p2Saved);  // (R2_VR_2P=window: the box offset's terms for the frame's viewport)
    u32 pr[7];
    memcpy(pr, s_xfProj, sizeof pr);
    if (shiftX != 0.f && pr[6] != 0) pr[1] = asBits(asFloat(pr[1]) + shiftX);  // orthographic: NDC
    if (mirror && pr[6] != 0) {
        pr[0] = asBits(-asFloat(pr[0]));
        pr[1] = asBits(2.f * axis - asFloat(pr[1]));
    }
    if (s_boxOffX || s_boxOffY) {
        // screen = ndc * scale + origin: moving the screen by -off moves ndc by -off / scale.
        // Perspective: ndc = clip / w with w = -z, so the shift enters p1/p3 negated;
        // orthographic: w = 1 and it adds directly.
        // ndc' = a ndc + b. Orthographic (w = 1): p' = a p, offset' = a offset + b. Perspective
        // (w = -z, the offset multiplies z): offset' = a offset - b.
        const float sx = asFloat(s_xfVp[0]), sy = asFloat(s_xfVp[1]);
        const bool ortho = pr[6] != 0;
        for (int axis = 0; axis < 2; axis++) {
            const AxisMap m = axisMap(axis);
            const int pScale = axis * 2, pOff = axis * 2 + 1;
            pr[pScale] = asBits(asFloat(pr[pScale]) * m.a);
            pr[pOff] = asBits(asFloat(pr[pOff]) * m.a + (ortho ? m.b : -m.b));
        }
        if (s_copyLog)
            logf("gfx", "box offset %d,%d: %s projection p1 %g -> %g, p3 %g -> %g (viewport scale %g %g)", s_boxOffX,
                 s_boxOffY, ortho ? "ortho" : "persp", asFloat(s_xfProj[1]), asFloat(pr[1]), asFloat(s_xfProj[3]),
                 asFloat(pr[3]), sx, sy);
    }
    if (p2Frame) vr2pVpFrameEnd(p2Saved);
    if (s_dump)
        fprintf(s_dump, "  SENT projection %g %g %g %g %g %g type %u\n", asFloat(pr[0]), asFloat(pr[1]), asFloat(pr[2]),
                asFloat(pr[3]), asFloat(pr[4]), asFloat(pr[5]), pr[6]);
    fifo::write_u8(0x10);
    fifo::write_u32((6u << 16) | 0x1020);
    for (u32 w : pr) fifo::write_u32(w);
}

// --- water experiments ----------------------------------------------------------------------
// R2_WATER=<item>[,<item>...] changes Rebel Strike's water draws (2 indirect stages, 12 TEV
// stages) to find which part of its effect goes wrong: noind (no indirect texturing: no ripple
// offsets, no bump alpha), cut<N> (only the first N TEV stages, the last one writing the
// result), off<N> (TEV stage N passes the previous result through), nind<N> (TEV stage N
// without its indirect lookup), noadd (no stage adds the previous stage's coordinates),
// nomip<M> (texture map M at its full-size level only), near<M> (map M point sampled), zless
// (depth test LESS instead of LEQUAL), noblend (no blending), wrap<M> (map M repeats instead of
// clamping), skip (not drawn).
struct WaterExp {
    bool on = false, noind = false, skip = false, noadd = false, zless = false, noblend = false;
    int cut = 0;
    u32 offMask = 0, nindMask = 0, nomipMask = 0, nearestMask = 0, wrapMask = 0;
};
const WaterExp& waterExp() {
    static const WaterExp e = [] {
        WaterExp w;
        const char* s = getenv("R2_WATER");
        if (!s || !*s) return w;
        w.on = true;
        std::string str(s);
        size_t pos = 0;
        while (pos <= str.size()) {
            const size_t end = str.find(',', pos);
            const std::string item = str.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            if (item == "noind") w.noind = true;
            else if (item == "skip") w.skip = true;
            else if (item.rfind("cut", 0) == 0) w.cut = atoi(item.c_str() + 3);
            else if (item.rfind("off", 0) == 0) w.offMask |= 1u << (atoi(item.c_str() + 3) & 15);
            else if (item.rfind("nind", 0) == 0) w.nindMask |= 1u << (atoi(item.c_str() + 4) & 15);
            else if (item == "noadd") w.noadd = true;
            else if (item == "zless") w.zless = true;
            else if (item == "noblend") w.noblend = true;
            else if (item.rfind("nomip", 0) == 0) w.nomipMask |= 1u << (atoi(item.c_str() + 5) & 7);
            else if (item.rfind("near", 0) == 0) w.nearestMask |= 1u << (atoi(item.c_str() + 4) & 7);
            else if (item.rfind("wrap", 0) == 0) w.wrapMask |= 1u << (atoi(item.c_str() + 4) & 7);
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        logf("gfx", "water experiment: %s", s);
        return w;
    }();
    return e;
}
bool isWaterDraw() {
    const u32 gm = s_bp[0];
    return ((gm >> 16) & 7) == 2 && ((gm >> 10) & 15) + 1 == 12;
}
std::vector<u32> s_waterRestore;  // BP writes that put the game's state back after the draw
bool waterExperimentBegin() {
    const WaterExp& e = waterExp();
    if (!e.on || !isWaterDraw()) return false;
    s_waterRestore.clear();
    auto set = [](u8 reg, u32 v) {
        s_waterRestore.push_back((u32(reg) << 24) | (s_bp[reg] & 0xFFFFFF));
        bpFull((u32(reg) << 24) | (v & 0xFFFFFF));
    };
    if (e.skip) {  // drawn with every pixel rejected: an alpha test that never passes
        set(0xF3, 0);
        return true;
    }
    if (e.noind)
        for (u8 r = 0x10; r < 0x1C; r++) set(r, 0);
    // a pixel two water tiles both cover: drawn once (LEQUAL -> LESS) / not blended
    if (e.zless && ((s_bp[0x40] >> 1) & 7) == 3) set(0x40, (s_bp[0x40] & ~0xEu) | (1u << 1));
    if (e.noblend) set(0x41, s_bp[0x41] & ~1u);
    for (int st = 0; st < 12; st++) {
        if (e.nindMask & (1u << st)) set(u8(0x10 + st), 0);
        else if (e.noadd && (s_bp[0x10 + st] & (1u << 20))) set(u8(0x10 + st), s_bp[0x10 + st] & ~(1u << 20));
    }
    for (int st = 0; st < 12; st++)
        if (e.offMask & (1u << st)) {
            set(u8(0xC0 + 2 * st), (s_bp[0xC0 + 2 * st] & 0xC00000) | 0x08FFF0);
            set(u8(0xC1 + 2 * st), (s_bp[0xC1 + 2 * st] & 0xC00000) | 0x08FF80);
        }
    for (int m = 0; m < 8; m++) {
        const u8 mode0 = u8((m < 4 ? 0x80 : 0xA0) + (m & 3)), mode1 = u8(mode0 + 4);
        if (e.nomipMask & (1u << m)) {  // level 0 only: max LOD 0, min filter without mips
            set(mode1, s_bp[mode1] & ~0xFFFFu);
            const u32 minf = (s_bp[mode0] >> 5) & 7;
            const u32 noMip = (minf == 0 || minf == 1 || minf == 2) ? 0 : 4;  // near / linear
            set(mode0, (s_bp[mode0] & ~(7u << 5)) | (noMip << 5));
        }
        if (e.nearestMask & (1u << m)) set(mode0, s_bp[mode0] & ~((7u << 5) | (1u << 4)));  // point sampled, no mips
        if (e.wrapMask & (1u << m)) set(mode0, (s_bp[mode0] & ~0xFu) | 0x5u);  // repeat in S and T (not clamp)
    }
    if (e.cut > 0 && e.cut < 12) {
        set(0x00, (s_bp[0] & ~(15u << 10)) | (u32(e.cut - 1) << 10));
        const int last = e.cut - 1;
        set(u8(0xC0 + 2 * last), s_bp[0xC0 + 2 * last] & ~0xC00000u);
        set(u8(0xC1 + 2 * last), s_bp[0xC1 + 2 * last] & ~0xC00000u);
    }
    return true;
}
void waterExperimentEnd() {
    for (auto it = s_waterRestore.rbegin(); it != s_waterRestore.rend(); ++it) bpFull(*it);
    s_waterRestore.clear();
}

// --- versus: targets tagged by the other player's targeting computer ----------------------
// The targeting computer reads the scene's alpha: each target is drawn with a tag in its alpha
// (konst K3's blue, 0x40 -> alpha 0x80, on a craft and the ground under it; or K2's alpha,
// pulsing) and the frame's alpha copy is coloured through palettes. In a split-screen match the
// game sets those tags for the whole frame, not per half, so while one player looks through his
// targeting computer the other player's craft carries them in its own half too. That half's glow
// pass copies the EFB's alpha, blurs it and adds it back: a white haze over player 1's TIE and the
// ground under it while player 2 holds his targeting computer (playtest, frames 2845 and 11566;
// headless at 1.896: alpha 0x80-0x96 on ~1700 pixels around the TIE before the glow copy, about
// none with the targeting computer closed - the same draws, TEV and textures, only K3's blue
// differs). Decision: hide it. In the half without the targeting computer (its tint,
// paletteFrameCopyDraw, drawn in this frame or the one before in the other half's viewport), a
// draw that writes alpha (no constant alpha) with an alpha stage reading K3's blue or K2's alpha
// is drawn with that konst value at 0, as untagged - unless a colour stage reads the same konst
// register. Left alone: the targeting computer's own half (its tint needs the tags), single
// player (a full-height viewport), every other draw. R2_KEEP_TC_GLOW=1: as the game draws it.
u32 s_konst[8] = {};          // BP E0-E7 as last written as konst registers (K0-K3)
u64 s_tcTintFrame = ~0ull;    // frame of the last targeting computer (or binoculars) tint
float s_tcTintOriginY = 0.f;  // the viewport it was drawn in: which half
u32 s_tcTagRestore[2] = {};   // konst writes that put the game's values back after the draw
u32 s_tcTagRestores = 0;
bool tcTagsBegin() {
    static const bool keep = envFlag("R2_KEEP_TC_GLOW");
    if (keep || s_tcTintFrame == ~0ull || s_frames - s_tcTintFrame > 1 || s_bpMask != 0xFFFFFF || !s_vpKnown) return false;
    if (!((s_bp[0x41] >> 4) & 1) || ((s_bp[0x42] >> 8) & 1)) return false;  // alpha writes, no constant alpha
    const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
    if (w < 400.f || h < 200.f || h > 240.f) return false;  // a split screen's half (512 x 224)
    if (std::abs(asFloat(s_xfVp[4]) - s_tcTintOriginY) < 100.f) return false;  // the targeting computer's half
    const u32 stages = ((s_bp[0x00] >> 10) & 0xF) + 1;
    bool k3b = false, k2a = false, k3c = false, k2c = false;
    for (u32 st = 0; st < stages; st++) {
        const u32 ksel = s_bp[0xF6 + st / 2] >> ((st & 1) ? 10 : 0);
        const u32 kcsel = (ksel >> 4) & 0x1F, kasel = (ksel >> 9) & 0x1F;
        const u32 cc = s_bp[0xC0 + 2 * st], ac = s_bp[0xC1 + 2 * st];
        bool cKonst = false, aKonst = false;
        for (int b = 0; b < 16; b += 4) cKonst |= ((cc >> b) & 0xF) == 0xE;
        for (int b = 4; b < 16; b += 3) aKonst |= ((ac >> b) & 7) == 6;
        if (cKonst) {  // K3: 0x0F and 0x13 + 4n; K2: 0x0E and 0x12 + 4n
            k3c |= kcsel == 0x0F || (kcsel >= 0x10 && (kcsel & 3) == 3);
            k2c |= kcsel == 0x0E || (kcsel >= 0x10 && (kcsel & 3) == 2);
        }
        if (aKonst) {
            k3b |= kasel == 0x1B;
            k2a |= kasel == 0x1E;
        }
    }
    s_tcTagRestores = 0;
    if (k3b && !k3c && (s_konst[7] & 0x7FF)) {  // E7: K3's blue (bits 0-10), green (12-22)
        s_tcTagRestore[s_tcTagRestores++] = 0xE7000000u | (s_konst[7] & 0xFFFFFF);
        bpFull(0xE7000000u | (s_konst[7] & 0xFFF800));
    }
    if (k2a && !k2c && ((s_konst[4] >> 12) & 0x7FF)) {  // E4: K2's red (bits 0-10), alpha (12-22)
        s_tcTagRestore[s_tcTagRestores++] = 0xE4000000u | (s_konst[4] & 0xFFFFFF);
        bpFull(0xE4000000u | (s_konst[4] & 0x8007FF));
    }
    if (!s_tcTagRestores) return false;
    static bool logged = false;
    if (!logged) {
        logged = true;
        logf("gfx", "versus: targeting computer tags drawn untagged in the other player's half (R2_KEEP_TC_GLOW=1: as the game draws them)");
    }
    return true;
}
void tcTagsEnd() {
    for (u32 i = 0; i < s_tcTagRestores; i++) bpFull(s_tcTagRestore[i]);
    s_tcTagRestores = 0;
}

// --- screen-space 2D ---------------------------------------------------------------------
// The targeting computer (cockpit view, Y) draws its orange screen as a 2D quad in 640x480
// screen units at corners the game projected from 3D with the camera's own projection, which
// widescreen already made wide: those are positions on the widened screen, and Aurora's 4:3
// layout for 2D squeezed the quad a second time (the screen came out narrower than its frame by
// the widening, and the targets it shows did not line up). hle_TargetingPass brackets that
// drawing with a BP write to an unused register (never forwarded); orthographic draws in
// screen units (not the identity projection: the centered reticle diamond keeps its shape)
// inside it go to Aurora as screen space (GX_AURORA_SET_SCREEN_SPACE_2D).
constexpr u8 kScreenSpaceMarker = 0x7E;
constexpr u32 kScreenSpaceMagic = 0x5C5200;
// hle_ReticleDraw's bracket (the flight reticle): every orthographic draw, the identity
// projection included - the reticle's own (issue #10)
constexpr u32 kScreenSpaceAllMagic = 0x5C5220;
bool s_screenSpaceWindow = false, s_screenSpaceAllWindow = false, s_screenSpaceSent = false;
// hle_HudElementDraw's bracket (Rebel Strike's aim reticles): 2D placed at a point the game
// projected with its widened camera. The two writes to the marker after the opening one carry
// the point (x, y before projection: 24-bit fixed point, 20 fraction bits); orthographic draws
// inside go to Aurora with it (GX_AURORA_SET_PROJECTED_2D): their 4:3 shape around the point,
// the point where the game put it. The opening value's second bit (0x5C5233, only with
// R2_VR_SIGHT_TOP=1): the pieces are a marking on a target, not an aim reticle - sent to Aurora as
// 2, which leaves them at their depth on the VR sight plane (hle_HudElementDraw).
constexpr u32 kProjected2DMagic = 0x5C5230;
bool s_projected2DWindow = false, s_projected2DSent = false;
bool s_projected2DMarking = false, s_projected2DMarkingSent = false;
int s_projected2DPending = 0;  // point coordinates still to come
float s_projected2DXY[2] = {}, s_projected2DSentXY[2] = {};
// hle_HudElementDraw's bracket for every caller but the aim reticles: pieces of the 4:3 HUD
constexpr u32 kHudPieceMagic = 0x5C5240;
bool s_hudPieceWindow = false;
u8 s_hudPieceSide = 0;  // its element's side: 1 left, 2 right, 3 middle (0: not given)
// hle_HudPanels' bracket (Rebel Strike's HUD panels and their flashes)
constexpr u32 kHudPanelsMagic = 0x5C5250;
bool s_hudPanelsWindow = false;
// >>> command cross: state (the rules are with the routing, below: crossPlan) >>>>>>>>>>>>>>>>>>>>>
// hle_HudElementDraw writes kCrossMagic | 8 (a co-op level) | player (1, 2) before the bracket of
// every piece of a player's wingman D-pad (the command cross); see cmdCrossMark there.
constexpr u32 kCrossMagic = 0x5C5600;
u8 s_crossPending = 0;  // the marker, taken by the next HUD piece bracket's opening
u8 s_crossPiece = 0;    // inside a piece's bracket: its cross (player | 8 co-op), else 0
u8 s_crossBuild = 0;    // a cross's halo is being built: the texture copies until the next piece are its halo
u8 s_crossHaloCoop[2] = {};
u32 s_crossHalo[2][4] = {};  // each player's halo textures (copy destinations; newest first)
u64 s_crossSeen[2] = {};     // the last frame (+1) a piece of each player's cross was drawn in (0: never)
// <<< command cross

// --- VR two-player, stage 0: who each draw belongs to, counted only ---------------------------
// docs/VR_TWO_PLAYER_DESIGN.md, section 1 ("Routing") and section 6, stage 0. R2_VR_2P_LOG=1 (a
// test switch, off by default) only counts and logs: no command to Aurora changes. Without it
// the game's hooks write no markers, nothing here runs and the bridge works as in build 23.
// - hle_ViewportAspect writes a marker for every camera the frame's camera update updates:
//   kViewMarkMagic | count << 4 | view (view 0xF: a camera that is not in the view records, such
//   as a view's pre-pass camera). The views' markers come before the frame's first draw; a
//   pre-pass camera's (0x7F3A9044 runs CameraUpdate inside FrameDraw) comes mid-frame.
// - 0x5C5261 just before a HUD piece's bracket: its point is at the middle (or not a number):
//   the piece belongs to neither half and is counted as unknown.
// - hle_HudElementDraw's bracket (kHudPieceMagic) carries in bit 3 the half the HUD element's
//   point is in: clear = the top half (player 1), set = the bottom half (player 2).
// The bridge runs on one thread at a time (the GP thread with R2_PERF_GPTHREAD, else the game
// thread; gpAssertOwner in onCommand): the classifier runs in onCommand and the counters are
// touched only there and in endFrame, on that same owner, so plain variables are safe. None of it
// is in a save state.
constexpr u32 kViewMarkMagic = 0x5C5300;
constexpr u32 kHudMiddleMagic = 0x5C5260;
bool s_hudPieceMiddle = false;  // (0x5C5261 seen; taken by the next bracket open)
bool vr2pLog() {
    static const bool on = envFlag("R2_VR_2P_LOG");
    return on;
}
// >>> coop2m stage 1 (two-monitor co-op: one player alone in the window) >>>>>>>>>>>>>>>>>>>>>>>>>>>
// docs/TWO_MONITOR_COOP_DESIGN.md section 2 and section 6, stage 1. R2_COOP_2M=p1 / =p2 are test
// values: VR off, one window, and in co-op play ONE player's view fills it as a one-player picture
// (their camera shaped for the window, their HUD at a full layout, the other player still
// simulated but not drawn). =p2 is VR two-player stage 1's path (R2_VR_2P=window) under the new
// name; =p1 mirrors it for player 1's half, the top one (the atlas's player 1 mapping without eyes,
// layers or band). Both route a frame by stage 4's rule, without the VR parts: only a frame whose
// own camera update shaped the player's camera, and whose first picture draw is player 1's half.
// Decided once, at the first question. Unset or 0: 0, and nothing of it runs. R2_COOP_2M=1 (both
// players, stage 2) is not built yet: off, logged. With VR, the stereo test or R2_VR_2P set: off,
// logged (one mode at a time).
// >>> coop2m stage 2: R2_COOP_2M=1 (both players, each a whole picture: player 1's the game's normal
// picture, player 2's in a band of the render target under it - the VR two-player atlas with stereo
// off) is value 3 of the same decision; with three screens (48:9) selected it is off, logged (one
// layout at a time; nothing here stops combining them later). coop2mAlone() stays stage 1's: 1 or
// 2 only; coop2mFlat() is "any of the flat values" (stage 4's arming and disarming rule, no VR).
// >>> coop2m stage 5: the setting coop_two_monitors (settings.ini / the F1 menu) turns =1 on as
// R2_COOP_2M=1 does; R2_COOP_2M, when set, wins either way (logged when it differs from the setting),
// as VR two-player's vr_two_player / R2_VR_2P. Still one decision for the session, made once.
// <<< coop2m stage 5
int coop2mMode() {
    static const int who = [] {
        const char* e = getenv("R2_COOP_2M");
        const bool setting = settings::get().coopTwoMonitors;  // (coop2m stage 5)
        const char* name = e;  // (the source named in the log lines)
        if (e && *e) {
            const bool envOn = strcmp(e, "0") != 0;
            if (envOn != setting && (strcmp(e, "0") == 0 || strcmp(e, "1") == 0))
                logf("coop2m", "R2_COOP_2M=%s overrides the setting (coop_two_monitors=%d): two monitors %s", e, int(setting),
                     envOn ? "on" : "off");
        } else if (setting) {
            e = "1";
            name = "coop_two_monitors=1 (the setting: settings.ini or the F1 menu)";
        }
        if (!(e && *e) || strcmp(e, "0") == 0) return 0;
        if (name == e) name = nullptr;
        const int w = strcmp(e, "p1") == 0 ? 1 : strcmp(e, "p2") == 0 ? 2 : strcmp(e, "1") == 0 ? 3 : 0;
        if (!w) {
            logf("coop2m", "R2_COOP_2M=%s: not a value of this build (1, or the tests p1 and p2): off", e);
            return 0;
        }
        const char* vr2p = getenv("R2_VR_2P");
        if (vr::xr::wanted() || getenv("R2_STEREO_TEST") || (vr2p && *vr2p && strcmp(vr2p, "0") != 0)) {
            // (VR and two monitors stay one at a time for now: a scope choice, not a limit - nothing
            // here stops a later stage from putting player 1 in the headset with a copy of an eye on
            // the main display and player 2 on the second one: the band, its routing and patch 0157's
            // band-to-the-second-window do not depend on stereo)
            if ((name || strcmp(e, "1") == 0) && vr::xr::wanted() && !(vr2p && *vr2p))
                logf("coop2m", "%s with VR on: VR two-player's way instead (player 1 in the headset, player 2 on the second "
                               "monitor unless R2_VR_2M=0 - the vr2p and vr2m lines); the flat two-monitor mode is for VR off",
                     name ? name : "R2_COOP_2M=1");
            else if (name)
                logf("coop2m", "%s ignored: VR is on (or R2_STEREO_TEST / R2_VR_2P is set) - one mode at a time for now; VR two-player is "
                               "the setting vr_two_player", name);
            else
                logf("coop2m", "R2_COOP_2M=%s ignored: it is the flat mode (VR off, no R2_VR_2P); VR, R2_STEREO_TEST or R2_VR_2P is set", e);
            return 0;
        }
        if (w == 3) {
            if (fullscreenSpans()) {
                logf("coop2m", "%s ignored: three screens (48:9) is selected (one layout at a time for now)", name ? name : "R2_COOP_2M=1");
                return 0;
            }
            logf("coop2m", "%s (two monitors, stages 2-5): in co-op and versus play player 1's view is the game's picture "
                           "and player 2's a band under it, each with its own camera shape and a full HUD; the band goes to the "
                           "second window when there is one (else R2_COOP_2M_BAND=WxH sizes it; R2_COOP_2M_SHOW=2 shows it in the "
                           "one window); field of view coop_two_monitors_fov (R2_COOP_2M_FOV), player 2's resolution "
                           "coop_two_monitors_res (R2_COOP_2M_RES)", name ? name : "R2_COOP_2M=1");
            return 3;
        }
        logf("coop2m", "R2_COOP_2M=%s (two monitors, stage 1, a test): in co-op play player %d's view fills the window as a "
                       "one-player picture, player %d's draws are dropped (still simulated); field of view R2_COOP_2M_FOV "
                       "(default 1.33)", e, w, 3 - w);
        return w;
    }();
    return who;
}
int coop2mAlone() {
    const int m = coop2mMode();
    return m == 1 || m == 2 ? m : 0;
}
bool coop2mBoth() { return coop2mMode() == 3; }
bool coop2mFlat() { return coop2mMode() != 0; }
// <<< coop2m stage 2
bool coop2mP1() { return coop2mAlone() == 1; }
// <<< coop2m stage 1 <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<
// Stage 1 (R2_VR_2P=window, a test value: VR off): player 2's view fills the window and player 1's
// draws are dropped (vr2pRouting, below). It needs the markers and the classifier as stage 0.
// (coop2m stage 1: R2_COOP_2M=p2 takes this path too)
bool vr2pWindow() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_2P");
        // (the flat test only: with VR or the stereo test it stays off, as hle_game_glre64.cpp's, which logs it)
        const bool w = e && strcmp(e, "window") == 0 && !vr::xr::wanted() && !getenv("R2_STEREO_TEST");
        if (w)
            logf("vr2p", "R2_VR_2P=window (VR two-player stage 1, a test): in co-op play player 2's view fills the window, "
                         "player 1's draws are dropped; field of view R2_VR_2P_FOV (default 1.33)");
        return w || coop2mAlone() == 2;
    }();
    return on;
}
// Stage 2 (R2_VR_2P=1 with VR or the stereo test): three views. Player 1's draws go to the eyes in
// stereo as one-player VR draws its scene, player 2's into a band of the render target under the
// eyes (Aurora patch 0151, AuroraSetViewBand / GX_AURORA_SET_VIEW_OWNER), which the window shows
// (patch 0152). Routed as stage 1 (the same markers, classifier and latch), only while both eyes
// are drawn and the VR layers are in play. R2_VR_2P=0 or unset: nothing of it.
// Stage 6: the setting (settings.ini vr_two_player, the F1 menu's VR page) turns it on as R2_VR_2P=1
// does; R2_VR_2P, when set, wins either way (logged when it differs from the setting). Decided once,
// at the first question (before the window opens): the menu's row takes effect at the next start,
// so a session never runs with part of the mode armed.
// (Dec 10) "Two players: two monitors" with VR on asks for VR two-player with player 2 on the second
// monitor: the setting coop_two_monitors, or R2_COOP_2M when set (=1 asks, anything else does not).
// Decided once, at the start. s_vr2pFromCoop: VR two-player itself came from it (vr_two_player and
// R2_VR_2P did not ask) - player 2's display is then coop_two_monitors_display (coop2m_window.cpp).
static bool coopAsksVr2p() {
    static const bool on = [] {
        if (!vr::xr::wanted()) return false;
        if (const char* e = getenv("R2_COOP_2M"); e && *e) return strcmp(e, "1") == 0;
        return settings::get().coopTwoMonitors;
    }();
    return on;
}
static bool s_vr2pFromCoop = false;
bool vr2pAtlas() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_2P");
        const bool setting = settings::get().vrTwoPlayer;
        bool want;
        const char* from;
        if (e && *e) {
            want = strcmp(e, "1") == 0;
            from = "R2_VR_2P=1";
            if (want != setting)
                logf("vr2p", "R2_VR_2P=%s overrides the setting (vr_two_player=%d): VR two-player %s", e, int(setting),
                     want ? "on" : "off");
        } else {
            want = setting;
            from = "vr_two_player=1 (the setting: settings.ini or the F1 menu's VR page)";
            // (Dec 10: "Two players: two monitors" with VR on is this mode with player 2 on the second
            // monitor - vr2mWanted below - one switch for both, as Sam asked; without VR it stays coop2m's)
            if (!want && coopAsksVr2p()) {
                want = true;
                s_vr2pFromCoop = true;
                from = "coop_two_monitors=1 with VR on (player 1 in the headset, player 2 on the second monitor)";
            }
        }
        if (!want) return false;
        if (!vr::xr::wanted() && !getenv("R2_STEREO_TEST")) {
            logf("vr2p", "%s ignored: it needs VR (R2_VR=1) or the stereo test (R2_STEREO_TEST)", from);
            return false;
        }
        logf("vr2p", "%s (VR two-player stage 2): in co-op play player 1's view goes to the eyes, player 2's to a band "
                     "under them that the window shows; settings vr_two_player_fov / _res (R2_VR_2P_FOV / R2_VR_2P_RES override)", from);
        return true;
    }();
    return on;
}
// player 2's half is sent as a frame of its own (stages 1 and 2)
// (coop2m stage 1: or player 1's, R2_COOP_2M=p1)
bool vr2pRemap() { return vr2pWindow() || vr2pAtlas() || coop2mP1() || coop2mBoth(); }  // (coop2m stage 2: =1 too)
// >>> coop2m stage 2
// player 1's half is sent as the whole frame (the atlas: for the eyes; =p1: alone; =1: the picture)
bool vr2pP1AsFrame() { return vr2pAtlas() || coop2mP1() || coop2mBoth(); }
// player 2's band under the picture is in use (Aurora 0151): the VR atlas, or two monitors (=1) with
// stereo off - owner 1 is then the picture as always, owner 2 the band
bool vr2pBandOn() { return vr2pAtlas() || coop2mBoth(); }
// <<< coop2m stage 2
bool vr2pOn() { return vr2pLog() || vr2pRemap(); }
u8 s_hudPieceOwner = 0;  // (only meaningful with R2_VR_2P_LOG / =window: 1 top half, 2 bottom half, 3 the middle)
// R2_VR_2P=window: hle_HudElementDraw's element point y (0x5C54yy before its bracket: -1..1 in 8
// bits), taken by the next bracket open; NaN: none came
constexpr u32 kHudPointYMagic = 0x5C5400;
float s_hudPointYPending = NAN, s_hudPieceY = NAN;
u8 s_vr2pCount = 0, s_vr2pSeen = 0;  // the views the last announcement named; which of them came
u32 s_vr2pMarksFrame = 0;            // view markers since the last frame end
u32 s_vr2pOtherCams = 0;             // camera updates of cameras that are not a view's (this window)
bool s_vr2pHalfKnown = false;        // the frame's first half rectangle (EFB): player 1's
float s_vr2pHalfX = 0.f, s_vr2pHalfY = 0.f;
bool s_vr2pBottomSeen = false;           // this frame: player 2's half was the bottom half by its viewport
float s_vr2pP2Top = 226.f, s_vr2pP2H = 224.f;  // player 2's half in the EFB (the last seen)
float s_vr2pP2X = 0.f, s_vr2pP2W = 512.f;     // (its columns: stage 2's owner frame)
u32 s_vr2pFrameScene[3] = {};            // this frame's scene draws by owner (stage 1: vr2pFrameEnd)
bool s_vr2pHudPass = false;              // this frame's HUD pass (a full-frame viewport) has begun (stage 2: vr2pPassOwner)

enum class ViewKind : u8 { Off, Pass, Scene, Hud, Both, Divider, Unknown };
struct ViewOwner {
    u8 owner = 0;  // 0 neither (or the full frame), 1 player 1, 2 player 2
    ViewKind kind = ViewKind::Off;
};
const char* viewKindName(ViewKind k) {
    switch (k) {
    case ViewKind::Pass: return "pass";
    case ViewKind::Scene: return "scene";
    case ViewKind::Hud: return "hud";
    case ViewKind::Both: return "both";
    case ViewKind::Divider: return "divider";
    case ViewKind::Unknown: return "unknown";
    default: return "off";
    }
}

// a two-view frame: the last announcement named two views and both came
bool vr2pArmed() { return s_vr2pCount == 2 && s_vr2pSeen == 3; }

void vr2pViewMark(u32 raw) {
    const u32 count = (raw >> 4) & 0xF, view = raw & 0xF;
    if (view >= count) {
        s_vr2pOtherCams++;
        return;
    }
    // view 0 starts a frame's announcement (the camera update goes 0, 1, ...)
    if (view == 0 || count != s_vr2pCount) s_vr2pCount = u8(count), s_vr2pSeen = 0;
    s_vr2pSeen |= u8(1u << view);
    s_vr2pMarksFrame++;
}

bool drawExtent(const u8* p, u32 len, float& minX, float& maxX, float& minY, float& maxY);  // (below)

// >>> coop2m-5 (the Ison fix): an off-screen pass as wide as the picture >>>>>>>>>>>>>>>>>>>>>>>>>>>
// The co-op Ison Corridor Ambush, after its mid-mission cutscene (coop_02_Ison.02c00), starts every
// frame with a render-to-texture pass as wide as the picture: six effect meshes drawn in perspective
// (a 60-degree square projection, 1.73197) into a 512x512 viewport at the EFB's corner and copied to
// a 512x512 texture with clear, then the same meshes into 256x256 twice and copied - once for
// player 1's camera and once for player 2's, before either half is drawn. Each half samples its own
// pair of textures near its end (gx_frame_98154: draws #0-#5 and #18-#23, copies to 011DAAA0 and
// 0135AAE0, read by player 1's draws #3438-#3443 and player 2's half). Stage 4's frame rule took the
// 512x512 viewport (400 wide or more) for the frame's first picture draw, found it was not player
// 1's half and cut every frame: the game's split screen on both displays for the rest of the
// mission. The classifier called these draws unknown (drawn twice) and, being 400 lines or more,
// let them open the HUD pass at the frame's start.
// No picture this game draws is that tall: the picture is 450 lines, full-screen fades and the
// pause screen 450-480, the EFB 528. So a perspective draw into a viewport at least 400 wide and
// 496 lines or taller is a pass: owner 0, drawn as the game draws it into its own corner of the
// picture's EFB and copied from there (its texture is memory both players' draws can read), and
// never the frame's first picture draw. A pause screen, results or a menu (2D, 450-480 lines) are
// still cut as before. R2_VR_2P_TALL_PASS=0: the old rule (the frame cut, the draws unknown).
constexpr float kVr2pTallPassRows = 496.f;
bool vr2pTallPassOn() {
    static const bool on = [] {
        const char* e = getenv("R2_VR_2P_TALL_PASS");
        return !(e && *e == '0');
    }();
    return on;
}
bool vr2pTallPass(float w, float h) {
    return vr2pTallPassOn() && w >= 400.f && h >= kVr2pTallPassRows && s_projKnown && s_xfProj[6] == 0;
}
// (the draw about to be sent: by the current viewport)
bool vr2pTallPassNow() {
    if (!s_vpKnown) return false;
    return vr2pTallPass(2.f * std::abs(asFloat(s_xfVp[0])), 2.f * std::abs(asFloat(s_xfVp[1])));
}
// <<< coop2m-5

// >>> coop2m-6 (respawn): a frame of play with only one player's half drawn >>>>>>>>>>>>>>>>>>>>>>>
// Playtest logs, December 9 (two monitors): at every respawn the game leaves the respawning
// player's half undrawn for 5 to 9 frames (83-150 ms) while both cameras still run.
// - Player 1's: the frame's first picture draw is then player 2's half (512x224 at row 226,
//   perspective), so the frame rule cut the frame ("not routed after all") and the classifier,
//   which takes the frame's first half for player 1's, counted player 2's draws as player 1's
//   (scene draws 1415 / 0), so play's latch went off too.
// - Player 2's: no bottom half in the frame, so play's latch went off (scene draws 3086 / 0).
// Either way both displays showed the game's split screen for those frames, at each respawn
// (13 times in one 50-minute session).
// With R2_COOP_2M_RESPAWN=1 (two monitors, R2_COOP_2M=1, only; off by default), while play is
// latched: a frame whose first half is the bottom one by the game's own rows (no box offset: not
// the ship select's) is player 2's with player 1's not drawn - routed, player 2 to the band, the
// picture without a view for those frames; and a frame with player 1's half at the top and no
// second half keeps the latch. At most kCoop2mLoneFrames such frames in a row (half a second),
// so a screen that really has one half only still falls back to the game's own picture.
bool coop2mRespawnOn() {
    static const bool on = [] {
        const char* e = getenv("R2_COOP_2M_RESPAWN");
        return e && *e == '1';
    }();
    return on;
}
constexpr u32 kCoop2mLoneFrames = 30;
bool s_coop2mLoneOk = false;     // the rule acts in this frame (set at the last frame's end: vr2pFrameEnd)
bool s_coop2mP1Missing = false;  // this frame: its first half was player 2's (viewOwner)
u32 s_coop2mLoneRun = 0;         // frames in a row with one half only
// (stage 4: this frame's first picture draw was not player 1's half: the frame is not routed - with
// s_vr2pFrameDecided, below; declared here so viewOwner can read it, review B2)
bool s_vr2pFrameOff = false;
// <<< coop2m-6

// The owner of the draw at p, by the rules of the design's section 1. The one function the later
// stages use to route (stage 1 acts on the owner instead of counting it). Reads the bridge's
// state as the draw will use it (viewport, box offset, projection, the hooks' brackets); calling
// it twice for one draw gives the same answer.
// - Not a two-view frame: Off (drawn as always).
// - Viewport narrower than 400: a render-to-texture pass inside a view (scratch, glow, shadow
//   and light maps): Pass, not routed. (coop2m-5: also a perspective viewport 400 wide or more
//   and taller than any picture, vr2pTallPass: Ison's effect pass.)
// - 400 wide and under 8 lines: the divider between the halves.
// - 400 wide and 200-240 lines: a view's half. Its rectangle in the EFB (after the scissor box
//   offset, as axisMap moves it: the co-op ship select's bottom half) - the first such rectangle
//   of the frame is player 1's, any other player 2's.
// - The full frame (400 lines or more): the HUD pass. Aim reticles by their projected point's y,
//   HudElementDraw's pieces by their bracket's half, 3D (the HUD's models) by the projection's
//   center (-p3), other 2D by its extent: wholly in one half that player's, across the middle
//   both. A sign within 0.02 of the middle, a draw whose extent is not known, or any other
//   viewport: Unknown.
ViewOwner viewOwner(const u8* p, u32 len) {
    if (!vr2pArmed()) return {0, ViewKind::Off};
    if (!s_vpKnown) return {0, ViewKind::Unknown};
    const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
    if (w < 400.f) return {0, ViewKind::Pass};
    if (vr2pTallPass(w, h)) return {0, ViewKind::Pass};  // (coop2m-5: taller than any picture; before the HUD pass's flag)
    if (h < 8.f) return {0, ViewKind::Divider};
    if (h >= 200.f && h <= 240.f) {
        const s32 offAdj = legacyBoxBias() ? 340 - 342 : 0;
        const float x = asFloat(s_xfVp[3]) - kGameVpBias - 0.5f * w - float(s_boxOffX + offAdj);
        const float y = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h - float(s_boxOffY + offAdj);
        if (!s_vr2pHalfKnown) {
            s_vr2pHalfKnown = true, s_vr2pHalfX = x, s_vr2pHalfY = y;
            // (coop2m-6: the frame's first half is the bottom one by the game's own rows: player 2's, in
            // a frame without player 1's - whose place, the top, is kept as the first half's)
            // (review B2: only a perspective draw in a frame not cut - vr2pFrameDecide's own test, which
            // ran just before for this draw - so a 2D panel at row 226 never counts as a respawn)
            if (s_coop2mLoneOk && s_projKnown && s_xfProj[6] == 0 && !s_vr2pFrameOff) [[unlikely]] {
                const float ownTop = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
                if (std::abs(y - ownTop) < 0.5f && ownTop >= h - 8.f && ownTop <= h + 16.f) s_vr2pHalfY = y - ownTop, s_coop2mP1Missing = true;
            }
        }
        const bool first = std::abs(x - s_vr2pHalfX) < 8.f && std::abs(y - s_vr2pHalfY) < 8.f;
        // (stage 1: player 2's half in co-op play is the frame's bottom half by its own viewport -
        // not the ship select's, moved there by a box offset - and where its peeks are mapped from)
        if (!first) {
            const float gameTop = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
            s_vr2pBottomSeen |= gameTop >= h - 8.f;
            s_vr2pP2Top = y, s_vr2pP2H = h;
            s_vr2pP2X = x, s_vr2pP2W = w;
        }
        return {u8(first ? 1 : 2), ViewKind::Scene};
    }
    if (h >= 400.f) s_vr2pHudPass = true;
    if (h < 400.f || !s_projKnown) return {0, ViewKind::Unknown};
    const auto bySign = [](float centerY) {
        return centerY > 0.02f ? ViewOwner{1, ViewKind::Hud} : centerY < -0.02f ? ViewOwner{2, ViewKind::Hud} : ViewOwner{0, ViewKind::Unknown};
    };
    const bool ortho = s_xfProj[6] != 0;
    if (!ortho) return bySign(-asFloat(s_xfProj[3]));
    if (s_projected2DWindow && s_projected2DPending == 0) return bySign(s_projected2DXY[1]);
    if (s_hudPieceWindow && s_hudPieceOwner == 3) return {0, ViewKind::Unknown};
    if (s_hudPieceWindow && s_hudPieceOwner) return {s_hudPieceOwner, ViewKind::Hud};
    float x0, x1, y0, y1;
    if (!drawExtent(p, len, x0, x1, y0, y1)) return {0, ViewKind::Unknown};
    if (y0 >= -0.01f) return {1, ViewKind::Hud};
    if (y1 <= 0.01f) return {2, ViewKind::Hud};
    return {0, ViewKind::Both};
}

// counted per 30 s window
struct Vr2pCounts {
    u64 frames = 0, armedFrames = 0, announced[4] = {};  // frames by views announced (0, 1, 2, more)
    u64 scene[3] = {}, hud[3] = {}, both = 0, pass = 0, divider = 0, unknown = 0, off = 0;
    u64 tall = 0, tallCopies = 0;  // (coop2m-5) passes taller than any picture (vr2pTallPass), and copies of them
};
Vr2pCounts s_vr2p;
u64 s_vr2pWindowTb = 0;
int s_vr2pUnknownLogged = 0;  // unknown draws reported in this window

void vr2pCount(const ViewOwner& o, u32 draw, const u8* p, u32 len) {
    switch (o.kind) {
    case ViewKind::Off: s_vr2p.off++; return;
    case ViewKind::Pass:
        s_vr2p.pass++;
        if (vr2pTallPassNow()) [[unlikely]] {  // (coop2m-5: the first few in the log, with the frame)
            s_vr2p.tall++;
            static int logs = 0;
            if (logs < 3 && ++logs)
                logf("vr2p", "frame %llu: draw #%u is an off-screen pass taller than any picture (viewport %gx%g at row %g, "
                     "perspective): drawn as the game draws it (owner 0, neither player's), not the frame's first picture draw%s",
                     (unsigned long long)s_frames, draw, 2.f * std::abs(asFloat(s_xfVp[0])), 2.f * std::abs(asFloat(s_xfVp[1])),
                     asFloat(s_xfVp[4]) - kGameVpBias - std::abs(asFloat(s_xfVp[1])), logs == 3 ? " (last report)" : "");
        }
        return;
    case ViewKind::Scene: s_vr2p.scene[o.owner]++, s_vr2pFrameScene[o.owner]++; return;
    case ViewKind::Hud: s_vr2p.hud[o.owner]++; return;
    case ViewKind::Both: s_vr2p.both++; return;
    case ViewKind::Divider: s_vr2p.divider++; return;
    case ViewKind::Unknown: break;
    }
    s_vr2p.unknown++;
    // the first 20 of each 30 s window (vr2pFrameEnd resets it), to find the rule that missed them
    int& logged = s_vr2pUnknownLogged;
    if (logged >= 20) return;
    logged++;
    float x0 = 0.f, x1 = 0.f, y0 = 0.f, y1 = 0.f;
    const bool ext = drawExtent(p, len, x0, x1, y0, y1);
    logf("vr2p", "unknown draw #%u in frame %llu: viewport %gx%g centered at %g,%g, projection %s p1 %g p3 %g, brackets hud %d/%u projected %d "
         "panels %d, extent %s y %.3f..%.3f%s", draw, (unsigned long long)s_frames, 2.f * std::abs(asFloat(s_xfVp[0])),
         2.f * std::abs(asFloat(s_xfVp[1])), asFloat(s_xfVp[3]) - kGameVpBias, asFloat(s_xfVp[4]) - kGameVpBias,
         s_projKnown ? (s_xfProj[6] ? "ortho" : "persp") : "unknown", asFloat(s_xfProj[1]), asFloat(s_xfProj[3]),
         int(s_hudPieceWindow), unsigned(s_hudPieceOwner), int(s_projected2DWindow), int(s_hudPanelsWindow), ext ? "known" : "not known",
         y0, y1, logged == 20 ? " (the last report of this 30 s window)" : "");
}

// --- VR two-player, stage 1: player 2's view alone in the window (R2_VR_2P=window) -----------
// docs/VR_TWO_PLAYER_DESIGN.md section 6, stage 1: VR off, one picture, and player 2's view fills
// it. The design's view rectangles in Aurora (one place per owner) are not needed while that place
// is the whole frame: the bridge maps player 2's half onto the frame itself, so Aurora gets a frame
// shaped as one-player play's (its widescreen, sprite, copy and peek rules see one picture, as in
// one player). Stage 2's atlas is where Aurora learns the owners. In a routed frame:
// - player 1's draws (scene, its pre-pass, its HUD) and the divider are not sent;
// - player 2's half (viewport and scissor) is sent as rows 0 .. its bottom (the frame: 0-450), and
//   hle_ViewportAspect gave its camera that shape (aspect, field of view; the culling follows);
// - a texture copy of player 2's half takes the frame instead (its clear too); its size in memory
//   stays the game's (save states read it back at that size);
// - player 2's HUD moves from the bottom half's layout to the frame's (vr2pHudMove);
// - render-to-texture passes (narrower than 400), draws for both (fades) and draws no rule
//   placed (counted as unknown) are sent as they are;
// - EFB peeks in player 2's half read the same place of the frame (efbPeekZ).
// Routed only in co-op play: two views announced and the last frame showed play's split layout
// (both halves drew 200+ scene draws and player 2's was the bottom half by its own viewport - the
// ship select puts it there with a box offset). Menus, the ship select, movies and the pause
// screen (no scene draws) are drawn as the game draws them. Without R2_VR_2P=window nothing here
// runs. Bridge owner thread only; s_vr2pPub tells the game thread's camera hook.
bool s_vr2pPlay = false;                 // the last frame showed co-op play's split layout
std::atomic<bool> s_vr2pPub{false};      // s_vr2pPlay for the game thread (hle_ViewportAspect)
bool s_vr2pRoutedLast = false;           // the last frame was routed (efbPeekZ: peeks come after it)
// (this frame's own announcement: a frame without camera updates - a pause screen - is not routed)
//
// Stage 4 (R2_VR_2P=1): arming and disarming. A co-op frame is routed exactly when it is co-op play
// drawn for the window's shape, decided by the frame itself, not by the frame before:
// - both views announced and player 2's camera given the window's shape in THIS frame's camera
//   update (hle_ViewportAspect's 0x7E5C5501 marker; the game thread can be a frame ahead of the
//   bridge, so the latch alone let one frame draw a half-shaped camera into the band at play's
//   start, or a frame-shaped one into a half at its end);
// - both eyes drawn, the layers not held on the screen (R2_VR_SCREEN=1). The cinematic and HUD
//   panel flags are NOT asked here: they are sampled from the game thread, which can be a frame
//   ahead, so at a cinematic's start they could turn away a frame whose player 2 camera was
//   still shaped - drawn flat, player 2's half stretched. They hold the shape back instead
//   (vr2pFrameEnd's pub), so the frame after is not shaped and goes to the screen;
// - and its first picture draw (400 wide or more) is player 1's half (vr2pFrameDecide): a pause
//   screen, results or a menu drawn in a frame whose cameras were still updated starts with a
//   full-frame draw - not routed, nothing of it has been placed yet.
// The VR layers follow the frame, not the 20-frame hysteresis of one-player VR: a routed frame is
// play (the eyes, the HUD panel) from its first draw; a frame of a co-op session that is not routed
// but was to be drawn as play (two views announced, or routed play within the last second) is the
// screen (vr2pFrameDecide): the game's flat picture in the
// headset, and in the window (Aurora patch 0153). So no frame shows a split picture in stereo, both
// players' HUDs on the panel, or the eyes in the window.
// (stage 1, R2_VR_2P=window: unchanged - the latch, s_vr2pPlay)
constexpr u32 kShapedMagic = 0x5C5500;
u8 s_vr2pShapedMarks = 0;        // this frame: 1 player 2's view camera shaped for the window, 2 its pre-pass's
bool s_vr2pFrameDecided = false;  // this frame's first picture draw has been seen (vr2pFrameDecide)
// (s_vr2pFrameOff, "...and it was not player 1's half: the frame is not routed", is declared above
// viewOwner: coop2m-6's rule there reads it)
bool s_vr2pCoop = false;          // a co-op session: two views announced since the last one-player play
u64 s_vr2pLastRouted = ~0ull;     // the last routed frame (s_frames)
struct Vr2pTurns {
    u64 toPlay = 0, toScreen = 0, cut = 0;  // frames switched at their first picture draw; frames cut there
};
Vr2pTurns s_vr2pTurns;  // (per 30 s window)
bool vr2pCoopNow() { return vr2pAtlas() && s_vr2pCoop; }
bool vr2pLayersFree() { return !vr::layers().on || vr::layers().screen != 1; }
// the frame may be routed (before its first picture draw: as far as its markers tell)
bool vr2pAtlasFrame() {
    return s_vrStereo && vr2pLayersFree() && !s_vr2pFrameOff && vr2pArmed() && s_vr2pMarksFrame > 0 && (s_vr2pShapedMarks & 1);
}
// (stage 2's name: the atlas routes this frame)
bool vr2pAtlasPlay() { return vr2pAtlas() && vr2pAtlasFrame(); }
// >>> coop2m stage 1 >>>
// R2_COOP_2M=p1/p2: stage 4's rule without the VR parts - this frame's own markers, the routed
// player's camera shaped in THIS frame's camera update (0x7E5C5501), and not cut at its first
// picture draw (vr2pFrameDecide). The latch (s_vr2pPlay) only drives the shape flag (vr2pFrameEnd).
struct Coop2mStats {
    u64 cut = 0, otherCopies = 0;  // frames cut at their first picture draw; copies of the other player's half not made
    u64 held = 0;                  // (coop2m stage 4, =1) frames kept in two-view play with a half under 200 scene draws
    u64 loneP1 = 0, loneP2 = 0;    // (coop2m-6) frames routed with player 1's half not drawn; kept in play with player 2's not drawn
    u64 loneBlack = 0;             // (coop2m-6, review B1) frames whose band was cleared to black for player 2's monitor
};
Coop2mStats s_coop2m;  // (per 30 s window)
bool coop2mFrame() { return !s_vr2pFrameOff && vr2pArmed() && s_vr2pMarksFrame > 0 && (s_vr2pShapedMarks & 1); }
// <<< coop2m stage 1 <<<
bool vr2pRouting() {
    if (vr2pAtlas()) return vr2pAtlasFrame();
    if (coop2mFlat()) return coop2mFrame();  // (coop2m stage 1; stage 2: =1 the same rule)
    return vr2pWindow() && s_vr2pPlay && vr2pArmed() && s_vr2pMarksFrame > 0;
}
void vrPublish();
// Stage 4: at the frame's first picture draw (a viewport 400 wide or more: everything before it is a
// small render-to-texture pass, drawn the same in play and on the screen; coop2m-5: or a pass as
// wide as the picture but taller than any picture, vr2pTallPass), the frame's fate: routed
// (the layers set to play if they were not), or not routed - then, in a co-op session, never drawn
// as play (the screen instead). Called for every draw before it is classified; acts once a frame.
void vr2pFrameDecide() {
    // >>> coop2m stage 1: the same decision, flat (no layers to switch): a frame whose first picture
    // draw is not player 1's half is cut - drawn as the game draws it, nothing of it placed yet
    if (coop2mFlat() && !s_vr2pFrameDecided && s_vpKnown) [[unlikely]] {  // (coop2m stage 2: =1 too)
        const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
        if (w < 400.f) return;
        if (vr2pTallPass(w, h)) return;  // (coop2m-5: an off-screen pass, not a picture draw: Ison's)
        s_vr2pFrameDecided = true;
        if (!coop2mFrame()) return;
        const s32 offAdj = legacyBoxBias() ? 340 - 342 : 0;
        const float top = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h - float(s_boxOffY + offAdj);
        if (h >= 200.f && h <= 240.f && std::abs(top) <= 2.f) return;  // (player 1's half: routed)
        // (coop2m-6: player 2's half first, in play - player 1's is not drawn while they respawn: routed)
        if (s_coop2mLoneOk && h >= 200.f && h <= 240.f && s_projKnown && s_xfProj[6] == 0) [[unlikely]] {
            const float ownTop = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
            if (std::abs(top - ownTop) < 0.5f && ownTop >= h - 8.f && ownTop <= h + 16.f) {
                s_coop2m.loneP1++;
                static int said = 0;
                if (said < 6 && ++said)
                    logf("coop2m", "frame %llu: its first picture draw is player 2's half (viewport %gx%g at row %g) and player 1's is "
                         "not drawn - a respawn: routed all the same (player 2 to the band, the picture without a view; frame %u of "
                         "at most %u in a row)%s", (unsigned long long)s_frames, w, h, top, s_coop2mLoneRun + 1, kCoop2mLoneFrames,
                         said == 6 ? " (last report)" : "");
                return;
            }
        }
        s_vr2pFrameOff = true;
        s_coop2m.cut++;
        static int logs = 0;
        if (logs < 20 && ++logs)
            logf("coop2m", "frame %llu not routed after all: its first picture draw is not player 1's half (viewport %gx%g at row %g, "
                 "projection %s) - a pause screen, results or a menu drawn while the cameras still ran%s",
                 (unsigned long long)s_frames, w, h, top, s_projKnown ? (s_xfProj[6] ? "ortho" : "persp") : "unknown",
                 logs == 20 ? " (last report)" : "");
        return;
    }
    // <<< coop2m stage 1
    if (s_vr2pFrameDecided || !vr2pAtlas() || !s_vpKnown) return;
    const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
    if (w < 400.f) return;
    if (vr2pTallPass(w, h)) return;  // (coop2m-5: an off-screen pass, not a picture draw: Ison's)
    s_vr2pFrameDecided = true;
    static const bool check = [] {
        const char* e = getenv("R2_VR_2P_FRAME_CHECK");
        return !(e && *e == '0');
    }();
    if (vr2pAtlasFrame()) {
        const s32 offAdj = legacyBoxBias() ? 340 - 342 : 0;
        const float top = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h - float(s_boxOffY + offAdj);
        const bool p1Half = h >= 200.f && h <= 240.f && std::abs(top) <= 2.f;
        if (!p1Half && check) {
            s_vr2pFrameOff = true;
            s_vr2pTurns.cut++;
            static int logs = 0;
            if (logs < 20 && ++logs)
                logf("vr2p", "atlas: frame %llu not routed after all: its first picture draw is not player 1's half (viewport %gx%g "
                     "at row %g, projection %s) - a pause screen, results or a menu drawn while the cameras still ran%s",
                     (unsigned long long)s_frames, w, h, top, s_projKnown ? (s_xfProj[6] ? "ortho" : "persp") : "unknown",
                     logs == 20 ? " (last report)" : "");
        } else {
            if (s_vrModeSent != 1 && vr::layers().on) {
                vrLayersSend(1);  // (as one-player VR's play: the eyes, the HUD on its panel)
                s_vrModeSent = 1;
                s_vrInEngine = false;
                vrPublish();
                s_vr2pTurns.toPlay++;
            }
            s_vr2pLastRouted = s_frames;
            return;
        }
    }
    // (two views announced, or routed play within the last second: a pause screen's first frames,
    // a death; a one-player mission after co-op - one view, nothing routed - is drawn as without the mode)
    const bool recent = s_vr2pLastRouted != ~0ull && s_frames - s_vr2pLastRouted <= 60;
    if (s_vr2pCoop && (vr2pArmed() || recent) && s_vrStereo && vr::layers().on && s_vrModeSent == 1 && vr::layers().screen != 0) {
        vrLayersSend(2);  // (the screen: the game's flat picture; the window shows it too, patch 0153)
        s_vrModeSent = 2;
        s_vrInEngine = false;
        vrPublish();
        s_vr2pTurns.toScreen++;
    }
}
// Stage 4: the "VR layers" line in a co-op session, by the frame's final mode (vrLayersFrame leaves
// it to this: a frame's first picture draw may switch it). The same words as one-player VR's.
void vr2pLayersLog() {
    static u8 logged = 0;
    static int lines = 0;
    if (!vr2pCoopNow() || !s_vrStereo || !vr::layers().on) {
        logged = s_vrModeSent;
        return;
    }
    if (s_vrModeSent == logged) return;
    logged = s_vrModeSent;
    if (lines >= 400) return;
    lines++;
    const bool routed = s_vr2pLastRouted == s_frames;
    logf("vr", "VR layers: %s (co-op, frame %llu: %s; the layers' own choice %s, cinematic %s, panels %s)%s",
         s_vrModeSent == 2 ? "screen (cutscene, movie or menu)" : s_vrModeSent == 1 ? "play: HUD on its panel" : "none",
         (unsigned long long)s_frames,
         routed            ? "routed - player 1 in the eyes, player 2 in the window"
         : s_vr2pFrameOff  ? "not routed: its first picture draw was not player 1's half"
         : vr2pArmed()     ? "two views, not routed (player 2's camera not shaped for the window)"
                           : "not routed",
         s_vrModeChosen == 2 ? "screen" : s_vrModeChosen == 1 ? "play" : "none", s_vrGame.cinematic ? (s_vrGame.movie ? "a movie" : "yes") : "no",
         s_vrGame.hudPanels ? "on" : "off", lines == 400 ? " (last report)" : "");
}

// What a routed frame does with a draw (vr2pAction): send it as it is, drop it, or send it with its
// projection's y mapped (ndc' = a ndc + b: player 2's HUD moved to the frame's layout).
struct Vr2pAct {
    bool drop = false, move = false;
    float a = 1.f, b = 0.f;
    u8 owner = 0;       // stage 2: Aurora's place for it (0 the picture as always, 1 the eyes, 2 player 2's band)
    bool both = false;  // stage 2: drawn for player 1 (the eyes) and again for player 2 (the band)
};
struct Vr2pStats {
    u64 routedFrames = 0, dropped = 0, moved = 0, copies = 0, peeks = 0, transitions = 0;
    u64 owned[3] = {}, twice = 0, ownerSwitches = 0, passes2 = 0, copies2 = 0;  // (stage 2)
};
Vr2pStats s_vr2pStats;

// The HUD move (design section 2, "HUD"): one rule for either player, by the element's point in its
// half (t: -0.5 bottom .. 0.5 top of the half). In the half the pieces keep their one-player size
// and sit at the half's corners; the frame is twice as tall, so they move, never scale:
// - in the upper part of the half: the same distance from the frame's top (player 2: up 1.0);
// - in the lower part: the same distance from the frame's bottom (player 1: down 1.0);
// - in the middle band (|t| < 0.12: messages, prompts): centered (0.5 either way).
// An aim reticle or target marking (a projected point) goes where the point lies in the frame
// (the point is in the half's coordinates, and the half's camera now has the frame's shape): moved
// by the point's own offset, keeping its shape. 2D covering about all of the half's height (a
// player's own tint) is stretched over the frame.
Vr2pAct vr2pHudMoveBy(u8 owner, float y, bool side) {
    Vr2pAct m;
    if (!(std::abs(y) <= 1.5f)) return m;
    const float t = owner == 2 ? y + 0.5f : y - 0.5f;
    constexpr float kBand = 0.12f;
    // An element at a side (the weapon box with its count and icon, the shield figure, the radar)
    // is a corner's: up or not, never centered. Its point need not be near its corner: the weapon
    // box's lies in the middle band of the half while its 3D icon's center is low (run
    // vr2p_s1_window_2560: the box and count moved up 0.5, the icon stayed, below the box).
    if (side) m.b = owner == 2 ? (t > kBand ? 1.f : 0.f) : (t < -kBand ? -1.f : 0.f);
    else if (t > kBand) m.b = owner == 2 ? 1.f : 0.f;
    else if (t < -kBand) m.b = owner == 2 ? 0.f : -1.f;
    else m.b = owner == 2 ? 0.5f : -0.5f;
    m.move = m.b != 0.f;
    return m;
}
constexpr float kVr2pSideX = 0.3f;  // (hle_HudElementDraw's kHudSideX: an element's point beyond it is at a side)
// A HUD halo's build draw (hudGlowBuildDraw's test, without its switch and log): a panel's pieces
// drawn once a mission with colour writes off and alpha on, then the rectangle around them is
// copied from where the game laid them out (in a half: that half's place). Moved, they were drawn
// where the copy does not read, and the halo came out empty (player 2's radar halo in stage 2).
// Never moved: the copy reads them where the game drew them, and the halo's quad (an ordinary
// piece of the panel) moves with its panel.
bool vr2pHaloBuild() {
    if (!s_hudPanelsWindow && !s_hudPieceWindow) return false;
    const u32 cmode = s_bp[0x41];
    return !((cmode >> 3) & 1) && ((cmode >> 4) & 1);  // colour off, alpha on
}
Vr2pAct vr2pHudMove(u8 owner, const u8* p, u32 len) {
    Vr2pAct m;
    if (!s_projKnown || (owner != 1 && owner != 2)) return m;
    if (vr2pHaloBuild()) return m;
    const bool ortho = s_xfProj[6] != 0;
    if (!ortho)  // a HUD model: its projection's center (x -p1, y -p3)
        return vr2pHudMoveBy(owner, -asFloat(s_xfProj[3]), std::abs(asFloat(s_xfProj[1])) > kVr2pSideX);
    if (s_projected2DWindow && s_projected2DPending == 0) {
        const float y = s_projected2DXY[1];
        if (!(std::abs(y) <= 1.5f)) return m;
        // (the half's y' = 2 y + 1 / 2 y - 1, minus y. The point Aurora keeps the piece's shape around
        // is the bracket's point through the projection sent, so it moves with the projection alone.)
        m.move = true;
        m.b = owner == 2 ? y + 1.f : y - 1.f;
        return m;
    }
    if (s_hudPieceWindow && !std::isnan(s_hudPieceY))
        return vr2pHudMoveBy(owner, s_hudPieceY, s_hudPieceSide == 1 || s_hudPieceSide == 2);
    float x0, x1, y0, y1;
    if (!drawExtent(p, len, x0, x1, y0, y1)) return m;
    if (y1 - y0 >= 0.9f) {  // (the half's whole height)
        m.move = true;
        m.a = 2.f, m.b = owner == 2 ? 1.f : -1.f;
        return m;
    }
    return vr2pHudMoveBy(owner, 0.5f * (y0 + y1), std::abs(0.5f * (x0 + x1)) > kVr2pSideX);
}

// 2D drawn with player 2's view (its viewport: the half sent as the frame), not in the HUD pass:
// the score, the flight reticle. Laid out in the half's own NDC, they came out twice as tall in the
// frame (run vr2p_s1_window_2560: "SCORE: 0" and the reticle's rings stretched). They keep their
// shape: y halved (the frame's NDC unit is twice the half's in pixels), about
// - the point the game projected (inside a projected-point bracket: a target marking's pieces) or
//   else the piece's own center: it stays where the game put it - with player 2's camera now shaped
//   for the frame, the half's NDC is the frame's (the reticle on its aim, markers on their targets).
// Not moved: 3D, the engine glows and flares (screen sprites: an additive quad with the identity
// projection, sized by the game with the camera's projection, already the frame's), 2D covering
// most of the half (backgrounds, tints: they fill the frame), 2D whose extent is not known.
// Stage 3 (R2_VR_2P=1): player 1's view-phase 2D the same way (owner 1: the top half, which
// vr2pVpFrameBegin sends as the frame too). On the HUD panel (the score: laid-out 2D) and on the
// sight plane (the flight reticle, target markings) the half's NDC unit is twice the frame's in
// height, so the pieces came out twice as tall there as well; halved about their point or center
// they keep their shape, and their place - a direction on the sight plane - stays the game's.
Vr2pAct vr2pViewHalf2D(const u8* p, u32 len, u8 owner = 2) {
    Vr2pAct m;
    if (!s_projKnown || s_xfProj[6] == 0 || !s_vpKnown) return m;
    const float h = 2.f * std::abs(asFloat(s_xfVp[1])), top = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
    // (only the half sent as the frame: vr2pVpFrameBegin - player 2's the bottom half, player 1's
    // the top one, from row 0, in the atlas only)
    // (review: player 1's by vr2pVpFrameBegin's own half test - at least 400 wide, 200-240 lines)
    const float w = 2.f * std::abs(asFloat(s_xfVp[0]));
    // (coop2m stage 1: =p1 too)
    const bool p1Half = vr2pP1AsFrame() && w >= 400.f && h >= 200.f && h <= 240.f && std::abs(top) <= 2.f;
    if (owner == 1 ? !p1Half : (top < h - 8.f || top > h + 16.f)) return m;
    const u32 count = be16(p + 1), cmode = s_bp[0x41];
    const bool sprite = (p[0] & 0xF8) == 0x80 && count == 4 && asFloat(s_xfProj[0]) == 1.f && asFloat(s_xfProj[2]) == 1.f &&
                        std::abs(asFloat(s_xfProj[1])) <= 0.05f && std::abs(asFloat(s_xfProj[3])) <= 0.05f && (cmode & 1) &&
                        !((cmode >> 11) & 1) && ((cmode >> 5) & 7) == 1;
    if (sprite) return m;
    // (the targeting computer's picture - the frame's copy through its palettes, on a quad as large as
    // the visor's opening, about 1.2 x 1.5 - is part of the view, not a 2D piece: halved, its tint and
    // target outlines covered half the visor's height and sat off their targets, in both places)
    if (paletteFrameCopyDraw()) return m;
    float x0, x1, y0, y1;
    if (!drawExtent(p, len, x0, x1, y0, y1)) return m;
    if (y1 - y0 >= 1.6f || x1 - x0 >= 1.9f) return m;
    m.move = true;
    m.a = 0.5f;
    // (review: a target marking's corner pieces close up around the point the game projected; any
    // other piece shrinks about its own center - continuous, so a marker the game moves across the
    // half never jumps; the cost: a piece near the half's edge, the score, sits up to 0.1 NDC further
    // in than "the same distance from the edge" would put it)
    if (s_projected2DWindow && s_projected2DPending == 0) m.b = 0.5f * s_projected2DXY[1];
    else m.b = 0.25f * (y0 + y1);
    return m;
}

// Stage 2: a render-to-texture pass (or a texture copy) of player 2's, by its rectangle in the EFB
// (after the box offset, as viewOwner): inside player 2's half, or inside the frame's picture
// (the 512 columns the display copy takes) while player 2's view is being drawn - after their
// first scene draw (the pre-pass) and before the HUD pass. Such a pass goes to the band with
// everything else of player 2's (Aurora maps it there as it maps their frame), so it never lands
// on player 1's eyes, and its copy reads it there. Anything else (player 1's passes, scratch areas
// beside the picture, the HUD's halos) stays in the picture, as in one-player VR.
bool vr2pRectIsP2(float x, float y, float w, float h) {
    const float right = s_vr2pP2X + s_vr2pP2W + 2.f, bottom = s_vr2pP2Top + s_vr2pP2H + 2.f;
    if (x < s_vr2pP2X - 2.f || x + w > right || y + h > bottom) return false;
    if (y >= s_vr2pP2Top - 2.f) return true;
    return y >= -2.f && s_vr2pFrameScene[2] > 0 && !s_vr2pHudPass;
}
u8 vr2pPassOwner() {
    if (!s_vpKnown) return 0;
    const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
    const s32 offAdj = legacyBoxBias() ? 340 - 342 : 0;
    const float x = asFloat(s_xfVp[3]) - kGameVpBias - 0.5f * w - float(s_boxOffX + offAdj);
    const float y = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h - float(s_boxOffY + offAdj);
    return vr2pRectIsP2(x, y, w, h) ? 2 : 0;
}
// Stage 2: every draw of a routed frame gets its owner. Player 1's scene and HUD: the eyes (owner 1:
// Aurora draws them as one-player VR draws its frame; player 1's half is sent as the frame,
// vr2pVpFrameBegin). Player 2's: their band (owner 2), shaped exactly as stage 1 shapes them for
// the window (view-phase 2D, HUD moves). Draws for both (fades) and unknown ones: twice, the eyes
// then the band. The divider: dropped. Passes: by place (vr2pPassOwner).
Vr2pAct vr2pAtlasAction(const ViewOwner& o, const u8* p, u32 len) {
    Vr2pAct act;
    switch (o.kind) {
    case ViewKind::Divider: act.drop = true; return act;
    case ViewKind::Scene:
    case ViewKind::Hud:
        if (o.owner == 2) {
            act = o.kind == ViewKind::Hud ? vr2pHudMove(2, p, len) : vr2pViewHalf2D(p, len);
            act.owner = 2;
            return act;
        }
        // (stage 3: player 1's HUD the same move, mirrored - from the top half's layout to the
        // frame's, a whole one-player HUD for the panel; the aim reticles and markings by their point,
        // so it lands on the sight plane where the half's camera aims - and their view-phase 2D
        // halved as player 2's)
        act = o.kind == ViewKind::Hud ? vr2pHudMove(1, p, len) : vr2pViewHalf2D(p, len, 1);
        act.owner = 1;
        return act;
    case ViewKind::Pass: act.owner = vr2pPassOwner(); return act;
    case ViewKind::Both:
    case ViewKind::Unknown:
        act.owner = 1;
        act.both = true;
        return act;
    default: return act;
    }
}

// The draw's fate in a routed frame (classified as o).
Vr2pAct vr2pAction(const ViewOwner& o, const u8* p, u32 len) {
    Vr2pAct act;
    if (!vr2pRouting()) return act;
    if (vr2pBandOn()) return vr2pAtlasAction(o, p, len);  // (coop2m stage 2, =1: the atlas's owners; owner 1 = the picture, stereo off)
    // >>> coop2m stage 1, R2_COOP_2M=p1: the mirror of the window test - player 2's draws and the
    // divider not sent; player 1's HUD moved to a full layout (vr2pHudMove(1): the atlas's stage 3
    // rules; the aim reticle and markings by y - 1 through the plain projection, vr2pMoveBegin, as
    // no sight plane is drawn flat), their view-phase 2D halved (vr2pViewHalf2D(.., 1))
    if (coop2mP1()) {
        if (o.kind == ViewKind::Divider || (o.owner == 2 && (o.kind == ViewKind::Scene || o.kind == ViewKind::Hud))) {
            act.drop = true;
            return act;
        }
        if (o.owner == 1 && o.kind == ViewKind::Hud) return vr2pHudMove(1, p, len);
        if (o.owner == 1 && o.kind == ViewKind::Scene) return vr2pViewHalf2D(p, len, 1);
        return act;
    }
    // <<< coop2m stage 1
    if (o.kind == ViewKind::Divider || (o.owner == 1 && (o.kind == ViewKind::Scene || o.kind == ViewKind::Hud))) {
        act.drop = true;
        return act;
    }
    if (o.owner == 2 && o.kind == ViewKind::Hud) return vr2pHudMove(2, p, len);
    if (o.owner == 2 && o.kind == ViewKind::Scene) return vr2pViewHalf2D(p, len);
    return act;
}

// >>> command cross (coop_partner_cross; R2_CROSS_LOG=1) >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>
// Sam, Dec 9 (two-monitor co-op): either player's command cross - the wingman D-pad that pops up
// when a player gives a wingman order - showed in BOTH players' pictures. He likes that, but wants
// the partner's cross told apart: in your own picture your own cross as the game draws it, the
// other player's cross tinted green.
// Whose cross a draw is: hle_HudElementDraw marks every piece the D-pad's two draw functions draw,
// with the player whose D-pad object it is (cmdCrossMark: the caller and the object say so, not the
// position). The panel's halo (a soft glow, drawn as one additive quad that samples a texture the
// game copied from the cross's own pieces once a mission) has no bracket of its own: the copies
// made right after that player's halo build pieces are remembered, and a quad in the HUD panels
// that samples one of them is that player's too.
// Where it lands: in a routed two-picture frame (two monitors, VR two-player's atlas; the window
// tests) each send goes to one player's picture (Vr2pAct: owner 1 / 2, "both" = sent again into
// player 2's). A send of player X's cross into player Y's picture is tinted (green), dropped
// (hidden) or left alone (normal); X's own picture never changes. In a frame that is not routed (the
// game's own split screen, in one window or mirrored) the cross is one draw in the shared picture:
// it is drawn clipped to its own player's half as always and once more, tinted, clipped to the other
// half (hidden: only the first) - a cross wholly in its own half looks exactly as before.
// Only in co-op levels (25-37, the hle's bit) and with two HUD players; versus and one-player play
// get no marks' effect (R2_CROSS_LOG still names them).
// The tint: one more TEV stage after the draw's last, out = last colour x a konst colour (a konst
// register no stage of the draw reads; none free: not tinted, logged), alpha passed through - the
// icons and the alpha stay as drawn; the game's registers are put back after the draw.
// R2_CROSS_TINT=RRGGBB: the tint's colour (default 40FF50).
// R2_CROSS_OFF=1: the hle marks nothing and nothing here runs (the build before this).
bool crossLog() {
    static const bool on = envFlag("R2_CROSS_LOG");
    return on;
}
int crossMode() { return std::clamp(settings::get().coopPartnerCross, 0, 2); }
// (the marks and the halo's copies are followed whatever the setting, so a change in the menu
// applies at once, the halo included - it is built once a mission; R2_CROSS_OFF=1: none of it)
bool crossWanted() {
    static const bool off = envFlag("R2_CROSS_OFF");
    return !off;
}
u32 crossTintColour() {
    static const u32 c = [] {
        const char* e = getenv("R2_CROSS_TINT");
        return e && strlen(e) == 6 ? u32(strtoul(e, nullptr, 16)) & 0xFFFFFFu : 0x40FF50u;
    }();
    return c;
}

// A copy (prepareCopy, texture copies): during a cross's halo build, that player's halo; any other
// copy to the same address takes it off the lists.
void crossCopySeen(u32 dest) {
    if (s_crossBuild) {
        const int pl = (s_crossBuild & 3) - 1;
        u32* h = s_crossHalo[pl];
        if (std::find(h, h + 4, dest) == h + 4) {
            std::copy_backward(h, h + 3, h + 4);
            h[0] = dest;
        }
        s_crossHaloCoop[pl] = s_crossBuild & 8;
        return;
    }
    for (auto& h : s_crossHalo)
        for (u32& d : h)
            if (d == dest) d = 0;
}

// The draw's cross (player 1 / 2, | 8 in a co-op level), or 0. A halo build piece (colour writes
// off, alpha on) starts the build and is no cross draw (nothing of it shows).
u8 crossOfDraw() {
    const u32 cmode = s_bp[0x41];
    const bool build = !((cmode >> 3) & 1) && ((cmode >> 4) & 1);
    if (s_crossPiece) {
        s_crossSeen[(s_crossPiece & 3) - 1] = s_frames + 1;
        if (build) {
            s_crossBuild = s_crossPiece;
            return 0;
        }
        return s_crossPiece;
    }
    if (!s_hudPanelsWindow || s_hudPieceWindow || s_projected2DWindow || build) return 0;
    const u32 tex = (s_bp[0x94] & 0xFFFFFF) << 5;
    if (!tex) return 0;
    // (only while that player's cross is open: a piece of it drawn this frame or the one before -
    // the halo is drawn before the arms. A halo address left from an earlier mission may by now
    // hold another HUD texture, which must not be taken for the halo.)
    for (int pl = 0; pl < 2; pl++)
        if (s_crossSeen[pl] && s_crossSeen[pl] >= s_frames)
            for (const u32 d : s_crossHalo[pl])
                if (d == tex) return u8((pl + 1) | s_crossHaloCoop[pl]);
    return 0;
}

// One frame's crosses, for R2_CROSS_LOG: per player
struct CrossFrameLog {
    u32 draws = 0, halo = 0, tinted = 0, hidden = 0;
    u8 normalIn = 0, tintedIn = 0;  // pictures (bit 0 player 1's, bit 1 player 2's; bit 2 the shared split picture)
    bool coop = false, split = false;
    u32 kinds[7] = {};  // by ViewKind
    float y0 = 1e30f, y1 = -1e30f;
};
CrossFrameLog s_crossLog[2];
bool s_crossLogAny = false;

// What onCommand does with a cross draw: per send, tinted or dropped; in a frame that is not
// routed, the half each send is clipped to and whether a second (tinted) send follows.
struct CrossPlan {
    u8 player = 0;                 // 1, 2 (0: not a cross draw, or nothing to change)
    bool tint1 = false, skip1 = false, tint2 = false, skip2 = false;
    u8 clip1 = 0, clip2 = 0;       // split picture: 1 the top half, 2 the bottom half (0: not clipped)
    bool extra = false;            // split picture: the second, tinted send into the other half
};
CrossPlan crossPlan(const Vr2pAct& act, bool atlasDraw, bool vr2pDraw, const ViewOwner& own, const u8* p, u32 len) {
    CrossPlan plan;
    const u8 c = crossOfDraw();
    if (!c) return plan;
    const u8 pl = c & 3;
    const bool coop = c & 8;
    const bool halo = !s_crossPiece;
    // (the HUD pass: a full-frame viewport)
    const bool hudPass = s_vpKnown && 2.f * std::abs(asFloat(s_xfVp[0])) >= 400.f && 2.f * std::abs(asFloat(s_xfVp[1])) >= 400.f;
    const int mode = crossMode();
    const bool act2 = coop && hudPass && mode != settings::kPartnerCrossNormal;
    const bool hide = mode == settings::kPartnerCrossHidden;
    CrossFrameLog* lg = crossLog() ? &s_crossLog[pl - 1] : nullptr;
    if (lg) {
        s_crossLogAny = true;
        lg->draws++, lg->halo += halo, lg->coop = coop;
        if (vr2pDraw) lg->kinds[std::min<int>(int(own.kind), 6)]++;
        float x0, x1, y0, y1;
        if (s_projKnown && s_xfProj[6] != 0 && drawExtent(p, len, x0, x1, y0, y1)) lg->y0 = std::min(lg->y0, y0), lg->y1 = std::max(lg->y1, y1);
    }
    const auto note = [&](u8 pic, bool tinted, bool skipped) {  // (pic: 1 / 2 a player's picture, 4 the split picture)
        if (!lg) return;
        if (skipped) lg->hidden++;
        else if (tinted) lg->tinted++, lg->tintedIn |= pic;
        else lg->normalIn |= pic;
    };
    plan.player = pl;
    if (atlasDraw && act.owner) {  // two pictures: the first send in act.owner's, "both" again in player 2's
        const bool other1 = act.owner != pl;
        plan.tint1 = act2 && other1 && !hide, plan.skip1 = act2 && other1 && hide;
        note(u8(1u << (act.owner - 1)), plan.tint1, plan.skip1);
        if (act.both) {
            const bool other2 = pl != 2;
            plan.tint2 = act2 && other2 && !hide, plan.skip2 = act2 && other2 && hide;
            note(2, plan.tint2, plan.skip2);
        }
    } else if (vr2pRouting() && !atlasDraw) {  // one player's picture (the window tests)
        if (act.drop) return plan;
        const u8 shown = coop2mP1() ? 1 : 2;
        const bool other = shown != pl;
        plan.tint1 = act2 && other && !hide, plan.skip1 = act2 && other && hide;
        note(shown, plan.tint1, plan.skip1);
    } else if (!vr2pRouting()) {  // the shared split picture
        if (lg) lg->split = true;
        if (act2) {
            plan.clip1 = pl;
            plan.extra = !hide;
            plan.clip2 = pl == 1 ? 2 : 1;
        }
        note(4, false, false);
        if (plan.extra) note(4, true, false);
    }  // (else: a routed frame's draw for neither picture - a pass: left alone)
    return plan;
}

// The tint (see above): one TEV stage more, colour x a free konst colour.
std::vector<u32> s_crossRestore;
bool s_crossNoKonstSaid = false;
bool crossTintBegin() {
    if (s_bpMask != 0xFFFFFF) return false;  // (a game's mask pending: not ours to spend)
    const u32 n = ((s_bp[0x00] >> 10) & 0xF) + 1;
    if (n >= 16) {
        if (!s_crossNoKonstSaid) {
            s_crossNoKonstSaid = true;
            logf("cross", "command cross: a draw with all 16 TEV stages in use - drawn untinted");
        }
        return false;
    }
    bool used[4] = {};
    for (u32 st = 0; st < n; st++) {
        const u32 ksel = s_bp[0xF6 + st / 2] >> ((st & 1) ? 10 : 0);
        const u32 kcsel = (ksel >> 4) & 0x1F, kasel = (ksel >> 9) & 0x1F;
        const u32 cc = s_bp[0xC0 + 2 * st], ac = s_bp[0xC1 + 2 * st];
        bool cKonst = false, aKonst = false;
        for (int b = 0; b < 16; b += 4) cKonst |= ((cc >> b) & 0xF) == 0xE;
        for (int b = 4; b < 16; b += 3) aKonst |= ((ac >> b) & 7) == 6;
        if (cKonst && kcsel >= 0x0C) used[kcsel >= 0x10 ? (kcsel & 3) : kcsel - 0x0C] = true;
        if (aKonst && kasel >= 0x10) used[kasel & 3] = true;
    }
    int k = 3;
    while (k >= 0 && used[k]) k--;
    if (k < 0) {
        if (!s_crossNoKonstSaid) {
            s_crossNoKonstSaid = true;
            logf("cross", "command cross: a draw whose stages read all four konst colours - drawn untinted");
        }
        return false;
    }
    s_crossRestore.clear();
    const auto set = [](u8 reg, u32 v) {
        s_crossRestore.push_back((u32(reg) << 24) | (s_bp[reg] & 0xFFFFFF));
        bpFull((u32(reg) << 24) | (v & 0xFFFFFF));
    };
    const u32 last = n - 1;
    const u32 lc = (s_bp[0xC0 + 2 * last] >> 22) & 3, la = (s_bp[0xC1 + 2 * last] >> 22) & 3;
    set(0x00, (s_bp[0x00] & ~(0xFu << 10)) | (n << 10));
    // colour: d 0, a 0, b the last stage's colour, c konst: last x konst; clamped, into PREV
    set(u8(0xC0 + 2 * n), (0xFu << 12) | ((2 * lc) << 8) | (0xEu << 4) | 0xFu | (1u << 19));
    // alpha: the last stage's, as it is
    set(u8(0xC1 + 2 * n), (7u << 13) | (7u << 10) | (7u << 7) | (la << 4) | (1u << 19));
    const u32 kshift = (n & 1) ? 14 : 4;
    set(u8(0xF6 + n / 2), (s_bp[0xF6 + n / 2] & ~(0x1Fu << kshift)) | ((0x0Cu + u32(k)) << kshift));
    const u32 tshift = (n & 1) ? 12 : 0;  // no texture, the zero colour channel
    set(u8(0x28 + n / 2), (s_bp[0x28 + n / 2] & ~(0x3FFu << tshift)) | ((7u | (7u << 7)) << tshift));
    set(u8(0x10 + n), 0);  // no indirect stage
    const u32 tc = crossTintColour();
    const u32 r = (tc >> 16) & 0xFF, g = (tc >> 8) & 0xFF, b = tc & 0xFF;
    for (int h = 0; h < 2; h++) {
        const u8 reg = u8(0xE0 + 2 * k + h);
        // (put back: the game's konst value as last written as one; never written, a zero konst)
        s_crossRestore.push_back(s_konst[reg - 0xE0] ? (u32(reg) << 24) | (s_konst[reg - 0xE0] & 0xFFFFFF) : (u32(reg) << 24) | 0x800000u);
        bpFull((u32(reg) << 24) | 0x800000u | (h ? (b | (g << 12)) : (r | (0xFFu << 12))));
    }
    return true;
}
void crossTintEnd() {
    for (auto it = s_crossRestore.rbegin(); it != s_crossRestore.rend(); ++it) bpFull(*it);
    s_crossRestore.clear();
}

// Clip the next send to one half of the HUD pass's picture (1 the top, 2 the bottom): the game's
// scissor narrowed to those rows. False: nothing of the half is inside the scissor (skip the send).
bool crossClipBegin(u8 half) {
    if (!s_vpKnown) return false;
    const float h = 2.f * std::abs(asFloat(s_xfVp[1])), top = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
    const s32 mid = s32(std::lround(top + 0.5f * h));
    const s32 r0 = half == 1 ? s32(std::lround(top)) : mid, r1 = half == 1 ? mid - 1 : s32(std::lround(top + h)) - 1;
    const u32 s0 = s_bp[0x20], s1 = s_bp[0x21];
    const s32 tp = std::max(s32(s0 & 0x7FF), r0 + 342), bm = std::min(s32(s1 & 0x7FF), r1 + 342);
    if (tp > bm || tp < 0) return false;
    s_bp[0x20] = (s0 & ~0x7FFu) | u32(tp);
    s_bp[0x21] = (s1 & ~0x7FFu) | u32(bm);
    sendScissor();
    s_bp[0x20] = s0, s_bp[0x21] = s1;
    return true;
}
void crossClipEnd() { sendScissor(); }

// R2_CROSS_LOG: a line for each frame a cross was drawn in - unless it says what the frame before
// said: then counted, and the count given with the next different line.
std::string s_crossLastLine;
u32 s_crossSame = 0;
void crossFrameEnd() {
    if (!s_crossLogAny) {
        if (s_crossSame) logf("cross", "  (the same for %u more frames, to frame %llu)", s_crossSame, (unsigned long long)(s_frames - 1));
        s_crossSame = 0;
        s_crossLastLine.clear();
        return;
    }
    s_crossLogAny = false;
    static const char* const kKind[7] = {"off", "pass", "scene", "hud", "both", "divider", "unknown"};
    std::string line;
    const auto pics = [](u8 m) {
        std::string s;
        if (m & 1) s += "player 1's picture ";
        if (m & 2) s += "player 2's picture ";
        if (m & 4) s += "the split picture ";
        if (!s.empty()) s.pop_back();
        return s.empty() ? std::string("none") : s;
    };
    for (int pl = 0; pl < 2; pl++) {
        CrossFrameLog& l = s_crossLog[pl];
        if (!l.draws) continue;
        char b[512];
        std::string kinds;
        for (int k = 0; k < 7; k++)
            if (l.kinds[k]) kinds += std::string(kinds.empty() ? "" : ", ") + kKind[k] + " " + std::to_string(l.kinds[k]);
        char ys[64] = "y not known";
        if (l.y1 >= l.y0) snprintf(ys, sizeof ys, "y %+.2f..%+.2f", double(l.y0), double(l.y1));
        snprintf(b, sizeof b, "player %d's cross: %u draws (%u halo), %s%s%s, classified [%s]; as drawn in: %s; %s: %s%s%s", pl + 1,
                 l.draws, l.halo, ys, l.coop ? "" : " (NOT a co-op level: left as drawn)", l.split ? " (frame not routed: split picture)" : "",
                 kinds.empty() ? "no classifier" : kinds.c_str(), pics(l.normalIn).c_str(),
                 crossMode() == settings::kPartnerCrossHidden ? "hidden" : "tinted", l.tinted || l.hidden ? "" : "none",
                 l.tinted ? (std::to_string(l.tinted) + " sends in " + pics(l.tintedIn)).c_str() : "",
                 l.hidden ? (" " + std::to_string(l.hidden) + " sends dropped").c_str() : "");
        line += std::string(line.empty() ? "" : " | ") + b;
        l = CrossFrameLog{};
    }
    if (line == s_crossLastLine) {
        s_crossSame++;
        return;
    }
    if (s_crossSame) logf("cross", "  (the same for %u more frames, to frame %llu)", s_crossSame, (unsigned long long)(s_frames - 1));
    s_crossSame = 0;
    s_crossLastLine = line;
    logf("cross", "frame %llu (setting %s): %s", (unsigned long long)s_frames,
         crossMode() == settings::kPartnerCrossGreen ? "green" : crossMode() == settings::kPartnerCrossHidden ? "hidden" : "normal",
         line.c_str());
}
// <<< command cross

// Player 2's half as the frame (viewport: sendViewport, sendProjection). In a routed frame a viewport
// at least 400 wide, 200-240 lines tall and starting below its own height (the bottom half, by the
// game's own rows: not moved there by a box offset) is sent as rows 0 .. its bottom; the game's
// values stay in s_xfVp (the classifier reads them): Begin puts the frame's in for the send, End
// puts the game's back.
// Stage 2: player 1's half (the top one, from row 0) is sent as the same frame, rows 0 .. player
// 2's bottom: stereo then splits a one-player-shaped picture into the eyes (the eyes' frustums
// replace the half's projection; 2D on the VR layers is placed by its NDC, whatever the viewport).
bool vr2pVpFrameBegin(u32 (&saved)[2]) {
    if (!vr2pRemap() || !s_vpKnown || !vr2pRouting()) return false;
    const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
    if (w < 400.f || h < 200.f || h > 240.f) return false;
    const float top = asFloat(s_xfVp[4]) - kGameVpBias - 0.5f * h;
    float rows = top + h;
    if (vr2pP1AsFrame() && std::abs(top) <= 2.f) rows = s_vr2pP2Top + s_vr2pP2H;  // (player 1's half; coop2m stage 1: =p1 too)
    else if (coop2mP1()) return false;  // (coop2m stage 1, =p1: player 2's half stays the game's - its draws are not sent)
    else if (top < h - 8.f || top > h + 16.f) return false;
    saved[0] = s_xfVp[1], saved[1] = s_xfVp[4];
    s_xfVp[1] = asBits(std::copysign(0.5f * rows, asFloat(saved[0])));
    s_xfVp[4] = asBits(kGameVpBias + 0.5f * rows);
    return true;
}
void vr2pVpFrameEnd(const u32 (&saved)[2]) { s_xfVp[1] = saved[0], s_xfVp[4] = saved[1]; }
// coop2m: a scissor that is only part of a player's half is stretched with the half. With the targeting
// computer open the game clips the aim reticle to the visor's opening (Ison Corridor, player 1: rows
// 47-181 of the half, player 2: 273-407); sent as it was, it lay over the stretched picture's upper
// half and the reticle (frame row ~225) was clipped away for both players. Returns the half's first row
// (0 / P2Top), or -1 for anything else: the viewport has to be a half, so small passes are left alone.
s32 coop2mPartScissor(u32 top, u32 bottom) {
    if (!coop2mBoth() || !s_vpKnown || !vr2pRouting()) return -1;
    const float vpW = 2.f * std::abs(asFloat(s_xfVp[0])), vpH = 2.f * std::abs(asFloat(s_xfVp[1]));
    if (vpW < 400.f || vpH < 200.f || vpH > 240.f) return -1;
    const s32 first = s32(top) - 342, last = s32(bottom) - 342;
    if (last < first || last - first + 1 >= 200) return -1;  // (a whole half: the rules below)
    const s32 half = first >= s32(s_vr2pP2Top) ? s32(s_vr2pP2Top) : 0;
    return first >= half && last < half + s32(vpH) ? half : -1;
}
// A row of a player's half as a row of the whole frame it is drawn as.
s32 coop2mHalfRow(s32 row) {
    return s32(std::lround(float(row) * float(s_vr2pP2Top + s_vr2pP2H) / float(s_vr2pP2H)));
}
// The scissor's rows (the registers' values: EFB row + 342), as vr2pVpFrameBegin: player 2's half from row 0.
u32 vr2pScissorTop(u32 top, u32 bottom) {
    if (!vr2pRemap() || !vr2pRouting() || coop2mP1()) return top;  // (coop2m stage 1, =p1: player 2's half stays the game's)
    const s32 h = s32(bottom) - s32(top) + 1, efbTop = s32(top) - 342;
    if (const s32 half = coop2mPartScissor(top, bottom); half >= 0) return u32(342 + coop2mHalfRow(efbTop - half));
    if (h < 200 || h > 240 || efbTop < h - 8 || efbTop > h + 16) return top;
    return 342;
}
// ...and its last row (stage 2: player 1's half, from row 0, reaches the frame's bottom)
u32 vr2pScissorBottom(u32 top, u32 bottom) {
    if (!vr2pP1AsFrame() || !vr2pRouting()) return bottom;  // (coop2m stage 1: =p1 too)
    const s32 h = s32(bottom) - s32(top) + 1, efbTop = s32(top) - 342;
    if (const s32 half = coop2mPartScissor(top, bottom); half >= 0)
        return u32(342 + coop2mHalfRow(s32(bottom) - 342 - half + 1) - 1);  // (the last row, inclusive)
    if (h < 200 || h > 240 || std::abs(efbTop) > 2) return bottom;
    return u32(342 + s32(s_vr2pP2Top + s_vr2pP2H) - 1);
}
// A texture copy's source in a routed frame: player 2's half (EFB, 400 wide or more) becomes the
// frame's rows 0 .. its bottom. Returns true when mapped.
bool vr2pCopySource(u32 w, u32& top, u32& h) {
    if (!vr2pRemap() || !vr2pRouting() || w < 400 || h < 200 || h > 240) return false;
    if (vr2pP1AsFrame() && top <= 2) {  // (stage 2: player 1's half is the same frame, in the eyes; coop2m stage 1: =p1, the window)
        h = u32(s_vr2pP2Top + s_vr2pP2H);
        top = 0;
        s_vr2pStats.copies++;
        return true;
    }
    if (coop2mP1()) return false;  // (coop2m stage 1, =p1: a copy of player 2's half is not made at all: coop2mSkipCopy)
    if (top + 8 < h || top > h + 16) return false;
    h += top;
    top = 0;
    s_vr2pStats.copies++;
    return true;
}
// >>> coop2m stage 1, R2_COOP_2M=p1: a texture copy of player 2's half in a routed frame is not
// made. Player 2's view is drawn after player 1's, and its pre-pass copy (512x224 from row 226,
// WITH clear: co-op frame 8388) would clear rows 226-450, which hold the lower half of player 1's
// picture by then. (In that frame the copy's clear is of alpha only - colour writes are off, the
// pre-pass keeps the glow mask in alpha - so the picture's colours would survive; not made, the
// EFB under player 1's picture stays as one-player play leaves it.) In frame 8388 nothing else
// reads that texture: after the copy only player 2's glow passes and two of player 2's scene draws
// sample it, and the next frame's player 1 pre-pass copy replaces it before any read. (Player 2's
// small passes, under 400 wide, are sent as they are, as the window test sends player 1's. In
// frame 8388 they cannot change player 1's picture: the 4x4 scratch is right of the 512 columns,
// and the 128x56 glow passes at the top left, drawn there after player 1's scene in split screen
// as well, write alpha only.)
bool coop2mSkipCopy() {
    if (!coop2mP1() || !vr2pRouting()) return false;
    const u32 tl = s_bp[0x49], wh = s_bp[0x4A];
    const u32 top = (tl >> 10) & 0x3FF, w = (wh & 0x3FF) + 1, h = ((wh >> 10) & 0x3FF) + 1;
    if (w < 400 || h < 200 || h > 240 || top + 8 < h || top > h + 16) return false;
    s_coop2m.otherCopies++;
    if (s_dump) fprintf(s_dump, "  NOT SENT: copy of player 2's half (rows %u-%u%s): coop2m, player 1 alone\n", top, top + h,
                        (s_bp[0x52] >> 11) & 1 ? ", with clear" : "");
    return true;
}
// <<< coop2m stage 1
// An EFB peek in player 2's half of a routed frame: the same place in the frame. Returns the
// owner whose frame it now is (0: not mapped). Stage 2: player 1's half (rows 0 .. its height) is
// mapped onto the same frame (the eyes', as one-player VR peeks it); player 2's is read from
// their band (Aurora: AURORA_READBACK_PEEK_Z_OWNER2).
u8 vr2pPeekMap(u32& x, u32& y) {
    (void)x;
    if (!vr2pRemap() || !(vr2pRouting() || s_vr2pRoutedLast)) return 0;
    const float top = s_vr2pP2Top, h = s_vr2pP2H;
    if (!(h >= 200.f)) return 0;
    if (vr2pP1AsFrame() && float(y) < h) {  // (coop2m stage 1: =p1 too, from the window's frame)
        y = u32(std::clamp(float(y) * (top + h) / h, 0.f, top + h - 1.f));
        s_vr2pStats.peeks++;
        return 1;
    }
    if (coop2mP1()) return 0;  // (coop2m stage 1, =p1: player 2's peeks read where the game asks; their glows are not drawn)
    if (!(float(y) >= top && float(y) < top + h)) return 0;
    y = u32(std::clamp((float(y) - top) * (top + h) / h, 0.f, top + h - 1.f));
    s_vr2pStats.peeks++;
    return 2;
}

// Stage 2: the owner Aurora places what follows by (GX_AURORA_SET_VIEW_OWNER), sent when it changes;
// with owner 2, player 2's frame as the bridge sends it (their half's columns, rows 0 .. its bottom:
// vr2pVpFrameBegin), which Aurora fits to the band. Back to 0 before a display copy and at the
// frame's end, so nothing out of a routed frame is ever placed in the band.
u8 s_vr2pOwnerSent = 0;
bool s_vr2pOwner2Frame = false;  // (coop2m-6: this frame sent owner 2 at least once; vr2pFrameEnd clears it)
void vr2pSendOwner(u8 owner) {
    if (owner == s_vr2pOwnerSent || !vr2pBandOn()) return;  // (coop2m stage 2: =1 too)
    s_vr2pOwnerSent = owner;
    if (owner == 2) s_vr2pOwner2Frame = true;
    s_vr2pStats.ownerSwitches++;
    const float x = s_vr2pP2X, w = s_vr2pP2W, rows = s_vr2pP2Top + s_vr2pP2H;
    aur(GX_AURORA_SET_VIEW_OWNER);
    fifo::write_u8(owner);
    fifo::write_f32(x), fifo::write_f32(0.f), fifo::write_f32(w), fifo::write_f32(rows);
    if (s_dump) fprintf(s_dump, "  SENT view owner %u (player 2's frame x %g-%g y 0-%g)\n", unsigned(owner), x, x + w, rows);
}
// >>> coop2m-6, review B1: player 2's band in a frame where player 2 respawns (R2_COOP_2M_RESPAWN=1).
// Such a frame is routed but nothing in it is sent with owner 2, so Aurora's band is not drawn and
// not copied, and patch 0157 then mirrors the main picture - player 1's view - to the second
// window for those 5-9 frames. Sending owner 2 and at once owner 0 just before the display copy
// makes Aurora clear player 2's frame in the band to black (patch 0152: the frame's first owner-2
// command clears it, note_band_drawn) and mark the band drawn, so the display copy copies the band
// and the second window shows black instead of the other player's view. Only in the frame the
// end-of-frame rule (vr2pFrameEnd, "kept in two-view play") is about to hold: routed, not cut,
// two views, the first half at player 1's place, no bottom half and no scene draw of player 2's
// so far. The frame rectangle sent with owner 2 is last frame's, still player 2's.
void coop2mLoneBand() {
    if (!s_coop2mLoneOk || s_vr2pOwner2Frame || s_vr2pFrameOff || !vr2pRouting()) return;
    const u32 views = s_vr2pMarksFrame ? u32(__builtin_popcount(s_vr2pSeen)) : 0;
    if (views != 2 || s_vr2pBottomSeen || s_vr2pFrameScene[2] != 0 || !s_vr2pHalfKnown || std::abs(s_vr2pHalfY) > 2.f) return;
    vr2pSendOwner(2);
    vr2pSendOwner(0);
    s_coop2m.loneBlack++;
    static int said = 0;
    if (said < 6 && ++said)
        logf("coop2m", "frame %llu: player 2's half not drawn before the display copy - their band cleared to black (not player "
             "1's view on the second window)%s", (unsigned long long)s_frames, said == 6 ? " (last report)" : "");
    if (s_dump) fprintf(s_dump, "  (coop2m-6: player 2's band cleared to black: their half was not drawn in this frame)\n");
}
// <<< coop2m-6
// Stage 2: player 2's band as last sent to Aurora (vr2pWindowPixels, the main thread); a frame dump's
// picture of a routed frame cuts the window's picture from it (savePicture)
std::atomic<u32> s_vr2pBandW{0}, s_vr2pBandH{0};
bool vr2pPictureBand(u32& w, u32& h) {
    if (!vr2pBandOn() || !vr2pRouting()) return false;  // (coop2m stage 2: =1 too)
    AuroraGetViewBand(&w, &h);  // (as Aurora sized this frame's target: held to the device's limit)
    return w && h;
}
// Stage 2: a texture copy's owner in a routed frame (prepareCopy, before its source is sent): player
// 2's half (taken as their frame) or a pass of theirs (vr2pRectIsP2) is copied from the band.
void vr2pCopyOwner(u32 left, u32 top, u32 w, u32 h) {
    // (coop2m-5: a copy of an off-screen pass taller than any picture - Ison's 512x512 - is taken
    // from the picture's EFB where the pass was drawn, owner 0, its source rows the game's: neither
    // vr2pCopySource nor coop2mSkipCopy touch a copy over 240 lines)
    if (vr2pTallPassOn() && vr2pArmed() && w >= 400 && float(h) >= kVr2pTallPassRows) [[unlikely]] {
        s_vr2p.tallCopies++;
        if (s_dump) fprintf(s_dump, "  (vr2p: a copy of an off-screen pass, rows %u-%u, columns %u-%u: from the picture, owner 0)\n", top,
                            top + h, left, left + w);
    }
    if (!vr2pBandOn()) return;  // (coop2m stage 2: =1 too)
    u8 owner = 0;
    if (vr2pRouting()) {
        const bool half = w >= 400 && h >= 200 && h <= 240;
        const bool p2Half = half && top + 8 >= h && top <= h + 16;
        owner = (half && top <= 2) ? 0 : (p2Half || vr2pRectIsP2(float(left), float(top), float(w), float(h))) ? 2 : 0;
    }
    if (owner == 2) s_vr2pStats.copies2++;
    vr2pSendOwner(owner);
}

// the bridge's frame end (endFrame): the frame's announcement counted; every 30 s the line
void vr2pFrameEnd() {
    vr2pSendOwner(0);  // (stage 2)
    s_vr2pHudPass = false;
    const u32 marks = s_vr2pMarksFrame;
    const u32 views = marks ? u32(__builtin_popcount(s_vr2pSeen)) : 0;
    const bool routed = vr2pRouting();  // (this frame's, before the announcement is cleared)
    if (vr2pAtlas()) {
        // stage 4: the frame's final layers in the log; the co-op session: set by any two-view frame
        // (the ship select's too), ended by 10 s of one-player play (one view, the world drawn, the
        // HUD's panels on, no cinematic) - a one-player mission after co-op is then as without the
        // mode; until then its cinematics are on the screen
        if (routed) s_vr2pLastRouted = s_frames;
        vr2pLayersLog();
        static u32 solo = 0;
        if (marks && vr2pArmed()) s_vr2pCoop = true, solo = 0;
        else if (marks && views == 1 && s_vrSceneDraws >= 200 && s_vrGame.hudPanels && !s_vrGame.cinematic && s_vr2pCoop && ++solo >= 600) {
            s_vr2pCoop = false, solo = 0;
            logf("vr2p", "atlas: 10 s of one-player play at frame %llu: the co-op session is over (cinematics as one-player VR's again)",
                 (unsigned long long)s_frames);
        }
    }
    s_vr2p.frames++;
    s_vr2p.announced[std::min<u32>(views, 3)]++;
    if (vr2pArmed() && marks) s_vr2p.armedFrames++;
    // a frame with no markers is not a two-view frame: the next draws are not classified until
    // the next announcement
    if (!marks) s_vr2pCount = s_vr2pSeen = 0;
    s_vr2pMarksFrame = 0;
    const bool halfAtTop = s_vr2pHalfKnown && std::abs(s_vr2pHalfY) <= 2.f;  // (coop2m-6: a first half, at player 1's place)
    s_vr2pHalfKnown = false;
    if (vr2pRemap()) {
        // stage 1: route the next frame if this one was co-op play's split screen (vr2pRouting)
        s_vr2pRoutedLast = routed;
        if (routed) s_vr2pStats.routedFrames++;
        bool play = views == 2 && s_vr2pFrameScene[1] >= 200 && s_vr2pFrameScene[2] >= 200 && s_vr2pBottomSeen;
        // >>> coop2m stage 4 (=1): the 200 scene draws decide only the way into two-view play (they keep the
        // ship select - its bottom half moved there by a box offset - and the menus out). Once in, a half
        // with fewer (player 1 or 2 dead or respawning, a view looking at empty sky) keeps it, as long as
        // two views are announced and player 2's half is the bottom one by its own viewport: no split
        // screen flashes on both displays while a player is down
        // (coop2m-6, review B2: a cut frame whose first half looked like player 2's never holds the latch;
        // s_coop2mP1Missing is only ever set with R2_COOP_2M_RESPAWN=1)
        if (coop2mBoth() && !play && s_vr2pPlay && views == 2 && s_vr2pBottomSeen && !(s_coop2mP1Missing && s_vr2pFrameOff)) [[unlikely]] {
            play = true;
            s_coop2m.held++;
        }
        // <<< coop2m stage 4
        // >>> coop2m-6: player 2's half not drawn at all while they respawn (player 1's is there, at the
        // top; the frame was routed by it): the latch holds, for at most kCoop2mLoneFrames frames in a row.
        // (Player 1's half missing is held by stage 4's rule above, now that the classifier knows the
        // bottom half for player 2's.)
        bool lone = s_coop2mP1Missing && !s_vr2pFrameOff;  // (review B2: a cut frame is not a respawn frame)
        if (s_coop2mLoneOk && !play && s_vr2pPlay && views == 2 && !s_vr2pBottomSeen && s_vr2pFrameScene[2] == 0 && halfAtTop &&
            !s_vr2pFrameOff) [[unlikely]] {
            play = lone = true;
            s_coop2m.loneP2++;
            static int said = 0;
            if (said < 6 && ++said)
                logf("coop2m", "frame %llu: player 1's half only (scene draws %u / 0), player 2's is not drawn - a respawn: kept in "
                     "two-view play (frame %u of at most %u in a row)%s", (unsigned long long)s_frames, s_vr2pFrameScene[1],
                     s_coop2mLoneRun + 1, kCoop2mLoneFrames, said == 6 ? " (last report)" : "");
        }
        if (marks) s_coop2mLoneRun = lone ? s_coop2mLoneRun + 1 : 0;
        // <<< coop2m-6
        if (play != s_vr2pPlay && coop2mFlat()) [[unlikely]] {  // (coop2m stage 1: its own words; the latch drives the shape flag only)
            static int logs = 0;
            if (logs < 40 && ++logs)
                logf("coop2m", "%s at frame %llu (scene draws %u / %u, player 2's half %s)%s",
                     play ? (coop2mBoth() ? "two-view play: each player's camera takes their own picture's shape from the next camera "
                                            "update (player 1 the picture, player 2 the band); frames routed from the first one it shapes"
                             : coop2mP1() ? "co-op play: player 1's camera takes the window's shape from the next camera update; "
                                            "frames routed from the first one it shapes"
                                          : "co-op play: player 2's camera takes the window's shape from the next camera update; "
                                            "frames routed from the first one it shapes")
                          : "not co-op play's split screen: the cameras the game's own from the next camera update",
                     (unsigned long long)s_frames, s_vr2pFrameScene[1], s_vr2pFrameScene[2],
                     s_vr2pBottomSeen ? "the bottom half" : "not seen at the bottom", logs == 40 ? " (last report)" : "");
        }
        if (play != s_vr2pPlay) {
            s_vr2pStats.transitions++;
            static int logs = 0;
            if (!coop2mFlat() && logs < 40 && ++logs)  // (coop2m stage 1: its own line, above)
                logf("vr2p", "%s: %s at frame %llu (scene draws %u / %u, player 2's half %s)%s", vr2pAtlas() ? "atlas" : "window",
                     play ? (vr2pAtlas() ? "co-op play: player 1 in the eyes, player 2 in the band (the window) from the next frame"
                                         : "co-op play: player 2's view fills the window from the next frame")
                          : "not co-op play's split screen: frames drawn as the game draws them",
                     (unsigned long long)s_frames, s_vr2pFrameScene[1], s_vr2pFrameScene[2],
                     s_vr2pBottomSeen ? "the bottom half" : "not seen at the bottom", logs == 40 ? " (last report)" : "");
            s_vr2pPlay = play;
        }
        {
            // (player 2's camera takes the window's shape only while frames are routed; stage 2: also
            // only while the eyes are drawn and the layers are in play)
            // (stage 4: the window's shape while the last frame whose cameras ran showed co-op play's
            // split layout, with the eyes drawn and no cinematic. A frame without camera updates (the
            // pause screen) leaves it as it was, so the first frame after a pause is shaped - and
            // routed - at once. The frame routes by its own marker, so the shape and the routing
            // always agree; the layers' choice no longer holds it back: vr2pFrameDecide sets play.
            // A frame cut at its first picture draw - the pause screen's first frame, if the cameras
            // still ran in it - leaves it as it was too.)
            bool pub = s_vr2pPlay && !vr2pAtlas();
            // (coop2m stage 1: stage 4's rule, flat - only frames whose cameras ran and that were not cut
            // update it; a pause keeps it, so the first frame after one is shaped and routed at once)
            if (coop2mFlat()) pub = marks && !s_vr2pFrameOff ? s_vr2pPlay : s_vr2pPub.load(std::memory_order_relaxed);  // (stage 2: =1 too)
            if (vr2pAtlas())
                pub = marks && !s_vr2pFrameOff ? s_vr2pPlay && s_vrStereo && vr2pLayersFree() && !s_vrGame.cinematic && s_vrGame.hudPanels
                            : s_vr2pPub.load(std::memory_order_relaxed);
            if (pub != s_vr2pPub.load(std::memory_order_relaxed)) s_vr2pPub.store(pub, std::memory_order_relaxed);
        }
    }
    s_vr2pFrameScene[0] = s_vr2pFrameScene[1] = s_vr2pFrameScene[2] = 0;
    s_vr2pBottomSeen = false;
    // (coop2m-6: the next frame's rule - two monitors, play latched, the run not used up)
    s_coop2mP1Missing = false;
    s_vr2pOwner2Frame = false;
    s_coop2mLoneOk = coop2mRespawnOn() && coop2mBoth() && s_vr2pPlay && s_coop2mLoneRun < kCoop2mLoneFrames;
    s_vr2pShapedMarks = 0;  // (stage 4)
    s_vr2pFrameDecided = s_vr2pFrameOff = false;
    const u64 now = tbNow();
    if (!s_vr2pWindowTb) s_vr2pWindowTb = now;
    if (now - s_vr2pWindowTb < 30 * kTbClock) return;
    const Vr2pCounts& k = s_vr2p;
    const double a = k.armedFrames ? double(k.armedFrames) : 1.0;
    logf("vr2p", "%llu frames: views announced 2 in %llu, 1 in %llu, 0 in %llu, 3+ in %llu (other cameras %llu); two-view frames %llu, "
         "per frame: scene p1 %.0f p2 %.0f, HUD p1 %.1f p2 %.1f both %.1f, passes %.0f, divider %.1f; unknown %llu draws in all; "
         "draws outside two-view frames %llu",
         (unsigned long long)k.frames, (unsigned long long)k.announced[2], (unsigned long long)k.announced[1],
         (unsigned long long)k.announced[0], (unsigned long long)k.announced[3], (unsigned long long)s_vr2pOtherCams,
         (unsigned long long)k.armedFrames, double(k.scene[1]) / a, double(k.scene[2]) / a, double(k.hud[1]) / a,
         double(k.hud[2]) / a, double(k.both + k.hud[0]) / a, double(k.pass) / a, double(k.divider) / a,
         (unsigned long long)k.unknown, (unsigned long long)k.off);
    if (k.tall) [[unlikely]]  // (coop2m-5)
        logf("vr2p", "off-screen passes taller than any picture (viewport 400+ wide, %g+ lines, perspective): %llu draws, %llu copies "
             "of them, %.1f draws per two-view frame - drawn as the game draws them (owner 0), never a frame's first picture draw",
             double(kVr2pTallPassRows), (unsigned long long)k.tall, (unsigned long long)k.tallCopies, double(k.tall) / a);
    if (vr2pAtlas()) {
        const Vr2pStats& r = s_vr2pStats;
        const double rf = r.routedFrames ? double(r.routedFrames) : 1.0;
        logf("vr2p", "atlas: %llu of %llu frames routed (eyes %s, layers %s), per routed frame: draws for the eyes %.0f, for the band %.0f, "
             "for neither (the picture: passes) %.0f, drawn twice (both, unknown) %.1f, dropped (divider) %.1f, HUD draws moved %.1f, "
             "passes in the band %.1f, copies %.1f of them from the band %.1f, owner switches %.1f; %llu peeks mapped; %llu switches "
             "into or out of play",
             (unsigned long long)r.routedFrames, (unsigned long long)k.frames, s_vrStereo ? "drawn" : "NOT drawn",
             !vr::layers().on ? "off" : s_vrModeSent == 1 ? "play" : s_vrModeSent == 2 ? "screen" : "none", double(r.owned[1]) / rf,
             double(r.owned[2]) / rf, double(r.owned[0]) / rf, double(r.twice) / rf, double(r.dropped) / rf, double(r.moved) / rf,
             double(r.passes2) / rf, double(r.copies) / rf, double(r.copies2) / rf, double(r.ownerSwitches) / rf,
             (unsigned long long)r.peeks, (unsigned long long)r.transitions);
        s_vr2pStats = {};
        const Vr2pTurns& t = s_vr2pTurns;
        logf("vr2p", "atlas: co-op session %s; frames set to play at their first picture draw %llu, to the screen %llu (co-op, not "
             "routed); frames whose first picture draw was not player 1's half %llu; player 2's camera shaped %s",
             s_vr2pCoop ? "yes" : "no", (unsigned long long)t.toPlay, (unsigned long long)t.toScreen, (unsigned long long)t.cut,
             s_vr2pPub.load(std::memory_order_relaxed) ? "now" : "not now");
        s_vr2pTurns = {};
    }
    // >>> coop2m stage 2, =1: its own 30 s line (the atlas's counts, without eyes or layers)
    if (coop2mBoth()) {
        const Vr2pStats& r = s_vr2pStats;
        const double rf = r.routedFrames ? double(r.routedFrames) : 1.0;
        u32 bw = 0, bh = 0;
        AuroraGetViewBand(&bw, &bh);
        logf("coop2m", "both players: %llu of %llu frames routed, per routed frame: draws for the picture (player 1) %.0f, for the band "
             "(player 2) %.0f, for neither (passes in the picture) %.0f, drawn twice (both, unknown) %.1f, dropped (divider) %.1f, HUD "
             "draws moved %.1f, passes in the band %.1f, copies %.1f of them from the band %.1f, owner switches %.1f; %llu peeks mapped; "
             "%llu switches into or out of play; frames whose first picture draw was not player 1's half %llu; frames kept in play with a "
             "half under 200 scene draws %llu; respawn frames (R2_COOP_2M_RESPAWN %s): routed without player 1's half %llu, kept in "
             "play without player 2's %llu (band black %llu); the cameras shaped %s; band %ux%u%s",
             (unsigned long long)r.routedFrames, (unsigned long long)k.frames, double(r.owned[1]) / rf, double(r.owned[2]) / rf,
             double(r.owned[0]) / rf, double(r.twice) / rf, double(r.dropped) / rf, double(r.moved) / rf, double(r.passes2) / rf,
             double(r.copies) / rf, double(r.copies2) / rf, double(r.ownerSwitches) / rf, (unsigned long long)r.peeks,
             (unsigned long long)r.transitions, (unsigned long long)s_coop2m.cut, (unsigned long long)s_coop2m.held,
             coop2mRespawnOn() ? "on" : "off", (unsigned long long)s_coop2m.loneP1, (unsigned long long)s_coop2m.loneP2, (unsigned long long)s_coop2m.loneBlack,
             s_vr2pPub.load(std::memory_order_relaxed) ? "now" : "not now", bw, bh,
             vr2pBandAspect() > 0.f ? "" : " (resting: no second display)");
        s_vr2pStats = {};
        s_coop2m = {};
    } else
    // <<< coop2m stage 2
    // >>> coop2m stage 1: its own 30 s line in place of the window test's
    if (coop2mAlone()) {
        const Vr2pStats& r = s_vr2pStats;
        const double rf = r.routedFrames ? double(r.routedFrames) : 1.0;
        const int me = coop2mAlone();
        logf("coop2m", "player %d alone: %llu of %llu frames routed, per routed frame: %.0f draws dropped (player %d's, the divider), "
             "%.1f HUD draws moved, %.1f copies of player %d's half taken as the frame, %.1f copies of player 2's half not made; "
             "%llu peeks mapped; %llu switches into or out of play; frames whose first picture draw was not player 1's half %llu; "
             "player %d's camera shaped %s",
             me, (unsigned long long)r.routedFrames, (unsigned long long)k.frames, double(r.dropped) / rf, 3 - me, double(r.moved) / rf,
             double(r.copies) / rf, me, double(s_coop2m.otherCopies) / rf, (unsigned long long)r.peeks, (unsigned long long)r.transitions,
             (unsigned long long)s_coop2m.cut, me, s_vr2pPub.load(std::memory_order_relaxed) ? "now" : "not now");
        s_vr2pStats = {};
        s_coop2m = {};
    } else
    // <<< coop2m stage 1
    if (vr2pWindow()) {
        const Vr2pStats& r = s_vr2pStats;
        const double rf = r.routedFrames ? double(r.routedFrames) : 1.0;
        logf("vr2p", "window: %llu of %llu frames routed (player 2 alone), per routed frame: %.0f draws dropped, %.1f HUD draws moved, "
             "%.1f copies of player 2's half taken from the frame; %llu peeks mapped; %llu switches into or out of play",
             (unsigned long long)r.routedFrames, (unsigned long long)k.frames, double(r.dropped) / rf, double(r.moved) / rf,
             double(r.copies) / rf, (unsigned long long)r.peeks, (unsigned long long)r.transitions);
        s_vr2pStats = {};
    }
    s_vr2p = {};
    s_vr2pOtherCams = 0;
    s_vr2pUnknownLogged = 0;
    s_vr2pWindowTb = now;
}

// Rebel Strike's on-foot binoculars and targeting computer: the scene's silhouettes go into the
// EFB's alpha, the whole frame is copied (A8, 512 wide) and read back as C8 through palettes by
// a 2D quad (identity projection) whose texture coordinates are its own screen positions: the
// orange screen over the eyepieces, at corners the game projected with its widened camera.
// Aurora's 4:3 layout for 2D squeezed it toward the middle (a narrower orange rectangle than
// the eyepieces, the scene untinted at their outer sides, gx_frame_16256 draw #1867). A 2D draw
// that reads a frame-sized copy through a palette is part of the picture: screen space.
bool paletteFrameCopyDraw() {
    if ((s_bp[0x00] & 0xF) == 0) return false;  // no texture coordinates: nothing sampled
    const u32 stages = ((s_bp[0x00] >> 10) & 0xF) + 1;
    for (u32 s = 0; s < stages; s++) {
        const u32 order = s_bp[0x28 + s / 2] >> (12 * (s & 1));
        if (!((order >> 6) & 1)) continue;  // stage samples no texture
        const u32 base = texRegBase(order & 7);
        if (!isPalette((s_bp[base + 0x08] >> 20) & 0xF)) continue;
        const auto it = s_copyDests.find((s_bp[base + 0x14] & 0x1FFFFF) << 5);
        if (it != s_copyDests.end() && it->second.w >= 400) return true;  // the frame (512/640), not a pass
    }
    return false;
}

// The same quad colours the targets: it reads that copy through palette BF0 at texture
// coordinates +0.002 and -0.002 (texture matrices 0078 / 0084, the highlight) and through BE0
// unshifted (the fill over it), so the highlight shows where a shifted target is not covered by
// the fill. On the console 0.002 is one texel of the 512-wide copy: a thin rim. At the render
// resolution the copy keeps the frame's detail and 0.002 is still the same share of the screen
// (8 pixels at 4K): a sharp yellow copy of each target beside it (playtest, gx_frame_11566,
// gx_frame_56436 draw #1901). For this draw the shift is made a pixel or two of the copy as
// rendered (AuroraGetCopyScale): the rim hugs each target at full resolution. Palettes and fill
// are the game's. R2_TC_GAME_HIGHLIGHT=1: the game's shift (the old look).
struct TcMtxRestore {
    u32 addr;
    u32 w[8];
    u32 sent[8];  // (what was sent in their place: vrTargetingDraw starts from these)
};
std::vector<TcMtxRestore> s_tcMtxRestore;

void xfLoad(u32 addr, const u32* w, u32 n) {
    fifo::write_u8(0x10);
    fifo::write_u32(((n - 1) << 16) | addr);
    for (u32 i = 0; i < n; i++) fifo::write_u32(w[i]);
}

bool targetingOutlineBegin() {
    static const bool gameHighlight = envFlag("R2_TC_GAME_HIGHLIGHT");
    if (gameHighlight || !s_projKnown || s_xfProj[6] == 0 || (s_bp[0x00] & 0xF) == 0) return false;
    const u32 stages = ((s_bp[0x00] >> 10) & 0xF) + 1;
    // the frame copy read as C8 through two palettes
    u32 addr = 0, tlut = 0, img = 0;
    bool two = false;
    for (u32 s = 0; s < stages && !two; s++) {
        const u32 order = s_bp[0x28 + s / 2] >> (12 * (s & 1));
        if (!((order >> 6) & 1)) continue;
        const u32 base = texRegBase(order & 7);
        if (((s_bp[base + 0x08] >> 20) & 0xF) != 9) continue;  // C8
        const u32 a = (s_bp[base + 0x14] & 0x1FFFFF) << 5, t = s_bp[base + 0x18] & 0x3FF;
        if (addr == 0) {
            const auto it = s_copyDests.find(a);
            if (it == s_copyDests.end() || it->second.w < 400) continue;
            addr = a, tlut = t, img = s_bp[base + 0x08];
        } else if (a == addr && t != tlut) {
            two = true;
        }
    }
    if (!two) return false;
    float sx = 0.f, sy = 0.f;
    AuroraGetCopyScale(&sx, &sy);
    if (sx <= 0.f || sy <= 0.f) return false;
    // (coop2m: the copy of a player's half holds the whole frame's rows, Aurora patch 0161)
    const u32 imgH = ((img >> 10) & 0x3FF) + 1;
    const float rows = coop2mBoth() && vr2pRouting() && imgH >= 200 && imgH <= 240 ? 2.f : 1.f;
    const float texW = float((img & 0x3FF) + 1) * sx, texH = float(imgH) * rows * sy;
    const float px = float(std::max(1L, std::lround(sy / 2.f)));  // 2 pixels at 1440p and 4K
    // the matrices of the stages reading it, where they only shift it by under two texels
    for (u32 s = 0; s < stages; s++) {
        const u32 order = s_bp[0x28 + s / 2] >> (12 * (s & 1));
        if (!((order >> 6) & 1)) continue;
        const u32 base = texRegBase(order & 7);
        if (((s_bp[base + 0x14] & 0x1FFFFF) << 5) != addr) continue;
        const u32 coord = (order >> 3) & 7;
        const u32 idx = coord < 4 ? (s_xfMem[0x1018] >> (6 + 6 * coord)) & 0x3F : (s_xfMem[0x1019] >> (6 * (coord - 4))) & 0x3F;
        const u32 m = idx * 4;
        if (m + 8 > 0x100) continue;
        if (std::any_of(s_tcMtxRestore.begin(), s_tcMtxRestore.end(), [&](const TcMtxRestore& r) { return r.addr == m; }))
            continue;
        const float tx = s_xfMtx[m + 3], ty = s_xfMtx[m + 7];
        if ((tx == 0.f && ty == 0.f) || std::abs(tx) > 0.004f || std::abs(ty) > 0.004f) continue;
        TcMtxRestore r{m, {}};
        memcpy(r.w, &s_xfMem[m], sizeof r.w);
        s_tcMtxRestore.push_back(r);
        u32 w[8];
        memcpy(w, r.w, sizeof w);
        const float nx = tx == 0.f ? 0.f : std::copysign(px / texW, tx), ny = ty == 0.f ? 0.f : std::copysign(px / texH, ty);
        memcpy(&w[3], &nx, 4);
        memcpy(&w[7], &ny, 4);
        memcpy(s_tcMtxRestore.back().sent, w, sizeof w);
        xfLoad(m, w, 8);
    }
    static int logs = 0;
    if (!s_tcMtxRestore.empty() && logs < 3 && ++logs)
        logf("gfx", "targeting computer highlight: shifted %g px of its %gx%g copy, not the game's %g%s", px, texW, texH,
             double(s_xfMtx[s_tcMtxRestore[0].addr + 3]), logs == 3 ? " (last report)" : "");
    return !s_tcMtxRestore.empty();
}

void targetingOutlineEnd() {
    for (const TcMtxRestore& r : s_tcMtxRestore) xfLoad(r.addr, r.w, 8);
    s_tcMtxRestore.clear();
}

// The Y-wing's bomb sight (cockpit view, bombs): an overhead camera drawn into a 376x188 viewport
// at the EFB's corner, copied (A8, read back through palettes for its tint, then RGB565 at
// 0x0113CA80 in a playtest's versus match) and shown on a 2D quad (identity projection) in a frame of
// the cockpit. That camera goes through the camera update, so with "Draw the whole wide view" the
// game widened it like the scene's (aspect 2.5 -> 3.5556 at 1.9:1): the copy holds a view k times
// wider than at 4:3, and the game's frame around the quad is k times wider too. Aurora's 4:3 layout
// for 2D kept the quad at its 4:3 width in the middle of that frame (x 430-895 of 1280 in a frame
// 345-1005), which also squeezed the wider view into it. A 2D draw showing a copy of a pass drawn
// with a camera the game widened is part of the widened picture: screen space, stretched with the
// screen as that camera was (gx_frame_53843 draw #7966, 69408 #6233). 4:3 is unchanged (no camera
// is widened there). R2_NO_WIDE_PICTURE_SS=1: the old 4:3 layout.
struct WidePass {
    bool on = false;
    u64 frame = 0;
    float left = 0.f, top = 0.f, w = 0.f, h = 0.f;  // the pass's viewport (EFB pixels)
};
WidePass s_widePass;

// A draw into a render-to-texture viewport (narrower than the 512/640 frame) with a perspective
// projection whose aspect is one the game widened (hle_ViewportAspect): remembered for the copy
// of that viewport.
void noteWidePass() {
    if (!s_projKnown || !s_vpKnown || s_xfProj[6] != 0) return;
    const float w = 2.f * std::abs(asFloat(s_xfVp[0])), h = 2.f * std::abs(asFloat(s_xfVp[1]));
    if (w >= 400.f || w < 16.f || h < 16.f) return;
    const float left = asFloat(s_xfVp[3]) - 342.f - w * 0.5f, top = asFloat(s_xfVp[4]) - 342.f - h * 0.5f;
    if (s_widePass.on && s_widePass.frame == s_frames && s_widePass.left == left && s_widePass.top == top &&
        s_widePass.w == w && s_widePass.h == h)
        return;
    // (the list is looked at once per projection and list change)
    static u32 lastP0 = 0, lastP2 = 0, lastGen = ~0u;
    static bool lastWide = false;
    const u32 gen = widenedAspectsGen();
    if (s_xfProj[0] != lastP0 || s_xfProj[2] != lastP2 || gen != lastGen) {
        lastP0 = s_xfProj[0], lastP2 = s_xfProj[2], lastGen = gen;
        lastWide = false;
        const float p0 = asFloat(s_xfProj[0]), p2 = asFloat(s_xfProj[2]);
        if (p0 != 0.f && std::isfinite(p0) && std::isfinite(p2)) {
            const float aspect = std::abs(p2 / p0);
            float list[8];
            u32 count = 0;
            widenedAspects(list, count);
            for (u32 i = 0; i < count && !lastWide; i++) lastWide = std::abs(aspect / list[i] - 1.f) < 0.002f;
        }
    }
    if (lastWide) s_widePass = {true, s_frames, left, top, w, h};
}

// A texture copy: whether its source is the pass noteWidePass saw this frame. A clearing copy
// ends that pass (the bomb sight copies it twice: A8 without clearing, RGB565 with).
bool widePassCopied(u32 left, u32 top, u32 w, u32 h, bool clear) {
    const WidePass& p = s_widePass;
    const bool wide = p.on && p.frame == s_frames && std::abs(float(left) - p.left) <= 2.f &&
                      std::abs(float(top) - p.top) <= 2.f && std::abs(float(w) - p.w) <= 2.f &&
                      std::abs(float(h) - p.h) <= 2.f;
    if (wide && clear) s_widePass.on = false;
    return wide;
}

// The draw samples (directly, not through a palette) a copy widePassCopied marked
bool widePictureDraw() {
    if ((s_bp[0x00] & 0xF) == 0) return false;  // no texture coordinates: nothing sampled
    const u32 stages = ((s_bp[0x00] >> 10) & 0xF) + 1;
    for (u32 s = 0; s < stages; s++) {
        const u32 order = s_bp[0x28 + s / 2] >> (12 * (s & 1));
        if (!((order >> 6) & 1)) continue;  // stage samples no texture
        const u32 base = texRegBase(order & 7);
        if (isPalette((s_bp[base + 0x08] >> 20) & 0xF)) continue;
        const u32 addr = (s_bp[base + 0x14] & 0x1FFFFF) << 5;
        const auto it = s_copyDests.find(addr);
        if (it == s_copyDests.end() || !it->second.widePicture) continue;
        static u32 logged[8] = {};
        static u32 nLogged = 0;
        if (nLogged < 8 && std::find(logged, logged + nLogged, addr) == logged + nLogged) {
            logged[nLogged++] = addr;
            logf("wide", "2D showing the %ux%u copy at %08X of a pass drawn with a widened camera (bomb sight): "
                 "stretched with the screen", it->second.w, it->second.h, addr);
        }
        return true;
    }
    return false;
}

// The bomb sight's frame is part of a cockpit model drawn after the picture with the scene's
// camera (one model matrix, its origin 0.24 in front of the camera). The side unit's top and
// bottom arms reach behind the frame and end 0.251 deep, past the frame's rounded inner corners
// (0.235 deep). The picture is 2D and writes no depth, so those arm ends were drawn over it:
// a chip out of the picture's top-left and bottom-left corners, both players (a playtest's versus
// gx_frame_6570 draws #7406/#7407/#7420, x 1103-1246 at 4096 wide, over picture #7401). The
// widened picture now also writes the depth of a screen at the model's origin: the frame in
// front of it still covers the picture's edges, the arms behind it no longer show. 4:3 is
// unchanged. R2_NO_WIDE_PICTURE_DEPTH=1: the old look. R2_WIDE_PICTURE_DEPTH=<d>: the screen
// d in front of the camera instead of 0.24.
// The 0.24 is not fixed: it is where the first 3D draw after the picture (the frame's model)
// had its origin the frame before. The frame and the arms are tubes centered on that model's
// z = 0 plane (gx_frame_6570: every vertex of #7402-#7424 logged lies within 0.0107 of it), so
// the screen sits there whatever the ship or cockpit placement. A model inside the near plane or
// farther than 1 (no cockpit part, for example a menu's 3D) gives no screen: the picture is
// drawn as before. So does a picture with no 3D after it, and the sight's first frame.
// Not on the z = 0 plane itself but a little in front of it (model z -0.0039, 0.2357 here): the
// top and bottom arms' tubes (y +-0.0815, radius 0.007) dip below the frame's inner edge and
// over the picture's top and bottom rows where they are 0.2366 deep or more (model z -0.0031),
// right at the plane, so a screen at 0.24 left them showing: a light sliver with a dark notch
// along the picture's top and bottom edges from the left corners (playtest, 5120x2160,
// gx_frame_13110 #6350-#6368 over picture #6346; about a pixel at the GameCube's 224 lines, 6 at
// 2160). The frame itself (#6370-#6411) lies between model z -0.0168 and -0.0047 (0.2348), and the
// buttons in front of that, so they stay in front. The arm ends behind (0.248 deep and more)
// stay hidden.
constexpr float kWideScreenModelZ = -0.0039f;
bool s_widePictureNow = false;  // this draw is a widened picture (screenSpace2D)
bool s_perspKnown = false;      // the last perspective projection's depth terms
float s_perspP4 = 0.f, s_perspP5 = 0.f;
bool s_widePictureAwait = false;  // the next 3D draw's model gives the screen's distance
float s_wideFrameDist = 0.f;      // that distance, and the frame it was seen in
u64 s_wideFrameDistFrame = ~0ull;

bool s_wideDepthOn = false;  // widePictureDepthBegin's depth (p4, p5) is in the projection sent for this draw
u32 s_wideDepthP45[2] = {};
bool widePictureDepthBegin() {
    static const bool off = envFlag("R2_NO_WIDE_PICTURE_DEPTH");
    // (a BP mask the game set for its next write would be used up by ours: left alone then)
    if (off || !s_widePictureNow || !s_perspKnown || !s_projKnown || s_xfProj[6] == 0 || s_bpMask != 0xFFFFFF)
        return false;
    static const float fixedDist = [] {
        const char* e = getenv("R2_WIDE_PICTURE_DEPTH");
        return e ? std::max(float(atof(e)), 0.f) : 0.f;
    }();
    s_widePictureAwait = true;
    const bool seen = s_wideFrameDistFrame != ~0ull && s_frames - s_wideFrameDistFrame <= 2;
    const float dist = fixedDist > 0.f ? fixedDist : seen ? s_wideFrameDist : 0.f;
    if (!(dist > 0.f && dist <= 1.f)) return false;
    // GX depth of a point that far in front of the camera: 1 + (p4 z + p5) / -z with z = -dist.
    // Orthographic (w = 1): 1 + p4 z + p5, so p4 = 0 and p5 = depth - 1 put the quad there.
    const float depth = 1.f + (s_perspP4 * -dist + s_perspP5) / dist;
    if (!(depth > 0.f && depth < 1.f)) return false;
    const u32 p4 = s_xfProj[4], p5 = s_xfProj[5];
    s_xfProj[4] = asBits(0.f);
    s_xfProj[5] = asBits(depth - 1.f);
    s_wideDepthP45[0] = s_xfProj[4], s_wideDepthP45[1] = s_xfProj[5], s_wideDepthOn = true;  // (vrSight2DBegin keeps them)
    sendProjection();
    s_xfProj[4] = p4;
    s_xfProj[5] = p5;
    bpFull((0x40u << 24) | 0x1Fu);  // depth: compare always, write
    static float logged = 0.f;
    static int logs = 0;
    if (dist != logged && logs < 4 && ++logs) {
        logged = dist;
        logf("wide", "bomb sight picture: writes the depth of a screen %g in front of the camera (%g)%s", dist, depth,
             fixedDist > 0.f ? " (R2_WIDE_PICTURE_DEPTH)" : "");
    }
    return true;
}

bool drawExtent(const u8* p, u32 len, float& minX, float& maxX, float& minY, float& maxY);  // (below)

// The targeting computer's view as vrTargetingDraw drew it this frame, for vrTcFrameDraw: the frame
// around it is found after it
struct TcView {
    u64 frame = ~0ull;
    u32 vp[6] = {};      // the viewport it was drawn in
    bool open = false;   // the run of the frame's draws still going (vrTcFrameDraw)
    bool tracked = false;  // a run was started for it (head-locked, placed by direction)
    u32 taken = 0;       // draws taken this frame
};
TcView s_tcView;
u32 s_tcNoModelRun = 0;  // head-locked frames in a row with no frame model after the view (the border)

// VR: the targeting computer (and the on-foot binoculars) follow the head. Their view is the quad
// above (paletteFrameCopyDraw): orthographic, its texture coordinates its own screen positions
// (s = (x + 1) / 2, t = (1 - y) / 2: Dubrillion's gunship, gx_frame_429 draw #8759: x -0.30..0.33,
// y -0.85..0.85, three texture coordinates from TEX0 through texture matrices 0078 and 0084, the
// highlight's shifts, and the identity), reading the frame's alpha copy through two palettes. In
// stereo that copy holds both eyes side by side, and the quad was drawn once over the whole picture
// (Aurora: 2D sampling a copy lands on itself): the tinted rectangle sat across the middle of the
// two eyes - the right side of the left eye's view and the left side of the right eye's (the tester's
// third session: "the targeting computer should also follow the head POV so you can scan with it").
// Now it is drawn once for each eye, into that eye alone (Aurora patch 0136,
// GX_AURORA_SET_VR_EYE_ONLY): as 2D over the eye it is head-locked, the same rectangle of each eye's
// view whichever way the head turns, and its texture coordinates are moved onto that eye's half of
// the copy, so it shows that eye's own scene tinted, its targets highlighted. The game projects the
// rectangle's corners with its camera, which VR widens for the culling (2 to 3 times sideways): the
// rectangle is widened back by as much, so it covers the share of the view it does on the display
// (R2_VR_TC_SCALE=<k> sets the factor; R2_VR_TC=0: drawn as before).
// The coordinates: for eye e, with the rectangle widened by k (x' = k x), a pixel at x' of the eye
// must read the copy at 0.5 e + 0.5 (x' + 1) / 2, i.e. s' = 0.5 k s + 0.5 e + 0.25 (1 - k): each
// texture coordinate reading the copy goes through a matrix of ours (in texture matrix slots 7-9,
// put back after the draw), that map times the game's matrix (or the identity).
// (vrTargetingDraw: a targeting computer view it leaves to the old way, logged the first times with why)
bool tcRefused(const char* why) {
    static int logs = 0;
    if (logs < 6 && ++logs)
        logf("vr", "targeting computer view NOT drawn per eye (%s): drawn once across both eyes%s", why, logs == 6 ? " (last report)" : "");
    return false;
}

bool vrTargetingDraw(const u8* p, u32 len) {
    static const int mode = [] {
        const char* e = getenv("R2_VR_TC");
        return e && *e == '0' ? 0 : 1;
    }();
    if (!mode || !s_vrStereo || !s_projKnown || s_xfProj[6] == 0 || !s_vpKnown || !paletteFrameCopyDraw()) return false;
    // Why one was drawn the old way, across the middle of the two eyes (the tester's F10 of 2861 s: a Y-wing's
    // targeting computer straddling the eyes; not known which test refused it): logged
    if (!vrInPlay()) return false;  // (the VR screen: the game's own picture, drawn once as for the window)
    if (2.f * std::abs(asFloat(s_xfVp[0])) < 400.f) return tcRefused("its viewport is under 400 wide");
    const u32 stages = ((s_bp[0x00] >> 10) & 0xF) + 1;
    u32 coords = 0;  // the texture coordinates reading the frame copy
    for (u32 st = 0; st < stages; st++) {
        const u32 order = s_bp[0x28 + st / 2] >> (12 * (st & 1));
        if (!((order >> 6) & 1)) continue;
        const u32 base = texRegBase(order & 7);
        const auto it = s_copyDests.find((s_bp[base + 0x14] & 0x1FFFFF) << 5);
        if (it != s_copyDests.end() && it->second.w >= 400) coords |= 1u << ((order >> 3) & 7);
    }
    const u32 ntex = s_xfMem[0x103F] & 0xF;
    if (!coords) return tcRefused("no texture coordinate reads the frame copy");
    for (u32 c = 0; c < 8; c++)  // (only regular texgens from texture coordinates: as the game's)
        if ((coords >> c) & 1) {
            const u32 gen = s_xfMem[0x1040 + c];
            if (c >= ntex || ((gen >> 4) & 7) != 0) return tcRefused("a texture coordinate from another texgen kind");
        }
    // the widening: the scene camera's shape against the picture's
    static const float kEnv = [] {
        const char* e = getenv("R2_VR_TC_SCALE");
        return e && *e ? float(atof(e)) : 0.f;
    }();
    float k = 1.f;
    if (kEnv > 0.1f && kEnv < 10.f) k = kEnv;
    else if (s_vrSceneTanX > 0.f && s_vrSceneTanY > 0.f && s_vrPictureAspect > 0.5f)
        k = std::clamp(s_vrSceneTanX / (s_vrSceneTanY * s_vrPictureAspect), 1.f, 4.f);
    // Placed by direction (the tester's fourth session: "the image is split down the middle, so I see two
    // targeting computers"; his F10s of 1311 and 1323 s): the same rectangle of each eye's picture is
    // not the same direction for both eyes, because a headset's eye frustums are off-center and
    // mirrored (his: the left eye 49.2 degrees to the left, 39.5 to the right, the right eye the other
    // way round). Its middle was 9.5 degrees left of ahead in the left eye and 9.5 right in the right
    // eye: two targeting computers 19 degrees apart that the eyes cannot fuse. Now each corner goes
    // where its direction is in that eye: the game's tangent (its NDC times the scene camera's
    // tangent, widened as it is) through the eye's own frustum - x' = A x + B, y' = C y + D with
    // A = 2 tanX / (r - l), B = -(r + l) / (r - l), and the same up and down - so both eyes see it
    // straight ahead of the head, at the angular size it has in the game's camera, at infinity.
    // R2_VR_TC_SCALE=<f> scales it about its middle; R2_VR_TC_PLACE=0: by the picture as before (A/B).
    static const bool byPicture = [] {
        const char* e = getenv("R2_VR_TC_PLACE");
        return e && *e == '0';
    }();
    struct EyeMap {
        float a, b, c, d;  // x' = a x + b, y' = c y + d (NDC of the eye)
    };
    EyeMap maps[2];
    bool byDirection = !byPicture && s_vrSceneTanX > 0.f && s_vrSceneTanY > 0.f;
    for (int eye = 0; eye < 2 && byDirection; eye++) {
        const auto& t = s_vrEyeTan[eye];
        if (!(t[1] > t[0] + 0.1f && t[2] > t[3] + 0.1f)) {
            byDirection = false;
            break;
        }
        const float size = kEnv > 0.1f && kEnv < 10.f ? kEnv : 1.f;
        maps[eye] = {2.f * s_vrSceneTanX / (t[1] - t[0]) * size, -(t[1] + t[0]) / (t[1] - t[0]),
                     2.f * s_vrSceneTanY / (t[2] - t[3]) * size, -(t[2] + t[3]) / (t[2] - t[3])};
    }
    if (!byDirection)
        for (int eye = 0; eye < 2; eye++) maps[eye] = {k, 0.f, 1.f, 0.f};
    // Two kinds (the tester's sixth session, Dec 3): some craft (the TIE Hunter) show their targeting
    // computer's view all the time, as a display of the cockpit; head-locked it followed the head,
    // away from the cockpit around it. The targeting computer is the player's only while Y is held
    // (the game's button for it; the pad as the game reads it, after the flight stick's and the
    // controller's mappings, R2_VR_TC_Y_HOLD=<frames> after it is let go, 6, for a view the game
    // still draws). Then the view follows the head (above). Otherwise it is the cockpit's display,
    // fixed to the cockpit as on the TV: each corner where the game's camera puts it, at
    // R2_VR_TC_SEAT_DIST meters (0.5) on its line from the seated head, seen by the eye (the head's
    // turn and position and the eye's offset, as sent to Aurora) through the eye's frustum; the quad
    // stays a rectangle (the means of its sides: no roll or keystone with the head's tilt), and still
    // shows that eye's own scene behind it, tinted. Out of view (a corner behind the eye): not drawn.
    // R2_VR_TC_MODE=old: always head-locked (as before); seat: always fixed to the cockpit (tests).
    static const int tcMode = [] {
        const char* e = getenv("R2_VR_TC_MODE");
        const int m = !e || !*e ? 1 : (!strcmp(e, "old") || !strcmp(e, "0")) ? 0 : !strcmp(e, "seat") ? 2 : 1;
        logf("vr", "targeting computer: R2_VR_TC_MODE=%s", m == 0 ? "old (always head-locked)" : m == 2 ? "seat (always fixed to the cockpit)"
                                                                                                    : "y (head-locked while Y is held; otherwise fixed to the cockpit)");
        return m;
    }();
    static const u64 kYHold = [] {
        const char* e = getenv("R2_VR_TC_Y_HOLD");
        return e && *e ? u64(std::clamp(atoi(e), 0, 600)) : 6ull;
    }();
    static const float kSeatDist = [] {
        const char* e = getenv("R2_VR_TC_SEAT_DIST");
        const float f = e && *e ? float(atof(e)) : 0.f;
        return f >= 0.05f && f <= 100.f ? f : 0.5f;
    }();
    const bool yHeld = s_yFrame != ~0ull && s_frames <= s_yFrame + kYHold;
    float qx0 = 0.f, qx1 = 0.f, qy0 = 0.f, qy1 = 0.f;  // the quad in the game's NDC
    const bool quadKnown = drawExtent(p, len, qx0, qx1, qy0, qy1) && qx1 - qx0 > 0.01f && qy1 - qy0 > 0.01f;
    // With Y held, a craft whose cockpit shows the view all the time may get either of two things
    // from the game (not known which for the TIE Hunter: no capture of it with Y held): the same
    // quad (then it is the player's view: head-locked while Y is held) or a view of its own drawn
    // beside the cockpit's display (then that one is head-locked and the cockpit's display stays in
    // the cockpit). The cockpit's display is known by its place: the quad last drawn with Y not held
    // (the game's camera is the seat: it does not move in the game's view). With Y held, a quad at
    // that place (within 0.05 on each side) while another quad was drawn this frame or the 2 before
    // is the cockpit's display.
    static float cockpitQuad[4] = {};
    static bool cockpitKnown = false;
    static u64 otherViewFrame = ~0ull;
    const bool atCockpit = quadKnown && cockpitKnown && std::abs(qx0 - cockpitQuad[0]) < 0.05f && std::abs(qx1 - cockpitQuad[1]) < 0.05f &&
                           std::abs(qy0 - cockpitQuad[2]) < 0.05f && std::abs(qy1 - cockpitQuad[3]) < 0.05f;
    if (tcMode == 1 && quadKnown) {
        if (!yHeld) {
            cockpitQuad[0] = qx0, cockpitQuad[1] = qx1, cockpitQuad[2] = qy0, cockpitQuad[3] = qy1;
            cockpitKnown = true;
        } else if (!atCockpit) {
            otherViewFrame = s_frames;
        }
    }
    const bool cockpitBeside = yHeld && atCockpit && otherViewFrame != ~0ull && s_frames <= otherViewFrame + 2;
    bool seat = byDirection && (tcMode == 2 || (tcMode == 1 && (!yHeld || cockpitBeside)));
    if (seat && !quadKnown) {
        seat = false;
        static int logs = 0;
        if (logs < 3 && ++logs)
            logf("vr", "targeting computer: the cockpit's display left head-locked (its corners not read from the draw)%s", logs == 3 ? " (last report)" : "");
    }
    for (int eye = 0; eye < 2 && seat; eye++)
        if (s_vrEyeView[eye][0] == 0.f && s_vrEyeView[eye][5] == 0.f && s_vrEyeView[eye][10] == 0.f) seat = false;  // (no view sent)
    if (seat) {
        const float D = kSeatDist * (s_vrScale > 0.f ? s_vrScale : 1.f);
        for (int eye = 0; eye < 2; eye++) {
            const auto& V = s_vrEyeView[eye];
            const auto& t = s_vrEyeTan[eye];
            float ex[2][2], ey[2][2];  // [left, right][bottom, top]: the corner in the eye's NDC
            for (int ix = 0; ix < 2; ix++)
                for (int iy = 0; iy < 2; iy++) {
                    const float P[3] = {(ix ? qx1 : qx0) * s_vrSceneTanX * D, (iy ? qy1 : qy0) * s_vrSceneTanY * D, -D};
                    float E[3];
                    for (int r = 0; r < 3; r++) E[r] = V[r * 4] * P[0] + V[r * 4 + 1] * P[1] + V[r * 4 + 2] * P[2] + V[r * 4 + 3];
                    if (!(E[2] < -0.01f * D)) {  // behind the eye: out of view
                        static int logs = 0;
                        if (logs < 3 && ++logs)
                            logf("vr", "targeting computer: the cockpit's display is behind the head: not drawn%s", logs == 3 ? " (last report)" : "");
                        return true;  // (s_tcView left alone: a head-locked view of this frame keeps its frame run)
                    }
                    const float u = E[0] / -E[2], v = E[1] / -E[2];
                    ex[ix][iy] = (2.f * u - (t[1] + t[0])) / (t[1] - t[0]);
                    ey[ix][iy] = (2.f * v - (t[2] + t[3])) / (t[2] - t[3]);
                }
            const float xl = 0.5f * (ex[0][0] + ex[0][1]), xr = 0.5f * (ex[1][0] + ex[1][1]);
            const float yb = 0.5f * (ey[0][0] + ey[1][0]), yt = 0.5f * (ey[0][1] + ey[1][1]);
            const float a = (xr - xl) / (qx1 - qx0), c = (yt - yb) / (qy1 - qy0);
            maps[eye] = {a, xl - a * qx0, c, yb - c * qy0};
        }
    }
    {   // (a line when a kind shows that the frame before did not have: both can be drawn in a frame)
        static int logs = 0;
        static u64 kindsFrame = ~0ull;
        static u32 kindsNow = 0, kindsBefore = 0;
        if (kindsFrame != s_frames) kindsBefore = kindsFrame + 1 == s_frames ? kindsNow : 0, kindsNow = 0, kindsFrame = s_frames;
        const int kind = !seat ? 0 : cockpitBeside ? 2 : 1;
        if (!((kindsBefore | kindsNow) >> kind & 1) && logs < 12 && ++logs) {
            logf("vr", "targeting computer: %s (Y %s; its quad x %.2f..%.2f y %.2f..%.2f of the game's view)%s",
                 kind == 0   ? "the player's: head-locked"
                 : kind == 2 ? "the cockpit's display beside the player's view: fixed to the cockpit"
                             : "the cockpit's display: fixed to the cockpit",
                 yHeld ? "held" : "not held", double(qx0), double(qx1), double(qy0), double(qy1), logs == 12 ? " (last report)" : "");
            if (seat)
                logf("vr", "targeting computer: fixed to the cockpit at %.2f m: left eye x' = %.3f x %+.3f, y' = %.3f y %+.3f; right eye x' = %.3f x %+.3f",
                     double(kSeatDist), maps[0].a, maps[0].b, maps[0].c, maps[0].d, maps[1].a, maps[1].b);
        }
        kindsNow |= 1u << kind;
    }
    constexpr u32 kSlots[3] = {57, 54, 51};  // texture matrix rows 9, 8, 7
    struct Gen {
        u32 coord, slot;
        float m[12];
        bool proj;
    };
    Gen gens[3];
    u32 n = 0;
    u32 idxA = s_xfMem[0x1018], idxB = s_xfMem[0x1019];
    for (u32 c = 0; c < 8 && n < 3; c++) {
        if (!((coords >> c) & 1)) continue;
        Gen& g = gens[n];
        g.coord = c, g.slot = kSlots[n];
        g.proj = (s_xfMem[0x1040 + c] >> 1) & 1;
        const u32 idx = c < 4 ? (idxA >> (6 + 6 * c)) & 0x3F : (idxB >> (6 * (c - 4))) & 0x3F;
        const float id[12] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
        memcpy(g.m, id, sizeof id);
        if (idx != 60) {
            const u32 m = idx * 4;
            if (m + (g.proj ? 12 : 8) > 0x100) return tcRefused("a texture matrix past the matrix memory");
            for (u32 i = 0; i < (g.proj ? 12u : 8u); i++) memcpy(&g.m[i], &s_xfMem[m + i], 4);
            for (const TcMtxRestore& r : s_tcMtxRestore)  // (the highlight's shift, as sent)
                if (r.addr == m)
                    for (u32 i = 0; i < 8; i++) memcpy(&g.m[i], &r.sent[i], 4);
        }
        const u32 slot = g.slot;
        if (c < 4) idxA = (idxA & ~(0x3Fu << (6 + 6 * c))) | (slot << (6 + 6 * c));
        else idxB = (idxB & ~(0x3Fu << (6 * (c - 4)))) | (slot << (6 * (c - 4)));
        n++;
    }
    if (n != u32(__builtin_popcount(coords))) return tcRefused("more than 3 texture coordinates read the frame copy");
    const u32 proj0 = s_xfProj[0], proj1 = s_xfProj[1], proj2 = s_xfProj[2], proj3 = s_xfProj[3];
    const auto writeIdx = [](u32 a, u32 b) {
        fifo::write_u8(0x08), fifo::write_u8(0x30), fifo::write_u32(a);
        fifo::write_u8(0x08), fifo::write_u8(0x40), fifo::write_u32(b);
        xfLoad(0x1018, &a, 1);
        xfLoad(0x1019, &b, 1);
    };
    writeIdx(idxA, idxB);
    for (int eye = 0; eye < 2; eye++) {
        const EyeMap& em = maps[eye];
        // the rectangle in the eye (orthographic: x_clip = p0 x + p1, y_clip = p2 y + p3)
        s_xfProj[0] = asBits(asFloat(proj0) * em.a), s_xfProj[1] = asBits(asFloat(proj1) * em.a + em.b);
        s_xfProj[2] = asBits(asFloat(proj2) * em.c), s_xfProj[3] = asBits(asFloat(proj3) * em.c + em.d);
        sendProjection();
        // the copy where that eye's pixel is: s = (x + 1) / 2 and t = (1 - y) / 2 of the game's quad
        // become s' = 0.5 e + (x' + 1) / 4 = 0.5 a s + 0.25 (1 - a + b) + 0.5 e and
        // t' = (1 - y') / 2 = c t + 0.5 (1 - c - d)
        const float sa = 0.5f * em.a, sb = 0.5f * float(eye) + 0.25f * (1.f - em.a + em.b);
        const float ta = em.c, tb = 0.5f * (1.f - em.c - em.d);
        for (u32 i = 0; i < n; i++) {
            const Gen& g = gens[i];
            u32 w[12];
            for (u32 j = 0; j < 4; j++) {
                // a row scaled, plus the offset times the row that makes q (row 2), or the input's
                // constant 1 (column 3) for a 2x4 matrix
                const float addS = g.proj ? sb * g.m[8 + j] : (j == 3 ? sb : 0.f);
                const float addT = g.proj ? tb * g.m[8 + j] : (j == 3 ? tb : 0.f);
                w[j] = asBits(sa * g.m[j] + addS);
                w[4 + j] = asBits(ta * g.m[4 + j] + addT);
            }
            for (u32 j = 8; j < (g.proj ? 12u : 8u); j++) w[j] = asBits(g.m[j]);
            xfLoad(g.slot * 4, w, g.proj ? 12 : 8);
        }
        aur(GX_AURORA_SET_VR_EYE_ONLY);
        fifo::write_u8(u8(eye + 1));
        fifo::write_data(p, len);
        fifo::finish_draw();
    }
    aur(GX_AURORA_SET_VR_EYE_ONLY);
    fifo::write_u8(0);
    // put back: the slots, the matrix indices, the projection
    for (u32 i = 0; i < n; i++) xfLoad(gens[i].slot * 4, &s_xfMem[gens[i].slot * 4], 12);
    writeIdx(s_xfMem[0x1018], s_xfMem[0x1019]);
    fifo::write_u8(0x08), fifo::write_u8(0x30), fifo::write_u32(s_cp[0x30]);
    fifo::write_u8(0x08), fifo::write_u8(0x40), fifo::write_u32(s_cp[0x40]);
    s_xfProj[0] = proj0, s_xfProj[1] = proj1, s_xfProj[2] = proj2, s_xfProj[3] = proj3;
    sendProjection();
    static int logs = 0;
    if (logs < 5 && ++logs)
        logf("vr", "targeting computer: drawn in each eye, %s (%u texture coordinates onto the eye's half of the copy; %s)%s",
             seat ? "fixed to the cockpit" : "head-locked", n,
             seat ? "placed where the game's camera puts it, seen from each eye"
             : byDirection ? "placed by direction: straight ahead of the head in both eyes"
                           : "widened as the picture",
             logs == 5 ? " (last report)" : "");
    if (byDirection && !seat && logs <= 1)
        logf("vr", "targeting computer: left eye x' = %.3f x %+.3f, y' = %.3f y %+.3f; right eye x' = %.3f x %+.3f (scene tangents %.3f x %.3f)",
             maps[0].a, maps[0].b, maps[0].c, maps[0].d, maps[1].a, maps[1].b, s_vrSceneTanX, s_vrSceneTanY);
    // (its frame, drawn next: vrTcFrameDraw; only where the view sits where a head-locked 3D draw
    // lands - placed by direction at the game's own size)
    // (fixed to the cockpit: its frame stays there too, and a head-locked view drawn this frame keeps
    // its frame run)
    if (s_tcView.frame != s_frames) {  // the first view of this frame
        if (s_tcView.tracked)  // (the last frame with a head-locked view: a model after it or none)
            s_tcNoModelRun = s_tcView.taken ? 0 : std::min(s_tcNoModelRun + 1, 1000u);
        s_tcView.frame = s_frames;
        s_tcView.open = s_tcView.tracked = false;
        s_tcView.taken = 0;
    }
    if (!seat) {
        memcpy(s_tcView.vp, s_xfVp, sizeof s_tcView.vp);
        s_tcView.open = byDirection && !(kEnv > 0.1f && kEnv < 10.f);
        s_tcView.tracked = s_tcView.open;
        s_tcView.taken = 0;
    }
    // A border for a view without a frame model of its own (the tester's direction, Dec 3: the TIE
    // Hunter's head-locked view had none; "reuse the X-wing's frame for now"). The X-wing's frame
    // can not be replayed elsewhere: its 65 draws read their vertices from the level's arrays and
    // their textures from guest memory that another mission (or the TIE's) has overwritten, and
    // keeping them (or a file of them) means copying every array, texture and TLUT with ~20
    // registers a draw into a form Aurora can take from the host - none of which could be tried
    // here. So a border of our own, the same in every craft and session: a beveled band around the
    // view (gunmetal, lighter at its inner edge, about the X-wing bezel's width: 6% of the view's
    // width, as wide in angle at the top and bottom), drawn into each eye with the view's own map
    // (head-locked with it), over everything, without depth or alpha writes. Only after 10 head-locked
    // frames in a row with no model taken after the view (vrTcFrameDraw; an X-wing's model resets it
    // the frame it shows). R2_VR_TC_BORDER=0: none (also none with R2_VR_TC_FRAME=0).
    static const bool border = [] {
        const char* e = getenv("R2_VR_TC_BORDER");
        const char* f = getenv("R2_VR_TC_FRAME");
        return !(e && *e == '0') && !(f && *f == '0');
    }();
    // (not around a view fixed to the cockpit: s_tcView.open can still be the head-locked view's of
    // this frame - 2D draws between do not end its run - when the cockpit's display is drawn after it)
    if (border && !seat && s_tcView.open && s_tcView.frame == s_frames && quadKnown && s_tcNoModelRun >= 10) {
        static int logs = 0;
        if (logs < 3 && ++logs)
            logf("vr", "targeting computer: no frame model after the view for %u frames: our border drawn around it (R2_VR_TC_BORDER=0: none)%s",
                 s_tcNoModelRun, logs == 3 ? " (last report)" : "");
        const auto cpw = [](u8 r, u32 v) { fifo::write_u8(0x08), fifo::write_u8(r), fifo::write_u32(v); };
        const auto bpw = [](u8 r, u32 v) { bpFull((u32(r) << 24) | (v & 0xFFFFFF)); };
        constexpr u8 kFmt = 7;
        constexpr u32 kMtx = 60;  // (position matrix row 60: GX_IDENTITY's, loaded with the identity and put back)
        cpw(0x50, 0x2200);  // POS, CLR0 direct
        cpw(0x60, 0);
        cpw(0x70 + kFmt, 0x40016009);  // POS XYZ f32, CLR0 RGBA8
        cpw(0x30, (s_cp[0x30] & ~0x3Fu) | kMtx);
        {
            const u32 one = 1, zero = 0, idx = (s_xfMem[0x1018] & ~0x3Fu) | kMtx;
            xfLoad(0x1008, &one, 1);  // one color, no normals or texture coordinates
            xfLoad(0x1009, &one, 1);  // one color channel
            xfLoad(0x100E, &one, 1);  // color 0: the vertex's, unlit
            xfLoad(0x1010, &one, 1);  // alpha 0: the vertex's, unlit
            xfLoad(0x103F, &zero, 1);  // no texture coordinates
            xfLoad(0x1018, &idx, 1);
            const u32 id[12] = {asBits(1.f), 0, 0, 0, 0, asBits(1.f), 0, 0, 0, 0, asBits(1.f), 0};
            xfLoad(kMtx * 4, id, 12);
        }
        bpw(0x00, 0x000010);                            // 1 color, 0 texture coordinates, 1 stage, no culling, no indirect
        bpw(0x10, 0);                                    // stage 0: no indirect
        bpw(0xC0, 0x08FFFA);                             // stage 0 color = the rasterized color
        bpw(0xC1, 0x08FFD0);                             // stage 0 alpha = the rasterized alpha
        bpw(0x28, (s_bp[0x28] & 0xFFF000) | 0x3F);       // stage 0: no texture, color 0
        bpw(0x40, 0);                                    // no depth test or write
        bpw(0x41, 0x000008);                             // color writes only (the alpha holds the targets' tags)
        bpw(0xF3, 0x3F0000);                             // alpha test: always
        bpw(0xF1, s_bp[0xF1] & ~(7u << 21));             // no fog
        // the band in the game's view (NDC), 4 quads, outer corners dark, inner light
        const float w = 0.06f * (qx1 - qx0);
        const float h = s_vrSceneTanY > 0.f ? w * s_vrSceneTanX / s_vrSceneTanY : w;
        const float ox0 = qx0 - w, ox1 = qx1 + w, oy0 = qy0 - h, oy1 = qy1 + h;
        constexpr u32 kOuter = 0x24272AFFu, kInner = 0x8A9096FFu;
        const float quads[4][4][2] = {
            {{ox0, oy1}, {ox1, oy1}, {qx1, qy1}, {qx0, qy1}},  // top
            {{qx0, qy0}, {qx1, qy0}, {ox1, oy0}, {ox0, oy0}},  // bottom
            {{ox0, oy0}, {ox0, oy1}, {qx0, qy1}, {qx0, qy0}},  // left
            {{qx1, qy0}, {qx1, qy1}, {ox1, oy1}, {ox1, oy0}},  // right
        };
        const bool outer[4][4] = {{1, 1, 0, 0}, {0, 0, 1, 1}, {1, 1, 0, 0}, {0, 0, 1, 1}};
        for (int eye = 0; eye < 2; eye++) {
            const EyeMap& em = maps[eye];
            // (through sendProjection, as the view's own draw: the scissor box offset's shift too)
            const u32 game[7] = {s_xfProj[0], s_xfProj[1], s_xfProj[2], s_xfProj[3], s_xfProj[4], s_xfProj[5], s_xfProj[6]};
            const u32 pr[7] = {asBits(em.a), asBits(em.b), asBits(em.c), asBits(em.d), 0, asBits(-0.5f), 1};
            memcpy(s_xfProj, pr, sizeof pr);
            sendProjection();
            memcpy(s_xfProj, game, sizeof game);
            aur(GX_AURORA_SET_VR_EYE_ONLY);
            fifo::write_u8(u8(eye + 1));
            fifo::write_u8(0x80 | kFmt);  // quads
            fifo::write_u16(16);
            for (int q = 0; q < 4; q++)
                for (int v = 0; v < 4; v++) {
                    fifo::write_u32(asBits(quads[q][v][0]));
                    fifo::write_u32(asBits(quads[q][v][1]));
                    fifo::write_u32(0);
                    fifo::write_u32(outer[q][v] ? kOuter : kInner);
                }
            fifo::finish_draw();
        }
        aur(GX_AURORA_SET_VR_EYE_ONLY);
        fifo::write_u8(0);
        // put back: the game's state as shadowed
        for (const u8 r : {u8(0x00), u8(0x10), u8(0xC0), u8(0xC1), u8(0x28), u8(0x40), u8(0x41), u8(0xF3), u8(0xF1)}) bpw(r, s_bp[r]);
        for (const u32 a : {0x1008u, 0x1009u, 0x100Eu, 0x1010u, 0x103Fu, 0x1018u}) xfLoad(a, &s_xfMem[a], 1);
        xfLoad(kMtx * 4, &s_xfMem[kMtx * 4], 12);
        sendProjection();
        cpw(0x50, s_cp[0x50]);
        cpw(0x60, s_cp[0x60]);
        cpw(0x70 + kFmt, s_cp[0x70 + kFmt]);
        cpw(0x30, s_cp[0x30]);
    }
    return true;
}

void widePictureDepthEnd() {
    s_wideDepthOn = false;
    sendProjection();
    bpFull((0x40u << 24) | (s_bp[0x40] & 0xFFFFFF));
}

// Rebel Strike's HUD halos (the soft glow over the radar, the weapon box, the shield ring and the
// wingman D-pad, brightest while they flash). Each panel builds its halo once, the first time it
// is drawn in a mission (0x7F59F34C: no texture yet; 0x7F59F2D4 ... 0x7F59ED78): its pieces are
// drawn at their 4:3 place with colour writes off and alpha on, the rectangle around them is
// copied as A8 (radar: 160x108 at (346, 18); D-pad: 72x80 at (32, 26)) and blurred in two passes.
// From then on the copy is drawn over the panel as an additive quad at that rectangle's place.
// The build's pieces went to Aurora as HUD 2D like the panel's every-frame ones: 1 / k narrower
// and moved to the screen's edge, while the copy reads the rectangle where the game laid it out.
// At 1.9:1 the D-pad's halo held the cross squeezed to 70% with its left tip cut off, and showed
// as an orange tint with a hard left edge beside the D-pad (a playtest's gx_frame_9904: the quad's edge
// at x 180 of 4096, the halo's middle at 261 instead of the cross's 371); the radar's sat in the
// right part of its ring. Those draws now go as screen space: where the copy is read. Colour
// writes are off, so nothing of them shows. Only the build draws have that state inside the
// HUD's brackets (seven F10 captures of the HUD, 300+ draws: none).
// R2_HUD_GLOW_BUILD_AS_HUD=1: the old placement (A/B).
bool hudGlowBuildDraw() {
    static const bool off = envFlag("R2_HUD_GLOW_BUILD_AS_HUD");
    if (off || (!s_hudPanelsWindow && !s_hudPieceWindow)) return false;
    const u32 cmode = s_bp[0x41];
    if (((cmode >> 3) & 1) || !((cmode >> 4) & 1)) return false;  // colour off, alpha on
    static bool logged = false;
    if (!logged) {
        logged = true;
        logf("wide", "HUD halo build: pieces drawn where their alpha copy is read (not moved with the HUD)");
    }
    return true;
}
// VR: the targeting computer's frame drawn around its head-locked view, as on the display (the tester's
// sixth session; VR_DESIGN.md session 5 #4: the view followed the head, its frame stayed with the
// cockpit, and the two met only with the head straight ahead).
// The frame is the game's own 3D model, drawn right after the view's quad, the last draws of the
// frame: in the X-wing (Relics of Geonosis, gx_frame_1571) draws #9684-9748 - the bezel around the
// view and the arm that holds it, 65 draws - all through one position matrix that is in the
// camera's own space (no world rotation; its origin 0.3 units in front of the camera:
// x -0.17, y 0.03, z -0.24), the game's depth test on. The same 65 draws through one such matrix
// follow the view in the tester's Deception at Destrillion dumps (gx_frame_57822/58628/59632: origin x -0.23,
// z -0.24, scaled 1.4 sideways at 16:9) and in a versus half (Walker Rampage, gx_frame_14158: x -0.57);
// in gx_frame_56270 only 2D follows the view (no model: nothing is taken).
// The view is placed by direction (vrTargetingDraw): each corner where its direction from the
// game's camera falls in the eye's frustum, as if the head looked straight ahead. A 3D draw seen
// through the eye's frustum without the head's turn and the eye's offset (Aurora patch 0144,
// GX_AURORA_SET_VR_HEAD_LOCKED) lands by the same map, so the game's own frame drawn that way sits
// around the view in both eyes as on the display, whichever way the head turns: its own mesh,
// textures, lighting and animation (it swings in with the view), at the view's distance (no
// parallax between the eyes: the view is at infinity). The game's depth test is kept (the model's
// own parts hide each other as on the display).
// Which draws: the perspective draws after the view in the same frame and viewport, without
// per-vertex matrices, whose position matrix is in the camera's space (its origin within 1.5 units
// of the camera; the scene's matrices are hundreds or thousands of units away); 2D draws between
// them (the reticle) are left alone; the first other perspective draw ends the run.
// R2_VR_TC_FRAME=0: drawn as before (seat-locked, with the cockpit); 2: both (tests).
bool vrTcFrameDraw(const u8* p, u32 len) {
    static const int mode = [] {
        const char* e = getenv("R2_VR_TC_FRAME");
        return e && *e ? std::clamp(atoi(e), 0, 2) : 1;
    }();
    if (!mode || !s_tcView.open || s_tcView.frame != s_frames || !s_vrStereo || !s_projKnown) return false;
    if (s_xfProj[6] != 0) return false;  // 2D: not the model (and the run goes on)
    const u32 mi = (s_cpMtxA & 0x3F) * 4;
    const float* m = &s_xfMtx[std::min(mi, 0xF4u)];
    const float d2 = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
    // R2_VR_TC_FRAME_DIST=<units> (1.5): how near the camera the frame's matrix must be. The tester's Dec 3
    // session: in the TIE Hunter (Fondor) the run ended at once, "0 draws head-locked; ended by a
    // draw away from the camera", 3 times out of 3 - its view had no frame model after it, or one
    // further away. The line now gives that draw's distance, to tell which.
    static const float kDist = [] {
        const char* e = getenv("R2_VR_TC_FRAME_DIST");
        const float f = e && *e ? float(atof(e)) : 0.f;
        return f > 0.05f && f < 1000.f ? f : 1.5f;
    }();
    if ((s_vcdLo & 1) || mi + 12 > 0x100 || memcmp(s_tcView.vp, s_xfVp, sizeof s_tcView.vp) != 0 || !(d2 < kDist * kDist) || !vrInPlay()) {
        static int logs = 0;
        if (logs < 8 && ++logs) {
            const bool away = !(s_vcdLo & 1) && memcmp(s_tcView.vp, s_xfVp, sizeof s_tcView.vp) == 0 && !(d2 < kDist * kDist);
            logf("vr", "targeting computer frame: %u draws head-locked; ended by a draw %s%s%s", s_tcView.taken,
                 (s_vcdLo & 1) ? "with per-vertex matrices"
                 : memcmp(s_tcView.vp, s_xfVp, sizeof s_tcView.vp) != 0 ? "in another viewport"
                 : away ? "away from the camera"
                        : "outside play",
                 away ? (" (its matrix's origin " + std::to_string(std::sqrt(d2)) + " units away, over " +
                         std::to_string(kDist) + "; x " + std::to_string(m[3]) + " y " + std::to_string(m[7]) +
                         " z " + std::to_string(m[11]) + (s_tcView.taken == 0 ? "; no frame model right after the view" : "") + ")")
                            .c_str()
                      : "",
                 logs == 8 ? " (last report)" : "");
        }
        s_tcView.open = false;
        return false;
    }
    s_tcView.taken++;
    if (mode == 2) {  // (tests: the frame where the game put it, too)
        fifo::write_data(p, len);
        fifo::finish_draw();
    }
    aur(GX_AURORA_SET_VR_HEAD_LOCKED);
    fifo::write_u8(1);
    for (int eye = 0; eye < 2; eye++) {
        aur(GX_AURORA_SET_VR_EYE_ONLY);
        fifo::write_u8(u8(eye + 1));
        fifo::write_data(p, len);
        fifo::finish_draw();
    }
    aur(GX_AURORA_SET_VR_EYE_ONLY);
    fifo::write_u8(0);
    aur(GX_AURORA_SET_VR_HEAD_LOCKED);
    fifo::write_u8(0);
    static int logs = 0;
    if (s_tcView.taken == 1 && logs < 3 && ++logs)
        logf("vr", "targeting computer frame: the game's model around the view drawn head-locked in each eye (%s; its matrix's origin x %.2f y %.2f z %.2f)%s",
             mode == 2 ? "and where the game put it" : "moved from the cockpit", double(m[3]), double(m[7]), double(m[11]),
             logs == 3 ? " (last report)" : "");
    return true;
}

void screenSpace2D() {
    const bool ortho = s_projKnown && s_xfProj[6] != 0;
    bool want = ortho && ((s_screenSpaceWindow && asFloat(s_xfProj[0]) != 1.f) || s_screenSpaceAllWindow);
    if (!want && ortho) want = hudGlowBuildDraw();
    static const bool noOverlayFix = envFlag("R2_NO_PALETTE_OVERLAY_SS");  // A/B: the old 4:3 layout
    const bool tint = ortho && paletteFrameCopyDraw();
    if (tint) {  // (tcTagsBegin)
        s_tcTintFrame = s_frames;
        s_tcTintOriginY = asFloat(s_xfVp[4]);
    }
    if (!want && !noOverlayFix) want = tint;
    static const bool noWidePicture = envFlag("R2_NO_WIDE_PICTURE_SS");  // A/B: the old 4:3 layout
    if (!ortho && !noWidePicture) noteWidePass();
    s_widePictureNow = false;
    if (!want && ortho && !noWidePicture) want = s_widePictureNow = widePictureDraw();
    if (s_widePictureAwait && s_projKnown && !ortho) {  // (widePictureDepthBegin)
        s_widePictureAwait = false;
        const u32 m = (s_cpMtxA & 0x3F) * 4;
        if (m + 12 <= 256) {
            // (the view depth of the model's point (0, 0, kWideScreenModelZ): -(m10 z + m11))
            s_wideFrameDist = -(s_xfMtx[m + 10] * kWideScreenModelZ + s_xfMtx[m + 11]);
            s_wideFrameDistFrame = s_frames;
        }
    }
    if (want == s_screenSpaceSent) return;
    s_screenSpaceSent = want;
    static int logs = 0;
    if (s_copyLog && logs < 20) {
        logs++;
        logf("gfx", "screen-space 2D %s (projection p0 %g)", want ? "on" : "off", asFloat(s_xfProj[0]));
    }
    aur(GX_AURORA_SET_SCREEN_SPACE_2D);
    fifo::write_u8(want ? 1 : 0);
}

// A camera widened in the middle of the game's frame (hle_ViewportAspect: a cutscene's camera with
// a new aspect) reaches Aurora in order with the draws: given at the frame boundary instead, the
// first frame of that camera was widened twice (playtest: the Emperor's hologram and co-op cutscenes
// jumped at their start)
u32 s_widenedSentGen = 0;
void widenedAspectsInOrder() {
    if (widenedAspectsGen() == s_widenedSentGen) return;
    float list[8];
    u32 count = 0;
    s_widenedSentGen = widenedAspects(list, count);
    aur(GX_AURORA_SET_WIDENED_ASPECTS);
    fifo::write_u8(u8(count));
    for (u32 i = 0; i < count; i++) fifo::write_f32(list[i]);
}

// The lines of the picture being drawn, for Aurora's letterbox factor (patch 0112): the ones the
// game's camera was built for (hle_game_glre64.cpp: the VI's, or while the VI is off for a mode
// switch, those its camera's aspect tells), sent in order with the draws at the start of each
// game frame and again when a camera says otherwise in the middle of one. Aurora took them from
// the last display copy instead, a frame late at each cut to or from a 304-line cinematic: the
// first frame at the new height was drawn for the old one (the top half of the first 450-line
// frame after a cinematic squeezed to 63%). The XFB's own height still decides the presentation;
// a frame whose copies come out at another height than it was drawn for is not presented (the
// guards at the display copies). R2_LB_FROM_COPY=1: from the copies, as before.
// (any release of Rebel Strike: hle_game_glre64.cpp builds for each)
#if defined(R2_GAME_GLRE64) || defined(R2_GAME_GLRP64) || defined(R2_GAME_GLRF64) || defined(R2_GAME_GLRD64) || defined(R2_GAME_GWXJ13)
constexpr bool kPictureLines = true;
#else
constexpr bool kPictureLines = false;  // (Rebel Strike's camera hooks give them)
#endif
std::atomic<u32> s_cameraLines{0};      // notePictureLines: the lines the last camera was built for
std::atomic<u32> s_cameraLinesGen{0};   // bumped by each note
u32 s_cameraLinesSeen = 0;              // the generation the draws have followed
u32 s_sentPictureLines = ~0u;           // the last value sent to Aurora
bool s_pictureFrameStart = true;        // the next draw starts a game frame
// what this game frame's draws were drawn for, in the letterbox factor's terms (pictureClass)
u32 s_frameClass = ~0u;
bool s_frameMixed = false;
const bool& lbFromCopy() {
    static const bool off = !kPictureLines || envFlag("R2_LB_FROM_COPY");
    return off;
}
// Lines as the letterbox factor sees them: 0 for a full picture (no factor; Aurora: 85% of 480 or
// more), the lines of a letterboxed one, ~0 when not known (Aurora used the copy's).
u32 pictureClass(u32 lines) { return lines == 0 ? ~0u : lines >= 408 ? 0 : lines; }

void sendPictureLines(u32 lines, bool frameStart) {
    if (lines != s_sentPictureLines) {
        if (s_copyLog) logf("gfx", "picture lines for the draws: %u%s (was %d)", lines, frameStart ? "" : " (a camera in the frame)", int(s_sentPictureLines));
        s_sentPictureLines = lines;
        aur(GX_AURORA_SET_PICTURE_LINES);
        fifo::write_u32(lines);
    }
    if (frameStart) {
        s_frameClass = pictureClass(lines);
        s_frameMixed = false;
    } else if (pictureClass(lines) != s_frameClass) {
        s_frameMixed = true;
    }
}

void pictureLinesInOrder() {
    if (lbFromCopy()) return;
    const u32 gen = s_cameraLinesGen.load(std::memory_order_relaxed);
    if (s_pictureFrameStart) {
        s_pictureFrameStart = false;
        // a camera built since the last frame started is this frame's (it read the VI then);
        // otherwise the VI's lines now. With the VI off and no camera yet (a menu or a loading
        // screen during a mode switch), not known: Aurora takes the copy's, as before, rather
        // than a cinematic camera's from frames ago.
        const bool camera = gen != s_cameraLinesSeen;
        s_cameraLinesSeen = gen;
        sendPictureLines(camera ? s_cameraLines.load(std::memory_order_relaxed) : viXfbLines(), true);
    } else if (gen != s_cameraLinesSeen) {
        s_cameraLinesSeen = gen;
        sendPictureLines(s_cameraLines.load(std::memory_order_relaxed), false);
    }
}

// The frame that a display copy of `lines` completes was drawn for that height throughout
bool frameDrawnFor(u32 lines) {
    return !lbFromCopy() && !s_frameMixed && s_frameClass != ~0u && s_frameClass == pictureClass(lines);
}

// Rebel Strike's HUD glows (item 41): the on-foot damage-direction arc (white, then red, at
// the shield ring), the flashes over the ring, the weapon box and the radar's panel are additive
// quads with the identity orthographic projection, their corners in NDC laid out for 4:3 like
// the pieces under them. Aurora took them for screen-position sprites (patch 0013: Rogue
// Leader's engine glows, placed where the scene's projection puts a point): sized for 4:3 but
// centred where the game put them, i.e. not drawn toward the middle by 1 / k as the rest of the
// HUD - at 1.9:1 the arc sat about 1.4 ring radii left of the ring (a playtest's gx_frame_34285 draw
// #4218: corners x -0.945..-0.727, drawn at -0.835 instead of -0.587 under the ring). In Rebel
// Strike these HUD pieces are drawn inside the HUD's panels (hle_HudPanels' bracket), so those
// go to Aurora as HUD 2D (GX_AURORA_SET_HUD_2D): laid out with the HUD exactly as plain 2D, and
// moved to a screen edge with it (hud_edges). Other craft's engine glows are such quads too, drawn
// with the scene: they stay screen-position sprites (as 8720d6a sent them, every quad that was not
// full-width, the wingmen's glows were drawn toward the middle, off their nozzles).
// R2_HUD_GLOWS_AS_SPRITES=1: the old placement (A/B).
bool additiveHudQuad(u8 op, u32 count) {
    static const bool off = envFlag("R2_HUD_GLOWS_AS_SPRITES");
    if (off || !s_hudPanelsWindow || (op & 0xF8) != 0x80 || count != 4 || !s_projKnown || s_xfProj[6] == 0)
        return false;
    if (asFloat(s_xfProj[0]) != 1.f || asFloat(s_xfProj[2]) != 1.f || std::abs(asFloat(s_xfProj[1])) > 0.05f ||
        std::abs(asFloat(s_xfProj[3])) > 0.05f)
        return false;
    const u32 cmode = s_bp[0x41];
    // blending on (not subtracting), destination factor one: what Aurora calls a sprite
    return (cmode & 1) && !((cmode >> 11) & 1) && ((cmode >> 5) & 7) == 1;
}

void projected2D() {
    const bool want = s_projected2DWindow && s_projected2DPending == 0 && s_projKnown && s_xfProj[6] != 0;
    const bool marking = want && s_projected2DMarking;
    if (want == s_projected2DSent && marking == s_projected2DMarkingSent &&
        (!want || (s_projected2DXY[0] == s_projected2DSentXY[0] && s_projected2DXY[1] == s_projected2DSentXY[1])))
        return;
    s_projected2DSent = want;
    s_projected2DMarkingSent = marking;
    s_projected2DSentXY[0] = s_projected2DXY[0];
    s_projected2DSentXY[1] = s_projected2DXY[1];
    aur(GX_AURORA_SET_PROJECTED_2D);
    fifo::write_u8(marking ? 2 : want ? 1 : 0);
    fifo::write_f32(s_projected2DXY[0]);
    fifo::write_f32(s_projected2DXY[1]);
}

// VR: the aim reticles' shape on the sight plane (the tester's Dec 7 session: "the AT-ST targeting
// reticle looks too wide", 14602 / 23201 / 23497 / 28608). Aurora lays 2D out for the picture as
// shown (aspect T, the panel's vrPictureAspect): a piece keeps its 4:3 shape around its point
// there (Aurora's x' = x / k about the point, k = T / the logical frame's aspect). The sight plane
// spans the game's own field of view, the scene camera's tangents, and with the headset that camera
// is widened for the culling (aspect 3.56 against the picture's 1.33 in the AT-ST): NDC x went onto
// the plane tanX / (T tanY) times too wide - 2.7x, the AT-ST's ring an ellipse about 3.4:1 in the
// full-size 14602 picture (the reticle sprite is 32x48 at 1/320, 1/225 a pixel: tex 02C9E1, draw
// #9140). Inside hle_HudElementDraw's bracket the piece's x is scaled about its point by
// g = T tanY / tanX (the projection: p0' = g p0, p1' = g p1 + (1 - g) ox, ox = p0 px + p1, so
// Aurora's point, ox, stays where the game projected it - on its target); the height is as before.
// Only with both eyes drawn in play with the layers on; flat (VR off) nothing changes.
// R2_VR_SIGHT_2D=0: as before (A/B).
// VR two-player stage 3: a draw of player 1's that is also moved (move: vr2pAtlasAction - their
// aim reticle from the top half's layout to where the half's camera aims, or their view-phase 2D
// halved) gets both in the one projection sent: x scaled here, y moved as vr2pMoveBegin moves it.
bool vrSight2DBegin(const Vr2pAct* move = nullptr) {
    static const bool off = [] {
        const char* e = getenv("R2_VR_SIGHT_2D");
        return e && *e == '0';
    }();
    if (off || !s_vrStereo || !vrInPlay() || !vr::layers().on || !s_projected2DSent || !s_projKnown || s_xfProj[6] == 0)
        return false;
    if (!(s_vrSceneTanX > 0.05f && s_vrSceneTanY > 0.05f && s_vrPictureAspect > 0.5f && s_vrPictureAspect < 8.f)) return false;
    const float g = std::clamp(s_vrPictureAspect * s_vrSceneTanY / s_vrSceneTanX, 0.1f, 2.f);
    if (std::abs(g - 1.f) < 0.01f) return false;
    const u32 p0 = s_xfProj[0], p1 = s_xfProj[1], p4 = s_xfProj[4], p5 = s_xfProj[5];
    const float ox = asFloat(p0) * s_projected2DXY[0] + asFloat(p1);
    const u32 p2 = s_xfProj[2], p3 = s_xfProj[3];
    s_xfProj[0] = asBits(asFloat(p0) * g);
    s_xfProj[1] = asBits(asFloat(p1) * g + (1.f - g) * ox);
    if (move && move->move) {  // (orthographic here: p2' = a p2, p3' = a p3 + b)
        s_xfProj[2] = asBits(asFloat(p2) * move->a);
        s_xfProj[3] = asBits(asFloat(p3) * move->a + move->b);
        s_vr2pStats.moved++;
    }
    if (s_wideDepthOn) s_xfProj[4] = s_wideDepthP45[0], s_xfProj[5] = s_wideDepthP45[1];  // (that draw's depth, as sent)
    sendProjection();
    s_xfProj[0] = p0, s_xfProj[1] = p1, s_xfProj[4] = p4, s_xfProj[5] = p5;  // (the game's again in the shadow)
    s_xfProj[2] = p2, s_xfProj[3] = p3;
    static int logs = 0;
    if (logs < 2 && ++logs)
        logf("vr", "aim reticle on the sight plane: x scaled %.3f about its point (picture %.3f, scene tangents %.3f x %.3f: "
                   "the sight plane %.2f times wider than the picture the reticle was laid out for; R2_VR_SIGHT_2D=0: as before)",
             double(g), double(s_vrPictureAspect), double(s_vrSceneTanX), double(s_vrSceneTanY), double(1.f / g));
    return true;
}
void vrSight2DEnd() {
    if (s_wideDepthOn) {  // (widePictureDepthEnd, after this, sends the game's)
        const u32 p4 = s_xfProj[4], p5 = s_xfProj[5];
        s_xfProj[4] = s_wideDepthP45[0], s_xfProj[5] = s_wideDepthP45[1];
        sendProjection();
        s_xfProj[4] = p4, s_xfProj[5] = p5;
        return;
    }
    sendProjection();
}

// R2_VR_2P=window (VR two-player stage 1): a HUD draw of player 2 moved to the frame's layout
// (vr2pHudMove): its projection's y sent as a ndc + b for the draw (orthographic: p2' = a p2,
// p3' = a p3 + b; perspective, w = -z: p3' = a p3 - b), the game's again after it, as vrSight2DBegin.
bool vr2pMoveBegin(const Vr2pAct& m) {
    if (!s_projKnown) return false;
    const bool ortho = s_xfProj[6] != 0;
    const u32 p2 = s_xfProj[2], p3 = s_xfProj[3], p4 = s_xfProj[4], p5 = s_xfProj[5];
    s_xfProj[2] = asBits(asFloat(p2) * m.a);
    s_xfProj[3] = asBits(asFloat(p3) * m.a + (ortho ? m.b : -m.b));
    if (s_wideDepthOn) s_xfProj[4] = s_wideDepthP45[0], s_xfProj[5] = s_wideDepthP45[1];  // (that draw's depth, as sent)
    sendProjection();
    s_xfProj[2] = p2, s_xfProj[3] = p3, s_xfProj[4] = p4, s_xfProj[5] = p5;  // (the game's again in the shadow)
    s_vr2pStats.moved++;
    return true;
}
void vr2pMoveEnd() { vrSight2DEnd(); }  // (the game's projection again, with that draw's depth)

// F10 with VR (the tester's Dec 7 captures had no head in them: which way the eyes looked, and what the
// game culled for, had to be guessed from the pictures): the head, the eyes' frustums, the layers and
// what the culling did with the scene's camera (the game thread's vrCullNote, taken in this frame's
// main job), under the frame's starting state.
void vrDumpHeader(FILE* f) {
    vr::Pose head;
    float yaw = 0.f, pitch = 0.f;
    const bool haveHead = vr::xr::latestHead(head);
    if (haveHead) vr::lookAngles(head, yaw, pitch);
    fprintf(f, "VR: eyes %s, layers %s%s; head %s %.1f right %.1f up at %.3f %.3f %.3f m",
            s_vrStereo ? "drawn" : "not drawn", s_vrModeSent == 1 ? "play" : s_vrModeSent == 2 ? "screen" : "-",
            s_vrInEngine ? " (in-engine cinematic)" : "", haveHead ? "turned" : "(none)", double(yaw) * 57.29578,
            double(pitch) * 57.29578, double(head.x), double(head.y), double(head.z));
    for (int e = 0; e < 2; e++) {
        const auto& t = s_vrEyeTan[e];
        fprintf(f, "; %s eye tangents %.3f %.3f %.3f %.3f", e ? "right" : "left", double(t[0]), double(t[1]), double(t[2]), double(t[3]));
    }
    fprintf(f, "\nVR: scene tangents %.4f x %.4f (aspect %.4f, the last frame's), picture %.4f\n", double(s_vrSceneTanX),
            double(s_vrSceneTanY), s_vrSceneTanY > 0.f ? double(s_vrSceneTanX / s_vrSceneTanY) : 0.0, double(s_vrPictureAspect));
    if (const std::string note = vrCullNote(s_vrGame.cull); !note.empty()) fprintf(f, "%s\n", note.c_str());
}

// 2D that is a piece of the game's 4:3 HUD layout whatever its blending or matrix: the HUD glows
// above, and what hle_HudElementDraw brackets for every caller but the aim reticles (the
// radar's ring, the weapon box, the shield ring, the wingman D-pad's highlight, drawn with a
// position matrix in pixel units that Aurora took for projected sprites), with the side of
// their element for HUD-edge anchoring (1 = Aurora decides by the piece's extent).
// Not the HUD (5): HUD anchoring moved any 2D draw clearly on one side to that edge, and it
// stays on while the game is paused (the panels' flag stays set: hle_game_glre64.cpp,
// hudEdgesFrame). The pause screen's objectives are a 4:3 list centred on 320 whose left part
// lies past the anchoring threshold (centre < -0.45 NDC): at 1.9:1 the bullets went to the left
// edge apart from their lines (a 4096x2160 screenshot), or, where the lines' first glyphs
// lie past it too (a run of glyphs keeps the scales of its first), the whole list did (the
// Death Star, gx_frame_18433). The HUD's pieces are drawn inside hle_HudPanels' and
// hle_HudElementDraw's brackets; other 2D goes to Aurora as not HUD: kept centred with the 4:3
// layout whatever its extent (projected and screen-position sprites as before).
// R2_HUD_EXTENT_ANYWHERE=1: the old placement (A/B).
u8 s_hud2DSent = 0;
void hud2D(u8 op, u32 count) {
    static const bool extentAnywhere = envFlag("R2_HUD_EXTENT_ANYWHERE");
    const bool ortho = s_projKnown && s_xfProj[6] != 0;
    u8 want = 0;
    if (ortho && !s_projected2DWindow && !s_screenSpaceWindow && !s_screenSpaceAllWindow) {
        if (s_hudPieceWindow) want = s_hudPieceSide ? u8(1 + s_hudPieceSide) : 1;
        else if (additiveHudQuad(op, count)) want = 1;
        else if (!s_hudPanelsWindow && !extentAnywhere) want = 5;
    }
    if (want == s_hud2DSent) return;
    s_hud2DSent = want;
    static bool logged = false;
    if (want && want != 5 && !logged) {
        logged = true;
        logf("wide", "HUD pieces laid out with the 4:3 HUD, not as screen or projected sprites");
    }
    aur(GX_AURORA_SET_HUD_2D);
    fifo::write_u8(want);
}

// VR layers (vrLayersFrame): the HUD's pieces drawn this frame (play or not), and the HUD's own 3D
// (the radar's contents, the figure), drawn inside hle_HudPanels' bracket, goes on the HUD panel
// with its 2D (Aurora's GX_AURORA_SET_VR_HUD_3D). Only while the eyes are drawn.
// VR two-player stage 3 (band: a draw for player 2's band, stage 2's atlas): player 2's scene is
// drawn after player 1's, so the "last scene draw's" tangents were theirs - the sight plane's x
// scale (vrSight2DBegin) and the targeting computer's view took the window's camera. Only player
// 1's (the eyes') scene draws give the tangents; player 2's pieces are not counted on the panel.
void vrHudDraw(bool band = false) {
    if (!s_vrStereo) return;
    const bool ortho = s_projKnown && s_xfProj[6] != 0;
    if (ortho && s_hud2DSent >= 1 && s_hud2DSent <= 4 && !band) s_vrHudPieces++;
    const bool hud3D = !ortho && s_hudPanelsWindow;
    if (s_projKnown && !ortho && !hud3D && !band && 2.f * std::abs(asFloat(s_xfVp[0])) >= 400.f) {
        s_vrSceneDraws++;
        const float p0 = asFloat(s_xfProj[0]), p2 = asFloat(s_xfProj[2]);  // (the targeting computer's widening)
        if (p0 > 0.05f && p2 > 0.05f) s_vrSceneTanX = 1.f / p0, s_vrSceneTanY = 1.f / p2;
    }
    if (hud3D == s_vrHud3DSent) return;
    s_vrHud3DSent = hud3D;
    aur(GX_AURORA_SET_VR_HUD_3D);
    fifo::write_u8(hud3D ? 1 : 0);
}

// --- movies filling the screen -------------------------------------------------------------
// Cutscene movies (the Death Star's explosion at the end of mission 1, the capital ship's in the
// Factor 5 intro) are quads in the 3D scene that cover the game's own view with some margin. A
// wider screen (or, for a letterboxed cinematic, a narrower one) showed the scene past their
// edges. hle_CutsceneVideoDraw brackets their drawing with BP writes to the unused register the
// targeting computer uses (another magic value); draws inside go to Aurora with
// GX_AURORA_SET_FILL_SCREEN: edges that stop inside the screen move out to it. The NDC shift a
// scissor box offset put into the projection (two-pass frames: sendProjection) goes along, so
// the frame's edges count, not the pass's.
constexpr u32 kFillMagic = 0x5C5210;
bool s_fillWindow = false, s_fillSent = false;
float s_fillShiftX = 0.f, s_fillShiftY = 0.f;

// Rebel Strike has no such bracket yet: its Death Star explosion at the end of the Yavin mission is
// the same kind of quad (512x336 in the scene, 452 units in front of the camera, textured with a
// 576x400 I8 Y plane and two 288x200 I8 planes), drawn into the cinematic's 512x264 picture. With
// the game's own 2.105:1 camera it covers x -0.99..0.98 and y -1.00..1.72 (the margins hidden by
// a TV's overscan); letterbox fill opens that camera up and down by k / v (0.90 at 4096x2160), so
// its bottom edge came up to -0.90 and the scene's star field showed past it: a strip at the
// bottom (about 100 pixels at 4K) and thinner ones at the sides (a playtest's F10, frame 23550). Draws
// of that shape - a quad whose three maps are an I8 picture and two I8 planes of half its size,
// which nothing else in the game draws (none of 175 frame dumps) - fill the screen as
// hle_CutsceneVideoDraw's do. R2_MOVIE_FILL=0: off (as before).
bool moviePlanesDraw(u8 op, u16 count) {
    static const bool off = [] {
        const char* e = getenv("R2_MOVIE_FILL");
        return e && *e == '0';
    }();
    if (off || (op & 0xF8) != 0x80 || count != 4 || (s_bp[0x00] & 0xF) < 3) return false;
    struct Img { u32 w, h, fmt; };
    const auto img = [](u32 r) { return Img{(r & 0x3FF) + 1, ((r >> 10) & 0x3FF) + 1, (r >> 20) & 0xF}; };
    const Img y = img(s_bp[0x88]), u = img(s_bp[0x89]), v = img(s_bp[0x8A]);
    const bool planes = y.fmt == 1 && u.fmt == 1 && v.fmt == 1 && u.w == v.w && u.h == v.h && y.w >= 64 && y.h >= 64 &&
                        (u.w * 2 == y.w || u.w * 2 == y.w + 1) && (u.h * 2 == y.h || u.h * 2 == y.h + 1);
    if (planes) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            logf("wide", "movie quad (%ux%u I8 planes): filling the screen", y.w, y.h);
        }
    }
    return planes;
}
bool s_fillMovie = false;  // this draw is moviePlanesDraw's

// Movies on the middle screen (a playtest, Dec 3): on three 16:9 screens side by side (48:9) a movie
// filled all three, three times as wide as it should be. A frame that shows one is presented at
// 16:9 in the middle of a window wider than 4:1 (Aurora patch 0108), black at the sides; the movie
// fills the frame (moviePlanesDraw), so that is the picture a 16:9 screen shows. The game's
// real-time cinematics stay full width. A movie's frame is one with the movie quad. Frames of at
// most two draws while a movie streams (hleFrame's "movie playing") count too, in case a movie is
// drawn some other way, and other frames that bare (black between pictures) keep what the one
// before had, so nothing flashes full width between a movie's frames. The first frame with more
// draws and no movie quad is full width again. R2_MOVIE_CENTER=0: off; R2_MOVIE_CENTER_MIN=<w/h>:
// the window aspect it starts above (4).
void movieCenterFrame() {
    static const float above = [] {
        const char* off = getenv("R2_MOVIE_CENTER");
        if (off && *off == '0') return 0.f;
        const char* e = getenv("R2_MOVIE_CENTER_MIN");
        const float v = e && *e ? float(atof(e)) : 4.f;
        return v > 1.f ? v : 4.f;
    }();
    static bool sent = false;
    if (above <= 0.f) return;
    // Only while the game streams a movie (hleFrame's "movie playing"): the menus' animated
    // backgrounds are drawn as the same I8-plane quad and must stay full width (a playtest, Dec 3 23:26).
    const bool playing = moviePlaying();
    bool center = sent;
    if (!playing) center = false;
    else if (s_movieInFrame) center = true;
    else if (s_frameDraws > 2) center = false;
    else center = true;
    // Spanning three screens of different widths, the middle one's middle rather than the
    // window's (Aurora patch 0110; spanMiddleCenter is 0 for screens of the same width: nothing sent)
    static float sentAt = 0.f;
    if (const float at = center ? spanMiddleCenter() : 0.f; at != sentAt) {
        sentAt = at;
        aur(GX_AURORA_SET_PRESENT_CENTER);
        fifo::write_f32(at);
    }
    if (center == sent) return;
    sent = center;
    s_movieCenterAbove.store(center ? above : 0.f, std::memory_order_relaxed);
    logf("wide", "%s", center ? "movie frame: shown at 16:9 in the middle (windows wider than R2_MOVIE_CENTER_MIN)"
                              : "frame full width again (no movie)");
    aur(GX_AURORA_SET_PRESENT_ASPECT);
    fifo::write_f32(center ? 16.f / 9.f : 0.f);
    fifo::write_f32(above);
}

void fillScreen() {
    const bool fill = s_fillWindow || s_fillMovie;
    float dx = 0.f, dy = 0.f;
    if (fill && (s_boxOffX || s_boxOffY)) {
        // (none where the offset went into the viewport instead: axisMap)
        const float sx = asFloat(s_xfVp[0]), sy = asFloat(s_xfVp[1]);
        const AxisMap mx = axisMap(0), my = axisMap(1);
        dx = mx.a == 1.f ? mx.b : sx != 0.f ? -float(s_boxOffX) / sx : 0.f;
        dy = my.a == 1.f ? my.b : sy != 0.f ? -float(s_boxOffY) / sy : 0.f;
    }
    if (fill == s_fillSent && dx == s_fillShiftX && dy == s_fillShiftY) return;
    s_fillSent = fill;
    s_fillShiftX = dx;
    s_fillShiftY = dy;
    aur(GX_AURORA_SET_FILL_SCREEN);
    fifo::write_u8(fill ? 1 : 0);
    fifo::write_f32(dx);
    fifo::write_f32(dy);
}

// Debugging: R2_GX_SKIP=<first>-<last>:<filter>[;...] drops the draws matching <filter> while
// the retrace count is in [first, last] (s<first>-<last>: seconds since the start instead; the
// retrace count runs ahead while a cinematic is skipped, and with the frame rate). Filters: v<VCD low hex> (e.g. v1E00),
// p<primitive hex> (e.g. pB8), t<map 0 image address hex> (BP 0x94 value, e.g. t47F9B),
// b<BP 0x41 blend mode hex>, z<BP 0x40 z mode hex>, i<first>-<last> (draw index within the
// frame, decimal), or * (everything). One rule per window: screenshots taken
// meanwhile show what each group of draws is.
struct SkipRule {
    u64 first, last;
    bool seconds;
    char kind;
    u32 value, value2;
};
std::vector<SkipRule> parseSkipRules() {
    std::vector<SkipRule> rules;
    const char* s = getenv("R2_GX_SKIP");
    while (s && *s) {
        char* end;
        SkipRule r{};
        r.seconds = *s == 's';
        if (r.seconds) s++;
        r.first = strtoull(s, &end, 10);
        r.last = *end == '-' ? strtoull(end + 1, &end, 10) : r.first;
        if (*end != ':') break;
        r.kind = end[1];
        if (r.kind == '*') {
            end += 2;
        } else if (r.kind == 'i') {
            r.value = u32(strtoul(end + 2, &end, 10));
            r.value2 = *end == '-' ? u32(strtoul(end + 1, &end, 10)) : r.value;
        } else {
            r.value = u32(strtoul(end + 2, &end, 16));
        }
        rules.push_back(r);
        logf("gfx", "skip rule: vblanks %llu-%llu drop %c%X", (unsigned long long)r.first, (unsigned long long)r.last,
             r.kind, r.value);
        s = *end == ';' ? end + 1 : end;
    }
    return rules;
}
bool skipDraw(u8 op) {
    static const std::vector<SkipRule> rules = parseSkipRules();
    const u32 draw = s_frameDraws++;
    static u64 announced = ~0ull;
    for (size_t i = 0; i < rules.size(); i++) {
        const SkipRule& r = rules[i];
        static const u64 startTb = tbNow();
        const u64 now = r.seconds ? (tbNow() - startTb) / kTbClock : s_vblanks;
        if (now < r.first || now > r.last) continue;
        if (announced != i) {
            announced = i;
            logf("gfx", "skip rule %zu active (vblank %llu, frame %llu)", i, (unsigned long long)s_vblanks, (unsigned long long)s_frames);
        }
        if (r.kind == '*' || (r.kind == 'v' && s_vcdLo == r.value) || (r.kind == 'p' && (op & 0xF8) == r.value) ||
            (r.kind == 't' && (s_bp[0x94] & 0xFFFFFF) == r.value) || (r.kind == 'i' && draw >= r.value && draw <= r.value2) ||
            (r.kind == 'b' && (s_bp[0x41] & 0xFFFF) == r.value) || (r.kind == 'z' && (s_bp[0x40] & 0x1F) == r.value))
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------
// widescreen menu backgrounds
// ---------------------------------------------------------------------------------------
// The menu screens (title, SELECT GAME, Options...) lay a mosaic of panel tiles over the 4:3
// screen: dozens of orthographic CMPR quads, each with its own texture, the textures allocated
// one after another and drawn in that order. In widescreen those quads keep their shape inside
// the 4:3 area (bars at the sides). Tiling fills the sides: each tile is drawn again one 4:3
// width to the left and to the right (the projection's x translation +-2 in NDC; Aurora then
// squeezes it like the original), so the right side continues with the background's left
// edge and the left side with its right edge.
// A run of at least kTileRun such draws with ascending texture addresses marks those textures
// as background tiles; draws using them are tiled from then on (the run's first frame is not).
// Off in missions (setMenuTiling): HUD pieces must never be repeated.
// The mosaic was not made to repeat, so where a copy meets the original the panels break off
// in a hard vertical line. Once the run is drawn (seamBlend, before the next draw that is not
// a tile), a band just outside each seam starts as the mirror image of the original's edge,
// which continues it seamlessly, and fades into the copy (a custom Aurora draw sampling a
// snapshot of the EFB).
constexpr u32 kTileRun = 8;
bool s_menuTiling = false;
struct TileTex {
    u64 lastFrame;
};
std::unordered_map<u64, TileTex> s_tileTex;  // texture (address | format/size << 32)
std::vector<u64> s_tileRun;                   // current run of ascending candidate textures
u32 s_tileRunLast = 0, s_tileRunLastEnd = 0;  // the last tile texture: its address and where it ends
bool s_tileRunOk = false;    // the current run reached kTileRun: its later tiles join at once
bool s_seamPending = false;  // tiles were copied since the last seam blend

// how many copies each side needs to reach the screen's edge (0: not wider than 4:3)
int tileCopies() {
    const settings::Settings& st = settings::get();
    float a = settings::aspectValue(settings::aspectInUse());  // (two monitors: aspectInUse)
    (void)st;
    if (float scale = 0.f, ta = 0.f; vr::xr::eyeRenderTarget(scale, ta)) {
        a = ta;  // (R2_VR_EYE_RES: the render target's shape, as vrLayersFrame)
    } else if (a <= 0.f) {
        u32 w = 0, h = 0;
        AuroraGetRenderSize(&w, &h);
        a = h ? float(w) / float(h) : 4.f / 3.f;
    }
    const float k = a / (4.f / 3.f);
    if (k < 1.01f) return 0;
    return int((k - 1.f) / 2.f) + 1;  // copy n covers up to 2n + 1 widths
}

// a candidate: orthographic, textured from map 0 with a CMPR texture of tile size
bool tileCandidate(u64& key) {
    if (!s_projKnown || s_xfProj[6] == 0) return false;
    if ((s_vcdHi & 3) == 0 || (s_bp[0x00] & 0xF) == 0) return false;  // no texture coordinates / texgens
    const u32 img = s_bp[0x88];
    if (((img >> 20) & 0xF) != 0xE) return false;  // CMPR
    const u32 w = (img & 0x3FF) + 1, h = ((img >> 10) & 0x3FF) + 1;
    if (w < 16 || h < 16 || w > 512 || h > 512) return false;
    const u32 addr = (s_bp[0x94] & 0xFFFFFF) << 5;
    key = u64(addr) | (u64(img & 0xFFFFFF) << 32);
    return true;
}

// the draw at p (already sent once): its copies at the sides
void tileDraw(const u8* p, u32 len) {
    if (!s_menuTiling) return;
    u64 key;
    if (!tileCandidate(key)) return;
    const u32 addr = u32(key);
    // run detection: each texture right after the one before in memory (the same texture again
    // continues it). Rebel Strike's mosaics are packed (gaps of 0-32 bytes in every menu dumped).
    // Its Options screen draws its B-wing (two 336x64 wing pieces and a 128x128 cockpit, a few KiB
    // apart just below the panels) before the panels in some frames: with "a few KiB apart" they
    // started the panels' run and were repeated at the sides as background (a second cockpit at
    // the right edge, the wing running on past it, both zooming with the screen's exit animation).
    const u32 img = u32(key >> 32), w = (img & 0x3FF) + 1, h = ((img >> 10) & 0x3FF) + 1;
    const u32 end = addr + ((w + 7) / 8) * ((h + 7) / 8) * 32;  // CMPR: 8x8 blocks of 32 bytes
    if (s_tileRun.empty() || addr != s_tileRunLast) {
        const bool continues = !s_tileRun.empty() && addr >= s_tileRunLastEnd && addr - s_tileRunLastEnd <= 0x40;
        if (!continues) {
            s_tileRun.clear();
            s_tileRunOk = false;
        }
        if (s_tileRunOk) {
            s_tileTex[key] = {s_frames};
        } else {
            s_tileRun.push_back(key);
            if (s_tileRun.size() >= kTileRun) {
                for (u64 k : s_tileRun) s_tileTex[k] = {s_frames};
                s_tileRunOk = true;
                static u32 logs = 0;
                if (logs < 20 && ++logs)
                    logf("gfx", "menu background tiles from %08X: copies at the sides (%d each side)", u32(s_tileRun.front()), tileCopies());
            }
        }
    }
    s_tileRunLast = addr;
    s_tileRunLastEnd = end;
    auto it = s_tileTex.find(key);
    if (it == s_tileTex.end()) return;
    it->second.lastFrame = s_frames;
    const int n = tileCopies();
    if (!n) return;
    for (int i = 1; i <= n; i++)
        for (const float side : {2.f, -2.f}) {
            sendProjection(side * float(i));
            fifo::write_data(p, len);
            fifo::finish_draw();
        }
    sendProjection();
    s_seamPending = true;
}

// is the draw about to be sent one of the known background tiles?
bool isTileDraw() {
    u64 key;
    return s_menuTiling && tileCandidate(key) && s_tileTex.count(key);
}

// --- seam blend ---------------------------------------------------------------------------
// Runs on Aurora's render worker inside the EFB pass: two bands, one outside each seam, as
// wide as kSeamBand of the target's height. The seams are where the 4:3 picture ends: the
// logical frame (640x480) maps to the target's full height, so they sit 2/3 of the height
// either side of the center. Each pixel mixes the mirror image across the seam (continues the
// original) into what is there (the copy) along a smoothstep. Shaders run per pixel even with
// MSAA; the snapshot is resolved.
constexpr float kSeamBand = 0.08f;
aurora::gfx::DrawTypeId s_seamType = aurora::gfx::InvalidDrawType;

struct SeamPayload {
    WGPUTextureView snapshot;  // a reference of its own, released by the draw
    float band;
};

const char* const kSeamShader = R"(
@group(0) @binding(0) var snap: texture_2d<f32>;
struct Band { band: f32 };
@group(0) @binding(1) var<uniform> u: Band;

struct VOut { @builtin(position) pos: vec4<f32> };

// the mirror axes: the seams moved in by two logical pixels (the picture's outermost texels
// carry the tiles' edge filtering, a bright line the mirror would double)
fn seams(dim: vec2<f32>) -> vec2<f32> {
    let half = dim.y * (2.0 / 3.0) - dim.y / 240.0;
    return vec2<f32>(dim.x * 0.5 - half, dim.x * 0.5 + half);
}

@vertex
fn vs_main(@builtin(vertex_index) vi: u32) -> VOut {
    let dim = vec2<f32>(textureDimensions(snap));
    let s = seams(dim);
    let band = dim.y * u.band;
    let right = vi >= 6u;
    let x0 = select(s.x, s.y, right);
    let x1 = select(s.x - band, s.y + band, right);
    let c = vi % 6u;
    let fu = select(0.0, 1.0, c == 1u || c == 4u || c == 5u);
    let fv = select(0.0, 1.0, c == 2u || c == 3u || c == 5u);
    let px = mix(x0, x1, fu);
    var o: VOut;
    o.pos = vec4<f32>(px / dim.x * 2.0 - 1.0, 1.0 - fv * 2.0, 0.0, 1.0);
    return o;
}

@fragment
fn fs_main(@builtin(position) p: vec4<f32>) -> @location(0) vec4<f32> {
    let dimi = vec2<i32>(textureDimensions(snap));
    let dim = vec2<f32>(dimi);
    let s = seams(dim);
    let seam = select(s.x, s.y, p.x > dim.x * 0.5);
    let t = smoothstep(0.0, 1.0, abs(p.x - seam) / (dim.y * u.band));
    let y = clamp(i32(p.y), 0, dimi.y - 1);
    let mx = clamp(i32(2.0 * seam - p.x), 0, dimi.x - 1);
    let a = textureLoad(snap, vec2<i32>(mx, y), 0);
    let b = textureLoad(snap, vec2<i32>(clamp(i32(p.x), 0, dimi.x - 1), y), 0);
    return mix(a, b, t);
}
)";

void seamDraw(const aurora::gfx::DrawContext& ctx, const wgpu::RenderPassEncoder& pass, const void* payload,
              size_t size, void*) {
    if (size != sizeof(SeamPayload)) return;
    SeamPayload sp;
    memcpy(&sp, payload, sizeof sp);
    const wgpu::TextureView snapshot = wgpu::TextureView::Acquire(sp.snapshot);
    const auto& layout = ctx.layout;
    if (!layout.colorAttachmentCount || !snapshot) return;
    // one pipeline per render target layout (render worker thread only)
    struct Pipe {
        wgpu::RenderPipeline pipeline;
        wgpu::BindGroupLayout bgl;
        wgpu::Buffer uniform;
        float band = -1.f;
    };
    static std::unordered_map<u64, Pipe> pipes;
    Pipe& pp = pipes[layout.key];
    if (!pp.pipeline) {
        wgpu::ShaderSourceWGSL wgsl{};
        wgsl.code = kSeamShader;
        const wgpu::ShaderModuleDescriptor md{.nextInChain = &wgsl, .label = "menu seams"};
        const wgpu::ShaderModule module = ctx.device.CreateShaderModule(&md);
        const wgpu::BindGroupLayoutEntry entries[2] = {
            {.binding = 0,
             .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
             .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat,
                         .viewDimension = wgpu::TextureViewDimension::e2D}},
            {.binding = 1,
             .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
             .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = 16}},
        };
        const wgpu::BindGroupLayoutDescriptor bd{.label = "menu seams", .entryCount = 2, .entries = entries};
        pp.bgl = ctx.device.CreateBindGroupLayout(&bd);
        const wgpu::PipelineLayoutDescriptor pld{.label = "menu seams", .bindGroupLayoutCount = 1,
                                                 .bindGroupLayouts = &pp.bgl};
        const wgpu::PipelineLayout pl = ctx.device.CreatePipelineLayout(&pld);
        std::array<wgpu::ColorTargetState, aurora::gfx::MaxColorAttachments> targets{};
        for (u32 i = 0; i < layout.colorAttachmentCount; i++)
            targets[i] = {.format = layout.colorAttachments[i].format,
                          .writeMask = i == aurora::gfx::SceneColorAttachmentIndex ? wgpu::ColorWriteMask::All
                                                                                   : wgpu::ColorWriteMask::None};
        const wgpu::FragmentState fs{
            .module = module, .entryPoint = "fs_main", .targetCount = layout.colorAttachmentCount, .targets = targets.data()};
        const wgpu::DepthStencilState ds{.format = layout.depthStencilFormat,
                                         .depthWriteEnabled = false,
                                         .depthCompare = wgpu::CompareFunction::Always};
        const wgpu::RenderPipelineDescriptor rd{
            .label = "menu seams",
            .layout = pl,
            .vertex = {.module = module, .entryPoint = "vs_main"},
            .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
            .depthStencil = layout.depthStencilFormat != wgpu::TextureFormat::Undefined ? &ds : nullptr,
            .multisample = {.count = layout.sampleCount},
            .fragment = &fs,
        };
        pp.pipeline = ctx.device.CreateRenderPipeline(&rd);
        const wgpu::BufferDescriptor ubd{.label = "menu seams",
                                         .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
                                         .size = 16};
        pp.uniform = ctx.device.CreateBuffer(&ubd);
    }
    if (pp.band != sp.band) {
        const float u[4] = {sp.band, 0.f, 0.f, 0.f};
        ctx.queue.WriteBuffer(pp.uniform, 0, u, sizeof u);
        pp.band = sp.band;
    }
    const wgpu::BindGroupEntry bge[2] = {{.binding = 0, .textureView = snapshot},
                                         {.binding = 1, .buffer = pp.uniform, .size = 16}};
    const wgpu::BindGroupDescriptor bgd{.label = "menu seams", .layout = pp.bgl, .entryCount = 2, .entries = bge};
    const wgpu::BindGroup bg = ctx.device.CreateBindGroup(&bgd);
    const u32 w = layout.colorAttachments[0].width, h = layout.colorAttachments[0].height;
    pass.SetPipeline(pp.pipeline);
    pass.SetBindGroup(0, bg);
    pass.SetViewport(0.f, 0.f, float(w), float(h), 0.f, 1.f);
    pass.SetScissorRect(0, 0, w, h);
    pass.Draw(12);
}

// After a run of tiles (and their copies): blend the seams on what is in the EFB now.
void seamBlend() {
    s_seamPending = false;
    if (aurora::gfx::is_offscreen()) return;
    if (s_seamType == aurora::gfx::InvalidDrawType)
        s_seamType = aurora::gfx::register_draw_type({.label = "menu seams", .draw = seamDraw});
    static const float band = [] {
        const char* e = getenv("R2_SEAM_BAND");  // tuning: fraction of the height (0 = off)
        return e ? float(atof(e)) : kSeamBand;
    }();
    if (band <= 0.f) return;
    aurora::gfx::ResolvedTargets out;
    if (!aurora::gfx::resolve_pass({.color = true}, out) || !out.color) return;
    SeamPayload sp{out.color.Get(), band};
    wgpuTextureViewAddRef(sp.snapshot);
    if (!aurora::gfx::push_custom_draw(s_seamType, &sp, sizeof sp)) wgpuTextureViewRelease(sp.snapshot);
}

// --- SELECT GAME's X-wing -----------------------------------------------------------------
// SELECT GAME shows an X-wing from behind (or below) as three orthographic CMPR sprites: the
// upper and the lower wing (560x160, rotated by their position matrices) and then the fuselage
// (224x256), right of the menu with both wings reaching left. In widescreen the picture goes
// on right of the fuselage, where the other two wings belong: each wing is drawn again,
// mirrored about the fuselage's center line (projection x scale negated, culling swapped for
// the flipped winding), so it moves and turns with the original. The fuselage comes after
// the wings, so the axis is the wing's center plus the offset to the fuselage measured before
// (the sprites move together).
bool s_wingSeen = false;  // this frame
float s_wingCenter = 0.f;
bool s_wingOffsetKnown = false;
float s_wingOffset = 0.f;  // fuselage center - wing center (NDC)

// The draw's extent in (4:3) NDC: its positions through the current position matrix and
// projection. Plain formats only: no per-vertex matrix index.
bool drawExtent(const u8* p, u32 len, float& minX, float& maxX, float& minY, float& maxY) {
    const u32 fmt = p[0] & 7, count = be16(p + 1);
    if (!count || !s_projKnown || (s_vcdLo & 1)) return false;
    const u32 vs = (len - 3) / count;
    const u32 A = s_vatA[fmt];
    const u32 posType = (s_vcdLo >> 9) & 3, compType = (A >> 1) & 7, comps = (A & 1) ? 3 : 2;
    const u32 cs = compSize(compType);
    if (!posType || !cs) return false;
    const float scale = 1.f / float(1u << ((A >> 4) & 0x1F));
    const u32 off = u32(__builtin_popcount((s_vcdLo >> 1) & 0xFF));  // texture matrix indices
    const float* m = &s_xfMtx[(s_cpMtxA & 0x3F) * 4];
    const float p0 = asFloat(s_xfProj[0]), p1 = asFloat(s_xfProj[1]);
    const float p2 = asFloat(s_xfProj[2]), p3 = asFloat(s_xfProj[3]);
    minX = minY = 1e30f;
    maxX = maxY = -1e30f;
    for (u32 i = 0; i < count; i++) {
        const u8* d = p + 3 + i * vs + off;
        if (posType >= 2) {
            const u32 idx = posType == 2 ? d[0] : be16(d);
            d = physPtr(s_arrays[0].base + idx * s_arrays[0].stride, comps * cs);
            if (!d) return false;
        }
        float v[3] = {0.f, 0.f, 0.f};
        for (u32 c = 0; c < comps; c++) {
            const u8* q = d + c * cs;
            switch (compType) {
            case 0: v[c] = float(q[0]) * scale; break;
            case 1: v[c] = float(s8(q[0])) * scale; break;
            case 2: v[c] = float(be16(q)) * scale; break;
            case 3: v[c] = float(s16(be16(q))) * scale; break;
            default: v[c] = asFloat(be32(q)); break;
            }
        }
        const float ex = m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3];
        const float ey = m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7];
        float x, y;
        if (s_xfProj[6]) {
            x = p0 * ex + p1;
            y = p2 * ey + p3;
        } else {
            const float ez = m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11];
            if (ez >= 0.f) return false;
            x = (p0 * ex + p1 * ez) / -ez;
            y = (p2 * ey + p3 * ez) / -ez;
        }
        minX = std::min(minX, x);
        maxX = std::max(maxX, x);
        minY = std::min(minY, y);
        maxY = std::max(maxY, y);
    }
    return true;
}
bool drawExtentX(const u8* p, u32 len, float& minX, float& maxX) {
    float minY, maxY;
    return drawExtent(p, len, minX, maxX, minY, maxY);
}

// the draw at p (already sent once): a wing gets its mirror image
void xwingDraw(const u8* p, u32 len) {
    if (!s_menuTiling || !s_projKnown || s_xfProj[6] == 0) return;
    const u32 img = s_bp[0x88];
    if (((img >> 20) & 0xF) != 0xE) return;  // CMPR
    const u32 w = (img & 0x3FF) + 1, h = ((img >> 10) & 0x3FF) + 1;
    const bool wing = w == 560 && h == 160, body = w == 224 && h == 256;
    if (!wing && !body) return;
    float x0, x1;
    if (!drawExtentX(p, len, x0, x1)) return;
    const float c = (x0 + x1) * 0.5f;
    if (body) {
        if (s_wingSeen) {
            s_wingOffset = c - s_wingCenter;
            s_wingOffsetKnown = true;
        }
        return;
    }
    s_wingSeen = true;
    s_wingCenter = c;
    if (!s_wingOffsetKnown || !tileCopies()) return;
    const u32 gen = s_bp[0x00] & 0xFFFFFF, cull = (gen >> 14) & 3;
    const bool swap = cull == 1 || cull == 2;
    if (swap) bpFull((gen & ~(3u << 14)) | ((3 - cull) << 14));
    sendProjection(0.f, true, c + s_wingOffset);
    fifo::write_data(p, len);
    fifo::finish_draw();
    sendProjection();
    if (swap) bpFull(gen);
}

// --- full-frame cards in widened views ------------------------------------------------------
// The crawl's "A long time ago..." card is one perspective quad (640x384 CMPR: blue text on
// black, clamped) placed to fill the cinematic's own 2.105:1 view edge to edge. Widescreen opens
// that view, and on displays wider than 2.105 (21:9, 32:9) the starfield drawn before it showed
// past its sides; on displays below about 3:2 (windows) the view opens taller and it showed above
// and below. Such a quad (four vertices covering the game's view, direct f32 positions, no indexed
// attributes) gets four extensions drawn after it: from each edge outward, every vertex carrying
// that edge's attributes (texture coordinates: the clamped edge column or row, the card's
// border). They do not overlap the card, so a fading card blends the same everywhere; where the
// view does not reach past the card they lie off-screen.
void cardFill(const u8* p, u32 len) {
    if (p[0] != 0x80 || be16(p + 1) != 4 || !s_projKnown || s_xfProj[6] != 0) return;  // one perspective quad
    const u32 lo = s_vcdLo, hi = s_vcdHi, fmt = p[0] & 7, A = s_vatA[fmt];
    if (lo & 0x1FF) return;                    // per-vertex matrix indices
    if (((lo >> 9) & 3) != 1 || ((A >> 1) & 7) != 4 || !(A & 1)) return;  // direct f32 xyz positions
    for (u32 sh = 11; sh <= 15; sh += 2)
        if (((lo >> sh) & 3) > 1) return;     // indexed normals / colors
    for (u32 t = 0; t < 8; t++)
        if (((hi >> (2 * t)) & 3) > 1) return;  // indexed texture coordinates
    const u32 vs = (len - 3) / 4;
    if (vs < 12) return;
    const float* m = &s_xfMtx[(s_cpMtxA & 0x3F) * 4];
    const float p0 = asFloat(s_xfProj[0]), p1 = asFloat(s_xfProj[1]), p2 = asFloat(s_xfProj[2]),
                p3 = asFloat(s_xfProj[3]);
    float pos[4][3], nx[4], ny[4];
    for (u32 i = 0; i < 4; i++) {
        const u8* d = p + 3 + i * vs;  // positions come first (no matrix indices)
        for (u32 c = 0; c < 3; c++) pos[i][c] = asFloat(be32(d + 4 * c));
        const float* v = pos[i];
        const float ex = m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3];
        const float ey = m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7];
        const float ez = m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11];
        if (ez >= 0.f) return;
        nx[i] = (p0 * ex + p1 * ez) / -ez;
        ny[i] = (p2 * ey + p3 * ez) / -ez;
    }
    const float minX = std::min({nx[0], nx[1], nx[2], nx[3]}), maxX = std::max({nx[0], nx[1], nx[2], nx[3]});
    const float minY = std::min({ny[0], ny[1], ny[2], ny[3]}), maxY = std::max({ny[0], ny[1], ny[2], ny[3]});
    if (minX > -0.98f || maxX < 0.98f || minY > -0.98f || maxY < 0.98f) return;  // not the whole view
    // a screen-aligned rectangle: two vertices on each side edge, two on the top and bottom
    const float tolX = 0.02f * (maxX - minX), tolY = 0.02f * (maxY - minY);
    bool left[4], top[4];
    for (u32 i = 0; i < 4; i++) {
        left[i] = nx[i] - minX < tolX;
        if (!left[i] && maxX - nx[i] >= tolX) return;
        top[i] = maxY - ny[i] < tolY;
        if (!top[i] && ny[i] - minY >= tolY) return;
    }
    u32 corners = 0;  // one vertex at each
    for (u32 i = 0; i < 4; i++) corners |= 1u << (left[i] * 2 + top[i]);
    if (corners != 15) return;
    // the vertex on the other side edge in the same row (h), on the other of top and bottom in
    // the same column (v)
    u32 partner[2][4] = {};
    for (u32 i = 0; i < 4; i++)
        for (u32 j = 0; j < 4; j++) {
            if (left[j] != left[i] && top[j] == top[i]) partner[0][i] = j;
            if (top[j] != top[i] && left[j] == left[i]) partner[1][i] = j;
        }
    constexpr float kOut = 4.f;  // how far out (card sizes): past a 32:9 screen's sides
    static std::vector<u8> buf;
    buf.assign(p, p + len);
    for (int side = 0; side < 4; side++) {  // left, right, top, bottom extensions
        const bool* edge = side < 2 ? left : top;
        const u32* other = partner[side / 2];
        for (u32 i = 0; i < 4; i++) {
            const bool onSide = edge[i] == (side % 2 == 0);
            const u32 src = onSide ? i : other[i];  // that edge's vertex in this row / column
            u8* d = buf.data() + 3 + i * vs;
            memcpy(d, p + 3 + src * vs, vs);
            if (onSide) {  // moved outward, away from the opposite edge
                const u32 o = other[i];
                for (u32 c = 0; c < 3; c++) {
                    const u32 w = asBits(pos[i][c] + (pos[i][c] - pos[o][c]) * kOut);
                    d[4 * c] = u8(w >> 24); d[4 * c + 1] = u8(w >> 16); d[4 * c + 2] = u8(w >> 8); d[4 * c + 3] = u8(w);
                }
            }
        }
        fifo::write_data(buf.data(), len);
        fifo::finish_draw();
    }
}

void tileFrameEnd() {
    s_tileRun.clear();
    s_tileRunLast = s_tileRunLastEnd = 0;
    s_tileRunOk = false;
    s_seamPending = false;
    s_wingSeen = false;
    // a screen's tiles stop being drawn: forget them (the memory may hold other textures later)
    if (s_frames % 64 == 0)
        for (auto it = s_tileTex.begin(); it != s_tileTex.end();)
            it = s_frames - it->second.lastFrame > 120 ? s_tileTex.erase(it) : std::next(it);
}
}  // namespace

// (the game thread asks these in its camera hooks, hle_game_glre64.cpp, while the bridge may be on the
// GP thread: they read what ensureFrame published after the frame's VR setup, vrPublish)
bool vrInPlay() { return s_vrPub.load(std::memory_order_relaxed) & 1; }
bool vrOnScreen() { return s_vrPub.load(std::memory_order_relaxed) & 2; }
bool vr2pWindowPlay() { return s_vr2pPub.load(std::memory_order_relaxed); }
int coop2mPlayerAlone() { return coop2mMode(); }  // (coop2m stage 1: R2_COOP_2M=p1 -> 1, =p2 -> 2; stage 2: =1 -> 3; else 0)
// VR two-player stage 2 (R2_VR_2P=1): player 2's band, the window's pixels times R2_VR_2P_RES
// (0.25-1; the window shows the band stretched to it), under the eyes in Aurora's render target
// (AuroraSetViewBand, taken at its next frame). Main thread, each frame (menu.cpp applyDisplayAspect);
// a change is sent once.
std::atomic<float> s_vr2pBandAspect{0.f};
bool vr2pAtlasOn() { return vr2pAtlas(); }
bool vr2mFromCoop() { return vr2pAtlas() && s_vr2pFromCoop; }  // (Dec 10: VR two-player came from "Two players: two monitors")
bool coopAsksVr2pOn() { return coopAsksVr2p(); }
bool cmdCrossWanted() { return crossWanted(); }  // (hle_HudElementDraw: mark the command cross's pieces)
// >>> coop2m stage 2/3 (R2_COOP_2M=1): player 2's band, sized from (in order) R2_COOP_2M_BAND=WxH (a
// test: a band without a second window), the second window's pixels (stage 3: coop2m_window.cpp),
// else the main window's; times R2_COOP_2M_RES (0.25-1: the second window then shows it scaled up).
// The main window keeps player 1's picture (Aurora patch 0157, coop::set_band_away) unless
// R2_COOP_2M_SHOW=2 (a test: the one window shows the band, as VR two-player's window does); with a
// second window the band goes there instead of the mirror (0157). Main thread, each frame (menu.cpp
// applyDisplayAspect, the same call as the VR band's); a change is sent once.
void coop2mBandPixels(int w, int h) {
    static const std::pair<int, int> fixed = [] {
        int bw = 0, bh = 0;
        const char* e = getenv("R2_COOP_2M_BAND");
        if (!(e && sscanf(e, "%dx%d", &bw, &bh) == 2 && bw >= 64 && bh >= 64 && bw <= 8192 && bh <= 8192)) bw = bh = 0;
        return std::pair<int, int>{bw, bh};
    }();
    static const float res = [] {  // (coop2m stage 5: the setting coop_two_monitors_res in percent; R2_COOP_2M_RES overrides; next start)
        const char* e = getenv("R2_COOP_2M_RES");
        const int pct = settings::get().coopTwoMonitorsRes;
        const float set = float(std::clamp(pct, 25, 100)) / 100.f;
        if (e && *e) logf("coop2m", "R2_COOP_2M_RES=%s overrides the setting (coop_two_monitors_res=%d)", e, pct);
        const float v = e && *e ? float(atof(e)) : set;
        return v >= 0.25f && v <= 1.f ? v : 1.f;
    }();
    static const bool show2 = [] {
        const char* e = getenv("R2_COOP_2M_SHOW");
        return e && strcmp(e, "2") == 0;
    }();
    const char* from = "the main window (no second window, no R2_COOP_2M_BAND)";
    bool toWindow = false;
    // >>> coop2m stage 5: no second display now (one monitor, or unplugged): the mode rests - the band's
    // shape is withdrawn (hle shapes neither camera without it, so no frame is routed from the next camera
    // update and the game plays its split screen); the band itself stays allocated if it was. A second
    // window again: the shape comes back (the same size: nothing is allocated again)
    static bool resting = false;
    // <<< coop2m stage 5
    if (fixed.first) {
        w = fixed.first, h = fixed.second;
        from = "R2_COOP_2M_BAND (a test: no second window)";
    } else {
        int sw = 0, sh = 0;
        const int second = coop2m::bandPixels(sw, sh);
        if (second < 0) return;  // (the second window is still to be made: its size first)
        if (second == 2) {  // (coop2m stage 5)
            if (!resting) {
                resting = true;
                const bool had = s_vr2pBandAspect.exchange(0.f, std::memory_order_relaxed) > 0.f;
                logf("coop2m", "two monitors rests: no second display - neither camera is shaped from the next camera update, the game "
                               "plays its split screen on the main window%s", had ? " (player 2's band stays allocated)" : "");
            }
            return;
        }
        if (second > 0) w = sw, h = sh, from = "the second window", toWindow = true;
    }
    if (w <= 0 || h <= 0) return;
    u32 bw = u32(std::max(64L, std::lround(double(w) * res))), bh = u32(std::max(64L, std::lround(double(h) * res)));
    // >>> coop2m stage 4: never wider than player 1's picture. The render target is max(picture, band) wide;
    // a band wider than the picture widens the picture's rows too, a layout that has never been right on
    // the PC (the stage 3 run: a 2176-wide main window over a 3840 band - the dumps' picture in the left
    // part of a wider image). So a narrower picture (swap onto a smaller display, F11's window) shrinks
    // the band evenly to its width; the second window scales it up (patch 0157), its shape unchanged
    u32 picW = 0, picH = 0;
    AuroraGetRenderSize(&picW, &picH);
    bool narrowed = false;
    if (picW >= 64 && bw > picW) {
        bh = u32(std::max(64L, std::lround(double(bh) * double(picW) / double(bw))));
        bw = picW;
        narrowed = true;
    }
    // <<< coop2m stage 4
    static u32 sentW = 0, sentH = 0;
    if (bw == sentW && bh == sentH) {
        if (resting) {  // (coop2m stage 5: a second window again, the same size)
            resting = false;
            s_vr2pBandAspect.store(float(bw) / float(bh), std::memory_order_relaxed);
            logf("coop2m", "two monitors again: player 2's band %ux%u as before - each player's picture from the next two-view play", bw, bh);
        }
        return;
    }
    resting = false;
    const bool first = sentW == 0;
    sentW = bw, sentH = bh;
    if (first) aurora::coop::set_band_away(!show2);  // (before the first frame that draws the band)
    AuroraSetViewBand(bw, bh);
    s_vr2pBandAspect.store(float(bw) / float(bh), std::memory_order_relaxed);
    s_vr2pBandW.store(bw, std::memory_order_relaxed), s_vr2pBandH.store(bh, std::memory_order_relaxed);
    const int msaa = settings::get().msaa >= 4 ? 4 : 1;
    u32 pw = 0, ph = 0;
    AuroraGetRenderSize(&pw, &ph);
    const double wide = double(std::max(pw, bw));
    const double px = wide * double(bh) + (wide - double(pw)) * double(ph);
    const double mib = ((12.0 * msaa + (msaa > 1 ? 4.0 : 0.0)) * px + 4.0 * double(bw) * double(bh)) / double(1u << 20);
    logf("coop2m", "player 2's band %ux%u under the picture %ux%u (%s %dx%d, resolution %g%s; shape %.4f); about %.0f MiB more "
                   "render target (MSAA %dx); %s", bw, bh, pw, ph, from, w, h, double(res),
         narrowed ? ", held to the picture's width" : "", double(bw) / double(bh), mib, msaa,
         show2 ? "the one window shows the band (R2_COOP_2M_SHOW=2, a test)"
         : toWindow ? "the second window shows it in play, the main window player 1's picture"
                    : "the main window shows player 1's picture; the band is shown nowhere (dumps: gx_frame_<n>_p2.png)");
}
// <<< coop2m stage 2/3
// >>> vr2m: VR + two monitors (notes vr2m_stages.md; Sam, Dec 9 13:38). With VR two-player on and a
// second display, player 2 plays on a borderless window of their own there (coop2m_window.cpp's second
// window and its present target, Aurora 0156) and the game's window, for people watching, shows a copy
// of player 1's left eye (Aurora 0159: a texture copy of the eye already drawn for the headset, at the
// eye's own shape with black bars; nothing is drawn again). Player 2's band is sized to the second
// window and goes there in routed play (0157's band away); out of play both windows show the game's flat
// picture - the headset's screen shows the same (0153). One display at the start, or the second one
// unplugged: VR two-player as without this (the band in the game's window, 0152). Switch: the setting
// vr_two_player_two_monitors with vr_two_player on (R2_VR_2M=1/0 overrides, logged); decided once at
// the start, as vr_two_player. Off: nothing below runs - vr2pWindowPixels is the VR two-player one.
bool vr2mWanted() {
    static const bool on = [] {
        if (!vr2pAtlas()) return false;  // (VR two-player off, or without VR / the stereo test: logged there)
        const bool fromCoop2m = coopAsksVr2p();  // (Dec 10: see vr2pAtlas)
        const bool setting = settings::get().vrTwoPlayerTwoMonitors || fromCoop2m;
        const char* e = getenv("R2_VR_2M");
        bool want = setting;
        const char* from = settings::get().vrTwoPlayerTwoMonitors ? "vr_two_player_two_monitors=1 (the setting)"
                                                                   : "coop_two_monitors=1 with VR on (\"Two players: two monitors\")";
        if (e && *e) {
            want = strcmp(e, "1") == 0;
            from = "R2_VR_2M=1";
            if (want != setting)
                logf("vr2m", "R2_VR_2M=%s overrides the setting (%s=%d): VR + two monitors %s", e,
                     settings::get().vrTwoPlayerTwoMonitors || !fromCoop2m ? "vr_two_player_two_monitors" : "coop_two_monitors with VR",
                     int(setting), want ? "on" : "off");
        }
        if (!want) return false;
        logf("vr2m", "%s (VR + two monitors): with a second display player 2 plays on a window of their own there and the game's "
                     "window shows a copy of player 1's left eye (fitted, bars); out of play both show the game's picture, as the "
                     "headset's screen; with one display VR two-player as without it", from);
        return true;
    }();
    return on;
}
// (main thread) which window player 2's band goes to: the second one (band away, the main window an
// eye's copy) or the game's own (VR two-player's rule); Aurora told on a change, logged
void vr2mRoute(bool second, int w, int h) {
    static int state = -1;
    if (state == int(second)) return;
    const bool first = state < 0;
    state = int(second);
    aurora::coop::set_band_away(second);           // (0157: the band to the second window in a frame that drew it)
    aurora::coop::set_eye_to_main(second ? 0 : -1);  // (0159: the left eye's copy in the game's window)
    if (second)
        logf("vr2m", "%splayer 2 on the second window (%dx%d), the game's window a copy of player 1's left eye in play; out of play "
                     "both the game's picture", first ? "" : "two monitors again: ", w, h);
    else
        logf("vr2m", "%s: player 2 in the game's window (VR two-player on one monitor)",
             first ? "no second window at the start (one display, or the coop2m line says why)" : "the second window is gone");
}
// <<< vr2m
void vr2pWindowPixels(int w, int h) {
    if (coop2mBoth()) [[unlikely]] {  // (coop2m stage 2/3: its own band, above)
        coop2mBandPixels(w, h);
        return;
    }
    if (!vr2pAtlas() || w <= 0 || h <= 0) return;
    // >>> vr2m: the band at the second window's pixels while it is there (times the resolution below);
    // without it the game window's, as VR two-player. Unplugged after it was sized: kept as it is (no
    // new allocation; the game's window shows it fitted, 0152), sized again only if a window of
    // another size comes back.
    bool vr2mSecond = false;
    if (vr2mWanted()) [[unlikely]] {
        int sw = 0, sh = 0;
        const int second = coop2m::bandPixels(sw, sh);
        if (second < 0) return;  // (the second window is still to be made, or minimized: its size first)
        vr2mSecond = second == 1;
        vr2mRoute(vr2mSecond, sw, sh);
        if (vr2mSecond) w = sw, h = sh;
        else if (s_vr2pBandAspect.load(std::memory_order_relaxed) > 0.f) return;  // (sized already: kept)
    }
    // <<< vr2m
    static const float res = [] {  // (stage 6: the setting vr_two_player_res in percent; R2_VR_2P_RES overrides; from the next start)
        const char* e = getenv("R2_VR_2P_RES");
        const float set = float(std::clamp(settings::get().vrTwoPlayerRes, 25, 100)) / 100.f;
        const float v = e && *e ? float(atof(e)) : set;
        if (e && *e) logf("vr2p", "R2_VR_2P_RES=%s overrides the setting (vr_two_player_res=%d)", e, settings::get().vrTwoPlayerRes);
        return v >= 0.25f && v <= 1.f ? v : 1.f;
    }();
    const u32 bw = u32(std::max(64L, std::lround(double(w) * res))), bh = u32(std::max(64L, std::lround(double(h) * res)));
    static u32 sentW = 0, sentH = 0;
    if (bw == sentW && bh == sentH) return;
    sentW = bw, sentH = bh;
    AuroraSetViewBand(bw, bh);
    s_vr2pBandAspect.store(float(bw) / float(bh), std::memory_order_relaxed);
    s_vr2pBandW.store(bw, std::memory_order_relaxed), s_vr2pBandH.store(bh, std::memory_order_relaxed);
    // (memory: color, depth and normal at the MSAA count, the resolved color, and the XFB's part)
    // (the target grows to max(picture, band) wide and by the band's rows: the rows are that wide; a
    // band wider than the picture widens the picture's rows too. The band stays allocated while the
    // switch is on, in and out of play: resizing the target at every switch would remake every
    // target and leave the first routed frame without a band)
    const int msaa = settings::get().msaa >= 4 ? 4 : 1;
    u32 pw = 0, ph = 0;
    AuroraGetRenderSize(&pw, &ph);
    const double wide = double(std::max(pw, bw));
    const double px = wide * double(bh) + (wide - double(pw)) * double(ph);
    const double mib = ((12.0 * msaa + (msaa > 1 ? 4.0 : 0.0)) * px + 4.0 * double(bw) * double(bh)) / double(1u << 20);
    logf("vr2p", "atlas: player 2's band %ux%u under the eyes (the %s %dx%d, R2_VR_2P_RES %g; shape %.4f); about %.0f MiB more "
                 "render target (MSAA %dx)", bw, bh, vr2mSecond ? "second window (VR + two monitors)" : "window", w, h, double(res),
         double(bw) / double(bh), mib, msaa);
}
float vr2pBandAspect() { return s_vr2pBandAspect.load(std::memory_order_relaxed); }

// --- VR two-player stage 5: the window's own pacing, both cadences (R2_VR_2P=1) --------------
// One game, two displays. The headset's frames run on their own thread (R2_VR_PACE, the default with
// VR): xrWaitFrame there is the only wait tied to a display's clock, and the game's thread never
// waits on it. The window is the game's own swapchain, presented on Aurora's render thread after the
// frame's eyes were handed to the headset (frameEncode / frameSubmitted). It presents without vsync
// (cfg.vsync = false: Aurora picks mailbox, else immediate), so it does not wait on the monitor; but
// if the only present mode offered can wait (FIFO), a present would hold the render thread - and with
// it the headset's next picture and the game's next frame. Aurora patch 0154 paces the window's
// presents so it never does: with a mode that can wait, at most the window display's refresh rate
// (a budget of 2 presents), a present skipped when the budget is empty (the window keeps its last
// picture: it drops a frame, the headset does not); no present at all while the window is minimized.
// This block (main thread: endFrameOnMain, beginFrameOnMain) feeds Aurora the window's state and
// display refresh, and logs both cadences every 30 s. R2_VR_2P unset: none of it runs.
// Test values: R2_VR_2P_PRESENT=vsync (the window presents with vsync: FIFO, the mode that can wait),
// R2_VR_2P_TEST_MINIMIZE=<retrace>[,<retrace>] (the window minimized, then shown again),
// R2_VR_2P_WINDOW_HZ=<Hz> (the window held to that many presents a second in any present mode, as on
// a monitor of that refresh; unset: the setting vr_two_player_window_hz, 60 by default; 0: no cap),
// R2_VR_2P_BUDGET=0 (no budget: with R2_VR_2P_PRESENT=vsync it shows
// what a present that waits does to the headset and the game - the control run).
// The window itself: borderless on the main display by default (SDL's fullscreen: the desktop's
// mode, no mode change), R2_VR_2P_WINDOWED=1 a window; R2_WINDOW (a test size) a window too.
bool vr2pBorderless() {
    static const bool on = [] {
        if (!vr2pAtlas()) return false;
        if (envFlag("R2_VR_2P_WINDOWED")) {
            logf("vr2p", "the window: a window (R2_VR_2P_WINDOWED=1)");
            return false;
        }
        if (settings::get().vrTwoPlayerWindowed && !getenv("R2_VR_2P_WINDOWED")) {  // (stage 6: the setting; R2_VR_2P_WINDOWED=0 overrides it)
            logf("vr2p", "the window: a window (the setting vr_two_player_windowed=1)");
            return false;
        }
        if (getenv("R2_WINDOW")) {
            logf("vr2p", "the window: a window of R2_WINDOW's size (a test size; without it borderless on the main display)");
            return false;
        }
        // (vr2m: vr_two_player_display is player 2's second window's display; the game's window stays on the main one)
        logf("vr2p", "the window: borderless on %s (vr_two_player_windowed=1 or R2_VR_2P_WINDOWED=1 for a window; F11 switches)",
             settings::get().vrTwoPlayerDisplay > 0 && !vr2mWanted() ? "the display chosen (vr_two_player_display)" : "the main display");
        return true;
    }();
    return on;
}
bool s_vr2pBorderlessHeld = true;  // (main thread) until F11 switches: the setting's windowed mode does not undo it
// (coop2m stage 5: also two monitors' main window, borderless on its display from the start - the defect of the
// stage 3 run: applyDisplaySettings made it the settings' 4:3 window again)
bool vr2pBorderlessHeld() { return s_vr2pBorderlessHeld && (vr2pBorderless() || coop2m::mainBorderless()); }
void vr2pBorderlessRelease() { s_vr2pBorderlessHeld = false; }
// Stage 6: player 2's window on the display the setting names (vr_two_player_display: the n-th display
// as SDL lists them; 0 the main display, where the window opens anyway). Main thread, once, after
// Aurora made the window and before applyDisplaySettings: SDL moves a borderless (desktop
// fullscreen) window to another display by its position, and centers a plain one there. A display
// that is not there (unplugged) leaves the window where it opened, logged. Not with R2_WINDOW (test
// runs keep their window where it was).
void vr2pPlaceWindow() {
    if (!vr2pAtlas() || getenv("R2_WINDOW")) return;
    // (vr2m: vr_two_player_display names player 2's display, where the second window opens -
    // coop2m_window.cpp chooseDisplay; the game's window, the eye's copy, stays where it opened)
    if (vr2mWanted()) [[unlikely]] return;
    const int want = settings::get().vrTwoPlayerDisplay;
    SDL_Window* win = aurora_get_window();
    if (want <= 0 || !win) return;
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    const SDL_DisplayID id = ids && want <= n ? ids[want - 1] : 0;
    SDL_free(ids);
    if (!id) {
        logf("vr2p", "the window: display %d (vr_two_player_display) is not there (%d display%s): it stays on the main display", want,
             n, n == 1 ? "" : "s");
        return;
    }
    SDL_SetWindowPosition(win, int(SDL_WINDOWPOS_CENTERED_DISPLAY(id)), int(SDL_WINDOWPOS_CENTERED_DISPLAY(id)));
    SDL_SyncWindow(win);
    const char* name = SDL_GetDisplayName(id);
    logf("vr2p", "the window: on display %d (%s) as vr_two_player_display asks; now on display %u", want, name ? name : "?",
         unsigned(SDL_GetDisplayForWindow(win)));
}

struct Vr2pPacing {
    u64 frames = 0;                  // game frames ended (pictures made)
    double beginMs = 0.0, beginMax = 0.0, endMs = 0.0, endMax = 0.0;
    u64 beginOver = 0, endOver = 0;  // over 2 ms
};
Vr2pPacing s_vr2pPacing;  // (main thread)
void vr2pPacingBegin(s64 ns) {
    const double ms = double(ns) / 1e6;
    auto& p = s_vr2pPacing;
    p.beginMs += ms, p.beginMax = std::max(p.beginMax, ms), p.beginOver += ms > 2.0;
}
const char* vr2pPresentModeName(u32 mode) {
    switch (wgpu::PresentMode(mode)) {
    case wgpu::PresentMode::Fifo: return "FIFO (vsync: can wait; paced)";
    case wgpu::PresentMode::FifoRelaxed: return "FIFO relaxed (vsync: can wait; paced)";
    case wgpu::PresentMode::Immediate: return "immediate (never waits; may tear)";
    case wgpu::PresentMode::Mailbox: return "mailbox (never waits; the newest picture at each refresh)";
    default: return mode ? "other" : "none yet";
    }
}
// (vr2m: the cap while it bites, for the second window's pacing too - coop2m_window.cpp; main thread)
float s_vr2pCapNow = 0.f;
float vr2pWindowCapNow() { return s_vr2pCapNow; }
// (main thread, each frame's end with R2_VR_2P=1) endNs: aurora_end_frame's time
void vr2pPacingFrame(s64 endNs) {
    using Clock = std::chrono::steady_clock;
    auto& p = s_vr2pPacing;
    const double ms = double(endNs) / 1e6;
    p.frames++;
    p.endMs += ms, p.endMax = std::max(p.endMax, ms), p.endOver += ms > 2.0;
    // the window's state and display: Aurora told on a change
    static const bool vsyncTest = [] {
        const char* e = getenv("R2_VR_2P_PRESENT");
        const bool v = e && strcmp(e, "vsync") == 0;
        if (v) logf("vr2p", "R2_VR_2P_PRESENT=vsync (a test): the window presents with vsync (FIFO), the mode that can wait; paced");
        return v;
    }();
    // The window's cap (Sam, Dec 9: "the flat screen capped at a runnable 60, while the headset gets its
    // 90"): at most this many presents a second in every present mode, on any monitor - a 120 or 144 Hz
    // one included. R2_VR_2P_WINDOW_HZ=<Hz> wins (0: no cap), else the setting vr_two_player_window_hz
    // (60 by default; 0: no cap). The cap only bites while the game makes more frames a second than it
    // allows (R2_GAME_HZ raised, a cutscene skip): at the game's own 59.94 every game frame is presented
    // already, one present per frame, so no budget runs and no frame is dropped to timing jitter.
    static const float capHz = [] {
        const char* e = getenv("R2_VR_2P_WINDOW_HZ");
        const bool env = e && *e;
        const float v = env ? float(atof(e)) : float(settings::get().vrTwoPlayerWindowHz);
        const char* from = env ? "R2_VR_2P_WINDOW_HZ" : "the setting vr_two_player_window_hz";
        if (v > 1.f)
            logf("vr2p", "the window presents at most %g times a second in any present mode, on any monitor (%s; the game's own "
                         "59.94 a second is presented whole; the headset keeps its own refresh)", double(v), from);
        else
            logf("vr2p", "the window's cap is off (%s=0): it presents every game frame (paced only in a present mode that can wait)",
                 from);
        return v > 1.f ? v : 0.f;
    }();
    static const bool budgetOff = [] {
        const char* e = getenv("R2_VR_2P_BUDGET");
        const bool off = e && *e == '0';
        if (off) logf("vr2p", "R2_VR_2P_BUDGET=0 (a test): no budget - a window present may wait for the monitor (counted only)");
        return off;
    }();
    static SDL_DisplayID shownOn = 0;
    static float displayHz = 0.f;
    static int state = -1;  // 0 shown, 1 minimized, 2 hidden, 3 occluded (presents go on: logged only)
    static bool sent = false;
    SDL_Window* win = aurora_get_window();
    // Test value R2_VR_2P_TEST_MINIMIZE=<retrace>[,<retrace>]: the window minimized at the first retrace
    // and shown again at the second (stage 5's run 2: the minimized window without anyone at the PC)
    static const std::pair<u64, u64> minimizeTest = [] {
        unsigned long long a = 0, b = 0;
        const char* e = getenv("R2_VR_2P_TEST_MINIMIZE");
        if (e && sscanf(e, "%llu,%llu", &a, &b) >= 1 && a)
            logf("vr2p", "R2_VR_2P_TEST_MINIMIZE (a test): the window minimized at retrace %llu, shown again at %llu", a, b);
        return std::pair<u64, u64>{u64(a), u64(b)};
    }();
    if (minimizeTest.first && win) [[unlikely]] {
        static int step = 0;
        const u64 r = u64(viNow().retraces);
        if (step == 0 && r >= minimizeTest.first) {
            step = 1;
            logf("vr2p", "R2_VR_2P_TEST_MINIMIZE: minimizing the window at retrace %llu", (unsigned long long)r);
            SDL_MinimizeWindow(win);
        } else if (step == 1 && minimizeTest.second && r >= minimizeTest.second) {
            step = 2;
            logf("vr2p", "R2_VR_2P_TEST_MINIMIZE: showing the window again at retrace %llu", (unsigned long long)r);
            SDL_RestoreWindow(win);
        }
    }
    const SDL_WindowFlags f = win ? SDL_GetWindowFlags(win) : 0;
    const int now = (f & SDL_WINDOW_MINIMIZED) ? 1 : (f & SDL_WINDOW_HIDDEN) ? 2 : (f & SDL_WINDOW_OCCLUDED) ? 3 : 0;
    static const char* const kState[] = {"shown", "minimized", "hidden", "occluded"};
    if (now != state) {
        logf("vr2p", "pacing: the window %s%s at frame %llu: %s", state < 0 ? "starts " : "", kState[now], (unsigned long long)s_frames,
             now == 1 || now == 2 ? "no window presents until it is shown again; the headset goes on"
             : now == 3 ? "the system says nobody sees it (presents go on)" : "presents");
        state = now;
        aurora::vr::set_window_hidden(now == 1 || now == 2);
    }
    if (const SDL_DisplayID d = win ? SDL_GetDisplayForWindow(win) : 0; d && d != shownOn) {
        shownOn = d;
        const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(d);
        displayHz = m ? m->refresh_rate : 0.f;
        const char* name = SDL_GetDisplayName(d);
        logf("vr2p", "pacing: the window is on display %u (%s): %dx%d at %.2f Hz%s", unsigned(d), name ? name : "?", m ? m->w : 0,
             m ? m->h : 0, double(displayHz), displayHz > 0.f ? "" : " (refresh not known: presents not budgeted)");
        sent = false;
    }
    // the cap bites while the game's retrace rate is over it (1% margin: 60 for a 59.94 game never bites)
    static bool capBites = false;
    if (const double gameHz = viRate(); (capHz > 0.f && gameHz > double(capHz) * 1.01) != capBites) {
        capBites = !capBites;
        sent = false;
        s_vr2pCapNow = capBites ? capHz : 0.f;  // (vr2m)
        static int logged = 0;
        if (logged++ < 8)
            logf("vr2p", "pacing: the game at %.2f Hz at frame %llu: %s", gameHz, (unsigned long long)s_frames,
                 capBites ? "over the window's cap: the window presents at most the cap a second (the rest skipped by the budget)"
                          : "within the window's cap: one present per game frame");
    }
    if (!sent) {
        sent = true;
        aurora::vr::WindowPacing wp;
        wp.on = true;
        // capped: the cap, or the display's refresh when that is lower (a mode that can wait never
        // waits); else the display's refresh, budgeted only in a mode that can wait (stage 5)
        wp.refreshHz = budgetOff ? 0.f : capBites ? (displayHz > 1.f ? std::min(capHz, displayHz) : capHz) : displayHz;
        wp.budgetAlways = capBites;
        wp.vsync = vsyncTest;
        aurora::vr::set_window_pacing(wp);
    }
    // both cadences, every 30 s
    static Clock::time_point last = Clock::now();
    static vr::xr::Cadence prev{};
    const Clock::time_point t = Clock::now();
    const double secs = std::chrono::duration<double>(t - last).count();
    if (secs < 30.0) return;
    last = t;
    const aurora::vr::WindowPresentStats w = aurora::vr::take_window_present_stats();
    const vr::xr::Cadence c = vr::xr::cadence();
    const u64 hf = c.frames - prev.frames;
    const double n = double(std::max<u64>(1, p.frames));
    logf("vr2p", "pacing %.0f s: game %llu frames (%.1f a second), waiting at a frame's start avg %.2f ms max %.1f (%llu over 2 ms), "
                 "Aurora's frame end avg %.2f ms max %.1f (%llu over 2 ms); headset (%s) %llu frames (%.1f a second, period %.2f ms): "
                 "%llu with a new picture, %llu the last one again, %llu without, %llu ended late, %llu refreshes missed, the longest "
                 "time between two frames %.1f ms; window %llu presents (%.1f a second), %llu skipped while minimized/hidden, %llu "
                 "skipped by the budget (%s), %llu not taken by the surface, a present avg %.2f ms max %.1f (%llu over 2 ms), the "
                 "longest time between two presents %.1f ms, present mode %s, %s on a %.2f Hz display, the window's cap %g a second "
                 "(0: none)",
         secs, (unsigned long long)p.frames, double(p.frames) / secs, p.beginMs / n, p.beginMax, (unsigned long long)p.beginOver,
         p.endMs / n, p.endMax, (unsigned long long)p.endOver, c.paced ? "frame thread" : "R2_VR_PACE=0: the game's thread",
         (unsigned long long)hf, double(hf) / secs, c.periodMs, (unsigned long long)(c.fresh - prev.fresh),
         (unsigned long long)(c.again - prev.again), (unsigned long long)(c.none - prev.none), (unsigned long long)(c.late - prev.late),
         (unsigned long long)(c.missed - prev.missed), c.maxGapMs, (unsigned long long)w.presented, double(w.presented) / secs,
         (unsigned long long)w.skippedHidden, (unsigned long long)w.skippedBudget,
         budgetOff ? "off: R2_VR_2P_BUDGET=0" : capBites ? "the window's cap, every mode" : "only in a mode that can wait", (unsigned long long)w.unavailable,
         w.presented ? w.callMsSum / double(w.presented) : 0.0, w.callMsMax, (unsigned long long)w.slow, w.intervalMsMax,
         vr2pPresentModeName(w.presentMode), kState[std::max(0, state)], double(displayHz), double(capHz));
    prev = c;
    p = Vr2pPacing{};
}

// F10 or its controller hotkey (hotkeys.cpp): dump the next two frames' GX commands to the user
// folder's logs (gx_frame_<n>.txt) with their pictures, for a picture that comes out wrong
void requestFrameDump() {
    GpBracket own;
    gpAssertOwner("requestFrameDump");
    if (s_dump || s_dumpFrame != ~0ull) {  // (one at a time)
        static int dropped = 0;
        if (dropped++ < 20) logf("gfx", "F10: pressed while frame %llu is still being captured: not taken (press again after \"Frame captured\")",
                                 (unsigned long long)s_dumpFrame);
        return;
    }
    s_dumpFrame = s_frames + 1;
    // R2_F10_FRAMES=<n> (2-60, default 2): F10 dumps that many frames in a row (playtest, Dec 3: the bomb
    // sight's stutter needs a run of frames)
    static const u64 kF10Frames = [] {
        const char* e = getenv("R2_F10_FRAMES");
        const long n = e && *e ? strtol(e, nullptr, 10) : 2;
        return u64(std::clamp(n, 2L, 60L));
    }();
    s_dumpCount = kF10Frames;
    logf("gfx", "F10: dumping frames %llu-%llu", (unsigned long long)s_dumpFrame, (unsigned long long)(s_dumpFrame + s_dumpCount - 1));
}


void markSessionClean() { sessionClean(); }

void setMenuTiling(bool on) {
    GpBracket own;  // (the Rogue Leader build's hook; Rebel Strike calls it in endFrame, a main job)
    gpAssertOwner("setMenuTiling");
    if (on == s_menuTiling) return;
    s_menuTiling = on;
    s_tileTex.clear();
    s_tileRun.clear();
    s_tileRunOk = false;
    s_seamPending = false;
    s_wingOffsetKnown = false;
}

// ---------------------------------------------------------------------------------------
// EFB peeks
// ---------------------------------------------------------------------------------------
// Rebel Strike tests each engine glow and lens flare for occlusion (0x8000AE74, in a draw-sync
// callback once the scene is drawn): it projects the glow's center, reads the EFB's depth there
// with a GXPeekZ and compares it with the glow's own. EFB reads used to give 0 here, so every
// test came out the same way and every glow was drawn: the glows of engines on the far side of a
// hull, or of ships behind another ship or the Destrillion ring, showed as discs floating next
// to the ship in front (a playtest's Deception at Destrillion frame 16665: the landing ships' engines).
// The depth is now read back from Aurora's EFB (AuroraReadbackCapturePeeks): a frame or two
// late, as Aurora's readback is, and found again by the peek's place in the frame's sequence
// (the same glows are tested in the same order each frame). The peeks of one burst (no GX
// command between them: the EFB is the same) go in one capture, sent before the next command.
// The setting glow_occlusion (on by default; off is the speed suggestion for the Deck, issue #7) turns the reads on;
// R2_NO_EFB_PEEKS=1 / =0 forces them off / on whatever the setting says (A/B).
//
// In the 16-bit depth format (PE control's pixel format 2, RGB565_Z16: the anti-aliased format
// the letterboxed in-engine cinematics render in) the console's EFB holds each depth compressed
// to 16 bits, and that is what a peek returns: the game passes it through GXDecompressZ16 with
// the frame's Z format (0x8000AF14) before it compares. Given the 24-bit depth there, the
// decompression took four of its middle bits for the exponent and came out at about 0xFFF800
// whatever was in front, further away than any glow: every glow of a cinematic passed its test
// (a playtest's Yavin intro, frame 24893: an engine's star over the TIE fighter in front of it; issue
// #16). Such a peek is now compressed as GXCompressZ16 does. R2_PEEK_Z16=0: 24 bits as before.
namespace {
// GXCompressZ16: linear (0), or 14 / 13 / 12 bits after a count of the leading ones (near, mid,
// far), which keeps the precision toward the far plane where a perspective depth crowds.
u32 compressZ16(u32 z24, u32 zfmt) {
    z24 &= 0xFFFFFF;
    u32 ones = 0;
    while (ones < 24 && (z24 & (0x800000u >> ones))) ones++;
    switch (zfmt & 7) {
    case 1: { const u32 e = std::min(ones, 3u); return ((z24 >> (e == 3 ? 7 : 9 - e)) & 0x3FFF) | (e << 14); }
    case 2: { const u32 e = std::min(ones, 7u); return ((z24 >> (e == 7 ? 4 : 10 - e)) & 0x1FFF) | (e << 13); }
    case 3: { const u32 e = std::min(ones, 12u); return ((z24 >> (e == 12 ? 0 : 11 - e)) & 0xFFF) | (e << 12); }
    default: return (z24 >> 8) & 0xFFFF;
    }
}
constexpr u32 kPeekBursts = 8;
std::vector<AuroraReadbackPeekRequest> s_peekPending;
AuroraReadbackStream s_peekStreams[kPeekBursts] = {};
// Answers arrive a frame or more late and are keyed by the peek's place in the frame (burst << 16 |
// index), so an answer is only used for a peek at about the same spot: when glows come and go (split
// screen versus, where both players' glows are peeked in one frame) the Nth peek can be a different
// glow, and taking its answer let a glow shine through what was in front of it for a moment.
struct PeekAnswer { u32 z; u16 x, y; u64 frame; };
std::unordered_map<u64, PeekAnswer> s_peekLast;
std::unordered_map<u64, std::pair<u16, u16>> s_peekAt;  // key -> where the pending peek was taken
u64 s_peekFrame = ~0ull;
u32 s_peekBurst = 0, s_peekIndex = 0;
bool s_peekFailed = false;

void flushPeeks() {
    if (s_peekPending.empty()) return;
    const u32 b = s_peekBurst % kPeekBursts;
    if (!s_peekStreams[b]) s_peekStreams[b] = AuroraReadbackCreateStream();
    if (!AuroraReadbackCapturePeeks(s_peekStreams[b], s_peekPending.data(), u32(s_peekPending.size())) &&
        !s_peekFailed) {
        s_peekFailed = true;
        logf("gfx", "EFB peeks: Aurora refused the capture (readback unavailable?): depth reads stay 0");
    }
    s_peekPending.clear();
    s_peekBurst++;
}
}  // namespace

u32 efbPeekZ(u32 x, u32 y) {
    // (the game's draw-done callback: the GP is stopped at its breakpoint then, so at stage 3 the
    // stop does not wait; the capture still goes out with the first command after the kick)
    GpBracket own;
    gpAssertOwner("efbPeekZ");
    static const int forced = [] {
        const char* e = getenv("R2_NO_EFB_PEEKS");
        return e && *e ? (*e != '0' ? 0 : 1) : -1;  // 0 off, 1 on, -1 the setting
    }();
    if (forced == 0 || (forced < 0 && !settings::get().glowOcclusion)) return 0;
    // (R2_VR_2P=window: player 2's half is the frame; =1, stage 2: each player's half is their frame,
    // player 2's read from their band. The answers are remembered at the game's own point, so the
    // two halves' answers never stand in for each other.)
    const u32 gameX = x, gameY = y;
    const u8 peekOwner = vr2pPeekMap(x, y);
    // (coop2m stage 1, =p1: keyed at the game's point as the atlas, so player 1's mapped answers and
    // player 2's unmapped ones never stand in for each other)
    const bool atlasPeek = vr2pP1AsFrame() && peekOwner != 0;  // (coop2m stage 2: =1 too)
    const u32 keyX = atlasPeek ? gameX : x, keyY = atlasPeek ? gameY : y;
    if (s_peekFrame != s_frames) {
        flushPeeks();
        s_peekFrame = s_frames;
        s_peekBurst = 0;
        s_peekIndex = 0;
    }
    const u32 b = s_peekBurst % kPeekBursts;
    const u64 key = u64(b) << 16 | (s_peekIndex++ & 0xFFFF);
    u32 z = 0;
    if (s_peekStreams[b]) {
        AuroraReadbackDest d{key, &z, sizeof z, GX_FALSE};
        const auto at = s_peekAt.find(key);
        if (at != s_peekAt.end() && AuroraReadbackGet(s_peekStreams[b], &d, 1) && d.found)
            s_peekLast[key] = {z, at->second.first, at->second.second, s_frames};
    }
    // The answer for this peek's place if it was taken near here; otherwise the nearest recent answer
    // near here; otherwise 0 (in front of everything: the glow stays hidden for that frame).
    constexpr int kNear = 12;     // EFB pixels
    constexpr u64 kRecent = 4;    // frames
    const auto near = [&](const PeekAnswer& a) {
        return s_frames - a.frame <= kRecent && std::abs(int(a.x) - int(keyX)) <= kNear &&
               std::abs(int(a.y) - int(keyY)) <= kNear;
    };
    z = 0;
    if (const auto it = s_peekLast.find(key); it != s_peekLast.end() && near(it->second)) {
        z = it->second.z;
    } else {
        int best = INT32_MAX;
        for (const auto& [k, a] : s_peekLast) {
            if (!near(a)) continue;
            const int d = std::abs(int(a.x) - int(keyX)) + std::abs(int(a.y) - int(keyY));
            if (d < best) best = d, z = a.z;
        }
    }
    s_peekAt[key] = {u16(keyX), u16(keyY)};
    s_peekPending.push_back({key, peekOwner == 2 && vr2pBandOn() ? AURORA_READBACK_PEEK_Z_OWNER2 : AURORA_READBACK_PEEK_Z, u16(x), u16(y)});
    static int logged = 0;
    if (logged < 4 && z) {
        logged++;
        logf("gfx", "EFB peek Z at (%u, %u): %06X (read back)", x, y, z);
    }
    // (an unanswered peek stays 0: nearest in either form)
    static const bool z16 = [] {
        const char* e = getenv("R2_PEEK_Z16");
        return !(e && *e == '0');
    }();
    if (z16 && z && (s_bp[0x43] & 7) == 2) {
        const u32 c = compressZ16(z, (s_bp[0x43] >> 3) & 7);
        static bool said = false;
        if (!said) {
            said = true;
            logf("gfx", "EFB peek Z in the 16-bit depth format (Z format %u): %06X returned as %04X", (s_bp[0x43] >> 3) & 7, z, c);
        }
        return c;
    }
    return z;
}

namespace {

void onCommand(const u8* p, u32 len) {
    gpAssertOwner("onCommand");
    if (!s_peekPending.empty()) [[unlikely]] flushPeeks();
    ensureFrame();
    if (s_checkHashing) [[unlikely]] stereoCheckRecord(p, len);
    // VR two-player stage 0 (R2_VR_2P_LOG): the draw's owner, before the dump notes it; stage 1
    // (R2_VR_2P=window): what a routed frame does with it (vr2pAction)
    ViewOwner vr2pOwn;
    Vr2pAct vr2pAct;
    const bool vr2pDraw = vr2pOn() && p[0] >= 0x80 && p[0] < 0xC0;
    if (vr2pDraw) [[unlikely]] {
        vr2pFrameDecide();  // (stage 4: once a frame, at its first picture draw)
        vr2pOwn = viewOwner(p, len);
        vr2pAct = vr2pAction(vr2pOwn, p, len);
    }
    if (s_dumpAtTb && (s_dumpByRetrace ? u64(viNow().retraces) : tbNow()) >= s_dumpAtTb && !s_dump) [[unlikely]] {
        s_dumpAtTb = 0;
        if (!s_dumpTimes.empty()) {
            s_dumpAtTb = s_dumpTimes.front();
            s_dumpTimes.erase(s_dumpTimes.begin());
        }
        s_dumpFrame = s_frames + 1;
    }
    if (s_frames >= s_dumpFrame && s_frames < s_dumpFrame + s_dumpCount) [[unlikely]] {
        if (!s_dump) {
            char name[64];
            snprintf(name, sizeof name, "gx_frame_%llu.txt", (unsigned long long)s_frames);
            std::error_code ec;
            const std::filesystem::path dir = std::filesystem::path(mods::userDir()) / "logs";
            std::filesystem::create_directories(dir, ec);
            s_dump = fopen((dir / name).string().c_str(), "w");
        }
        if (s_dump && s_frames != s_dumpLast) {
            // the frame's starting state: every BP register and the vertex arrays
            fprintf(s_dump, "=== presented frame %llu\nBP state:", (unsigned long long)s_frames);
            for (int r = 0; r < 256; r++) fprintf(s_dump, "%s%02X=%06X", r % 16 ? " " : "\n  ", r, s_bp[r] & 0xFFFFFF);
            fprintf(s_dump, "\nCP arrays:");
            for (int r = 0; r < 16; r++) fprintf(s_dump, " %d:%08X/%u", r, s_arrays[r].base, s_arrays[r].stride);
            fputc('\n', s_dump);
            if (s_vrStereo || vrSampling()) vrDumpHeader(s_dump);
            if (s_dumpVpStarted) {
                // started in the middle of a frame (R2_GX_DUMP=v...): the viewport and projection
                // the game had set by then, as the XF writes they came from
                s_dumpVpStarted = false;
                fprintf(s_dump, "XF 101A x6:");
                for (int i = 0; i < 6; i++) fprintf(s_dump, " %08X(%g)", s_xfVp[i], asFloat(s_xfVp[i]));
                fprintf(s_dump, "\nXF 1020 x7:");
                for (int i = 0; i < 7; i++) fprintf(s_dump, " %08X(%g)", s_xfProj[i], asFloat(s_xfProj[i]));
                fputc('\n', s_dump);
            }
            s_dumpLast = s_frames;
        }
        if (s_dump) {
            char note[112];
            if (vr2pDraw) {
                snprintf(note, sizeof note, "owner %u %s%s", unsigned(vr2pOwn.owner), viewKindName(vr2pOwn.kind),
                         vr2pAct.drop ? " (window: dropped)"
                         : vr2pAct.both ? " (atlas: eyes + band)"
                         : !vr2pBandOn() || !vr2pRouting() ? ""
                         : vr2pAct.owner == 2 ? " (atlas: band)"
                         : vr2pAct.owner == 1 ? (coop2mBoth() ? " (two monitors: picture)" : " (atlas: eyes)")
                                              : " (atlas: picture)");
                if (vr2pAct.move) {
                    const size_t n = strlen(note);
                    snprintf(note + n, sizeof note - n, " (window: moved, y' = %g y %+g)", double(vr2pAct.a), double(vr2pAct.b));
                }
            }
            dumpCommand(p, len, vr2pDraw ? note : nullptr);
        }
    } else if (s_dump) {
        for (const auto& l : s_dumpLoads) {
            fprintf(s_dump, "LATER %08X:", l.addr);
            if (const u8* d = physPtr(l.addr, l.words * 4))
                for (u32 i = 0; i < l.words; i++) fprintf(s_dump, " %08X", be32(d + 4 * i));
            fputc('\n', s_dump);
        }
        s_dumpLoads.clear();
        fclose(s_dump);
        s_dump = nullptr;
        // on screen too, so a capture is known to have worked without opening the folder
        static std::string s_capturedToast;  // (the menu's toasts are the main thread's: a main job)
        s_capturedToast = "Frame captured: gx_frame_" + std::to_string(s_dumpFrame) + ".txt";
        gpOnMain([] { toast(s_capturedToast); });
        s_dumpFrame = ~0ull;
        logf("gfx", "frames dumped to the logs folder (gx_frame_*.txt)");
    }
    const u8 op = p[0];
    if (op >= 0x80 && op < 0xC0) {
        headTestOnce();
        // skipping a cinematic (hle_game.cpp): the game runs flat out and nothing is drawn -
        // but render-to-texture passes (a viewport narrower than the frame; the frame is 512 or
        // 640 wide, the passes 256 at most) still are: their texture copies are made either way,
        // and a texture the game renders once and keeps came out of an EFB nothing was drawn in.
        // Rebel Strike's Death Star renders its lights' textures as play starts, within the
        // skip's last 30 frames: after a held-B skip the level stayed black but for a few lights.
        const bool pass = s_vpKnown && 2.f * std::abs(asFloat(s_xfVp[0])) < 400.f;
        if (skipNow() && !pass) {
            s_skipFrame = s_frames;
            s_frameDraws++;  // (counted all the same: the skip ends when frames are no longer a movie's)
            return;
        }
        if (skipDraw(op)) [[unlikely]]
            return;
        if (vr2pDraw) [[unlikely]] vr2pCount(vr2pOwn, s_frameDraws - 1, p, len);  // (skipDraw counted it)
        if (vr2pAct.drop) [[unlikely]] {  // (R2_VR_2P=window: player 1's, or the divider)
            s_vr2pStats.dropped++;
            return;
        }
        // (R2_VR_2P=1, stage 2: the draw's place - the eyes, player 2's band, or the picture as always)
        const bool vr2pAtlasDraw = vr2pDraw && vr2pBandOn() && vr2pRouting();  // (coop2m stage 2: =1 too, owner 1 the picture)
        const bool vr2pBand = vr2pAtlasDraw && vr2pAct.owner == 2;
        if (vr2pAtlasDraw) [[unlikely]] {
            vr2pSendOwner(vr2pAct.owner);
            s_vr2pStats.owned[std::min<u8>(vr2pAct.owner, 2)]++;
            if (vr2pBand && vr2pOwn.kind == ViewKind::Pass) s_vr2pStats.passes2++;
        }
        if (s_seamPending && !isTileDraw()) seamBlend();  // the background is complete
        screenSpace2D();
        projected2D();
        hud2D(op, be16(p + 1));
        vrHudDraw(vr2pBand);
        widenedAspectsInOrder();
        pictureLinesInOrder();
        s_fillMovie = moviePlanesDraw(op, be16(p + 1));
        s_movieInFrame |= s_fillMovie;
        fillScreen();
        prepareArrays(p);
        {
            aurora::r3perf::Timer texTimer{aurora::r3perf::PrepTexNs};
            prepareTextures();
        }
        // Aurora merges consecutive draws with unchanged state. That broke on this game's
        // empty/short strips until Aurora patch 0005; R2_NO_MERGE=1 makes every draw stand alone
        // again (a TLUT load into slot 1023, none, is always handled and dirties the textures).
        static const bool allowMerge = !envFlag("R2_NO_MERGE");
        if (!allowMerge && s_bpMask == 0xFFFFFF) {
            fifo::write_u8(0x61);
            fifo::write_u32(0x650003FFu);
        }
        const bool water = waterExperimentBegin();
        const bool tcOutline = targetingOutlineBegin();
        const bool wideDepth = widePictureDepthBegin();  // (after screenSpace2D, which marks the draw)
        const bool tcTags = tcTagsBegin();
        // (stage 2: player 2's draws are a flat picture in the band - no sight plane, no VR targeting view)
        // (stage 3: player 1's moved pieces on the sight plane get the move in the same projection)
        const bool sight2D = !vr2pBand && vrSight2DBegin(vr2pAct.move ? &vr2pAct : nullptr);
        const bool p2Move = vr2pAct.move && !sight2D && vr2pMoveBegin(vr2pAct);  // (R2_VR_2P=window: player 2's HUD)
        // (command cross: a partner's cross in a player's picture - tinted, dropped, or in the split
        // picture clipped to its own half with a tinted send into the other half after it)
        CrossPlan cross;
        if ((s_crossPiece || s_hudPanelsWindow) && crossWanted()) [[unlikely]]
            cross = crossPlan(vr2pAct, vr2pAtlasDraw, vr2pDraw, vr2pOwn, p, len);
        const bool crossClip1 = cross.clip1 && crossClipBegin(cross.clip1);
        const bool crossSkip1 = cross.skip1 || (cross.clip1 && !crossClip1);
        const bool crossTint1 = !crossSkip1 && cross.tint1 && crossTintBegin();
        if (!crossSkip1 && (vr2pBand || (!vrTargetingDraw(p, len) && !vrTcFrameDraw(p, len))))
        {
            fifo::write_data(p, len);
            fifo::finish_draw();
        }
        if (crossTint1) crossTintEnd();
        if (crossClip1) crossClipEnd();
        if (cross.extra && crossClipBegin(cross.clip2)) [[unlikely]] {
            const bool tint = crossTintBegin();
            fifo::write_data(p, len);
            fifo::finish_draw();
            if (tint) crossTintEnd();
            crossClipEnd();
        }
        if (p2Move) vr2pMoveEnd();
        if (sight2D) vrSight2DEnd();
        if (tcTags) tcTagsEnd();
        if (water) waterExperimentEnd();
        if (wideDepth) widePictureDepthEnd();
        if (tcOutline) targetingOutlineEnd();
        if (vr2pAtlasDraw && vr2pAct.both) [[unlikely]] {
            // (stage 2: a fade or flash over both pictures, or a draw no rule placed: again, into the
            // band, after the helpers above have put the game's own state back)
            vr2pSendOwner(2);
            if (!cross.skip2) {  // (command cross: player 1's cross in player 2's picture)
                const bool tint = cross.tint2 && crossTintBegin();
                fifo::write_data(p, len);
                fifo::finish_draw();
                if (tint) crossTintEnd();
            }
            s_vr2pStats.twice++;
        }
        tileDraw(p, len);
        xwingDraw(p, len);
        cardFill(p, len);
        return;
    }
    switch (op) {
    case 0x08: {  // CP register
        const u8 reg = p[1];
        const u32 v = be32(p + 2);
        s_cp[reg] = v;
        s_cpValid.set(reg);
        if (reg >= 0xA0 && reg <= 0xAF) {  // array base: sent as a host pointer when used
            Array& a = s_arrays[reg - 0xA0];
            if (a.base != (v & 0x03FFFFFF)) {
                a.base = v & 0x03FFFFFF;
                a.sentSize = 0;
            }
            return;
        }
        if (reg >= 0xB0 && reg <= 0xBF) s_arrays[reg - 0xB0].stride = v & 0xFF;
        else if (reg == 0x50) s_vcdLo = v;
        else if (reg == 0x60) s_vcdHi = v;
        else if ((reg & 0xF8) == 0x70) s_vatA[reg & 7] = v;
        else if ((reg & 0xF8) == 0x80) s_vatB[reg & 7] = v;
        else if ((reg & 0xF8) == 0x90) s_vatC[reg & 7] = v;
        else if (reg == 0x30) s_cpMtxA = v;
        fifo::write_data(p, len);
        return;
    }
    case 0x20: case 0x28: case 0x30: case 0x38: {  // indexed XF load from arrays 12-15
        const u32 n = 12 + (op - 0x20) / 8;
        const u32 idx = be16(p + 1), cnt = (be16(p + 3) >> 12) + 1;
        const u32 stride = s_arrays[n].stride ? s_arrays[n].stride : 4;
        const u32 dst = be16(p + 3) & 0xFFF;
        if (const u8* d = physPtr(s_arrays[n].base + idx * stride, cnt * 4)) {
            for (u32 i = 0; i < cnt && dst + i < kXfShadow; i++) {
                const u32 w = be32(d + 4 * i);
                s_xfMem[dst + i] = w;
                if (n == 12 && dst + i < 256) memcpy(&s_xfMtx[dst + i], &w, 4);  // position matrices
            }
            if (dst < kXfShadow) s_xfBlock[dst] = std::max(s_xfBlock[dst], u16(cnt));
        }
        sendArray(n, idx * stride + cnt * 4);
        fifo::write_data(p, len);
        return;
    }
    case 0x61: {  // BP register
        const u32 raw = be32(p + 1);
        const u8 reg = u8(raw >> 24);
        if (reg == kScreenSpaceMarker && s_projected2DPending > 0) {  // hle_HudElementDraw's point
            const s32 fixed = s32(raw << 8) >> 8;
            s_projected2DXY[2 - s_projected2DPending--] = float(fixed) / float(1 << 20);
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFC) == kProjected2DMagic) {
            s_projected2DWindow = raw & 1;  // hle_HudElementDraw's bracket
            s_projected2DMarking = (raw & 3) == 3;
            s_projected2DPending = (raw & 1) ? 2 : 0;
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFF0) == kCrossMagic) {
            s_crossPending = u8(raw & 0xB);  // hle_HudElementDraw: the next piece is a command cross's (player | 8 co-op)
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFF0) == kHudPieceMagic) {
            s_crossPiece = (raw & 1) ? s_crossPending : 0;  // (command cross: whose piece this is)
            s_crossPending = 0;
            if (raw & 1) s_crossBuild = 0;  // (a halo build's copies end at the next piece)
            s_hudPieceWindow = raw & 1;  // hle_HudElementDraw's bracket (the HUD's 4:3 panels)
            s_hudPieceSide = u8((raw >> 1) & 3);
            s_hudPieceOwner = (raw & 1) ? u8(s_hudPieceMiddle ? 3 : (raw & 8) ? 2 : 1) : 0;  // (R2_VR_2P_LOG / =window only)
            s_hudPieceMiddle = false;
            s_hudPieceY = (raw & 1) ? s_hudPointYPending : NAN;  // (R2_VR_2P=window only)
            s_hudPointYPending = NAN;
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFF00) == kHudPointYMagic) {
            s_hudPointYPending = float(raw & 0xFF) / 127.5f - 1.f;  // hle_HudElementDraw (R2_VR_2P=window): the element's point y
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kHudMiddleMagic) {
            s_hudPieceMiddle = raw & 1;  // hle_HudElementDraw (R2_VR_2P_LOG): the next piece is at the middle
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFF00) == kViewMarkMagic) {
            vr2pViewMark(raw);  // hle_ViewportAspect's view marker (R2_VR_2P_LOG): not for the GPU
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFF00) == kShapedMagic) {
            s_vr2pShapedMarks |= (raw & 0xF) == 1 ? 1 : 2;  // hle_ViewportAspect: player 2's camera shaped (stage 4)
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kHudPanelsMagic) {
            s_hudPanelsWindow = raw & 1;  // hle_HudPanels' bracket
            if (!(raw & 1)) s_crossBuild = 0;  // (command cross)
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kScreenSpaceMagic) {
            s_screenSpaceWindow = raw & 1;  // hle_TargetingPass's bracket: not for the GPU (and
            return;                         // a pending BP mask stays for the game's next write)
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kScreenSpaceAllMagic) {
            s_screenSpaceAllWindow = raw & 1;  // hle_ReticleDraw's bracket
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kFillMagic) {
            s_fillWindow = raw & 1;  // hle_CutsceneVideoDraw's bracket
            return;
        }
        // R2_CLEAR_TEST=1: EFB copies clear to magenta (shows where nothing was drawn)
        if ((reg == 0x4F || reg == 0x50) && [] { static const bool on = getenv("R2_CLEAR_TEST"); return on; }()) {
            const u32 val = reg == 0x4F ? 0xFFFFu : 0x00FFu;  // A,R = FF; G = 00, B = FF
            const u8 buf[5] = {0x61, reg, u8(val >> 16), u8(val >> 8), u8(val)};
            s_bp[reg] = val;
            s_bpValid.set(reg);
            s_bpMask = 0xFFFFFF;
            fifo::write_data(buf, 5);
            return;
        }
        if (reg == 0xFE) {
            s_bpMask = raw & 0xFFFFFF;
            fifo::write_data(p, len);
            return;
        }
        const u32 v = (s_bp[reg] & ~s_bpMask) | (raw & s_bpMask & 0xFFFFFF);
        s_bpMask = 0xFFFFFF;
        s_bp[reg] = v;
        s_bpValid.set(reg);
        if (reg >= 0xE0 && reg <= 0xE7 && ((v >> 23) & 1)) s_konst[reg - 0xE0] = v;  // (also color registers)
        if ((reg >= 0x80 && reg <= 0x9B) || (reg >= 0xA0 && reg <= 0xBB)) {
            const u32 idx = reg & 0x1F;
            if (idx < 0x1C) s_tex[(idx & 3) + (reg >= 0xA0 ? 4 : 0)].dirty = true;
        } else if (reg == 0x59) {
            // Scissor box offset. Hardware: field = (offset + 342) / 2 (the SDK's
            // GXSetScissorBoxOffset; 171 is no offset), and both the scissor box and the
            // primitives move by -offset in the EFB. Aurora only moves its scissor, by 2 * a 9-bit
            // signed field, which cannot hold these games' offsets (Rogue Leader's bottom-half
            // pass uses 236). So Aurora always gets the fixed bias (-342: no offset) and the
            // bridge applies the offset itself: to the scissor box, and to the viewport and
            // projection (axisMap). This used 340 once, which put everything 2 pixels up and left
            // of its viewport: its last two rows and columns went undrawn (Rebel Strike's water
            // ripple map, a line along every water tile's edge).
            const s32 bias = legacyBoxBias() ? 340 : 342;
            const s32 offX = s32(2 * (v & 0x3FF)) - bias, offY = s32(2 * ((v >> 10) & 0x3FF)) - bias;
            if (offX != s_boxOffX || offY != s_boxOffY || !s_boxBiasSent) {
                s_boxOffX = offX;
                s_boxOffY = offY;
                s_boxBiasSent = true;
                const u32 f = (0u - (legacyBoxBias() ? 170u : 171u)) & 0x3FF;
                bpFull(0x59000000u | (f << 10) | f);
                sendScissor();
                if (s_vpKnown) sendViewport();
                sendProjection();
            }
            return;
        } else if (reg == 0x20 || reg == 0x21) {  // scissor box: moved by the box offset
            sendScissor();
            return;
        } else if (reg == 0x65) {  // TLUT load into TMEM: remember it, bind at draw time
            s_tlutLoads[v & 0x3FF] = {(s_bp[0x64] & 0x1FFFFF) << 5, ((v >> 10) & 0x7FF) * 16};
            return;
        } else if (reg == 0x52) {
            if (s_seamPending) seamBlend();  // before the copy takes the background
            const bool disp = v & (1u << 14);
            if (!disp && coop2mSkipCopy()) [[unlikely]] return;  // (coop2m stage 1, =p1: player 2's half's copy, above)
            // A display copy makes a picture only if it lands in the frame buffer the VI scans
            // out (front or back). The game builds each 640x450 XFB from two 640x226 copies
            // (top and bottom halves rendered in separate EFB passes), and also uses display
            // copies into a scratch buffer just to clear EFB bands: those go to Aurora as
            // texture copies, which keeps the clear without touching the picture.
            const u32 dest = (s_bp[0x4B] & 0xFFFFFF) << 5, stride = (s_bp[0x4D] & 0x3FF) * 32;
            const u32 h = ((s_bp[0x4A] >> 10) & 0x3FF) + 1;
            u32 line = 0, lines = 0;
            const ViSnap vi = viNow();
            bool shown = disp && viLocateCopy(vi, dest, stride, line, lines);
            // A whole picture copied while the VI shows nothing (VTR's active lines 0: the game
            // switches video modes, e.g. into a 304-line letterboxed cutscene) is shown at its own
            // height. The game keeps drawing a frame every retrace meanwhile; hardware showed black
            // for those ~0.1 s, Red Three held the last frame and it read as a hitch. (Not the
            // 2-line scratch copies that clear EFB bands, nor 528-line copies of the whole EFB.)
            // Not half a picture: Rebel Strike's frames are two copies of 226 and 224 lines (the
            // halves of a 450-line XFB). Shown at their own height, each half filled the screen
            // for a frame, twice as tall as it should be (the results screen after Mission Failed
            // flickered larger while the VI switched back from the letterboxed mode). A half is
            // placed in the XFB the VI showed last, at the height it had, when it lands in it, and
            // is otherwise left out (the last picture stays on screen). Halves only come with a
            // full-height XFB, so they are placed at the last full height the VI had.
            static u32 s_lastFullLines = 450;
            if (const u32 vl = vi.lines; vl >= 400) s_lastFullLines = vl;
            if (disp && !shown && vi.lines == 0 && h >= 200 && h <= 480 && stride && stride >= 2 * ((s_bp[0x4A] & 0x3FF) + 1)) {
                if (h >= 240) {
                    shown = true;
                    line = 0;
                    lines = h;
                } else {
                    shown = viLocateCopy(vi, dest, stride, line, lines, s_lastFullLines);
                }
            }
            // Reaching the bottom completes the frame. So does a second copy to the top (a
            // frame that never reached the bottom was a whole picture after all), which bounds
            // how many game frames can pile into one of Aurora's. Battle of Hoth's intro copies
            // its first 304-line frame while the VI still scans 450 lines (the new VI setup
            // lands at the next retrace), the second into an XFB the VI does not show yet, and
            // only the third completes: ~54,000 draws in one frame (Aurora patch 0018).
            bool completes = shown && (line + h >= lines || (line == 0 && s_topCopied));
            if (completes) s_pictureFrameStart = true;  // (the game's next frame starts: pictureLinesInOrder)
            // Widescreen fills a letterboxed frame and draws it compensated for the XFB's height,
            // which Aurora learns from the copies: the first frame at a new height (450 -> 304
            // lines at a cut to a cutscene, and back) was drawn for the old one and showed the
            // wrong shape for a frame. That frame is not presented: the next one, drawn for the new
            // height, completes the picture (the previous stays on screen 16 ms longer).
            static u32 s_shownLines = 0;
            // Leaving a letterboxed picture for a full one is held until the full height has lasted
            // kHoldFrames pictures; until then the letterboxed picture stays on screen (the held
            // frames still end, so their draws don't pile up, and their copies become texture
            // copies as off-screen ones do). Rebel Strike's cuts out of a cinematic often go
            // 304 lines -> 450 for about 6 frames -> 304 for about 35 -> 450 (the end of the
            // Death Star explosion at 1173 s of a playtest's 12-40-46 log, also at 52 s, 89 s, 277 s,
            // 440 s, 1047 s), and each switch reframed the whole picture (letterbox fill, the
            // game's camera widened or not): the screen jumped three times in a second. Held, the
            // 6-frame blip never shows and the cut back is one switch. Into a letterboxed picture
            // nothing is held (a cut into a cinematic shows at once, as before), nor without
            // widescreen. R2_MODE_HOLD=<pictures> (0: off, the default, as before; 15 = 0.25 s, to try).
            // (Rebel Strike only: Rogue Leader's cuts were not seen to do this)
            static const int kHoldFrames = [] {
                const char* e = getenv("R2_MODE_HOLD");
                return e && *e ? std::max(atoi(e), 0) : 0;
            }();
            static u32 s_holdLines = 0;
            static int s_holdRun = 0;
            bool held = false;
            if (shown && s_xfb && kHoldFrames > 0 && settings::aspectInUse() != settings::Aspect::R4_3) {  // (two monitors: aspectInUse)
                if (s_shownLines && s_shownLines < 400 && lines >= 400) {
                    if (lines != s_holdLines) {
                        s_holdLines = lines;
                        s_holdRun = 0;
                        logf("gfx", "VI picture %u -> %u lines: held until it lasts %d pictures", s_shownLines, lines, kHoldFrames);
                    }
                    if (completes) s_holdRun++;
                    held = s_holdRun < kHoldFrames;
                } else if (s_holdLines) {
                    logf("gfx", "VI picture back to %u lines after %d pictures at %u: not shown", lines, s_holdRun, s_holdLines);
                    s_holdLines = 0;
                    s_holdRun = 0;
                }
            }
            if (held) {
                if (line == 0) s_topCopied = true;
                const u32 tex = v & ~(1u << 14);
                prepareCopy(tex);
                fifo::write_u8(0x61);
                fifo::write_u32(0x52000000u | tex);
                fifo::publish();
                if (completes) endFrame();  // (the XFB as it was: the held picture is presented again)
                return;
            }
            if (shown && s_holdLines) {
                s_holdLines = 0;  // (held long enough: the new height is shown from here)
                s_holdRun = 0;
            }
            // The same for a picture of two copies (Rebel Strike's 450-line frames: halves of 226
            // and 224 lines): the height changes at the top copy, which does not complete, so the
            // check above never saw `changed` and `completes` together and the first full frame
            // after a cinematic was presented with its top half drawn for 304 lines (squeezed to
            // 63% of its height: the picture jumped) and its bottom half for 450. Such a frame is
            // marked at its top copy and not presented at its bottom one: the next frame, both
            // halves drawn for the new height, is the first shown. (One frame; its copies are made
            // as usual.) R2_NO_LB_GUARD2=1: as before.
            // With the picture's lines sent with the draws (pictureLinesInOrder), a frame drawn
            // for the height its copies have throughout is right as it is and shown; these guards
            // drop only frames whose copies and VI (camera) disagree.
            static const bool noGuard2 = envFlag("R2_NO_LB_GUARD2");
            static bool s_changedAtTop = false;
            if (shown) {
                const bool changed = s_shownLines && lines != s_shownLines;
                s_shownLines = lines;
                const bool guard = settings::aspectInUse() != settings::Aspect::R4_3;  // (two monitors: aspectInUse)
                if (changed && completes && guard && frameDrawnFor(lines)) {
                    s_changedAtTop = false;
                    if (s_copyLog) logf("gfx", "picture height %u: drawn for it, presented", lines);
                } else if (changed && completes && guard) {
                    completes = false;
                    s_topCopied = true;  // (the next copy to the top completes)
                    s_changedAtTop = false;
                } else if (changed && line == 0 && guard && !noGuard2) {
                    s_changedAtTop = true;  // (a picture of several copies: dropped when it completes)
                    if (s_copyLog) logf("gfx", "picture height %u at its top copy: the frame is not presented", lines);
                } else if (s_changedAtTop && completes && frameDrawnFor(lines)) {
                    s_changedAtTop = false;
                    if (s_copyLog) logf("gfx", "first %u-line picture of two copies: drawn for it, presented", lines);
                } else if (s_changedAtTop && completes) {
                    s_changedAtTop = false;
                    completes = false;
                    s_topCopied = false;  // (the next frame's top copy starts it; its bottom completes it)
                    if (s_copyLog) logf("gfx", "first %u-line picture of two copies not presented (drawn partly for the old height)", lines);
                }
            }
            if (shown && line == 0) s_topCopied = true;
            // R2_VR_EYE_RES: the render target is sized for the part of it this copy takes
            if (shown) vr::xr::noteDisplayCopy((s_bp[0x4A] & 0x3FF) + 1, lines);
            if (disp && s_copyLog)
                logf("gfx", "display copy src %u,%u %ux%u stride %u -> %08X: %s line %u of %u (%u draws in the frame) [%s]", s_bp[0x49] & 0x3FF,
                     (s_bp[0x49] >> 10) & 0x3FF, (s_bp[0x4A] & 0x3FF) + 1, h, stride, dest, shown ? "XFB" : "not in XFB",
                     line, lines, s_frameDraws, viDescribe().c_str());
            if (shown) [[unlikely]] if (pictureWanted()) pictureCopy(line, lines, (s_bp[0x49] >> 10) & 0x3FF, h, (s_bp[0x4A] & 0x3FF) + 1);
            static const bool presentAtTexCopy = getenv("R2_NO_XFB") && atoi(getenv("R2_NO_XFB")) == 2;
            if (!disp && presentAtTexCopy) {  // debugging: show the EFB as a texture copy sees it
                endFrame();
                ensureFrame();
            }
            if (disp && !shown) {
                const u32 tex = v & ~(1u << 14);
                prepareCopy(tex);
                fifo::write_u8(0x61);
                fifo::write_u32(0x52000000u | tex);
                fifo::publish();
                return;
            }
            if (completes && !s_xfb) {  // present the EFB as it is before the copy clears it
                endFrame();
                ensureFrame();
            }
            // The XFB is also a texture. Skipping the intro, the game fades the last frame out by
            // drawing its XFB (512x450 RGB565 at the XFB's address) over the next ones. Display
            // copies reach only Aurora's XFB, so that texture was the 4-bit copy the game made
            // there at boot to clear the EFB: green for a few frames (the green screen). Each
            // picture copy is therefore also made as an RGB565 texture copy: the top one first as
            // the whole XFB's texture, which the copies after it in the frame fill row by row
            // (patch 0024's enclosing copies). R2_NO_XFB_TEXTURE: as before.
            static const bool noXfbTexture = envFlag("R2_NO_XFB_TEXTURE");
            const u32 copyW = (s_bp[0x4A] & 0x3FF) + 1;
            if (shown && !noXfbTexture && stride == copyW * 2 && line * stride <= dest) {
                const u32 left = s_bp[0x49] & 0x3FF, top = (s_bp[0x49] >> 10) & 0x3FF;
                auto texCopy = [&](u8* host, u32 srcTop, u32 srcH, u32 dstH, u32 rowOffset, bool soft) {
                    if (!host) return;
                    aur(GX_AURORA_LOAD_COPY_SRC);
                    fifo::write_u32(left);
                    fifo::write_u32(srcTop);
                    fifo::write_u32(copyW);
                    fifo::write_u32(srcH);
                    aur(GX_AURORA_LOAD_COPY_DST);
                    fifo::write_u32(copyW);
                    fifo::write_u32(dstH);
                    fifo::write_u32(4);  // GX_TF_RGB565
                    // the soft copy: at twice the XFB's own size at most (Aurora patches 0049,
                    // 0050), drawn stretched; the hardware's snapshot is the XFB itself
                    fifo::write_u8(u8((soft ? 2 | 1 << 4 : 0) | rowOffset << 2));
                    aur(GX_AURORA_LOAD_COPY_DEST);
                    fifo::write_u64(reinterpret_cast<u64>(host));
                    fifo::write_u8(0x61);
                    fifo::write_u32(0x52000000u | (4u << 4) | (v & 3));  // RGB565, no clear
                };
                // A texture is stored in tiles of 4 rows (RGB565: 8 bytes a column per tile row), so
                // a copy's address can only name a row that is a multiple of 4. Rebel Strike's bottom
                // half starts at line 226: it is copied to the tile row at 224 with a row offset of 2
                // (Aurora patch 0049), into the whole XFB's texture made with the top half, so every
                // line comes from its own half. Joining at 228 left 226-227 as the top half's pass
                // had them, which the game clears (a black line across the snapshot after a skip);
                // joining at 224 took 2 rows above the bottom half that are not picture.
                const u32 base = dest - line * stride;
                // Not into the XFB a snapshot in use is drawn from (prepareTextures): its copies stay
                // the picture the snapshot was taken of.
                if (!snapLocked(base)) {
                    const bool whole = line == 0 && lines > h && top + lines <= 528;
                    const u32 partOffset = line / 4 * (copyW * 8);
                    u8* keys[2] = {physPtr(base, 32), nullptr};
                    static const bool sharpOnly = envFlag("R2_SHARP_SNAPSHOT");
                    if (!sharpOnly && copyW <= 1024) {
                        // Allocated once at the largest size and never resized: the renderer keeps
                        // the copy under this address, and a buffer that moved left it reading freed
                        // memory (a crash launching Hoth, when the XFB's width changed)
                        auto& soft = s_softKeys[base];
                        if (soft.empty()) soft.resize(size_t(1024) * 2 * 580);
                        keys[1] = soft.data();
                    }
                    for (int k = 0; k < 2; k++) {
                        if (!keys[k]) continue;
                        // the whole XFB with the top half (the rows below it: the scene as that pass
                        // has it), then each later part into it
                        if (whole) texCopy(keys[k], top, lines, lines, 0, k == 1);
                        else texCopy(keys[k] + partOffset, top, h, h, line % 4, k == 1);
                    }
                }
                if (line == 0 && (lines == h || top + lines <= 528))
                    s_xfbTex[dest] = (4u << 20) | ((lines - 1) << 10) | (copyW - 1);
                // the snapshot's stand-in is the last XFB whose picture is complete: switching at its
                // top half drew a frame whose bottom half was still to come (black)
                if (line + h >= lines && s_xfbTex.count(base)) {
                    s_shownXfb = base;
                    s_shownXfbW = copyW;
                    s_shownXfbLines = lines;
                }
            }
            if (shown) {
                aur(GX_AURORA_LOAD_DISP_COPY_DST);
                fifo::write_u32(line);
                fifo::write_u32(lines);
                // The VI's horizontal scaling: the 512-wide XFB of Rebel Strike's missions is
                // shown 640 wide (Aurora patch 0036). Without it the picture was 80% as wide as it
                // should be, with bars at the sides (issue #1).
                static float s_sentScaleX = 1.f;
                static const bool noScale = envFlag("R2_NO_XFB_SCALE");  // (testing: as before patch 0036)
                if (const float sx = noScale ? 1.f : vi.scaleX; sx != s_sentScaleX) {
                    s_sentScaleX = sx;
                    aur(GX_AURORA_SET_XFB_SCALE_X);
                    fifo::write_f32(sx);
                }
                movieCenterFrame();
            }
            prepareCopy(v);
            fifo::write_data(p, len);
            fifo::publish();
            if (completes && s_xfb) endFrame();  // the XFB is complete
            return;
        }
        // Debugging: R2_GX_OVERRIDE=nocull,zalways,aalways,nofog relaxes per-draw tests to find
        // what rejects missing geometry.
        static const char* ovr = getenv("R2_GX_OVERRIDE");
        if (ovr && (reg == 0x00 || reg == 0x40 || reg == 0xF3 || reg == 0xF1)) {
            u32 w = v;
            if (reg == 0x00 && strstr(ovr, "nocull") && ((w >> 14) & 3) != 3) w &= ~(3u << 14);  // not CULL_ALL
            if (reg == 0x40 && strstr(ovr, "zalways")) w |= 7u << 1;
            if (reg == 0xF3 && strstr(ovr, "aalways")) w = (w & ~(0xFFu << 16)) | (7u << 16) | (7u << 19);
            if (reg == 0xF1 && strstr(ovr, "nofog")) w &= ~(7u << 21);
            bpFull((u32(reg) << 24) | w);
            return;
        }
        fifo::write_data(p, len);
        // Draw done / draw sync tokens: the game may reuse the memory behind earlier draws once
        // it sees them (Aurora's worker reads arrays and textures when it gets to a draw)
        if ((reg == 0x45 && (v & 2)) || reg == 0x47 || reg == 0x48) gpSync();
        return;
    }
    case 0x10: {  // XF register load: shadow the viewport and projection (scissor box offset)
        const u32 hdr = be32(p + 1);
        const u32 addr = hdr & 0xFFFF, cnt = (len - 5) / 4;
        bool touched = false, vpTouched = false, projTouched = false;
        if (addr < kXfShadow) s_xfBlock[addr] = std::max(s_xfBlock[addr], u16(cnt));  // (the longest: it covers most)
        for (u32 i = 0; i < cnt; i++) {
            const u32 a = addr + i, w = be32(p + 5 + 4 * i);
            if (a < kXfShadow) s_xfMem[a] = w;
            if (a < 0x100) {
                memcpy(&s_xfMtx[a], &w, 4);
            } else if (a >= 0x101A && a <= 0x101F) {
                s_xfVp[a - 0x101A] = w;
                s_vpKnown = true;
                vpTouched = true;
                touched = true;
            } else if (a >= 0x1020 && a <= 0x1026) {
                s_xfProj[a - 0x1020] = w;
                s_projKnown = true;
                projTouched = true;
                touched = true;
            }
        }
        fifo::write_data(p, len);
        if (vpTouched) sendViewport();  // (always: Aurora's origin bias differs from the game's)
        if (touched && (s_boxOffX || s_boxOffY)) sendProjection();
        // The bomb sight's pass loads its widened camera even when that camera sees nothing to
        // draw (banked hard, it looks off to the side): noted at the load, not only at a draw, or
        // its copy was not marked and the picture went back to its 4:3 width (gx_frame_7717, 8987).
        // Only at a projection load: a viewport set under a scene camera left loaded is not a pass.
        static const bool noWidePicture = envFlag("R2_NO_WIDE_PICTURE_SS");
        if (projTouched && !noWidePicture) noteWidePass();
        if (projTouched && s_xfProj[6] == 0) {  // (widePictureDepthBegin)
            s_perspP4 = asFloat(s_xfProj[4]);
            s_perspP5 = asFloat(s_xfProj[5]);
            s_perspKnown = true;
        }
        return;
    }
    case 0x40:  // CALL_DL: inlined by the CP model
        return;
    default:
        fifo::write_data(p, len);
        return;
    }
}

#ifdef _WIN32
void sendToBack(void* hwnd) {
    constexpr unsigned SWP_NOSIZE = 0x1, SWP_NOMOVE = 0x2, SWP_NOACTIVATE = 0x10;
    SetWindowPos(hwnd, reinterpret_cast<void*>(1) /* HWND_BOTTOM */, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
    // Out of the way entirely: left of every monitor and without a taskbar button (a tool
    // window), so a test run cannot be clicked, closed or minimized by someone working at the
    // machine. DWM still renders it, and PrintWindow still captures it. R2_ONSCREEN=1 keeps it
    // visible.
    if (envFlag("R2_ONSCREEN")) return;
    constexpr int GWL_EXSTYLE = -20, SM_XVIRTUALSCREEN = 76, SW_HIDE = 0, SW_SHOWNOACTIVATE = 4;
    constexpr long long WS_EX_TOOLWINDOW = 0x80, WS_EX_APPWINDOW = 0x40000;
    ShowWindow(hwnd, SW_HIDE);  // (the taskbar only drops the button of a hidden window)
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW);
    SetWindowPos(hwnd, reinterpret_cast<void*>(1), GetSystemMetrics(SM_XVIRTUALSCREEN) - 8000, 0, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
#else
void sendToBack(void*) {  // (Windows only: test windows out of the way)
#endif
}

void logCallback(AuroraLogLevel level, const char* module, const char* message, unsigned int len) {
    static const char* names[] = {"debug", "info", "warn", "error", "fatal"};
    static const bool debug = envFlag("R2_AURORA_DEBUG");
    if (level == LOG_DEBUG && !debug) return;
    logf("aurora", "%s %s: %.*s", names[level], module, int(len), message);
    if (level == LOG_FATAL) fatal("Aurora: %.*s", int(len), message);
}

}  // namespace

bool init(int argc, char** argv, std::string& disc, const std::string& discNote) {
    AuroraConfig cfg{};
    cfg.appName = game::kGame.app;
    // Pipeline cache and other Aurora files: %APPDATA%\Red Two for the player. Automated runs
    // (R2_BACKGROUND, R2_HEADLESS or R2_INPUT) keep their own in build/test_cache, so debugging
    // overrides never leave pipelines in the player's cache (Aurora warms the whole cache at
    // startup: one bad entry crashed every start). R2_CACHE_DIR picks any directory.
    static std::string cacheDir, userPathDir;
    if (const char* dir = getenv("R2_CACHE_DIR")) cacheDir = dir;
    else if (envFlag("R2_BACKGROUND") || envFlag("R2_HEADLESS") || getenv("R2_INPUT")) cacheDir = "build/test_cache/";
    else if (const std::string l = mods::launcherData(); !l.empty()) {
        cacheDir = l + "cache/";  // RecompLauncher's {data}/cache (left out of save backups)
        userPathDir = l;          // input.json beside settings.ini
    }
    else if (mods::portable()) cacheDir = mods::userDir();  // (else Aurora's own: %APPDATA%\Red Two, the same)
    if (!cacheDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cacheDir, ec);
        cfg.cachePath = cacheDir.c_str();
        if (userPathDir.empty()) userPathDir = cacheDir;
        cfg.userPath = userPathDir.c_str();  // controller/keyboard bindings (input.json) too
    }
    guardCacheAgainstCrashes(cacheDir.empty() ? std::string() : cacheDir);
    cfg.desiredBackend = BACKEND_AUTO;
    cfg.msaa = settings::get().msaa >= 4 ? 4 : 1;  // (WebGPU: 1 or 4 samples)
    cfg.vsync = false;  // the game paces itself on the emulated retrace
    s_testClear = envFlag("R2_GFX_TEST");
    if (const char* d = getenv("R2_GX_DUMP")) {
        char* end = nullptr;
        if (*d == 'v') {
            float v[4] = {};
            if (sscanf(d + 1, "%fx%f@%f,%f", &v[0], &v[1], &v[2], &v[3]) == 4) {
                memcpy(s_dumpVp, v, sizeof v);
                s_dumpVpArmed = true;
                s_dumpCount = 4;
                logf("gfx", "R2_GX_DUMP: armed for the first viewport %gx%g at (%g, %g)", v[0], v[1], v[2], v[3]);
            }
            end = const_cast<char*>(strchr(d, ','));  // the count, if any, after the place's comma
            if (end) end = const_cast<char*>(strchr(end + 1, ','));
        } else if (*d == 'r') {
            s_dumpByRetrace = true;
            end = const_cast<char*>(d);
            while (*end == 'r') {
                s_dumpTimes.push_back(strtoull(end + 1, &end, 10));
                if (*end == ';' || *end == '+') end++;
            }
            s_dumpAtTb = s_dumpTimes.front();
            s_dumpTimes.erase(s_dumpTimes.begin());
        } else if (*d == 't') {
            end = const_cast<char*>(d);
            while (*end == 't') {
                s_dumpTimes.push_back(u64(strtod(end + 1, &end) * double(kTbClock)));
                if (*end == ';' || *end == '+') end++;
            }
            s_dumpAtTb = s_dumpTimes.front();
            s_dumpTimes.erase(s_dumpTimes.begin());
        } else {
            s_dumpFrame = strtoull(d, &end, 10);
        }
        if (end && *end == ',') s_dumpCount = strtoull(end + 1, nullptr, 10);
    }
    s_xfb = !envFlag("R2_NO_XFB");
    s_copyLog = envFlag("R2_COPY_LOG");
    cfg.emulateXfb = s_xfb;
    cfg.windowWidth = 1280;
    cfg.windowHeight = 960;
    // (Linux desktops match the window to the AppImage's .desktop file by this id: red-two,
    // red-three - the program's name with dashes)
    {
        static std::string appId = rt::game::kGame.exe;
        for (char& c : appId)
            if (c == '_') c = '-';
        SDL_SetHint(SDL_HINT_APP_ID, appId.c_str());
    }
    // a 4:3 window sized to the screen: smaller screens (the Steam Deck's 1280x800 desktop) get
    // one that fits their usable area, larger ones (a 4K monitor) one about 80% of its height
    // (the menus scale with the window). Usable bounds are in the same units as the window size.
    if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable) && usable.h > 0) {
            const int h = usable.h < 1000 ? std::max(480, usable.h - 60) : std::max(960, usable.h * 4 / 5), w = h * 4 / 3;
            cfg.windowWidth = u32(std::min(w, std::max(640, usable.w)));
            cfg.windowHeight = u32(h);
            // VR two-player: player 2's window is 16:9 (player 2's picture fills the window: a 4:3 one
            // came out 2176x1632 on a 4096x2160 monitor), about 2/3 of the main display's usable area
            // each way, a multiple of 16 wide so the height is whole. It is the size of the windowed
            // option (vr_two_player_windowed=1 / R2_VR_2P_WINDOWED=1) and of the window F11 gives;
            // borderless fills the display whatever this is. R2_WINDOW (below) still wins.
            // Sized from the display the window ends up on: vr_two_player_display's when that one is
            // there (vr2pPlaceWindow centers it there; a smaller second monitor must still hold it),
            // else the main display. The 640 floor never goes past the display's own width.
            if (vr2pAtlas()) {
                SDL_Rect area = usable;
                const char* areaName = "the main display's";
                if (const int want = settings::get().vrTwoPlayerDisplay; want > 0) {
                    int n = 0;
                    SDL_DisplayID* ids = SDL_GetDisplays(&n);
                    SDL_Rect r{};
                    if (ids && want <= n && SDL_GetDisplayUsableBounds(ids[want - 1], &r) && r.w > 0 && r.h > 0)
                        area = r, areaName = "the chosen display's (vr_two_player_display)";
                    SDL_free(ids);
                }
                const int fit = std::min(area.w * 2 / 3, area.h * 2 / 3 * 16 / 9);
                const int w2 = std::max(std::min(640, area.w / 16 * 16), fit / 16 * 16);
                cfg.windowWidth = u32(w2);
                cfg.windowHeight = u32(w2 / 16 * 9);
                logf("vr2p", "the window's size as a window: %ux%u (16:9, about 2/3 of %s usable %dx%d)", cfg.windowWidth,
                     cfg.windowHeight, areaName, area.w, area.h);
            }
        }
    }
    if (const char* ws = getenv("R2_WINDOW")) {  // R2_WINDOW=<w>x<h> (screenshots)
        unsigned w = 0, h = 0;
        if (sscanf(ws, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 240) {
            cfg.windowWidth = w;
            cfg.windowHeight = h;
        }
    }
    cfg.windowPosX = -1;
    cfg.windowPosY = -1;
    cfg.logCallback = logCallback;
    cfg.imGuiInitCallback = [](const AuroraWindowSize* size) { menuImGuiInit(size); };
    // Controllers keep working when the window is not focused (SDL drops their events
    // otherwise, and a window started from another program often opens unfocused). Not for
    // automated runs: someone's controller must not steer a scripted test (R2_BG_PADS=0/1
    // overrides).
    const char* bgPads = getenv("R2_BG_PADS");
    cfg.allowJoystickBackgroundEvents = bgPads ? *bgPads == '1'
                                               : !envFlag("R2_BACKGROUND") && !envFlag("R2_HEADLESS") && !getenv("R2_INPUT");
    cfg.logLevel = envFlag("R2_AURORA_DEBUG") ? LOG_DEBUG : LOG_INFO;
    {
        const char* t = getenv("R2_GX_THREAD");
        s_gxThread = !t || *t != '0';
    }
    cfg.gxProcessingMode = s_gxThread ? GX_PROCESSING_THREAD : GX_PROCESSING_INLINE;
    cfg.mem1Size = 0;
    cfg.mem2Size = 0;
    if (envFlag("R2_HEADLESS")) cfg.surface.type = AURORA_SURFACE_HEADLESS;
    cfg.allowCpuAdapter = envFlag("R2_CPU_GPU");  // a software renderer (llvmpipe / WARP): tests on machines without a GPU
    cfg.startFullscreen = settings::get().fullscreen;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--fullscreen")) cfg.startFullscreen = settings::get().fullscreen = true;
    // The 48:9 choice starts windowed and spans the screens once Aurora is up (applyDisplaySettings):
    // SDL's fullscreen first would fill one of them for a moment.
    // VR two-player (R2_VR_2P=1): the window starts borderless on the main display unless asked not to
    if (vr2pBorderless()) cfg.startFullscreen = true;
    coop2m::beforeAurora(cfg);  // (co-op on two monitors: the main window borderless)
    if (fullscreenSpans()) cfg.startFullscreen = false;
    // R2_BACKGROUND: automated runs - the window opens behind everything without taking focus
    // (it still renders, and PrintWindow can capture it).
    const bool background = envFlag("R2_BACKGROUND");
    if (background) {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED, "0");
    }
    // Controllers are updated on the input thread (input.cpp): SDL's device scans take seconds
    // on some machines, and the event pump would run them on the game's thread.
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
#ifdef R2_HAS_ICON
    // the icon built into the exe (res/red_two.rc) for the window and taskbar too
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
#endif
    // The ubershader mode before Aurora loads the pipeline cache: with them off, the uber
    // pipelines are neither derived from the cached shaders nor built from their stored rows
    // (patch 0028) - Aurora's own default is on, and applyDisplaySettings below comes too late.
    AuroraSetUberShaders(uberShaderMode());
    // VR: the frame is drawn for two eyes (most draws twice): room for twice the uniforms a frame
    // (Aurora's largeFrames: ~290 MB more memory; without it a busy frame lost its last draws,
    // the HUD among them)
    // Four times since the tester's fifth session: an in-engine cutscene in an asteroid field ran out of
    // the twice-sized buffer, up to 22,000 draws a frame dropped (`frame buffers full`), and the
    // headset showed a black picture. ~1 GB of memory in all (the five staging copies).
    // R2_VR_UNIFORMS=<1-4>: that many times the window's 48 MiB (2: as before).
    if (getenv("R2_STEREO_TEST") || vr::xr::wanted()) {
        auto& h = aurora::vr::hooks();
        h.largeFrames = true;
        const char* e = getenv("R2_VR_UNIFORMS");
        const int k = e && *e ? atoi(e) : 4;
        h.largeFramesScale = u32(std::clamp(k, 1, 4));
        logf("vr", "uniform buffer: %u x 48 MiB a frame (stereo draws most draws twice; R2_VR_UNIFORMS=1-4)", h.largeFramesScale);
    }
    // VR (vr/openxr.cpp): with a headset found, the renderer goes on the headset's adapter (D3D12)
    if (int backend = cfg.desiredBackend; vr::xr::preInit(&backend)) cfg.desiredBackend = AuroraBackend(backend);
    const AuroraInfo info = aurora_initialize(argc, argv, &cfg);
    vr::xr::postInit();
    settings::gameHzSettle();  // (R2_GAME_HZ=hmd | hmd/2: the game's rate from the headset's refresh, before the game boots)
    // R2_VR_VIEW_DUMP (tests): the headset's picture saved with the frame dumps (no headset: the hooks are free)
    if (envFlag("R2_VR_VIEW_DUMP") && !aurora::vr::hooks().frameEncode) {
        aurora::vr::hooks().frameEncode = vrViewEncode;
        aurora::vr::hooks().frameSubmitted = vrViewSubmitted;
        logf("vr", "R2_VR_VIEW_DUMP: the picture as a headset gets it is saved with each frame dump (gx_frame_<n>_vr.png)");
    }
    // R2_STEREO_CHECK (debugging): reads the same picture back through the same hook
    if (stereoCheckInit()) {
        auto& hooks = aurora::vr::hooks();
        if (!hooks.frameEncode) {
            hooks.frameEncode = vrViewEncode;
            hooks.frameSubmitted = vrViewSubmitted;
        }
        s_checkOn = hooks.frameEncode == vrViewEncode;
        if (!s_checkOn)
            logf("vr", "R2_STEREO_CHECK off: a headset's session has the picture (the check runs with R2_STEREO_TEST, no headset)");
    }
    if (background) {
        if (SDL_Window* w = aurora_get_window()) {
            if (void* hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))
                sendToBack(hwnd);
        }
    }
    vr2pPlaceWindow();       // (VR two-player: player 2's window on the display chosen; before the display settings)
    coop2m::placeMain();     // (co-op on two monitors, swap: the main window on player 2's display; before the display settings)
    applyDisplaySettings();  // (also the ubershader mode)
    coop2m::afterAurora();   // (co-op on two monitors: the second window on display 2, its present target, the mirror)
    mods::texturesInit();  // texture packs (Dolphin's format) into Aurora's replacement registry
    buttonIconsUpdate();   // Xbox button prompts (button_icons.cpp)
    static const char* backends[] = {"auto", "D3D11", "D3D12", "Metal", "Vulkan", "OpenGL", "OpenGL ES", "WebGPU", "null"};
    logf("gfx", "Aurora up: %s backend, window %ux%u", backends[info.backend], info.windowSize.width, info.windowSize.height);
    input::init(true);  // (before the launcher: the controllers drive it)
    // the launcher; also when there is no usable disc (it asks for one: setting off or not)
    launcherSetDisc(disc, discNote);
    if (disc.empty() || launcherWanted(argc, argv)) {
        if (disc.empty()) logf("disc", "none found: the launcher asks for it%s%s", discNote.empty() ? "" : ": ", discNote.c_str());
        runLauncher();
        disc = launcherDisc();
    }
    precompileShaders();
    s_enabled = true;
    gxSetSink(onCommand);
    gxSetSyncHook(gpSync);
    gxSetParkHook(gpSync);  // (R2_PERF_GPTHREAD=2 and up: on the GP thread when it parks)
    return true;
}

// R2_RESIZE="<seconds>:<w>x<h>[,...]": resize the window at those times (tests of what a
// player's resizing does, e.g. with the aspect matching the window)
static void scriptedResize() {
    struct Resize {
        u64 tb;
        int w, h;
    };
    static std::vector<Resize> list = [] {
        std::vector<Resize> v;
        if (const char* e = getenv("R2_RESIZE")) {
            for (const char* p = e; *p;) {
                double s = 0;
                int w = 0, h = 0;
                if (sscanf(p, "%lf:%dx%d", &s, &w, &h) == 3 && w >= 160 && h >= 120)
                    v.push_back({u64(s * double(kTbClock)), w, h});
                const char* comma = strchr(p, ',');
                if (!comma) break;
                p = comma + 1;
            }
        }
        return v;
    }();
    if (list.empty()) return;
    GpBracket own;
    gpAssertOwner("scriptedResize");
    static const u64 start = tbNow();
    if (tbNow() - start < list.front().tb) return;
    if (SDL_Window* w = aurora_get_window()) {
        SDL_SetWindowSize(w, list.front().w, list.front().h);
        logf("gfx", "R2_RESIZE: window %dx%d", list.front().w, list.front().h);
    }
    list.erase(list.begin());
}

void vblank() {
    s_vblanks++;
    if (!s_enabled) return;
    scriptedResize();
    hotkeys::tick();  // (before the game's input: a hotkey's buttons are muted for it)
    input::poll();
    // Keep the window responsive (and closable) while the game is not presenting: loading
    // screens, or a frame that never ends. Polling only reads SDL events, so it is safe mid-frame.
    if (tbNow() - s_lastPollTb > kTbClock / 10) pollEvents();
}

u64 frames() { return s_frames; }

std::string stats() {
    GpBracket own;
    gpAssertOwner("stats");
    const AuroraStats* st = aurora_get_stats();
    if (!st) return {};
    char b[320];
    snprintf(b, sizeof b,
             "aurora: %u draws (%u merged), pipelines %u queued %u created, %u skipped %u uber draws, %u KiB verts, "
             "%u KiB tex upload; arrays sent: %llu (%llu MiB)",
             st->drawCallCount, st->mergedDrawCallCount, st->queuedPipelines, st->createdPipelines, st->skippedDraws,
             st->uberDraws, st->lastVertSize / 1024,
             st->lastTextureUploadSize / 1024, (unsigned long long)s_arraySends, (unsigned long long)(s_arrayBytes >> 20));
    s_arraySends = s_arrayBytes = 0;
    std::string out = b;
    if (mods::loadedTextureCount()) out += "; " + mods::textureStats();
    return out;
}

}  // namespace rt::gfx

// --- save states ----------------------------------------------------------------------------
// The register state the stream built (BP, CP, XF as loaded, palette loads) is part of a state.
// After a load it goes to Aurora again through onCommand, as the game's own writes would
// (actions left out: EFB copies, palette loads, draw done and tokens), so Aurora's state, which
// belongs to the session's own timeline, matches the restored game. Textures and arrays are
// sent again at their next use; one frame may mix the two timelines.
namespace rt::gfx {
namespace {
struct TlutRec {
    u32 tmem, addr, entries;
};
bool replayedBp(u32 reg) {
    switch (reg) {
    case 0x45: case 0x47: case 0x48:  // draw done, tokens
    case 0x52:                        // EFB copy
    case 0x64: case 0x65: case 0x66:  // palette load, texture cache invalidation
    case 0x67:                        // performance counters
    case kScreenSpaceMarker:
    case 0xFE:                        // mask
        return false;
    default:
        return true;
    }
}
}  // namespace

void gpuDrain() { gpSync(); }
u32 lastFrameDraws() { return s_lastFrameDraws.load(std::memory_order_relaxed); }
float movieCenterAbove() { return s_movieCenterAbove.load(std::memory_order_relaxed); }

void notePictureLines(u32 lines) {
    s_cameraLines.store(lines, std::memory_order_relaxed);
    s_cameraLinesGen.fetch_add(1, std::memory_order_relaxed);
}

// Before a save state: what the game's texture copies hold, read back into guest memory. They
// live only on the GPU here (the hardware writes them to memory), and some are made once - in
// Guns of Dubrillion's play a 96x96 RGBA8 copy the walkway's walls sample is made long before -
// so after a load in a new session they were whatever memory held (the walls drew as rainbow
// noise). Read back, they are in the state, as on the console. The save waits for the readback
// (a frame or two; at most 30 tries, then it saves without what didn't come). R2_NO_SAVE_COPIES=1: off.
bool saveCopiesReady() {
    gpAssertOwner("saveCopiesReady");
    static const bool off = envFlag("R2_NO_SAVE_COPIES");
    if (off || !s_enabled) return true;
    static AuroraReadbackStream stream = 0;
    static int tries = 0;
    static std::vector<u32> addrs;
    if (!stream) stream = AuroraReadbackCreateStream();
    if (tries == 0) {
        addrs.clear();
        std::vector<AuroraReadbackCopySrc> srcs;
        for (const auto& [addr, d] : s_copyDests) {
            if (s_dispDests.count(addr)) continue;  // (display copies: the XFB, not a texture)
            const u8* host = physPtr(addr, copyBytes(d.fmt, d.w, d.h));
            if (!host) continue;
            // Only where memory is as it was at the copy: memory the game has since filled with
            // something else is the game's now (writing the copy over it crashed the game).
            const u8* all = physPtr(addr, d.bytes);
            if (!all || XXH3_64bits(all, d.bytes) != d.hash) continue;
            addrs.push_back(addr);
            srcs.push_back({u64(addr), host});
        }
        if (srcs.empty()) return true;
        if (!AuroraReadbackCaptureCopies(stream, srcs.data(), u32(srcs.size()))) {
            logf("state", "save: the texture copies can't be read back (saved without them)");
            return true;
        }
        tries = 1;
        return false;
    }
    std::vector<std::vector<u8>> bufs(addrs.size());
    std::vector<AuroraReadbackDest> dests(addrs.size());
    for (size_t i = 0; i < addrs.size(); i++) {
        const CopyDest& d = s_copyDests[addrs[i]];
        bufs[i].resize(copyBytes(d.fmt, d.w, d.h));
        dests[i] = {u64(addrs[i]), bufs[i].data(), u32(bufs[i].size()), GX_FALSE};
    }
    AuroraReadbackGet(stream, dests.data(), u32(dests.size()));
    u32 found = 0;
    for (const auto& d : dests) found += d.found ? 1 : 0;
    if (found < dests.size() && ++tries <= 30) return false;
    for (size_t i = 0; i < addrs.size(); i++) {
        if (!dests[i].found) continue;
        CopyDest& d = s_copyDests[addrs[i]];
        const u8* all = physPtr(addrs[i], d.bytes);
        if (!all || XXH3_64bits(all, d.bytes) != d.hash) continue;  // (changed while waiting)
        if (u8* mem = physPtr(addrs[i], u32(bufs[i].size()))) {
            memcpy(mem, bufs[i].data(), bufs[i].size());
            if (const u8* all = physPtr(addrs[i], d.bytes)) d.hash = XXH3_64bits(all, d.bytes);  // (still the copy)
        }
    }
    logf("state", "save: %u of %zu texture copies read back into memory (%d tries)", found, dests.size(), tries);
    tries = 0;
    return true;
}

void bridgeSaveState(state::Writer& w) {
    if (s_check.phase == StereoCheck::Saving) s_check.savedSeen = true;  // (R2_STEREO_CHECK)
    gpAssertOwner("bridgeSaveState");
    w.section("GFX ");
    w.pod(s_bp);
    w.pod(s_bpValid);
    w.pod(s_bpMask);
    w.pod(s_cp);
    w.pod(s_cpValid);
    w.pod(s_xfMem);
    w.pod(s_xfBlock);
    std::vector<TlutRec> tluts;
    for (const auto& [tmem, ld] : s_tlutLoads) tluts.push_back({tmem, ld.addr, ld.entries});
    w.vec(tluts);
    w.pod(s_screenSpaceWindow);
    w.pod(s_fillWindow);
}

void bridgeLoadState(state::Reader& r) {
    gpAssertOwner("bridgeLoadState");
    r.section("GFX ");
    r.pod(s_bp);
    r.pod(s_bpValid);
    r.pod(s_bpMask);
    r.pod(s_cp);
    r.pod(s_cpValid);
    r.pod(s_xfMem);
    r.pod(s_xfBlock);
    std::vector<TlutRec> tluts;
    r.vec(tluts);
    s_tlutLoads.clear();
    for (const TlutRec& t : tluts) s_tlutLoads[t.tmem] = {t.addr, t.entries};
    r.pod(s_screenSpaceWindow);
    r.pod(s_fillWindow);
}

void bridgeAfterLoad() {
    if (s_check.phase == StereoCheck::Loading) s_check.loadedSeen = true;  // (R2_STEREO_CHECK)
    gpAssertOwner("bridgeAfterLoad");
    if (!s_enabled) return;
    const u32 mask = s_bpMask;
    std::vector<u8> cmd;
    auto put32 = [&](u32 v) {
        for (int s = 24; s >= 0; s -= 8) cmd.push_back(u8(v >> s));
    };
    for (u32 reg = 0; reg < 256; reg++) {  // CP (array bases included: the bridge keeps those)
        if (!s_cpValid[reg]) continue;
        cmd = {0x08, u8(reg)};
        put32(s_cp[reg]);
        onCommand(cmd.data(), u32(cmd.size()));
    }
    for (u32 a = 0; a < kXfShadow; a++) {  // XF, in the blocks the game loaded
        const u32 n = std::min<u32>(s_xfBlock[a], kXfShadow - a);
        if (!n) continue;
        cmd = {0x10};
        put32(((n - 1) << 16) | a);
        for (u32 i = 0; i < n; i++) put32(s_xfMem[a + i]);
        onCommand(cmd.data(), u32(cmd.size()));
    }
    for (u32 reg = 0; reg < 256; reg++) {  // BP
        if (!s_bpValid[reg] || !replayedBp(reg)) continue;
        cmd = {0x61};
        put32((reg << 24) | (s_bp[reg] & 0xFFFFFF));
        onCommand(cmd.data(), u32(cmd.size()));
    }
    sendScissor();
    sendProjection();
    if (mask != 0xFFFFFF) {  // the game's pending BP mask (its next write takes it)
        s_bpMask = mask;
        fifo::write_u8(0x61);
        fifo::write_u32(0xFE000000u | mask);
    }
    // EFB copy destinations belong to the session before the load (they are not saved): the
    // loaded game has its own textures there. Kept, Aurora went on sampling the old copies for
    // them - after a load in Guns of Dubrillion's play, the walls beside the walkway (CMPR
    // 512x512 at 011CA5E0 and its neighbours) drew as rainbow noise. The game remakes its copies
    // each frame.
    for (const auto& [addr, dest] : s_copyDests) {
        if (u8* host = physPtr(addr, 32)) {
            aur(GX_AURORA_DESTROY_COPY_TEX);
            fifo::write_u64(reinterpret_cast<u64>(host));
        }
    }
    s_copyDests.clear();
    s_dispDests.clear();
    for (Array& a : s_arrays) a.sentSize = 0;
    for (TexMap& t : s_tex) t.dirty = true;
    for (TlutSlot& t : s_tlutSlots) t = TlutSlot{};
    for (auto& [key, t] : s_texInfo) {
        t.frame = ~0ull;
        t.hashTb = 0;
    }
    setMenuTiling(false);
    logf("state", "renderer state replayed");
}

}  // namespace rt::gfx
