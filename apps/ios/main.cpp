// SPDX-License-Identifier: Apache-2.0
// iOS entry point (ADR-2617). The exported game folder (game/game.vpak, export.json) is copied
// into the app bundle as a resource folder named "game"; bundle resources are ordinary read-only
// files on iOS, so the player mounts that folder directly, exactly as an exported desktop game.
// SDL_main.h turns `main` into the function SDL calls from UIApplicationMain.
//
// Launch arguments, used by the simulator smoke test (`xcrun simctl launch ... -- --frames 120`):
//   --frames N        stop after N frames (deterministic 1/60 s time, like `gamut run --frames`)
//   --screenshot F    write a PNG after the last frame; relative paths go to the app's Documents
//   --scene S         start in another scene of the game
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "gamut/core/log.hpp"
#include "gamut/player/player.hpp"

#include <charconv>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

namespace {
std::string documents_dir() {
    const char* home = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    return home ? std::string(home) : std::string();
}
} // namespace

int main(int argc, char* argv[]) {
    // Engine messages go to the unified log (ConsoleSink uses os_log on iOS).
    gamut::log::logger().add_sink(std::make_shared<gamut::log::ConsoleSink>(false));
    // Games are landscape (Info.plist lists the same two orientations).
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    gamut::player::PlayerOptions o;
    const char* base = SDL_GetBasePath(); // the .app bundle folder, with a trailing slash
    o.project = gamut::fs::Path(std::string(base ? base : "") + "game");
    o.fullscreen = true;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view key = argv[i];
        const std::string value = argv[i + 1];
        if (key == "--frames") {
            std::uint64_t n = 0;
            std::from_chars(value.data(), value.data() + value.size(), n);
            o.max_frames = n;
        } else if (key == "--screenshot") {
            o.screenshot = (!value.empty() && value.front() == '/') ? value : documents_dir() + value;
        } else if (key == "--scene") {
            o.scene = value;
        }
    }
    GAMUT_LOG_INFO("ios", "starting game from {}", o.project.string());
    auto r = gamut::player::run(o);
    if (!r) {
        // Also in the system log (Console.app, `simctl spawn ... log`) and in Documents/, where the
        // Files app and `simctl get_app_container` can reach it.
        GAMUT_LOG_ERROR("ios", "{}", r.error().message);
        SDL_Log("gamut: the game could not start: %s", r.error().message.c_str());
        std::ofstream(documents_dir() + "gamut_error.txt") << r.error().message << "\n";
        if (o.max_frames == 0) // a person is looking; automated runs must not block on the alert
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "The game could not start", r.error().message.c_str(), nullptr);
        return 1;
    }
    GAMUT_LOG_INFO("ios", "game ended after {} frames", r->frames);
    SDL_Log("gamut: game ended after %llu frames", static_cast<unsigned long long>(r->frames));
    return 0;
}
