// Oculus (LibOVR) games: finds the ones Meta's PC app installed and starts them with the
// Oculus bridge (pc/runtime-oculus), so they run on the active OpenXR runtime. Windows only.
#pragma once

#include <vector>

#include "game_library.h"

namespace rcs::oculus {

#ifdef _WIN32
// The bridge and its launcher are installed next to the streamer.
bool IsAvailable();
// The games in the libraries of Meta's PC app (empty without the bridge or the app).
std::vector<Game> Scan();
bool Launch(const Game& game);
#else
inline bool IsAvailable() { return false; }
#endif

}  // namespace rcs::oculus
