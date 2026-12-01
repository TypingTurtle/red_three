#pragma once
// Full CPU speed on SteamOS (cpu_speed.cpp). * Ported from Red Two (fdee314, MIT, Copyright (c)
// 2026 fhclimited); Red Two's notes follow. SteamOS's default CPU policy (amd-pstate's
// "balance_performance" energy preference under the "powersave" governor) held a Steam Deck's
// cores at their 2.4 GHz base clock (3.5 GHz with boost). The game thread is the limit on a Deck:
// players' logs showed Red Two's heavy missions at 38-48 fps with it 94-100% busy (Prisons of the
// Maw; found in Twin Snakes Recomp, whose busiest place went 30 -> 60 fps from the clock alone).
// steamos-manager lets the player's own programs
// choose the governor (steamosctl, no password): "performance" while the game runs (the cores
// boost to 3.5 GHz), the governor found at start again when it quits. Only on SteamOS (where
// steamosctl is), only with the setting full_cpu_speed on; elsewhere it only logs the policy
// (Linux), and on Windows, macOS and Android it does nothing.
#include <string>

namespace rt::cpuspeed {

// At start, after the settings: the CPU policy into the log, then the setting applied
void init();

// The setting changed (menu): applied at once
void apply(bool on);

// Before the process ends or replaces itself (quit, a restart): the governor found at start
// back. A restart (execv) hands it to the new image, which gives it back when it quits.
void restore(bool forRestart);

// For the menu: whether the setting does anything here, and what it is doing now
bool available();
std::string statusText();

}  // namespace rt::cpuspeed
