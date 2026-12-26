// Lists installed PC VR games (Steam's VR manifest, and on Windows the Oculus games of Meta's
// PC app) and launches them.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "../util.h"

namespace rcs {

struct Game {
    std::string id;        // "steam.app.620980", "oculus.app.ready-at-dawn-lone-echo"
    std::string name;
    std::string source;    // steam | oculus
    std::string launchUrl;         // steam
    std::filesystem::path exe;     // oculus: the game's program, and its arguments
    std::string args;
    std::filesystem::path image;  // header/capsule art, may be empty
    int64_t lastPlayed = 0;
};

class GameLibrary {
   public:
    std::vector<Game> Scan();
    bool Launch(const std::string& id);
    // JPEG/PNG bytes of the game's capsule art (empty if none).
    std::vector<uint8_t> Image(const std::string& id);

   private:
    std::vector<Game> m_cache;
};

}  // namespace rcs
