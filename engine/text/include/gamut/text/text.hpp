// SPDX-License-Identifier: Apache-2.0
// Gamut text: OpenType shaping and bidirectional line layout for UI text (ADR-0224).
//
// - `Font` wraps one TrueType/OpenType face (HarfBuzz for shaping, stb_truetype for glyph
//   coverage). Font bytes are untrusted: they are validated and rejected with an error, never
//   trusted to be well formed.
// - `FontStack` is a primary face followed by fallbacks. Each character uses the first face that
//   has a glyph for it (marks and joiners stay with their base), so Latin text in Inter and
//   Bengali or Arabic in Noto mix in one string.
// - `layout_text` splits paragraphs at '\n', resolves embedding levels with the Unicode
//   Bidirectional Algorithm (SheenBidi), wraps at word boundaries, reorders each line visually
//   and shapes every run (HarfBuzz) in its direction and script. The result is glyph ids with pen
//   positions in pixels, ready to draw.
// - `GlyphAtlas` rasterises glyphs by id (not by code point, which shaped text needs) into one
//   8-bit coverage texture.
// - `SystemFonts` finds installed operating-system fonts for characters no bundled face covers
//   (CJK, Thai, Devanagari, ...): FontStack::extend_from_system appends them (ADR-0498).
#pragma once

#include "gamut/core/result.hpp"

#include <cstdint>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gamut::text {

enum class Direction : std::uint8_t {
    Auto,        // from the first strong character of each paragraph (UAX #9 rules P2-P3)
    LeftToRight,
    RightToLeft,
};

class Font {
public:
    // Parses a .ttf/.otf face. `copy` keeps a private copy of the bytes; otherwise `data` must
    // outlive the font (embedded fonts). Fails on data that is not a usable font.
    [[nodiscard]] static Result<std::shared_ptr<Font>> create(std::span<const std::uint8_t> data, std::string name,
                                                              bool copy = true);
    // Face `face_index` of a .ttf/.otf file or .ttc/.otc collection on disk. The file is
    // memory-mapped where the platform allows (it must not be truncated while the font lives).
    [[nodiscard]] static Result<std::shared_ptr<Font>> create_from_file(const std::string& path, unsigned face_index = 0);
    // Number of faces in a font file (1 for .ttf/.otf, n for collections); 0 when unreadable.
    [[nodiscard]] static unsigned face_count(const std::string& path);
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    [[nodiscard]] bool has_glyph(char32_t cp) const noexcept;
    [[nodiscard]] int units_per_em() const noexcept { return upem_; }
    // hhea ascent / descent (descent negative) / line gap in font units.
    [[nodiscard]] int ascent() const noexcept { return ascent_; }
    [[nodiscard]] int descent() const noexcept { return descent_; }
    [[nodiscard]] std::uint32_t glyph_count() const noexcept { return glyphs_; }

    struct Impl;
    [[nodiscard]] Impl& impl() const noexcept { return *impl_; }

private:
    Font() = default;
    std::string name_;
    std::vector<std::uint8_t> owned_;
    std::unique_ptr<Impl> impl_;
    int upem_{1000}, ascent_{800}, descent_{-200};
    std::uint32_t glyphs_{0};
};

class FontStack {
public:
    FontStack() = default;
    explicit FontStack(std::vector<std::shared_ptr<Font>> faces) : faces_(std::move(faces)) {}
    void add(std::shared_ptr<Font> face) {
        if (face) faces_.push_back(std::move(face));
    }
    [[nodiscard]] std::span<const std::shared_ptr<Font>> faces() const noexcept { return faces_; }
    [[nodiscard]] bool empty() const noexcept { return faces_.empty(); }
    // Index of the first face with a glyph for `cp`, or 0 (the primary face draws .notdef).
    [[nodiscard]] std::uint16_t face_for(char32_t cp) const noexcept;
    // True when some face has a glyph for `cp`.
    [[nodiscard]] bool covers(char32_t cp) const noexcept;
    // Appends system faces (see SystemFonts) for characters of UTF-8 `text` that no face in the
    // stack covers. Existing face indices do not change. Returns the number of faces added.
    std::size_t extend_from_system(std::string_view text, class SystemFonts& system);
    // Increments whenever faces are added (layout caches key on it).
    [[nodiscard]] std::uint32_t revision() const noexcept { return revision_; }

private:
    std::vector<std::shared_ptr<Font>> faces_;
    std::uint32_t revision_{0};
};

// Fallback to fonts installed on the device (ADR-0498). Directories are scanned once, on the
// first lookup; each font file is then opened at most once to read its character coverage, in an
// order that tries files whose names match the character's script first ("CJK", "Thai", ...),
// then common families (Noto, Droid, Arial, Segoe, ...), then everything else. Faces that cover a
// looked-up character stay loaded; coverage of the others is kept as a compact set. Thread-safe.
struct SystemFontOptions {
    // Empty = the platform's font folders (default_directories()).
    std::vector<std::string> directories;
    std::size_t max_files{4096};         // font files indexed at most
    std::size_t max_loaded_faces{16};    // faces kept loaded for drawing
    bool skip_color_bitmap_fonts{true};  // CBDT/sbix-only faces (colour emoji) have no outlines to rasterise
};

struct SystemFontStats {
    std::size_t files{0};   // font files found
    std::size_t probed{0};  // faces whose coverage was read
    std::size_t loaded{0};  // faces kept loaded
    std::size_t lookups{0};
    std::size_t misses{0};  // lookups no installed font could satisfy
};

class SystemFonts {
public:
    explicit SystemFonts(SystemFontOptions options = {});
    ~SystemFonts();
    SystemFonts(const SystemFonts&) = delete;
    SystemFonts& operator=(const SystemFonts&) = delete;

    // The process-wide instance on the platform's folders, or nullptr when disabled with
    // GAMUT_SYSTEM_FONTS=0. GAMUT_SYSTEM_FONT_DIRS (':'-separated, ';' on Windows) replaces
    // the default folders.
    [[nodiscard]] static std::shared_ptr<SystemFonts> shared();
    // Linux: /usr/share/fonts, /usr/local/share/fonts, ~/.local/share/fonts, ~/.fonts;
    // Android: /system/fonts, /product/fonts; Windows: %WINDIR%\Fonts and the per-user font
    // folder; macOS: /System/Library/Fonts (+ Supplemental), /Library/Fonts, ~/Library/Fonts.
    [[nodiscard]] static std::vector<std::string> default_directories();

    // A face with a glyph for `cp`, loading it on first use; nullptr when none (cached).
    [[nodiscard]] std::shared_ptr<Font> face_for(char32_t cp);
    [[nodiscard]] SystemFontStats stats() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

struct LayoutOptions {
    // Font size in pixels with the same meaning as Dear ImGui's and stb_truetype's
    // "pixel height": the primary face's ascent minus descent spans `size` pixels. Fallback faces
    // use the same em size so mixed scripts match.
    float size{16};
    float wrap_width{0}; // > 0 wraps at word boundaries (long words break between characters)
    Direction direction{Direction::Auto};
    float line_height{0}; // pixels between baselines; 0 = `size`
};

struct Glyph {
    std::uint32_t id{0};       // glyph index in faces()[face]
    std::uint16_t face{0};     // index into Layout::faces
    std::uint16_t style{0};    // StyleSpan::style of the glyph's characters (0 when unstyled)
    std::uint32_t cluster{0};  // byte offset into the laid-out text of the cluster's first character
    float x{0}, y{0};          // pen position of the glyph origin relative to the line's left edge and baseline
    float advance{0};
    float scale{1};            // size relative to Layout::em: draw at em * scale (rich text <size>)
};

struct Line {
    std::vector<Glyph> glyphs;   // visual order, left to right
    float width{0};              // advance width in pixels
    std::uint32_t begin{0}, end{0}; // byte range of the line's characters (end excludes the trailing break)
    bool rtl{false};             // paragraph base direction
    // Vertical metrics, in pixels from the layout's top: lines holding larger text grow so it
    // fits, and never shrink below the base size.
    float top{0};                // the line's top edge
    float ascent{0};             // baseline below `top`
    float height{0};             // distance to the next line's top
};

struct Layout {
    std::vector<Line> lines;
    // Faces referenced by Glyph::face (the stack's faces; for styled layouts every style's faces
    // in order). Shared, so a cached layout keeps its fonts alive.
    std::vector<std::shared_ptr<Font>> faces;
    float size{0};
    float line_height{0};
    float ascent{0};             // primary face ascent in pixels (baseline below the line top)
    float em{0};                 // em size in pixels used for every face
    std::uint32_t missing{0};    // characters no face in the stack could draw (.notdef)
    [[nodiscard]] float width() const noexcept;
    [[nodiscard]] float height() const noexcept { return lines.empty() ? 0.0f : lines.back().top + lines.back().height; }
};

// Shapes and lays out UTF-8 `text`. Invalid UTF-8 is replaced with U+FFFD per byte; an empty
// stack produces no glyphs. Never throws.
[[nodiscard]] Layout layout_text(const FontStack& fonts, std::string_view text, const LayoutOptions& options);

// A byte range of the text drawn with font stack `style` (see the styled layout_text).
struct StyleSpan {
    std::uint32_t begin{0}, end{0};
    std::uint16_t style{0};
};

// Styled layout: characters in a span use stacks[span.style] (others use stacks[0]); runs of
// different styles are shaped separately but wrapped and bidi-reordered as one paragraph, so a
// bold word inside Arabic text lands in the right place. Sizes come from stacks[0]'s primary
// face. Null or empty stacks fall back to stacks[0]. `scales`, when given, sizes style s at
// options.size * scales[s] (missing, non-finite or non-positive entries count as 1; the rest are
// kept within 0.1 to 10).
[[nodiscard]] Layout layout_text(std::span<const FontStack* const> stacks, std::string_view text, const LayoutOptions& options,
                                 std::span<const StyleSpan> spans, std::span<const float> scales = {});

// Horizontal position (pixels from the line's left edge) of a caret before byte `offset` in the
// line that contains it. Offsets inside a cluster snap to the cluster start; offsets at the end
// of an LTR line return its width (RTL: 0).
[[nodiscard]] float caret_x(const Layout& layout, std::size_t line, std::uint32_t offset) noexcept;

// Line holding byte `offset` (the last line when past the end).
[[nodiscard]] std::size_t line_of(const Layout& layout, std::uint32_t offset) noexcept;

// Rasterised glyph in a GlyphAtlas.
struct AtlasGlyph {
    float u0{0}, v0{0}, u1{0}, v1{0}; // texture coordinates
    float x0{0}, y0{0}, x1{0}, y1{0}; // quad relative to the glyph origin, pixels (y down)
    bool empty{true};                 // nothing to draw (space)
};

struct AtlasStats {
    std::uint32_t glyphs{0};     // resident glyphs
    std::uint32_t rasterised{0}; // glyphs rasterised since the last reset of this counter
    std::uint32_t overflows{0};  // requests that did not fit
    std::uint32_t resets{0};     // times the atlas was cleared to make room
    std::uint32_t grows{0};      // times the atlas doubled in size
    float occupancy{0};          // fraction of rows used
};

// Shelf-packed 8-bit coverage atlas. Glyphs are rasterised at the exact em size (quantised to
// 1/4 pixel), with one pixel of padding so bilinear sampling never bleeds between glyphs.
class GlyphAtlas {
public:
    // Starts at width x height and doubles (width first) up to max_width x max_height when a glyph
    // does not fit; only a full atlas at the maximum size is cleared (see begin_frame).
    explicit GlyphAtlas(std::uint32_t width = 256, std::uint32_t height = 256, std::uint32_t max_width = 2048,
                        std::uint32_t max_height = 2048);
    // Glyph `id` of `font` at `em` pixels; nullptr when the atlas is full at its maximum size.
    // Growing rescales every resident glyph's texture coordinates, so callers that emit vertices
    // should request all of a frame's glyphs before using any coordinates.
    [[nodiscard]] const AtlasGlyph* glyph(const Font& font, std::uint32_t id, float em);
    // Clears the atlas when, at its maximum size, it is more than `max_occupancy` full or a glyph
    // did not fit, so a new frame can refill it. Returns true when it cleared (every previous
    // AtlasGlyph is invalid).
    bool begin_frame(float max_occupancy = 0.9f);
    void clear();

    // Texture coordinates of an opaque 3x3 texel block that glyphs never use: solid fills drawn
    // with it share the atlas texture, so text and rectangles batch into one draw call.
    [[nodiscard]] float white_u() const noexcept { return 1.5f / static_cast<float>(width_); }
    [[nodiscard]] float white_v() const noexcept { return 1.5f / static_cast<float>(height_); }
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] std::span<const std::uint8_t> pixels() const noexcept { return pixels_; }
    [[nodiscard]] std::uint8_t* mutable_pixels() noexcept { return pixels_.data(); }
    // True when pixels changed since the last call (the caller re-uploads the texture).
    [[nodiscard]] bool take_dirty() noexcept {
        const bool d = dirty_;
        dirty_ = false;
        return d;
    }
    [[nodiscard]] AtlasStats& stats() noexcept { return stats_; }

private:
    struct Key {
        const Font* font;
        std::uint32_t id;
        std::uint32_t size_q;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept;
    };
    bool place(int w, int h, int& x, int& y);
    bool grow();

    std::uint32_t width_, height_, max_width_, max_height_;
    std::vector<std::uint8_t> pixels_;
    std::unordered_map<Key, AtlasGlyph, KeyHash> glyphs_;
    int shelf_x_{4}, shelf_y_{1}, shelf_h_{0};
    bool dirty_{true};
    AtlasStats stats_;
};

// Text drawn into an 8-bit coverage bitmap (world-space text, ADR-0424): `layout_text` with
// `options`, every line aligned within the widest one, `padding` pixels of empty border on every
// side. The bitmap is at most `max_size` pixels on each side (glyphs beyond it are clipped);
// text without glyphs gives an empty bitmap.
enum class TextAlign : std::uint8_t { Left, Center, Right };
struct TextBitmap {
    std::uint32_t width{0}, height{0};
    std::vector<std::uint8_t> coverage; // width * height, row-major, top row first
    std::uint32_t lines{0};
    std::uint32_t missing{0}; // characters no face could draw
    [[nodiscard]] bool empty() const noexcept { return coverage.empty(); }
};
[[nodiscard]] TextBitmap rasterize_text(const FontStack& fonts, std::string_view text, const LayoutOptions& options,
                                        TextAlign align = TextAlign::Left, std::uint32_t padding = 2,
                                        std::uint32_t max_size = 4096);

} // namespace gamut::text
