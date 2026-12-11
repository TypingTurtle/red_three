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

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <aurora/gfx.hpp>
#include <dolphin/gx/GXStruct.h>
#include <aurora/texture.hpp>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <xxhash.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXCommandList.h>

#include <algorithm>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <vector>

#include "../../../extern/aurora/lib/gx/fifo.hpp"

#ifdef _WIN32
// user32 SetWindowPos without pulling <windows.h> into this file (its macros clash with GX names).
extern "C" __declspec(dllimport) int __stdcall SetWindowPos(void*, void*, int, int, int, int, unsigned);
extern "C" __declspec(dllimport) long long __stdcall GetWindowLongPtrW(void*, int);
extern "C" __declspec(dllimport) long long __stdcall SetWindowLongPtrW(void*, int, long long);
extern "C" __declspec(dllimport) int __stdcall GetSystemMetrics(int);
extern "C" __declspec(dllimport) int __stdcall ShowWindow(void*, int);
#endif
#include "../achievements.h"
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
std::unordered_map<u32, std::vector<u8>> s_softKeys;  // XFB address -> the soft copy's key memory
bool snapLocked(u32 xfb) { return s_snapSrc == xfb && s_frames <= s_snapFrame + 2; }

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

#ifdef __ANDROID__
// (Android: SDL's event pump, Aurora and the menu's handlers call Java: runtime.h onHostStack.
// Elsewhere pollEvents is this function itself, as before.)
void pollEventsHost();
void pollEvents() {
    onHostStack([] { pollEventsHost(); });
}
void pollEventsHost() {
#else
void pollEvents() {
#endif
    GpBracket own;  // (level 2: SDL events reach the menu, settings, F10, the window)
    gpAssertOwner("pollEvents");
    s_lastPollTb = tbNow();
    const AuroraEvent* e = aurora_update();
    for (; e && e->type != AURORA_NONE; ++e) {
        if (e->type == AURORA_EXIT) {
            logf("gfx", "window closed");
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
            aurora_end_frame();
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

#ifdef __ANDROID__
// (again when the app comes back from the background: main.cpp, markSessionRunning)
void sessionRunning() {
    if (s_sessionMarker.empty()) return;
    if (FILE* f = fopen(s_sessionMarker.c_str(), "w")) {
        fputs("Red Three is running (removed when it quits normally)\n", f);
        fclose(f);
    }
}
#endif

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
#ifdef __ANDROID__
    sessionRunning();
#else
    if (FILE* f = fopen(s_sessionMarker.c_str(), "w")) {
        fputs("Red Three is running (removed when it quits normally)\n", f);
        fclose(f);
    }
#endif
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
            aurora_end_frame();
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
void gpSync() {
    gpAssertOwner("gpSync");
    if (!(s_gxThread && s_inFrame)) return;
    const u64 t0 = gpTick();
    fifo::drain();
    gpPerfSync(gpTick() - t0);
}

// The main thread's part of a frame's start (SDL events, the window). With R2_PERF_GPTHREAD the
// bridge runs on the GP thread and this runs as a main job (gpOnMain); the FIFO writes after it
// stay on the caller.
void beginFrameOnMain() {
    // (Android: ImGui's new frame sets the cursor, a Java call)
    R2_ON_HOST_STACK(
        pollEvents();
        s_inFrame = aurora_begin_frame();
    )
}
void ensureFrame() {
    if (s_inFrame) return;
    gpOnMain(beginFrameOnMain);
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
};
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
        u32 outW = 0, outH = 0;
        for (const PicturePart& part : pic.parts)
            if (part.done) {
                outW = std::max(outW, part.w);
                outH = std::max<u32>(outH, u32(double(pic.lines) * part.h / 480.0 + 0.5));
            }
        if (outW && outH) {
            std::vector<u8> out(size_t(outW) * outH * 4, 0);
            for (size_t i2 = 0; i2 < out.size(); i2 += 4) out[i2 + 3] = 255;
            for (size_t j = 0; j < pic.parts.size(); j++) {
                const PicturePart& part = pic.parts[j];
                if (!part.done) continue;
                const double sy = part.h / 480.0;
                const u32 from = u32(part.srcTop * sy + 0.5), n = u32(part.rows * sy + 0.5), to = u32(part.line * sy + 0.5);
                for (u32 r = 0; r < n && from + r < part.h && to + r < outH; r++)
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
                if (part.done) targetW = part.w, targetH = part.h;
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
            }
            logf("gfx", "picture of frame %llu saved (%zu parts)", (unsigned long long)pic.frame, pic.parts.size());
        }
    }
}

// A frame's end is all main-thread work (menu, touch, the present, the perf line, pictures, the
// pad's Start, menu tiling): a main job with R2_PERF_GPTHREAD (gpOnMain).
#ifdef __ANDROID__
// (Android: the menu's actions and ImGui's text input and clipboard call Java: onHostStack.
// Elsewhere endFrameOnMain is this function itself, as before.)
void endFrameHost();
void endFrameOnMain() {
    onHostStack([] { endFrameHost(); });
}
void endFrameHost() {
#else
void endFrameOnMain() {
#endif
    menuDraw();
    touchDraw();
    const u64 endStart = tbNow();
    mods::textureFrame(false);  // (Aurora's replacement counters reset at the end of a frame)
    aurora_end_frame();
    mods::textureFrame(true);
    const u64 endDone = tbNow();
    frameLog(endStart, endDone);
    diagFramePresented(s_frameDraws, endDone - endStart);  // session log: perf lines, stall reports (profiler.cpp)
    tileFrameEnd();
    s_inFrame = false;
    s_frames++;
    if (padState(0).buttons & 0x1000) s_startFrame = s_frames;  // (PAD_BUTTON_START)
    if (!s_pictures.empty()) [[unlikely]] picturePoll();
    // Rebel Strike's menu screens (results, Mission Failed...) lay the same kind of panel mosaic
    // over 4:3 as Rogue Leader's. Its missions have no state hook here, but tiling only acts on
    // a run of kTileRun ascending CMPR panels: in every mission, cutscene and intro capture the
    // longest run was 2 (the menu mosaics: 30). Not in letterboxed frames (cinematics).
    {
        const u32 lines = viXfbLines();
        setMenuTiling(settings::get().tileMenus && (lines == 0 || lines >= 440));
    }
    s_lastFrameDraws.store(s_frameDraws, std::memory_order_relaxed);
    s_frameDraws = 0;
    s_movieInFrame = false;
    s_topCopied = false;
    s_lastFrameTb = tbNow();
}
void endFrame() {
    if (!s_inFrame) return;
    gpOnMain(endFrameOnMain);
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

void prepareCopy(u32 cp) {
    const u32 tl = s_bp[0x49], wh = s_bp[0x4A];
    const u32 left = tl & 0x3FF, top = (tl >> 10) & 0x3FF;
    const u32 w = (wh & 0x3FF) + 1, h = ((wh >> 10) & 0x3FF) + 1;
    if (cp & (1u << 14)) {  // to the XFB
        s_dispDests.insert((s_bp[0x4B] & 0xFFFFFF) << 5);  // (see CopyDest)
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
    aur(GX_AURORA_LOAD_COPY_SRC);
    fifo::write_u32(left);
    fifo::write_u32(top);
    fifo::write_u32(w);
    fifo::write_u32(h);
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

void dumpCommand(const u8* p, u32 len) {
    const u8 op = p[0];
    if (op >= 0x80 && op < 0xC0) {
        const u32 n = be16(p + 1), vs = n ? (len - 3) / n : 0;
        fprintf(s_dump, "DRAW #%u prim %02X fmt %u count %u vsize %u vcd %08X/%08X vat %08X %08X %08X:", s_frameDraws, op & 0xF8, op & 7, n,
                vs, s_vcdLo, s_vcdHi, s_vatA[op & 7], s_vatB[op & 7], s_vatC[op & 7]);
        for (u32 i = 3; i < len && i < 3 + 4 * vs && i < 67; i++) fprintf(s_dump, " %02X", p[i]);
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
    const u32 tp = adj(s0 & 0x7FF, s_boxOffY), lf = adj((s0 >> 12) & 0x7FF, s_boxOffX);
    const u32 bm = adj(s1 & 0x7FF, s_boxOffY), rt = adj((s1 >> 12) & 0x7FF, s_boxOffX);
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
    u32 vp[6];
    memcpy(vp, s_xfVp, sizeof vp);
    for (int axis = 0; axis < 2; axis++) {
        const AxisMap m = axisMap(axis);
        vp[axis] = asBits(m.scale);
        vp[3 + axis] = asBits(m.origin);
    }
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
// the point where the game put it.
constexpr u32 kProjected2DMagic = 0x5C5230;
bool s_projected2DWindow = false, s_projected2DSent = false;
int s_projected2DPending = 0;  // point coordinates still to come
float s_projected2DXY[2] = {}, s_projected2DSentXY[2] = {};
// hle_HudElementDraw's bracket for every caller but the aim reticles: pieces of the 4:3 HUD
constexpr u32 kHudPieceMagic = 0x5C5240;
bool s_hudPieceWindow = false;
u8 s_hudPieceSide = 0;  // its element's side: 1 left, 2 right, 3 middle (0: not given)
// hle_HudPanels' bracket (Rebel Strike's HUD panels and their flashes)
constexpr u32 kHudPanelsMagic = 0x5C5250;
bool s_hudPanelsWindow = false;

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
    const float texW = float((img & 0x3FF) + 1) * sx, texH = float(((img >> 10) & 0x3FF) + 1) * sy;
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

void widePictureDepthEnd() {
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
    if (want == s_projected2DSent &&
        (!want || (s_projected2DXY[0] == s_projected2DSentXY[0] && s_projected2DXY[1] == s_projected2DSentXY[1])))
        return;
    s_projected2DSent = want;
    s_projected2DSentXY[0] = s_projected2DXY[0];
    s_projected2DSentXY[1] = s_projected2DXY[1];
    aur(GX_AURORA_SET_PROJECTED_2D);
    fifo::write_u8(want ? 1 : 0);
    fifo::write_f32(s_projected2DXY[0]);
    fifo::write_f32(s_projected2DXY[1]);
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
    float a = settings::aspectValue(st.aspect);
    if (a <= 0.f) {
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

// The draw's horizontal extent in (4:3) NDC: its positions through the current position
// matrix and projection. Plain formats only: no per-vertex matrix index.
bool drawExtentX(const u8* p, u32 len, float& minX, float& maxX) {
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
    minX = 1e30f;
    maxX = -1e30f;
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
        float x;
        if (s_xfProj[6]) {
            x = p0 * ex + p1;
        } else {
            const float ez = m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11];
            if (ez >= 0.f) return false;
            x = (p0 * ex + p1 * ez) / -ez;
        }
        minX = std::min(minX, x);
        maxX = std::max(maxX, x);
    }
    return true;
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
#ifdef __ANDROID__
void markSessionRunning() { sessionRunning(); }
#endif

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
        return s_frames - a.frame <= kRecent && std::abs(int(a.x) - int(x)) <= kNear &&
               std::abs(int(a.y) - int(y)) <= kNear;
    };
    z = 0;
    if (const auto it = s_peekLast.find(key); it != s_peekLast.end() && near(it->second)) {
        z = it->second.z;
    } else {
        int best = INT32_MAX;
        for (const auto& [k, a] : s_peekLast) {
            if (!near(a)) continue;
            const int d = std::abs(int(a.x) - int(x)) + std::abs(int(a.y) - int(y));
            if (d < best) best = d, z = a.z;
        }
    }
    s_peekAt[key] = {u16(x), u16(y)};
    s_peekPending.push_back({key, AURORA_READBACK_PEEK_Z, u16(x), u16(y)});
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
        if (s_dump) dumpCommand(p, len);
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
        if (s_seamPending && !isTileDraw()) seamBlend();  // the background is complete
        screenSpace2D();
        projected2D();
        hud2D(op, be16(p + 1));
        widenedAspectsInOrder();
        pictureLinesInOrder();
        s_fillMovie = moviePlanesDraw(op, be16(p + 1));
        s_movieInFrame |= s_fillMovie;
        fillScreen();
        prepareArrays(p);
        prepareTextures();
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
        fifo::write_data(p, len);
        fifo::finish_draw();
        if (tcTags) tcTagsEnd();
        if (water) waterExperimentEnd();
        if (wideDepth) widePictureDepthEnd();
        if (tcOutline) targetingOutlineEnd();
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
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kProjected2DMagic) {
            s_projected2DWindow = raw & 1;  // hle_HudElementDraw's bracket
            s_projected2DPending = (raw & 1) ? 2 : 0;
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFF8) == kHudPieceMagic) {
            s_hudPieceWindow = raw & 1;  // hle_HudElementDraw's bracket (the HUD's 4:3 panels)
            s_hudPieceSide = u8((raw >> 1) & 3);
            return;
        }
        if (reg == kScreenSpaceMarker && (raw & 0xFFFFFE) == kHudPanelsMagic) {
            s_hudPanelsWindow = raw & 1;  // hle_HudPanels' bracket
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
            if (shown && s_xfb && kHoldFrames > 0 && settings::get().aspect != settings::Aspect::R4_3) {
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
                const bool guard = settings::get().aspect != settings::Aspect::R4_3;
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
    const AuroraInfo info = aurora_initialize(argc, argv, &cfg);
#ifdef __ANDROID__
    androidLifecycleInit();  // (SDL is up: background and end events)
#endif
    if (background) {
        if (SDL_Window* w = aurora_get_window()) {
            if (void* hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))
                sendToBack(hwnd);
        }
    }
    applyDisplaySettings();  // (also the ubershader mode)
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
    // (Android: SDL and Aurora's controllers call Java - rumble, sensors: runtime.h onHostStack)
    R2_ON_HOST_STACK(
        scriptedResize();
        hotkeys::tick();  // (before the game's input: a hotkey's buttons are muted for it)
        input::poll();
        // Keep the window responsive (and closable) while the game is not presenting: loading
        // screens, or a frame that never ends. Polling only reads SDL events, so it is safe mid-frame.
        if (tbNow() - s_lastPollTb > kTbClock / 10) pollEvents();
    )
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
