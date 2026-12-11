// Runtime internals shared by the host side (not used by generated code).
#pragma once
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

#include "ctx.h"

namespace rt {

// --- logging --------------------------------------------------------------------------
void logf(const char* tag, const char* fmt, ...);
[[noreturn]] void fatal(const char* fmt, ...);
[[noreturn]] void quit(int code);  // terminate now (no DLL teardown)
const char* symName(u32 addr);  // nearest known name or nullptr
std::string describeAddr(u32 addr);
bool envFlag(const char* name);
// (diagnostic, R2_HEAP_CHECK: cpu.cpp) writes into guest RAM that are not guest stores (DMA, dcbz)
// are recorded (watchHost records them too); the game's heap check names the ones that touched a
// broken chunk
extern bool g_heapCheck;
void heapNoteWrite(u32 phys, u32 len, const char* who);
std::vector<std::string> heapWritesTouching(u32 lo, u32 hi, u64 sinceTb, size_t max);
std::string traceRing(int n);  // recent guest function entries (R2_TRACE)
void printTraceRing(FILE* f, int n);
void debugInit();  // R2_LOGFN, R2_WATCH
void dumpThreads();  // guest OSThread list (debugging)
u32 peekGuest32(u32 a);  // a guest word without faulting (VM pages not mapped read as 0)
std::string guestBacktrace();  // threads.cpp: the running guest thread's call chain (fatal errors)
void printHostStack(FILE* f, int skip);  // main.cpp: the host call stack, symbolized (fatal errors)
#ifndef _WIN32
[[noreturn]] void hostCrash(int sig, void* siginfo, void* ucontext);  // main.cpp: a host crash (signal handlers)
#endif

// --- memory ---------------------------------------------------------------------------
constexpr u32 kMem1Size = 0x01800000;
constexpr u32 kVmBase = kVmStart, kVmSize = kVmLen;  // the VM region: ctx.h, from game_addr.h
constexpr u32 kLockedCache = 0xE0000000, kLockedCacheSize = 0x4000;
// The port's own guest memory, past the end of MEM1 in the BAT window (no game code addresses
// it): enlarged copies of tables the game sizes for its 4:3 view (hle_game.cpp, port tables).
// Committed at start and saved in states.
constexpr u32 kPortArena = 0x8F000000, kPortArenaSize = 0x80000;
// The game's heap extension: 8 MiB of RAM right after MEM1 (physical 0x01800000-0x01FFFFFF,
// cached 0x81800000 and uncached 0xC1800000, mapped with MEM1 like a 32 MiB console), which the
// game is never told about (0x80000028 says 24 MiB) and only gets for an allocation its full
// heap would fail (hle_game.cpp, heap extension). Inside 32 MiB so every device register that
// holds a physical address reaches it (texture bases keep 20-21 bits of address >> 5).
constexpr u32 kMem1Ext = 0x00800000, kMem1Mapped = kMem1Size + kMem1Ext;
bool memInit();
// MEM1 or its extension (guest RAM at g_base + a)
inline bool isMem1(u32 a) { return (a >= 0x80000000u && a < 0x80000000u + kMem1Mapped) || (a >= 0xC0000000u && a < 0xC0000000u + kMem1Mapped); }
// Physical address (as DMA engines see it) -> host pointer into MEM1, or nullptr.
u8* physPtr(u32 phys, u32 len);

// --- VM region (vm.cpp) ---------------------------------------------------------------
void vmFlushAll();
void vmSetSdr1(u32 v);
void vmAramReport();  // R2_VM_SLOTS: the game's ARAM swap slots
void vmSlotPeak();    // R2_VM_PEAK=1: the most ARAM swap slots in use, every 30 s (main.cpp: each frame)
void vmStatsFrame();          // R2_VM_STATS=1: per presented frame (profiler.cpp)
std::string vmStatsText();    // R2_VM_STATS=1: ", VM per frame ..." for the 30 s perf line ("" off)
// whether the page holding a is in the game's page table now (an access there cannot fault)
bool vmMapped(u32 a);

// --- guest functions ------------------------------------------------------------------
GuestFn lookupFn(u32 addr);
void replaceFn(u32 addr, GuestFn fn);  // an indirectly called function's table entry (hleInit)
GuestFn lookupOrig(u32 addr);  // translated body of a hooked function
void tableInit();
void interpret(Ctx& c, u32 addr);  // interp.cpp: code with no recompiled function
GuestFn lookupExtra(u32 addr);      // interp.cpp: recompiled resource code the game copied to addr
bool runExtra(Ctx& c, u32 addr);    // runs it there (relocation base: addr); false: none
void profilerStart();  // profiler.cpp: R2_PROFILE=<seconds> (call on the guest's host thread)
void profilerGpThread();  // profiler.cpp: called on the GP thread as it starts (R2_PROFILE_THREAD=gp|both)
// profiler.cpp, always on: stall reports (no frame for 250 ms: where the game thread is) and a
// perf line every 30 s. diagStart on the guest's host thread; diagFramePresented per frame.
void diagStart();
void diagFramePresented(u32 draws, u64 presentTb);
u64 diagLastPresentTb();  // time base of the last frame the game presented (0: none yet)  // presentTb: time in aurora_end_frame
extern u64 g_idleTb;  // time the guest's host thread waited for the next event (idleWait)

// --- time and events ------------------------------------------------------------------
constexpr u64 kBusClock = 162000000, kCpuClock = 486000000, kTbClock = kBusClock / 4;
u64 tbNow();
// The game's clock (cpu.cpp): the guest time base set from the PC's local time at boot, as a
// GameCube's boot ROM sets it from its real-time clock; R2_CLOCK=HH:MM / local (tests)
void timeBaseInit();
u32 guestClockSeconds();  // the game's clock now: seconds since 2000-01-01 00:00 (local time)
u32 rtcSeconds();         // what the EXI real-time clock reads (hw.cpp)
extern u64 g_warpTb;  // total idle skip (events.cpp)
// Deterministic guest clock (events.cpp; experimental netplay): the guest's time moves only with
// the guest (detAdvance where it reads time or polls hardware; idle jumps to the next event)
void setDeterministic(bool on);
bool deterministic();
void detAdvanceOn(u64 ticks);
extern bool g_detLoops;  // (set with the deterministic clock, events.cpp)
// Inline so the default build's MMIO and time base reads pay one load and branch, no call
inline void detAdvance(u64 ticks) {
    if (g_detLoops) [[unlikely]] detAdvanceOn(ticks);
}
u64 tbHostNow();  // the host's clock in time base units (tbNow less any idle skip, events.cpp)                       // guest time base (40.5 MHz)
u64 timerThreadCpuUs();  // events.cpp: CPU time the event timer thread has used, in us (0: not known)
void schedule(int id, u64 atTb);   // (re)arm event id at time base value
void unschedule(int id);
bool scheduled(int id);
void eventsInit();
void runDueEvents();               // on the guest thread: fire every due event
void wakeGuest();                  // from any host thread: make the guest poll
enum Event : int {
    EV_VI = 0,
    EV_DEC,
    EV_DI,
    EV_AI,
    EV_ARAM,
    EV_DSP,
    EV_SI,
    EV_EXI0,
    EV_EXI1,
    EV_PE = EV_EXI1,  // (slot reused: a draw done's interrupt, a little after the GP reads it - hw.cpp)
    EV_EXI2,
    EV_COUNT
};
void decWrite(u32 v);
u32 decRead();

// --- interrupts -----------------------------------------------------------------------
// PI interrupt sources (INTSR bits)
enum : u32 {
    PI_ERROR = 1 << 0,
    PI_RSW = 1 << 1,
    PI_DI = 1 << 2,
    PI_SI = 1 << 3,
    PI_EXI = 1 << 4,
    PI_AI = 1 << 5,
    PI_DSP = 1 << 6,
    PI_MEM = 1 << 7,
    PI_VI = 1 << 8,
    PI_PE_TOKEN = 1 << 9,
    PI_PE_FINISH = 1 << 10,
    PI_CP = 1 << 11,
    PI_DEBUG = 1 << 12,
    PI_HSP = 1 << 13,
};
void piSetIrq(u32 bits, bool on);
bool piPending();
bool decPending();
void decAck();

// --- threads (threads.cpp) ------------------------------------------------------------
void threadsInit(Ctx*& bootCtx);
Ctx& curCtx();
void deliverException(Ctx& c, u32 exc, u32 pc);

// --- devices --------------------------------------------------------------------------
bool discOpen(const std::string& path);
bool discRead(u64 off, void* dst, u32 len);
// main.cpp: whether an image is the disc Red Two needs (Rogue Leader, USA, GSWE64 revision 0):
// "" if so, else why not in a sentence; *what: what it is ("Star Wars Rogue Squadron II (GSWE64),
// RVZ image, 1.4 GiB") when it could be read
std::string discProblem(const std::string& path, std::string* what = nullptr);
std::string discFileAt(u64 off);  // "path+0xoffset" of the disc file containing off (debugging)
bool discIsMovie(u64 off);        // main.cpp: off is in a movie file (.vid / .thp)
double secondsSinceMovieRead();   // hw.cpp: guest seconds since the disc last read a movie file
void hwInit();
void viFrameHook();  // called once per guest frame (XFB handoff)
bool viIsFramebuffer(u32 addr);  // hw.cpp: has the VI been told to scan out this XFB?
void viSetRate(double fps);  // hw.cpp: retrace rate (60 = 59.94 Hz NTSC, or 90/120/144; R2_GAME_HZ=hmd/2 37.5)
double viRate();           // current retrace rate in Hz
// hw.cpp (R2_GAME_HZ=hmd: vr/openxr.cpp locks the retrace to the headset's frames): the next
// retrace that much later (negative: earlier), in ns; added up until it comes, at most 1/32 of a
// period a retrace
void viTrim(int64_t ns);
u32 viRetraceCount();      // retraces so far
bool benchUncap();         // events.cpp: R2_BENCH_UNCAP=<retrace> (test only), retraces on demand from then on
extern u64 g_benchViWanted;  // events.cpp/hw.cpp: the held retrace's due time
std::string hwState();    // PI interrupts and the retrace, one line (freeze captures)
std::string eventsState(); // the event table (freeze captures)
std::string peState();     // hw.cpp: the PE's interrupt flags and queues (freeze captures)
std::string diHistory();   // hw.cpp: the last 64 disc commands and whether each finished (freeze captures)
std::string gxFifoState(); // hw/gx_fifo.cpp: the GP FIFO, its breakpoint and the PE's interrupts (freeze captures)
u32 viXfbLines();          // lines the VI scans out (304 for letterboxed cinematics, 450 in game)
void setAudioSpeed(double speed, bool mute);  // hw.cpp: AI (audio) clock speed-up, output muted
void setDvdBoost(double boost);               // hw.cpp: disc reads that much faster
bool cinematicSkip();                         // hle_game.cpp: a cinematic is being skipped
std::string aiClockText();  // hw.cpp: perf lines - how late audio blocks came, blocks skipped (since the last call)
bool aiCatchUpPending();  // hw.cpp: an audio (AI) block is due and MusyX may take it (threads.cpp safepoint)
bool aiCatchUpStep();     // hw.cpp: start that block now if MusyX is ready for it
bool cinematicShown();                        // hle_game.cpp: a cinematic or movie is on screen (VR screen)
bool movieShown();                            // hle_game.cpp: of those, a movie (pre-rendered: always on the VR screen)
bool hudPanelsOn();                           // hle_game.cpp: the HUD's panels are on (a mission, in play or paused)
bool missionTimerOn();                        // hle_game.cpp: the mission timer is wanted (mission_timer or R2_MISSION_TIMER=1)
bool missionTimerShown(float* seconds);       // hle_game.cpp: the mission timer is shown now, with the game's mission clock (s)
float vrChaseScale();                         // hle_game.cpp: VR: the world scale's factor this frame (R2_VR_CHASE_SCALE in the chase view; else 1)
// VR: what the culling did with the scene's camera in its last update (hle_game_glre64.cpp; game
// thread: gx_bridge.cpp copies it in the frame's main job and formats it only for F10's dump)
struct VrCullDiag {
    u32 camera = 0, held = 0, alt = 0, calls = 0;
    bool head = false, checked = false, fresh = false, turned = false, reach = false;
    float tanX0 = 0.f, tanY0 = 0.f, volX = 0.f, volY = 0.f, farDist = 0.f, farK = 1.f, yaw = 0.f, pitch = 0.f, lead = 0.f, margin = 0.f;
    s32 rows = 0, room = 0;
    float rowsFactor = 0.f;
};
VrCullDiag vrCullDiagNow();
std::string vrCullNote(const VrCullDiag& d);
u32 cameraCuts();                             // hle_game.cpp: VR: player 1's camera's cuts so far (R2_VR_CUTSCENE_CAM; game thread: gx_bridge.cpp reads it in the frame's main job)
float cinematicHoldProgress();                // hle_game.cpp: 0-1 while B is held to skip one (0: not held)
int p1AssistSwitch(int which);                 // hle_game_glre64.cpp: player 1's auto roll (0) / auto level (1), the game's own switch: 1 on, 0 off, -1 not available (F1 CONTROLS rows)
void setP1AssistSwitch(int which, bool on);    // hle_game_glre64.cpp: set it (applied on the game's thread at its next frame)
bool moviePlaying();                          // hle_game_glre64.cpp: a movie is streaming
bool skyDitherHooked();                       // hle_game_glre64.cpp: game_dither works in this release (DitherStage hooked)
extern u16 g_injectButtons;                   // input.cpp: pressed on port 1 for the game (the cinematic skip)
void hleFrame();                              // hle_game.cpp: once per guest frame (viFrameHook)
void hleInit();                               // hle_game.cpp: once, after the function table is built
void setGameAspect(double aspect);  // hle_game.cpp: the game's camera aspect (widescreen)
// hw.cpp: a display copy to dest lands at this line of the VI's (front or back) frame buffer
bool viLocateCopy(u32 dest, u32 strideBytes, u32& line, u32& lines, u32 linesIfOff = 0);  // (linesIfOff: the height to assume while the VI shows nothing)
float viXfbScaleX();  // hw.cpp: the VI's horizontal scaling of the XFB (1: none)
std::string viDescribe();  // hw.cpp: the VI registers that place the picture (for logs)
// hw.cpp: what the GX bridge reads of the VI (and the cinematic skip) while it executes, taken by
// the game thread at a kick (R2_PERF_GPTHREAD=2 and up: the bridge runs on the GP thread)
struct ViSnap {
    u32 lines = 0;        // viXfbLines
    float scaleX = 1.f;   // viXfbScaleX
    u32 top[2] = {};      // the frame buffers viLocateCopy looks in
    u32 retraces = 0;     // viRetraceCount
    bool skip = false;    // cinematicSkip
};
void viSnapshot(ViSnap& s);
bool viLocateCopy(const ViSnap& vi, u32 dest, u32 strideBytes, u32& line, u32& lines, u32 linesIfOff = 0);
// hw.cpp: memory card images (the save importer, dolphin_import.cpp)
std::string cardImagePath(int slot);                       // the image file of slot A
bool cardCurrentImage(int slot, std::vector<u8>& out);     // the inserted card (false: none yet)
void cardDetach(int slot);  // the file was replaced: keep the game's later writes in memory only
void cardFlushNow();        // card writes not yet in the image file go there now (before quitting)
// main.cpp: start a new instance with the same arguments, then quit. The new instance goes
// straight into the game, or to the launcher with toLauncher (R2_LAUNCHER=1/0 in its environment).
void restartGame(bool toLauncher = false);
void resetGame(bool toLauncher = false);
void setRestartProgram(const std::string& path);  // main.cpp: restarts start this program instead (an update)  // main.cpp: the menu's reset (card writes flushed, then restartGame)
// main.cpp: the window was closed or the menu's quit chosen: a save state being written and the
// memory card's last writes reach their files, then the process ends
[[noreturn]] void quitToDesktop();

// hle_game.cpp: the game's own passcode unlocks (flags of its progress block, kept in its save),
// for the menu's cheats page. Each game has its own list (Item: Rogue Leader's).
namespace unlocks {
enum Item : int { AllMissions, TechUpgrades, AceMode, ArtGallery, MusicHall, Documentary, Commentary, Credits, BlackWhite, Count };
int count();                    // the rows: 0 .. count() - 1
const char* section(int item);  // a heading shown before this row (nullptr: none)
const char* name(int item);
const char* help(int item);
int state(int item);          // 1 on, 0 off, -1 not known yet (the game has not run a frame)
void set(int item, bool on);  // applied at the game's next frame
// the record in the settings (the launcher, before the game has loaded its save): 1 on, 0 off,
// -1 none kept for this game; record() also changes the settings (saved by the caller)
int recorded(int item);
void record(int item, bool on);
}  // namespace unlocks

void vr2pBeforeSave();  // hle_game_glre64.cpp: R2_VR_2P=window: player 2's field of view put back before a save state

namespace gfx {
bool menuOpen();  // gfx/menu.cpp: the settings menu has the controls (the game sees idle pads)
bool launcherShowing();  // gfx/menu.cpp: the launcher is up (the game has not started)
// gfx/touch.cpp: on-screen touch controls (Android): every SDL event, drawn inside a frame,
// merged into port 1's PADStatus (false: not in use)
void touchEvent(const void* sdlEvent);
void touchDraw();
bool touchApply(void* padStatus);
void setHudAnchoring(bool on);  // gfx/menu.cpp: widescreen HUD pieces at the screen edges (in flight)
u32 lastFrameDraws();  // gfx/gx_bridge.cpp: draws in the last presented frame (a movie: one or two)
void notePictureLines(u32 lines);  // gfx/gx_bridge.cpp: the lines of the picture a camera was just built for (Aurora's letterbox factor; game thread)
float movieCenterAbove();  // gfx/gx_bridge.cpp: a movie is shown at 16:9 in windows wider than this (0: none)
bool vrInPlay();       // gfx/gx_bridge.cpp: both eyes are drawn and the frame is play (the VR layers' play, not the VR screen)
bool vrOnScreen();     // gfx/gx_bridge.cpp: VR is on and the frame goes on the VR screen (the game's own picture: menus, movies, pause)
bool vr2pWindowPlay(); // gfx/gx_bridge.cpp: R2_VR_2P=window and the last frame was co-op play's split screen (player 2's camera gets the window's shape)
bool vr2pAtlasOn();    // gfx/gx_bridge.cpp: R2_VR_2P=1 (or, unset, the setting vr_two_player) with VR or the stereo test (VR two-player stage 2; decided once at start)
void vr2pWindowPixels(int w, int h);  // gfx/gx_bridge.cpp: the window's pixels (menu.cpp, each frame): stage 2's band for player 2
float vr2pBandAspect();  // gfx/gx_bridge.cpp: stage 2: player 2's band's shape (width / height; 0: none yet)
bool vr2pBorderless();         // gfx/gx_bridge.cpp: stage 5: R2_VR_2P=1 and the window starts borderless (not R2_VR_2P_WINDOWED=1 / R2_WINDOW)
bool vr2pBorderlessHeld();     // ... and F11 has not switched it since (applyDisplaySettings keeps it borderless)
void vr2pBorderlessRelease();  // F11: the window mode is the player's from now on
void vr2pPacingBegin(s64 ns);  // gfx/gx_bridge.cpp: stage 5 (main thread): the frame start's wait (aurora_begin_frame)
void vr2pPacingFrame(s64 endNs);  // ... each frame's end: the window's state and display to Aurora, both cadences every 30 s
// >>> coop2m stage 1
int coop2mPlayerAlone();  // gfx/gx_bridge.cpp: two-monitor co-op stage 1's test: R2_COOP_2M=p1 -> 1, =p2 -> 2 (that player alone fills the window); stage 2: =1 -> 3 (both, player 2 in the band); else 0
// <<< coop2m stage 1
// >>> vr2m (VR + two monitors: notes vr2m_stages.md)
bool vr2mWanted();         // gfx/gx_bridge.cpp: VR two-player on AND vr_two_player_two_monitors=1 (R2_VR_2M=1/0 overrides) - decided once at start
bool vr2mFromCoop();       // gfx/gx_bridge.cpp: VR two-player was turned on by "Two players: two monitors" with VR on (Dec 10)
bool coopAsksVr2pOn();     // gfx/gx_bridge.cpp: "Two players: two monitors" (or R2_COOP_2M=1) with VR on - decided once at start
float vr2pWindowCapNow();  // gfx/gx_bridge.cpp: the window's presents cap (Hz) while it bites (the game over it), else 0
// <<< vr2m
bool cmdCrossWanted();  // gfx/gx_bridge.cpp: hle marks the command cross's pieces (two HUD players; off only with R2_CROSS_OFF=1)
u32 widenedAspects(float* out, u32& count);  // gfx/menu.cpp: the list (at most 8) and its generation
u32 widenedAspectsGen();
void noteWidenedAspect(float aspect, bool deferred = false);  // gfx/menu.cpp: a projection aspect a camera was widened to (deferred: Aurora gets it at the next frame boundary; for game-thread hooks mid-frame)
void buttonIconsUpdate();  // gfx/button_icons.cpp: Xbox / PlayStation button prompts per the setting, controller and bindings
void buttonIconsNoteTexture(u32 fmt, u32 w, u32 h, const u8* data, u32 bytes);  // a bound texture (baked prompts)
void setMenuTiling(bool on);    // gfx/gx_bridge.cpp: widescreen menu backgrounds tiled into the sides
}

namespace input {
void init(bool pads);  // pads: Aurora PAD (after the window exists); false = R2_INPUT script only
void poll();  // once per frame: Aurora pads/keyboard -> SI controller state
void rumble(int chan, u32 cmd);  // SI motor bits: 0 stop, 1 rumble, 2 hard stop
bool isPlayStation(int sdlGamepadType);  // an SDL_GamepadType of a PS3 / PS4 / PS5 controller
bool port1PlayStation();  // port 1's controller is a PlayStation one (as of the last poll; button prompts)
// the settings' deadzone (round, rescaled) and sensitivity of the control stick or the C-stick; -1..1
void shapeStick(float& x, float& y, bool mainStick, int port = 0);  // port: whose settings (0-based)
// The control stick (-1..1, as the controller reports it) as the game gets it: raw PADStatus
// values, which the game's own PADClamp then takes 15 off and limits to 72 (stick menu meter: the
// turn / pitch rate that gives in flight, 0..1 of the craft's maximum, in rateX / rateY).
// shaped false: x, y are taken as they are (a flight stick: its own deadzone, no sensitivity); port: whose settings (0-based)
void mainStickToGame(float x, float y, s8& rawX, s8& rawY, float* rateX = nullptr, float* rateY = nullptr, bool shaped = true,
                     int port = 0);
// The C-stick likewise (PADClamp: 15 off, at most 59, 31 each on the diagonal); gameX / gameY: the
// fraction of its range the game reads (stick menu meter).
void cStickToGame(float x, float y, s8& rawX, s8& rawY, float* gameX = nullptr, float* gameY = nullptr, int port = 0);
// Port 1's triggers for the menu's trigger meter: how far each is pulled (0..1, from SDL), what
// the game gets (analog 0..255 after the travel curve; the click bit) and where the click sits on
// the travel (0: not on the trigger - the bumpers have it). 1: read; 0: no controller on port 1;
// -1: the input thread has the controllers (a device scan): keep the last reading.
struct TriggerView {
    float travel[2];
    u8 analog[2];
    bool click[2];
    float clickAt[2];
};
int portTriggers(TriggerView& v, int port = 0);  // port 0 or 1 (player 1 or 2)
// R2_COOP_SPEED_LOG=1 (log only; hle_game_glre64.cpp coopSpeedLine): ports 1 and 2 at each stage
// of poll() since the last coopInputTake, lowest..highest of each value, so a second's line can say
// whether one player's controller reached the other player's port, and at which stage.
struct CoopStage {  // one port at one stage
    // stick X, Y, C-stick X, Y (-128..127; the device stage: SDL's own sign, Y down), triggers L, R (0..255)
    int lo[6] = {1 << 30, 1 << 30, 1 << 30, 1 << 30, 1 << 30, 1 << 30};
    int hi[6] = {-(1 << 30), -(1 << 30), -(1 << 30), -(1 << 30), -(1 << 30), -(1 << 30)};
    u32 orButtons = 0, andButtons = ~0u;  // the buttons word, OR and AND over the period
    u32 n = 0;                            // readings
    void add(const int v[6], u32 buttons) {
        for (int i = 0; i < 6; i++) lo[i] = v[i] < lo[i] ? v[i] : lo[i], hi[i] = v[i] > hi[i] ? v[i] : hi[i];
        orButtons |= buttons, andButtons &= buttons, n++;
    }
    int span(int i) const { return n ? hi[i] - lo[i] : 0; }
    bool buttonsMoved() const { return n && orButtons != andButtons; }
};
struct CoopInputPeriod {
    CoopStage dev[2];    // the port's own controller read from SDL directly (not through Aurora's port routing)
    CoopStage keys[2];   // the keyboard, on the port that has its bindings: [0] keys down, buttons word = which (a hash)
    CoopStage aurora[2]; // the port as Aurora's PADRead gave it (controller and keyboard), before the flight stick
    CoopStage stick[2];  // the flight stick's part: the port after hotas::apply, on readings where it changed it
    CoopStage extra[2];  // the port after gyro aiming, touch controls, the skip's taps or a test script, where they changed it
    CoopStage si[2];     // what the SI poll answers the game (padState: after shaping, menu idling, mutes)
    u32 polls = 0, devPolls = 0;  // polls; polls with the controllers read (the controller lock held)
    u32 samePolls = 0;            // polls in which ports 1 and 2 resolved to the same controller
    u32 menuPolls = 0, mutedPolls = 0, idlePolls[2] = {};  // the menu open; a hotkey muting; the port idled after the menu
    bool devFromAurora[2] = {};   // the port's controller is not an SDL gamepad (an adapter or none): dev = Aurora's port
    int stickPort = -1;           // the port the flight stick plays as (0-based; -1: none). Its part on the other port is a bleed.
};
void coopInputTake(CoopInputPeriod& out);  // the period so far; a new one starts
// The game thread may call SDL's controller API while this is held. Not held: the input thread
// is updating the controllers, maybe a device scan of seconds - use the previous state instead.
class JoystickAccess {
public:
    JoystickAccess();
    ~JoystickAccess();
    JoystickAccess(const JoystickAccess&) = delete;
    JoystickAccess& operator=(const JoystickAccess&) = delete;
    explicit operator bool() const { return m_held; }

private:
    bool m_held = false;
};
}  // namespace input

}  // namespace rt
