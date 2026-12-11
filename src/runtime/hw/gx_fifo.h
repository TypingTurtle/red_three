#pragma once
#include "../ctx.h"

namespace rt {

struct PadState {
    bool connected = false;
    u16 buttons = 0x0080;  // PAD_USE_ORIGIN is always set by the controller
    u8 stickX = 0x80, stickY = 0x80, substickX = 0x80, substickY = 0x80, triggerL = 0, triggerR = 0;
};
PadState& padState(int port);

// Gather pipe (0xCC008000) -> GX command stream
void gxFifoWrite(u32 v, int size);
struct GxStats {
    u64 bytes = 0, draws = 0, vertices = 0, bp = 0, xf = 0, cp = 0, dl = 0, unknown = 0;
};
GxStats& gxStats();
// Receives every complete GX command (raw bytes, big-endian), e.g. for a renderer.
using GxSink = void (*)(const u8* cmd, u32 len);
void gxSetSink(GxSink sink);
void gxSetSyncHook(void (*hook)());  // called when the CPU reads the GP's status or pointers
// Level 2 and up (R2_PERF_GPTHREAD): called on the GP thread each time it parks, before it
// publishes its read pointer and breakpoint flag (the renderer catches up first); the CPU's reads
// then see the published values and call no sync hook.
void gxSetParkHook(void (*hook)());

// FIFO registers: CP (0xCC000000) and the PI's CPU FIFO (0xCC00300C-0x14)
void gxInit();
u16 gxCpRead(u32 off);
void gxCpWrite(u32 off, u16 v);
u32 gxPiRead(u32 off);
void gxPiWrite(u32 off, u32 v);
void gxResetGatherPipe();  // WPAR write
void gxFlushGatherPipe();  // PPCSync: drain a partly filled gather buffer

// PE events raised by the stream
void peToken(u16 token, bool irq);
void peFinish();

// --- the GP on its own thread (R2_PERF_GPTHREAD; docs/PERF_GPTHREAD_STAGES.md) ----------------
int gpThreadMode();            // R2_PERF_GPTHREAD: 0 off, 1 lockstep (stage 1), 2 protocol in lockstep (stage 2), 3 overlap
int gpThreadDefault();         // the mode without R2_PERF_GPTHREAD or the setting gp_thread: 3 on Windows, else 0 (Android: off until an arm64 phone test passes)
bool gpOnGpThread();
// Ownership (level 2 and up; no-ops below). The game thread stops the GP at a command boundary
// before it touches CP registers or bridge state, and lets it go afterwards; work that appeared
// meanwhile (a register write that would have run the GP) runs at the outermost gpResume. They
// nest; inside a main job they only count; on the GP thread they do nothing.
void gpStop();
void gpResume();
// Level 3 (a no-op below): before a state save, the GP runs on to its breakpoint or write
// pointer and parks, so the state is one any level loads. Game thread, outside gpStop.
void gpSettleForSave();
// Level 2: the GP thread's interrupts (draw done, tokens, the CP's line) reach the game thread as
// mail, served after each handoff and at safepoints (threads.cpp), in the order they were posted.
// Level 2: the VI snapshot the bridge reads while it executes (taken by the game thread at each
// kick and at the outermost gpStop); nullptr below level 2 (the bridge reads the VI live).
const struct ViSnap* gpViSnapshot();
// Level 3 (a no-op below): what the snapshot holds has changed (hw.cpp viWrite: video mode, frame
// buffers, XFB scaling; the cinematic skip). Game thread.
void gpViChanged();
// R2_GP_ASSERT=1 (level 2 and up): every bridge entry checks that its thread owns the bridge (the
// GP thread while it runs; the game thread under gpStop, in a main job, or before the GP thread
// exists) and logs the first times each entry did not. gpAssertMain: entries for the main thread
// only (the menu's toasts).
extern bool g_gpAssert;
void gpAssertFail(const char* entry, bool mainOnly);
inline void gpAssertOwner(const char* entry) {
    if (g_gpAssert) [[unlikely]] gpAssertFail(entry, false);
}
inline void gpAssertMain(const char* entry) {
    if (g_gpAssert) [[unlikely]] gpAssertFail(entry, true);
}
bool gpBusy();  // level 3: the GP thread is executing or waits for a main job (false below level 3)
bool gpMailPending();
void gpServiceMail();  // game thread
struct GpBracket {  // gpStop() ... gpResume() for a scope
    GpBracket() { gpStop(); }
    ~GpBracket() { gpResume(); }
    GpBracket(const GpBracket&) = delete;
    GpBracket& operator=(const GpBracket&) = delete;
};
// From the GP thread: the main (game) thread runs fn and this thread waits for it. From any other
// thread: calls fn. For what belongs to the main thread: SDL events, the window, the frame's
// begin and end. Timed as a main job (GpPerf::jobTb).
void gpOnMain(void (*fn)());
// Counters (always) and timers (R2_GP_PERF=1) since the last take; taken once a presented frame.
// A "stretch" is one run of the CP read side that fetches at least one byte (a kick).
struct GpPerf {
    u64 execTb = 0;      // executing stretches (split, bridge, waits on Aurora, main jobs), either thread
    u64 syncTb = 0;      // of that: waiting for Aurora's FIFO worker (gpSync)
    u64 jobTb = 0;       // of that: main jobs (frame begin and end)
    u64 handoffTb = 0;   // lockstep: the game thread inside a handoff (execTb + the two switches)
    u64 readSyncTb = 0;  // not in execTb: gpSync for the CPU reading the GP's status or pointers
    u64 waitTb = 0;      // level 3: the game thread waiting in gpStop for a running GP to park
    u32 stopsWaited = 0; // level 3: gpStops that had to wait
    u32 kicksReg = 0, kicksBurst = 0;    // stretches started by a CP register write / by a linked burst
    u64 bytesReg = 0, bytesBurst = 0;    // FIFO bytes fetched by each
    u32 syncs = 0, readSyncs = 0, jobs = 0;
    // Level 3: stopsWaited by where the game thread waited - gpHold (any gpStop; stopsHoldCpw: of
    // those, a CP register write's), gpSettle (a CP read pointer or distance read), gpSettleHeld
    // (a FIFO pointer write, or a state save)
    u32 stopsHold = 0, stopsSettle = 0, stopsSettleHeld = 0, stopsHoldCpw = 0;
    u64 jobMainTb = 0;      // level 3: the game thread running the GP thread's main jobs (gpServiceJob)
    u32 kicksSkipped = 0;   // R2_GP_BP_NOSTOP: outermost gpResumes that left work for the completing write
    u32 bpAhead = 0;        // R2_GP_BP_AHEAD: breakpoint writes done without stopping the GP (0x3C, 0x3E, CP_CR)
    u32 bpAheadHeld = 0;    // of the 0x3E and CP_CR writes tried that way, those written held after all
    u32 runsNoStop = 0;     // R2_GP_RUN_NOSTOP: CP_CLEAR and link/interrupt-enable CP_CR writes done while the GP ran
    u32 runsFallback = 0;   // of those writes, the ones that found it running a main job or a low half pending: held
};
GpPerf gpPerfTake();                 // timer fields in time-base units (0 unless R2_GP_PERF=1)
bool gpPerfTimers();                 // R2_GP_PERF=1
u64 gpTick();                        // 0 unless R2_GP_PERF=1
void gpPerfSync(u64 ticks);          // gx_bridge.cpp gpSync

}  // namespace rt
