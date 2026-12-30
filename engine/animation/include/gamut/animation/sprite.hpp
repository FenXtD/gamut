// SPDX-License-Identifier: Apache-2.0
// 2D sprite animation: sprite sheets (.vsheet) slice a texture into a grid of frames and name
// clips (frame lists with a rate and loop flag); SpriteAnimator plays them on a Sprite.
//
// .vsheet (JSON):
//   {
//     "format": "gamut.spritesheet", "version": 1,
//     "texture": "<uuid of the sheet texture>",
//     "columns": 4, "rows": 2,                      // grid, frames numbered row by row from top-left
//     "clips": {
//       "idle": { "frames": [0, 1, 2, 1], "fps": 6 },          // explicit frames (repeats allowed)
//       "run":  { "from": 4, "to": 7, "fps": 12, "loop": true } // inclusive range (to < from plays back)
//     }
//   }
//
// Version 2 adds packed atlases (ADR-0496): instead of a grid, "frames" lists pixel rectangles in
// a texture of "width" x "height" pixels (top-left origin). Clip "frames" may then name frames
// as well as index them. An optional per-frame "pivot" (0..1, y up, as Sprite.pivot) and a
// sheet-level "pixels_per_unit" let frames of different sizes (trimmed sprites) line up:
//   { "format": "gamut.spritesheet", "version": 2, "texture": "...",
//     "width": 256, "height": 128, "pixels_per_unit": 32,
//     "frames": [ { "name": "run_0", "x": 0, "y": 0, "w": 30, "h": 41, "pivot": [0.5, 0.1] }, ... ],
//     "clips": { "run": { "frames": ["run_0", "run_1"], "fps": 12 } } }
// Files without "frames" are still written as version 1.
//
// Version 3 (ADR-1523) adds rotated frames: `"rotated": true` marks a frame stored a quarter turn
// clockwise in the texture, as TexturePacker's "Allow rotation" writes them. "w" and "h" stay the
// upright size, so the frame covers h x w pixels of the texture from (x, y). Sheets without a
// rotated frame are still written as version 2.
#pragma once

#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::animation {

inline constexpr std::string_view kSpriteSheetExtension = ".vsheet";
inline constexpr std::int64_t kSpriteSheetVersion = 3;
inline constexpr std::uint32_t kMaxAtlasSize = 16384; // pixels per side
inline constexpr std::uint32_t kMaxSpriteSheetFrames = 65536;

struct SpriteClip {
    std::string name;
    std::vector<std::uint32_t> frames; // sheet frame indices, at least one
    float fps{10.0f};
    bool loop{true};
    [[nodiscard]] float duration() const noexcept { return fps > 0 ? static_cast<float>(frames.size()) / fps : 0.0f; }
};

// One rectangle of a packed atlas, in pixels from the texture's top-left corner. `w` and `h` are
// the upright size; a rotated frame lies a quarter turn clockwise in the texture and covers h x w
// pixels from (x, y) (ADR-1523).
struct SpriteFrame {
    std::string name;                // optional; unique when set
    std::uint32_t x{0}, y{0}, w{1}, h{1};
    bool rotated{false};
    bool has_pivot{false};
    math::Vec2 pivot{0.5f, 0.5f};    // 0..1, y up (Sprite.pivot); applied when has_pivot
    Uuid source;                     // packed by Studio: the texture this frame was copied from
    friend bool operator==(const SpriteFrame&, const SpriteFrame&) = default;
};

// How a Studio-packed atlas was packed, so it can be re-packed when a source image changes.
struct SpritePackSettings {
    bool present{false};
    std::uint32_t padding{2}, max_size{4096};
    bool extrude{true};
    float fps{10.0f};
    friend bool operator==(const SpritePackSettings&, const SpritePackSettings&) = default;
};

struct SpriteSheet {
    Uuid texture;
    std::uint32_t columns{1}, rows{1};       // grid sheets (used when `frames` is empty)
    std::uint32_t width{0}, height{0};       // atlas texture size in pixels (packed sheets)
    std::vector<SpriteFrame> frames;         // packed sheets: explicit rectangles
    float pixels_per_unit{0};                // > 0: the animator sizes the Sprite to each frame
    std::vector<SpriteClip> clips;
    SpritePackSettings pack;                 // packed sheets written by the packer

    [[nodiscard]] bool packed() const noexcept { return !frames.empty(); }
    // Every frame records the texture it came from (the sheet can be re-packed).
    [[nodiscard]] bool repackable() const noexcept;
    [[nodiscard]] std::uint32_t frame_count() const noexcept {
        return packed() ? static_cast<std::uint32_t>(frames.size()) : columns * rows;
    }
    // u0, v0 (top), u1, v1 (bottom) of a frame (clamped to the last frame), as render::Sprite::uv.
    // For a rotated frame this is the rectangle it covers in the texture (see frame_rotated).
    [[nodiscard]] math::Vec4 frame_uv(std::uint32_t frame) const noexcept;
    // True when the frame is stored a quarter turn clockwise (Sprite.uv_rotated, ADR-1523).
    [[nodiscard]] bool frame_rotated(std::uint32_t frame) const noexcept;
    // World size of a frame when pixels_per_unit > 0 (packed sheets), else nullopt.
    [[nodiscard]] std::optional<math::Vec2> frame_size(std::uint32_t frame) const noexcept;
    // Frame pivot when the frame has one (packed sheets), else nullopt.
    [[nodiscard]] std::optional<math::Vec2> frame_pivot(std::uint32_t frame) const noexcept;
    [[nodiscard]] std::optional<std::uint32_t> find_frame(std::string_view name) const noexcept;
    [[nodiscard]] const SpriteClip* find(std::string_view clip) const noexcept;
};

// ---- atlas import and packing (ADR-0496) ----------------------------------------------------

struct AtlasImportOptions {
    float pixels_per_unit{0}; // 0 = keep the Sprite's size; trimmed frames then pick the tallest source height
    float default_fps{10.0f}; // when the file has no frame durations
};

struct AtlasImportReport {
    std::string source;                 // "aseprite" or "texturepacker"
    std::string image;                  // meta.image (the texture file the JSON describes)
    std::uint32_t trimmed{0};           // frames that were trimmed (given a pivot)
    std::uint32_t slices{0};            // Aseprite slices read (ADR-1524)
    std::uint32_t slice_pivots{0};      // frames whose pivot came from a slice
    std::uint32_t slice_regions{0};     // named frames added for slice regions
    std::uint32_t layers{0};            // Aseprite split layers recognised (ADR-1539), 0 = not split
    std::vector<std::string> warnings;  // e.g. tags with no frames, mixed durations
};

// Reads the JSON that Aseprite ("Export Sprite Sheet", array or hash) and TexturePacker (JSON
// array/hash) write: frame rectangles, meta.size, Aseprite frameTags (forward, reverse, pingpong)
// and per-frame durations (clip fps = 1000 / mean duration). Without tags there is one "default"
// clip over every frame. Rotated frames (TexturePacker's "Allow rotation") keep their upright size
// and are marked rotated (ADR-1523). Aseprite slices (meta.slices, ADR-1524): the first slice with
// a pivot sets the pivot of the frames its keys cover, and each slice adds a named frame (after
// the animation frames) for its region in the frame of its first key. Frames outside meta.size
// and unknown documents are errors; malformed slices are skipped with a warning. Aseprite sheets
// exported with Split Layers (ADR-1539; two or more meta.layers and every frame named "(Layer) N",
// as Aseprite does by default) get one clip per layer
// and tag, "Layer/tag" (or "Layer" without tags), over that layer's frames.
// `texture` is stored as the sheet texture (nil = assign later).
[[nodiscard]] Result<SpriteSheet> import_atlas_json(const json::Value& doc, const Uuid& texture,
                                                    const AtlasImportOptions& options = {},
                                                    AtlasImportReport* report = nullptr);

struct PackedRect {
    std::uint32_t x{0}, y{0};
};

// Skyline bottom-left packing of `sizes` (w, h in pixels) with `padding` pixels between rects and
// around the border. Tries power-of-two sizes from the smallest that could fit up to `max_size`
// and returns the first that holds everything (width, height and one position per input).
// Fails (LimitExceeded) when even max_size x max_size is too small.
struct PackResult {
    std::uint32_t width{0}, height{0};
    std::vector<PackedRect> positions;
};
[[nodiscard]] Result<PackResult> pack_rectangles(std::span<const std::pair<std::uint32_t, std::uint32_t>> sizes,
                                                 std::uint32_t padding = 2, std::uint32_t max_size = 4096);

// Shows `frame` on a Sprite: its uv and uv_rotated, and for packed sheets its size
// (pixels_per_unit > 0) and pivot (frames that carry one).
void apply_sprite_frame(const SpriteSheet& sheet, std::uint32_t frame, scene::SpriteComponent& sprite) noexcept;

// Strict parse: unknown format/version, bad types, empty or out-of-range frames, fps <= 0 and
// grids over kMaxSpriteSheetFrames are errors naming the field.
[[nodiscard]] Result<SpriteSheet> parse_sprite_sheet(const json::Value& doc);
[[nodiscard]] json::Value to_json(const SpriteSheet& sheet);
[[nodiscard]] Result<SpriteSheet> load_sprite_sheet_file(const std::filesystem::path& path);
[[nodiscard]] Status save_sprite_sheet_file(const std::filesystem::path& path, const SpriteSheet& sheet);

// Plays clips of a sprite sheet on this entity's Sprite: each update sets the Sprite's texture
// to the sheet's and its uv to the current frame.
struct SpriteAnimatorComponent {
    Uuid sheet;            // .vsheet asset
    std::string clip;      // clip to play; empty shows `frame` (a static atlas cell)
    bool playing{true};
    float speed{1.0f};     // playback rate (negative plays backwards)
    float time{0.0f};      // seconds into the clip; restarts when `clip` changes
    std::uint32_t frame{0}; // sheet frame shown when `clip` is empty
};

struct SpriteAnimatorStatus {
    bool valid{false};           // entity has a SpriteAnimator whose sheet resolved
    std::string clip;            // playing clip ("" when showing a static frame)
    std::uint32_t frame{0};      // sheet frame shown
    std::uint32_t clip_frame{0}; // index into the clip's frame list
    float time{0}, duration{0};
    bool playing{false}, looping{false}, finished{false};
};

// Returns the sheet of a .vsheet asset, or null when it does not exist or is invalid.
using SheetProvider = std::function<std::shared_ptr<const SpriteSheet>(const Uuid& sheet)>;

// Clip frame index shown `time` seconds into `clip` (loops wrap, others clamp; negative times
// count from the end of looping clips).
[[nodiscard]] std::uint32_t clip_frame_at(const SpriteClip& clip, float time) noexcept;

} // namespace gamut::animation
