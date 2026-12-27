// SPDX-License-Identifier: Apache-2.0
// Heightmap import and export: 16-bit and 8-bit grayscale PNG, raw little-endian 16-bit
// (.r16/.raw) and, through heightmap_formats.cpp, the floating-point formats (EXR, TIFF, PFM, raw
// 32-bit; ADR-1278), plus tile sets - what World Machine, Gaea, Houdini, Unity, Unreal and GIS
// tools exchange. Untrusted input: sizes are checked before decoding and every decoder error is
// reported.
#include "gamut/terrain/terrain.hpp"
#include "heightmap_formats.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/zip.hpp"
#include "stb_static.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <optional>

namespace gamut::terrain {
namespace {
Error bad(std::string message) { return make_error(ErrorCode::ParseError, "heightmap: " + std::move(message)); }

bool is_square_power_plus_one(std::uint32_t n) noexcept { return valid_resolution(n); }

std::string lower_ext(const std::filesystem::path& p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return e;
}

void put_be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(v >> s));
}

void put_chunk(std::vector<std::uint8_t>& out, const char type[4], std::span<const std::uint8_t> data) {
    put_be32(out, static_cast<std::uint32_t>(data.size()));
    const std::size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, zip::crc32(std::span<const std::uint8_t>(out.data() + start, out.size() - start)));
}
} // namespace

namespace detail {
Result<std::vector<std::uint8_t>> inflate_zlib(std::span<const std::uint8_t> in, std::size_t expected) {
    if (in.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        expected > static_cast<std::size_t>(std::numeric_limits<int>::max()) - 1)
        return bad("a compressed block is too large");
    // One spare byte tells "exactly expected" apart from "more than expected".
    std::vector<std::uint8_t> out(expected + 1);
#ifdef __clang_analyzer__
    // stb's fixed-buffer path never allocates: with z_expandable == 0, stbi__zexpand fails instead of
    // calling realloc. clang-analyzer-unix.Malloc cannot see that and reports a leak inside
    // stb_image.h, where NOLINT cannot reach. Only the static analyzer sees this branch.
    const int n = -1;
#else
    const int n = stbi_zlib_decode_buffer(reinterpret_cast<char*>(out.data()), static_cast<int>(out.size()),
                                          reinterpret_cast<const char*>(in.data()), static_cast<int>(in.size()));
#endif
    if (n < 0 || static_cast<std::size_t>(n) != expected) return bad("a deflate block does not expand to its size");
    out.resize(expected);
    return out;
}

std::vector<std::uint8_t> deflate_zlib(std::span<const std::uint8_t> in) {
    if (in.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return {};
    int len = 0;
    unsigned char* z = stbi_zlib_compress(const_cast<unsigned char*>(in.data()), static_cast<int>(in.size()), &len, 8);
    if (!z) return {};
    std::vector<std::uint8_t> out(z, z + len);
    STBIW_FREE(z);
    return out;
}
} // namespace detail

bool HeightImage::valid() const noexcept {
    const std::size_t n = static_cast<std::size_t>(width) * height;
    return width >= 2 && height >= 2 && (is_float() ? values.size() == n : samples.size() == n);
}

std::pair<float, float> heightmap_value_range(const HeightImage& img) noexcept {
    if (!img.is_float()) return {0.0f, img.samples.empty() ? 0.0f : 65535.0f};
    float lo = std::numeric_limits<float>::infinity(), hi = -lo;
    for (const float v : img.values)
        if (std::isfinite(v)) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    if (!(lo <= hi)) return {0.0f, 0.0f};
    return {lo, hi};
}

std::vector<float> normalized_heightmap(const HeightImage& img, const HeightmapImport& settings) {
    std::vector<float> out;
    if (!img.valid()) return out;
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    out.resize(n);
    if (!img.is_float()) {
        for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<float>(img.samples[i]) / 65535.0f;
        return out;
    }
    double lo = settings.source_low, hi = settings.source_high;
    if (!std::isfinite(lo) || !std::isfinite(hi) || lo == hi) {
        const auto [a, b] = heightmap_value_range(img);
        lo = a;
        hi = b;
    }
    const double span = hi - lo;
    for (std::size_t i = 0; i < n; ++i) {
        const float v = img.values[i];
        out[i] = !std::isfinite(v) || span == 0.0 ? 0.0f : static_cast<float>(std::clamp((static_cast<double>(v) - lo) / span, 0.0, 1.0));
    }
    return out;
}

HeightmapFormat heightmap_format_for(const std::filesystem::path& path) noexcept {
    const std::string e = lower_ext(path);
    if (e == ".png") return HeightmapFormat::Png;
    if (e == ".r16" || e == ".raw") return HeightmapFormat::Raw16;
    if (e == ".r32") return HeightmapFormat::Raw32;
    if (e == ".exr") return HeightmapFormat::Exr;
    if (e == ".tif" || e == ".tiff") return HeightmapFormat::Tiff;
    if (e == ".pfm") return HeightmapFormat::Pfm;
    return HeightmapFormat::Auto;
}

std::uint32_t nearest_resolution(std::uint32_t size) noexcept {
    std::uint32_t best = kMinResolution;
    for (std::uint32_t r = kMinResolution; r <= kMaxResolution; r = (r - 1) * 2 + 1) {
        const auto d = [&](std::uint32_t x) { return x > size ? x - size : size - x; };
        if (d(r) <= d(best)) best = r; // ties go to the larger resolution
    }
    return best;
}

Result<HeightImage> decode_heightmap(std::span<const std::uint8_t> bytes, HeightmapFormat format, std::uint32_t raw_width) {
    if (bytes.empty()) return bad("the file is empty");
    const bool png = bytes.size() >= 8 && std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0;
    if (format == HeightmapFormat::Auto) {
        if (png) format = HeightmapFormat::Png;
        else if (detail::looks_like_exr(bytes)) format = HeightmapFormat::Exr;
        else if (detail::looks_like_tiff(bytes)) format = HeightmapFormat::Tiff;
        else if (detail::looks_like_pfm(bytes)) format = HeightmapFormat::Pfm;
        else format = HeightmapFormat::Raw16;
    }
    switch (format) {
    case HeightmapFormat::Raw16: return detail::decode_raw(bytes, 2, raw_width);
    case HeightmapFormat::Raw32: return detail::decode_raw(bytes, 4, raw_width);
    case HeightmapFormat::Exr: return detail::decode_exr(bytes);
    case HeightmapFormat::Tiff: return detail::decode_tiff(bytes);
    case HeightmapFormat::Pfm: return detail::decode_pfm(bytes);
    default: break;
    }
    HeightImage img;
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return bad("the file is too large");
    int w = 0, h = 0, comp = 0;
    const auto* data = reinterpret_cast<const stbi_uc*>(bytes.data());
    const int len = static_cast<int>(bytes.size());
    if (!stbi_info_from_memory(data, len, &w, &h, &comp)) return bad(std::string("not a readable PNG (") + stbi_failure_reason() + ")");
    if (w < 2 || h < 2 || w > static_cast<int>(kMaxHeightmapSize) || h > static_cast<int>(kMaxHeightmapSize))
        return bad(std::format("{} x {} is outside 2..{}", w, h, kMaxHeightmapSize));
    stbi_us* px = stbi_load_16_from_memory(data, len, &w, &h, &comp, 1); // grey; colour images use luminance
    if (!px) return bad(std::string("PNG decode failed (") + stbi_failure_reason() + ")");
    img.width = static_cast<std::uint32_t>(w);
    img.height = static_cast<std::uint32_t>(h);
    img.samples.assign(px, px + static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    stbi_image_free(px);
    return img;
}

void apply_heightmap(Heightfield& hf, const HeightImage& img, const HeightmapImport& settings) {
    if (hf.empty() || !img.valid()) return;
    const std::vector<float> src = normalized_heightmap(img, settings);
    const float lo = std::clamp(settings.min_height, 0.0f, 1.0f);
    const float hi = std::clamp(settings.max_height, lo, 1.0f);
    const auto at = [&](std::uint32_t x, std::uint32_t y) {
        const std::uint32_t row = settings.flip_rows ? img.height - 1 - y : y;
        return src[static_cast<std::size_t>(row) * img.width + x];
    };
    const std::uint32_t n = hf.resolution;
    for (std::uint32_t z = 0; z < n; ++z) {
        const float fy = static_cast<float>(z) * static_cast<float>(img.height - 1) / static_cast<float>(n - 1);
        const auto y0 = std::min(static_cast<std::uint32_t>(fy), img.height - 2);
        const float ty = fy - static_cast<float>(y0);
        for (std::uint32_t x = 0; x < n; ++x) {
            const float fx = static_cast<float>(x) * static_cast<float>(img.width - 1) / static_cast<float>(n - 1);
            const auto x0 = std::min(static_cast<std::uint32_t>(fx), img.width - 2);
            const float tx = fx - static_cast<float>(x0);
            const float a = at(x0, y0) + (at(x0 + 1, y0) - at(x0, y0)) * tx;
            const float b = at(x0, y0 + 1) + (at(x0 + 1, y0 + 1) - at(x0, y0 + 1)) * tx;
            hf.heights[hf.index(x, z)] = lo + (a + (b - a) * ty) * (hi - lo);
        }
    }
    hf.touch_all();
}

Result<Heightfield> heightfield_from_heightmap(const HeightImage& img, const HeightmapImport& settings) {
    std::uint32_t res = settings.resolution;
    if (res == 0) res = img.width == img.height && is_square_power_plus_one(img.width) ? img.width : nearest_resolution(std::max(img.width, img.height));
    auto hf = make_flat(res);
    if (!hf) return hf.error();
    apply_heightmap(*hf, img, settings);
    return hf;
}

Result<Heightfield> import_heightmap_file(const std::filesystem::path& path, const HeightmapImport& settings, std::uint32_t raw_width) {
    auto bytes = fs::read_binary(path, 512ull << 20);
    if (!bytes) return bytes.error();
    auto img = decode_heightmap(*bytes, heightmap_format_for(path), raw_width);
    if (!img) return img.error();
    return heightfield_from_heightmap(*img, settings);
}

std::vector<std::uint8_t> encode_heightmap(const Heightfield& hf, HeightmapFormat format, float float_scale) {
    std::vector<std::uint8_t> out;
    if (hf.empty()) return out;
    const std::uint32_t n = hf.resolution;
    if (format == HeightmapFormat::Raw32 || format == HeightmapFormat::Exr || format == HeightmapFormat::Tiff || format == HeightmapFormat::Pfm) {
        const float scale = std::isfinite(float_scale) ? float_scale : 1.0f;
        std::vector<float> v(hf.heights.size());
        for (std::size_t i = 0; i < v.size(); ++i) v[i] = (std::isfinite(hf.heights[i]) ? hf.heights[i] : 0.0f) * scale;
        switch (format) {
        case HeightmapFormat::Raw32: return detail::encode_raw32(v);
        case HeightmapFormat::Exr: return detail::encode_exr(v, n, n);
        case HeightmapFormat::Tiff: return detail::encode_tiff(v, n, n);
        default: return detail::encode_pfm(v, n, n);
        }
    }
    const auto q = [&](std::size_t i) {
        return static_cast<std::uint16_t>(std::lround(std::clamp(hf.heights[i], 0.0f, 1.0f) * 65535.0f));
    };
    if (format == HeightmapFormat::Raw16) {
        out.resize(hf.heights.size() * 2);
        for (std::size_t i = 0; i < hf.heights.size(); ++i) {
            const std::uint16_t v = q(i);
            out[2 * i] = static_cast<std::uint8_t>(v & 0xff);
            out[2 * i + 1] = static_cast<std::uint8_t>(v >> 8);
        }
        return out;
    }
    // 16-bit greyscale PNG: filter byte 0 per row, samples big endian, zlib through stb.
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(n) * (1 + 2 * n));
    for (std::uint32_t z = 0; z < n; ++z) {
        raw.push_back(0);
        for (std::uint32_t x = 0; x < n; ++x) {
            const std::uint16_t v = q(hf.index(x, z));
            raw.push_back(static_cast<std::uint8_t>(v >> 8));
            raw.push_back(static_cast<std::uint8_t>(v & 0xff));
        }
    }
    int zlen = 0;
    unsigned char* z = stbi_zlib_compress(raw.data(), static_cast<int>(raw.size()), &zlen, 8);
    if (!z) return out;
    static constexpr std::uint8_t kSig[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    out.assign(std::begin(kSig), std::end(kSig));
    std::vector<std::uint8_t> ihdr;
    put_be32(ihdr, n);
    put_be32(ihdr, n);
    ihdr.insert(ihdr.end(), {16, 0, 0, 0, 0}); // 16-bit, greyscale, deflate, adaptive filters, no interlace
    put_chunk(out, "IHDR", ihdr);
    put_chunk(out, "IDAT", std::span<const std::uint8_t>(z, static_cast<std::size_t>(zlen)));
    STBIW_FREE(z);
    put_chunk(out, "IEND", {});
    return out;
}

Status export_heightmap_file(const std::filesystem::path& path, const Heightfield& hf, float float_scale) {
    const HeightmapFormat f = heightmap_format_for(path);
    if (f == HeightmapFormat::Auto)
        return make_error(ErrorCode::InvalidArgument, "heightmap: use a .png, .r16, .raw, .r32, .exr, .tif, .tiff or .pfm file name");
    if (hf.empty()) return make_error(ErrorCode::InvalidArgument, "heightmap: the terrain has no samples");
    const auto bytes = encode_heightmap(hf, f, float_scale);
    if (bytes.empty()) return make_error(ErrorCode::OutOfMemory, "heightmap: encoding failed");
    return fs::write_atomic(path, bytes);
}

Result<HeightImage> join_heightmap_tiles(std::span<const HeightImage> tiles, std::uint32_t columns, bool shared_edges) {
    if (tiles.empty() || columns == 0 || tiles.size() % columns != 0) return bad("tiles do not fill a grid");
    const auto rows = static_cast<std::uint32_t>(tiles.size() / columns);
    const auto tile = [&](std::uint32_t c, std::uint32_t r) -> const HeightImage& { return tiles[std::size_t{r} * columns + c]; };
    for (const HeightImage& t : tiles)
        if (!t.valid()) return bad("a tile is not a valid image");
    const std::uint32_t overlap = shared_edges ? 1 : 0;
    std::uint64_t width = 0, height = 0;
    std::vector<std::uint32_t> x0(columns), y0(rows);
    for (std::uint32_t c = 0; c < columns; ++c) {
        const std::uint64_t start = width - (c > 0 ? overlap : 0);
        x0[c] = static_cast<std::uint32_t>(std::min<std::uint64_t>(start, kMaxHeightmapSize));
        width = start + tile(c, 0).width;
    }
    for (std::uint32_t r = 0; r < rows; ++r) {
        const std::uint64_t start = height - (r > 0 ? overlap : 0);
        y0[r] = static_cast<std::uint32_t>(std::min<std::uint64_t>(start, kMaxHeightmapSize));
        height = start + tile(0, r).height;
    }
    if (width > kMaxHeightmapSize || height > kMaxHeightmapSize)
        return bad(std::format("the joined tiles are {} x {}, past {} per side", width, height, kMaxHeightmapSize));
    bool any_float = false;
    for (std::uint32_t r = 0; r < rows; ++r)
        for (std::uint32_t c = 0; c < columns; ++c) {
            const HeightImage& t = tile(c, r);
            if (t.width != tile(c, 0).width || t.height != tile(0, r).height)
                return bad(std::format("tile ({}, {}) is {} x {}; tiles in a column share a width and tiles in a row a height", c, r,
                                       t.width, t.height));
            any_float = any_float || t.is_float();
        }
    HeightImage out;
    out.width = static_cast<std::uint32_t>(width);
    out.height = static_cast<std::uint32_t>(height);
    if (any_float) out.values.assign(width * height, std::numeric_limits<float>::quiet_NaN());
    else out.samples.assign(width * height, 0);
    for (std::uint32_t r = 0; r < rows; ++r)
        for (std::uint32_t c = 0; c < columns; ++c) {
            const HeightImage& t = tile(c, r);
            for (std::uint32_t y = 0; y < t.height; ++y)
                for (std::uint32_t x = 0; x < t.width; ++x) {
                    const std::size_t to = std::size_t{y0[r] + y} * out.width + x0[c] + x;
                    const std::size_t from = std::size_t{y} * t.width + x;
                    if (any_float) out.values[to] = t.is_float() ? t.values[from] : static_cast<float>(t.samples[from]);
                    else out.samples[to] = t.samples[from];
                }
        }
    return out;
}

namespace {
// The tile coordinates at the end of a file stem and the stem without them.
struct TileName {
    std::string base;
    std::uint32_t x{0}, y{0};
    int style{0};
};
std::optional<std::uint32_t> parse_index(std::string_view s) {
    if (s.empty() || s.size() > 4) return std::nullopt;
    std::uint32_t v = 0;
    for (const char ch : s) {
        if (ch < '0' || ch > '9') return std::nullopt;
        v = v * 10 + static_cast<std::uint32_t>(ch - '0');
    }
    return v;
}
std::optional<TileName> parse_tile_name(const std::string& stem) {
    // Trailing "<sep><a><sep><b>" where each part may carry an x/y prefix.
    const auto split = stem.find_last_of("_-");
    if (split == std::string::npos || split == 0) return std::nullopt;
    std::string_view last = std::string_view(stem).substr(split + 1);
    std::string_view head = std::string_view(stem).substr(0, split);
    const auto lower = [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); };
    // "_x0y0" (L3DT style): one part.
    if (last.size() >= 4 && lower(last[0]) == 'x') {
        const auto ypos = last.find_first_of("yY");
        if (ypos != std::string_view::npos) {
            const auto xi = parse_index(last.substr(1, ypos - 1)), yi = parse_index(last.substr(ypos + 1));
            if (xi && yi) return TileName{std::string(head), *xi, *yi, 3};
        }
    }
    const auto split2 = head.find_last_of("_-");
    if (split2 == std::string_view::npos || split2 == 0) return std::nullopt;
    std::string_view first = head.substr(split2 + 1);
    const std::string base(head.substr(0, split2));
    if (first.size() >= 2 && last.size() >= 2 && lower(first[0]) == 'x' && lower(last[0]) == 'y') {
        const auto xi = parse_index(first.substr(1)), yi = parse_index(last.substr(1));
        if (xi && yi) return TileName{base, *xi, *yi, 1};
    }
    if (first.size() >= 2 && last.size() >= 2 && lower(first[0]) == 'y' && lower(last[0]) == 'x') {
        const auto yi = parse_index(first.substr(1)), xi = parse_index(last.substr(1));
        if (xi && yi) return TileName{base, *xi, *yi, 2};
    }
    const auto a = parse_index(first), b = parse_index(last);
    if (a && b) return TileName{base, *a, *b, 4}; // "_<column>_<row>"
    return std::nullopt;
}
} // namespace

Result<HeightmapTileSet> find_heightmap_tiles(const std::filesystem::path& any_tile) {
    const auto me = parse_tile_name(any_tile.stem().string());
    if (!me) return bad(std::format("{} does not end in tile coordinates such as _x0_y0", any_tile.filename().string()));
    const std::string ext = lower_ext(any_tile);
    std::filesystem::path dir = any_tile.parent_path();
    if (dir.empty()) dir = ".";
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::filesystem::path> found;
    std::error_code ec;
    std::size_t scanned = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (++scanned > 100000) return bad("the tile folder has too many files");
        if (!entry.is_regular_file(ec) || lower_ext(entry.path()) != ext) continue;
        const auto t = parse_tile_name(entry.path().stem().string());
        if (!t || t->base != me->base || t->style != me->style) continue;
        found[{t->y, t->x}] = entry.path();
    }
    if (ec) return make_error(ErrorCode::IoError, std::format("heightmap: cannot list {}: {}", dir.string(), ec.message()));
    std::uint32_t min_x = ~0u, min_y = ~0u, max_x = 0, max_y = 0;
    for (const auto& [key, path] : found) {
        min_y = std::min(min_y, key.first);
        max_y = std::max(max_y, key.first);
        min_x = std::min(min_x, key.second);
        max_x = std::max(max_x, key.second);
    }
    HeightmapTileSet set;
    set.columns = max_x - min_x + 1;
    set.rows = max_y - min_y + 1;
    if (std::uint64_t{set.columns} * set.rows > 4096) return bad("a tile set has at most 4096 tiles");
    for (std::uint32_t y = min_y; y <= max_y; ++y)
        for (std::uint32_t x = min_x; x <= max_x; ++x) {
            const auto it = found.find({y, x});
            if (it == found.end()) return bad(std::format("tile x{} y{} of {} is missing", x, y, me->base));
            set.files.push_back(it->second);
        }
    return set;
}

Result<HeightImage> load_heightmap_tiles(const std::filesystem::path& any_tile, bool shared_edges, std::uint32_t raw_width) {
    auto set = find_heightmap_tiles(any_tile);
    if (!set) return set.error();
    std::vector<HeightImage> images;
    images.reserve(set->files.size());
    std::uint64_t budget = 0;
    for (const auto& file : set->files) {
        auto bytes = fs::read_binary(file, 512ull << 20);
        if (!bytes) return bytes.error();
        budget += bytes->size();
        if (budget > (1ull << 30)) return bad("a tile set is limited to 1 GiB of files");
        auto img = decode_heightmap(*bytes, heightmap_format_for(file), raw_width);
        if (!img) return make_error(img.error().code, std::format("{}: {}", file.filename().string(), img.error().message));
        images.push_back(std::move(*img));
    }
    return join_heightmap_tiles(images, set->columns, shared_edges);
}
} // namespace gamut::terrain
