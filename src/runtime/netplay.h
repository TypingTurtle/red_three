// Online multiplayer is not part of this build. The flight stick (hotas.cpp) turns its flight sim
// controls and speed lever off during an online game, which it asks netplay::active(); without
// online play there is never one. The experimental line's netplay.h (the real one, with
// netplay.cpp) replaces this file.
#pragma once

namespace rt::netplay {

inline bool active() { return false; }

}  // namespace rt::netplay
