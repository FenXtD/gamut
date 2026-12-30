// SPDX-License-Identifier: Apache-2.0
// In-game developer console (ADR-1001): the drop-down console of a running game, opened with the
// backquote key (` / ~) in the style of Quake and Unreal. It runs console variable and command
// lines (cvar::Registry::execute), keeps a history (Up/Down, saved between runs), completes names
// with Tab and shows the engine log. While it is open the game receives no keyboard, mouse or
// gamepad input.
//
// The console itself is headless: it is fed one frame of keys and typed text at a time and keeps
// the text to show, so tests drive it without a window. The player draws it over the frame.
#pragma once
#include "gamut/core/cvar.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/log.hpp"

#include "gamut/core/math.hpp"
#include "gamut/net/net.hpp"
#include "gamut/rhi/rhi.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct ImDrawList;

namespace gamut::platform {
class InputState;
}

namespace gamut::scene {
class Scene;
}
namespace gamut::physics {
struct DebugLine;
class CollisionMeshCache;
} // namespace gamut::physics

namespace gamut::text {
class FontStack;
}

namespace gamut::player {

// Phones and tablets open and close the console by holding three or more fingers on the screen
// this long (ADR-1561); it fires once per hold. The on-screen keyboard follows the console.
inline constexpr float kConsoleTouchHold = 0.6f;

// One frame of console input. `text` is the UTF-8 typed this frame (IME and keyboard layouts
// already applied); the other fields are key presses (true on the frame the key went down, and
// again on every auto-repeat while held).
struct ConsoleInput {
    bool toggle{false}; // backquote / tilde, or three fingers held kConsoleTouchHold seconds (ADR-1561)
    bool enter{false}, escape{false}, tab{false};
    bool backspace{false}, del{false};
    bool left{false}, right{false}, home{false}, end{false};
    bool up{false}, down{false}, page_up{false}, page_down{false};
    bool ctrl{false}; // held: Ctrl+L clears, Ctrl+U clears the line, Ctrl+Left/Right jump words
    bool key_l{false}, key_u{false};
    std::string text;
};

// Collects log records from any thread; the console takes them on the main thread.
class ConsoleLogSink final : public log::Sink {
public:
    void write(const log::Record& record) override;
    [[nodiscard]] std::vector<log::Record> take();

private:
    std::mutex mutex_;
    std::vector<log::Record> pending_;
};

class DevConsole {
public:
    struct Line {
        std::string text;
        log::Level level{log::Level::Info};
        bool echo{false}; // a line the user typed ("> ...")
    };

    explicit DevConsole(cvar::Registry& registry, std::size_t scrollback = 1000, std::size_t history = 100);

    [[nodiscard]] bool is_open() const noexcept { return open_; }
    void set_open(bool open) noexcept;
    void toggle() noexcept { set_open(!open_); }

    // Applies one frame of input. Returns true when the console used the frame (it was open or
    // was opened or closed by it), so the game must not see that frame's input.
    bool handle(const ConsoleInput& in);

    // Builds ConsoleInput from a platform snapshot, with key auto-repeat for held editing keys
    // (first repeat after 0.4 s, then every 0.035 s). Call once per frame with the frame time.
    [[nodiscard]] ConsoleInput read_input(const platform::InputState& state, float dt);

    // Runs a line as if typed and Enter pressed (history and echo included).
    void submit(std::string_view line);
    void print(std::string text, log::Level level = log::Level::Info);
    void add_log(const log::Record& record);
    // Drains a sink's records into the scrollback (main thread).
    void pump(ConsoleLogSink& sink);
    void clear() noexcept;

    // Edit line and caret (byte offset, always on a UTF-8 boundary).
    [[nodiscard]] const std::string& line() const noexcept { return line_; }
    [[nodiscard]] std::size_t caret() const noexcept { return caret_; }
    [[nodiscard]] const std::deque<Line>& lines() const noexcept { return lines_; }
    [[nodiscard]] const std::vector<std::string>& history() const noexcept { return history_; }
    // Lines scrolled up from the bottom (0 = newest visible).
    [[nodiscard]] std::size_t scroll() const noexcept { return scroll_; }
    // Names that matched the last ambiguous Tab, shown under the line until the next edit.
    [[nodiscard]] const std::vector<std::string>& suggestions() const noexcept { return suggestions_; }
    // Lines the view shows per page (PageUp/PageDown step); set by the renderer from its height.
    void set_page_lines(std::size_t n) noexcept { page_lines_ = n == 0 ? 1 : n; }

    // History file: one line per entry, newest last. Missing files are fine; a load keeps at
    // most the history size and skips empty lines.
    Status load_history(const fs::Path& path);
    Status save_history(const fs::Path& path) const;

    // Log records below this level are not shown (default Info).
    void set_min_level(log::Level level) noexcept { min_level_ = level; }

private:
    void complete();
    void insert(std::string_view text);
    void erase_before();
    void erase_after();
    void history_step(int dir);
    void push_line(Line line);

    cvar::Registry& registry_;
    std::size_t scrollback_, history_cap_;
    bool open_{false};
    std::string line_;
    std::size_t caret_{0};
    std::deque<Line> lines_;
    std::vector<std::string> history_;
    // Position while browsing history: history_.size() = the line being typed.
    std::size_t history_pos_{0};
    std::string draft_; // the line being typed before browsing history
    std::size_t scroll_{0};
    std::size_t page_lines_{10};
    std::vector<std::string> suggestions_;
    log::Level min_level_{log::Level::Info};
    // Auto-repeat state per editing key (index into a fixed key list in read_input).
    struct Repeat {
        float held{0};
        float next{0};
    };
    std::vector<Repeat> repeat_;
    float touch_hold_{0};      // seconds three or more fingers have been down
    bool touch_fired_{false};  // this hold already toggled

public:
    // Lines with non-ASCII text, shaped and kept in the Dear ImGui font atlas (ADR-1566).
    struct ShapedLines;
    [[nodiscard]] ShapedLines& shaped_lines();

private:
    std::shared_ptr<ShapedLines> shaped_;
};

// True when `s` holds a byte outside ASCII: the console then lays the line out with HarfBuzz
// and the bidirectional algorithm instead of Dear ImGui's Latin font (ADR-1566).
[[nodiscard]] constexpr bool console_needs_shaping(std::string_view s) noexcept {
    for (const char c : s)
        if (static_cast<unsigned char>(c) >= 0x80) return true;
    return false;
}
// The faces console text is shaped with: the built-in Inter Medium (Latin, Latin Extended,
// Cyrillic, Greek), then installed system fonts for other scripts as lines need them.
[[nodiscard]] std::shared_ptr<text::FontStack> console_font_stack();

// Draws the console as a translucent panel over the top `height_fraction` of a width x height
// frame into `dl` (the current Dear ImGui context's font), sets its page size from the panel
// height and blinks the caret from `time` (seconds). `scale` multiplies text size and padding.
void draw_dev_console(ImDrawList* dl, DevConsole& console, float width, float height, float scale, double time,
                      float height_fraction = 0.45f);

// Where the `screenshot [name]` console command writes (ADR-1003). An empty name picks the first
// free screenshot_0001.png, screenshot_0002.png, ... in `dir`; a given name gets ".png" added
// when it has no extension. Names with path separators, ".." or characters that are not
// portable in file names are refused, so a console line cannot write outside `dir`.
[[nodiscard]] Result<fs::Path> screenshot_path(const fs::Path& dir, std::string_view name);

// GPU time of the newest frame whose pass timings have all come back (ADR-1559), for `stats` with
// `r.gpu_timing` on. Timings arrive 1-3 frames late, grouped by GpuPassTiming::frame; a frame
// counts as complete once a later frame's first timing arrives.
class GpuFrameTimes {
public:
    void add(std::span<const rhi::GpuPassTiming> timings);
    [[nodiscard]] bool has_frame() const noexcept { return last_frame_ != 0; }
    [[nodiscard]] double total_ms() const noexcept { return last_total_; }
    // "GPU 4.2 ms (opaque 2.1, shadows 1.0, bloom 0.5)": the `top` slowest labels (passes with
    // the same label are summed); "GPU timing pending" before the first complete frame.
    [[nodiscard]] std::string summary(std::size_t top = 3) const;

private:
    std::uint64_t frame_{0}, last_frame_{0};
    std::vector<std::pair<std::string, double>> passes_, last_passes_;
    double last_total_{0};
};

// The `net.status` reply (ADR-1560): "client connected, 48 ms round trip, 12.0 kB/s up,
// 30.5 kB/s down, 24 entities, tick 1200, encrypted" (servers list clients instead of the trip).
[[nodiscard]] std::string format_net_status(const net::NetDiagnostics& d);

// CPU memory of the running game's systems for `stats` (ADR-1565). `resident` is the whole
// process; "other" is what the listed systems do not account for (engine code, renderer and
// asset copies, allocator slack).
struct CpuMemoryParts {
    std::uint64_t resident{0};
    std::uint64_t scripts{0};    // Luau heap (ScriptHost::stats().heap_bytes)
    std::uint64_t components{0}; // ECS component columns, reserved
    std::uint64_t entities{0};   // ECS entity lists and slot table
    std::uint64_t audio{0};      // decoded, non-streamed clips
};
// "CPU: scripts 1.2 MB, components 0.3 MB, entities 0.1 MB, audio 4.0 MB, other 52.0 MB".
[[nodiscard]] std::string format_cpu_memory(const CpuMemoryParts& m);

// True when an `audio.volume.<bus>` variable holding `var` no longer matches the engine's bus
// volume `engine` (a game script changed it, ADR-1558); values within 1e-4 count as equal.
[[nodiscard]] constexpr bool volume_var_stale(float var, float engine) noexcept {
    return var - engine > 1e-4f || engine - var > 1e-4f;
}

// `screenshot [name] [noui] [x2|x3|x4]` (ADR-1557): `noui` leaves the game's UI canvases and
// subtitles out, and `xN` renders the shot at N times the window size (each side capped at
// kMaxScreenshotSide). Options may come in any order; the one other word is the name.
inline constexpr std::uint32_t kMaxScreenshotSide = 8192;
struct ScreenshotRequest {
    std::string name;
    bool ui{true};
    std::uint32_t scale{1};
};
[[nodiscard]] Result<ScreenshotRequest> parse_screenshot_args(std::span<const std::string> args);
// The shot's scale for a frame of `w` x `h`: `scale`, lowered until both sides fit
// kMaxScreenshotSide (at least 1).
[[nodiscard]] std::uint32_t screenshot_scale(std::uint32_t scale, std::uint32_t w, std::uint32_t h) noexcept;

// The `r.show_fps` overlay text: frames per second and frame time, e.g. "60 fps  16.7 ms".
[[nodiscard]] std::string fps_overlay_text(float fps, float frame_ms);
// Draws that text in the top-right corner of a `width` wide frame, on a dark backing.
void draw_fps_overlay(ImDrawList* dl, float fps, float frame_ms, float width, float scale);

// What the game commands (ADR-1054) act on; the player fills them in. Empty hooks leave their
// commands out.
struct GameConsoleHooks {
    std::function<std::string()> current_scene;          // project-relative path of the running scene
    std::function<std::vector<std::string>()> scenes;    // every scene in the project (project-relative)
    // Switch to `path` between frames, passing `params` (an object, or null) to `scene.params()`.
    std::function<Status(std::string path, json::Value params)> load_scene;
    std::function<json::Value()> scene_params;           // the running scene's params (null when none)
    std::function<math::Vec3()> gravity;                 // the physics world's 3D gravity
    std::function<void(math::Vec3)> set_gravity;
    std::function<math::Vec2()> gravity_2d;              // the 2D physics gravity (ADR-1062)
    std::function<void(math::Vec2)> set_gravity_2d;
    std::function<std::string()> stats;                  // one or more lines about the running game
};
// Registers the game's console commands and variables (ADR-1054) and returns their names (the
// player removes them when the run ends):
//   scene.current, scene.list [filter], scene.load <scene> [key=value ...], scene.reload [key=value ...]
//     (a scene by its path, its path without ".vscene" or a unique file name: "scene.load forest"
//     finds "scenes/forest.vscene"; key=value pairs become `scene.params()`, ADR-1062: numbers,
//     true/false and null keep their type, anything else is a string; scene.reload without pairs
//     keeps the running scene's params)
//   game.paused (bool: freezes game time; the frame keeps drawing and the console keeps working)
//   physics.gravity [x y z | y]   physics.gravity2d [x y | y]   stats
[[nodiscard]] std::vector<std::string> register_game_commands(cvar::Registry& registry, GameConsoleHooks hooks);
// The scene `query` names among `scenes` (see scene.load), or an error listing close matches.
// Reads console `key=value` words into a params object (ADR-1062); dotted keys nest and values
// starting with '[' or '{' are JSON (ADR-1205); empty `words` give null.
[[nodiscard]] Result<json::Value> parse_scene_params(std::span<const std::string> words);
[[nodiscard]] Result<std::string> resolve_scene_name(std::span<const std::string> scenes, std::string_view query);

// Whether the console is available: "off" never, "development" in `gamut run` and Studio
// projects but not exported games, "always" also in exports. Unknown words read as "development".
[[nodiscard]] bool console_enabled(std::string_view setting, bool packaged) noexcept;

// In-game debug drawing (ADR-1545), switched by the `physics.debug_draw` and `nav.debug_draw`
// console variables: appends collider wireframes (3D and 2D colliders, character capsules and
// joints, as Studio draws them; convex and mesh colliders when `meshes` can resolve them) and the
// scene's navmesh outlines and agent paths to `out`, and with `ai` (`ai.debug_draw`, ADR-1555)
// the AI system's perception sight cones and lines to current targets, at most kMaxDebugDrawLines
// in all. Returns how many were added.
inline constexpr std::size_t kMaxDebugDrawLines = 262144;
std::size_t debug_draw_lines(scene::Scene& scene, bool colliders, bool navmesh, std::vector<physics::DebugLine>& out,
                             physics::CollisionMeshCache* meshes = nullptr, bool ai = false);

} // namespace gamut::player
