// Co-op on two monitors (docs/TWO_MONITOR_COOP_DESIGN.md): the second OS window, on another
// display, with a present target of its own (Aurora patch 0156). Stage 0: the window shows a
// copy of the ordinary game picture (R2_COOP_2M_MIRROR=1, a test). Stage 3: with R2_COOP_2M=1 the
// same window shows player 2's band in two-view play (Aurora 0157) and that copy out of play.
// Unset, on() is false and nothing here runs: no window, no Aurora call.
// Every function runs on the main thread (SDL), except wantPicture (the bridge's thread).
#pragma once
#include "../ctx.h"

#include <aurora/aurora.h>  // (AuroraConfig: a typedef of an unnamed struct, not forward-declarable)

union SDL_Event;

namespace rt::gfx::coop2m {
// whether the session runs the second window (decided once, at the first call: gfx::init before
// Aurora): R2_COOP_2M_MIRROR=1, or R2_COOP_2M=1 without R2_COOP_2M_BAND. Off with VR, the stereo
// test, a headless run, a background run without R2_ONSCREEN or the 48:9 spanning window (logged).
bool on();
// before aurora_initialize: the main window starts borderless (not with R2_WINDOW, a test size)
void beforeAurora(AuroraConfig& cfg);
// after Aurora is up and the display settings are applied: the second window, its present target
// and the mirror. Off for the session (logged) when there is no second display and no
// R2_COOP_2M_WINDOW2, or when the window or its target cannot be made.
void afterAurora();
// every SDL event Aurora hands over (pollEvents). true: the second window's own event, handled
// here and kept from the menu, touch controls and the rest (the main window's events stay theirs).
bool event(const SDL_Event& e);
// the main window was closed (Aurora's exit event): the second window's target, then the window
void close();
// each frame: the game's wait for a frame slot at the frame's start (ns) ...
void frameBegin(s64 waitNs);
// ... and its end (aurora_end_frame's time, ns): window states, displays, pacing, the 30 s line
void frameEnd(u64 frame, s64 endNs);
// (the bridge's thread, a frame being dumped) the second window's picture of this frame is saved
// as gx_frame_<n>_p2.png
void wantPicture(u64 frame);
// >>> coop2m stage 3 (R2_COOP_2M=1 with a second window): player 2's band is sized to the second
// window and presented there (Aurora 0157) instead of the mirror.
// (main thread) the band's pixels: 1 = the second window's (w, h set), 0 = no second window (the
// bridge sizes the band otherwise), -1 = not known yet (the window is made after Aurora is up)
int bandPixels(int& w, int& h);
// (any thread) the second window's own read back saves gx_frame_<n>_p2.png (the bridge's frame dump
// then saves the band as drawn under another name)
bool savesP2();
// <<< coop2m stage 3
// >>> coop2m stage 5 (settings and edges)
// (main thread) beforeAurora started the main window borderless (two displays, not R2_WINDOW):
// applyDisplaySettings keeps it so until F11 or the Fullscreen row (gx_bridge.cpp vr2pBorderlessHeld)
bool mainBorderless();
// (main thread, after Aurora is up, before the display settings) swap (coop_two_monitors_swap /
// R2_COOP_2M_SWAP): the main window - player 1, with the F1 menu - moved to player 2's display;
// player 2's window then opens on the main window's own (afterAurora). Decided once: next start.
void placeMain();
// (main thread, the menu) the displays the system has (1 with R2_COOP_2M_FAKE_DISPLAYS=1, a test)
int displayCount();
// (main thread, the menu) this session: 0 two monitors off, 1 on (the second window is there),
// 2 resting (no second display now: split screen until one comes)
int sessionState();
// (main thread, the menu) VR + two monitors (vr2m) this session: 0 off, 1 on (player 2's window is there),
// 2 resting (no second display now: player 2 in the game's window, VR two-player on one monitor)
int vr2mState();
// <<< coop2m stage 5
}  // namespace rt::gfx::coop2m
