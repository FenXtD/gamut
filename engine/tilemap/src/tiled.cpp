// SPDX-License-Identifier: Apache-2.0
// Tiled JSON map import (ADR-2689). Untrusted input: sizes, gids and encoded blocks are checked
// before anything is allocated from them.
#include "gamut/tilemap/tiled.hpp"

#include "gamut/core/compress.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/zip.hpp"
#include "stb_static.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <span>

namespace gamut::tilemap {
namespace {

constexpr std::uint32_t kFlipH = 0x80000000u;
constexpr std::uint32_t kFlipV = 0x40000000u;
constexpr std::uint32_t kFlipD = 0x20000000u;
constexpr std::uint32_t kRotateHex = 0x10000000u;
constexpr std::uint32_t kGidMask = 0x0FFFFFFFu;
constexpr std::uint32_t kMaxSide = static_cast<std::uint32_t>(kMaxCoordinate);

Error bad(std::string_view what) { return make_error(ErrorCode::ParseError, std::format("Tiled map: {}", what)); }

void warn(std::vector<std::string>& warnings, std::string message) {
    if (std::find(warnings.begin(), warnings.end(), message) == warnings.end()) warnings.push_back(std::move(message));
}

// A non-negative whole number that fits `max`, or nullopt.
std::optional<std::uint32_t> whole(const json::Value& v, std::uint32_t max) {
    if (!v.is_number()) return std::nullopt;
    const double d = v.as_number();
    if (!(d >= 0.0) || d > static_cast<double>(max) || d != std::floor(d)) return std::nullopt;
    return static_cast<std::uint32_t>(d);
}

std::optional<std::int64_t> signed_whole(const json::Value& v) {
    if (!v.is_number()) return std::nullopt;
    const double d = v.as_number();
    constexpr double kLimit = static_cast<double>(kMaxCoordinate) * 4.0;
    if (!(d >= -kLimit && d <= kLimit) || d != std::floor(d)) return std::nullopt;
    return static_cast<std::int64_t>(d);
}

const json::Value* property(const json::Value& owner, std::string_view name) {
    const json::Value* props = owner.find("properties");
    if (!props || !props->is_array()) return nullptr;
    for (const auto& p : props->as_array())
        if (p.is_object() && p["name"].is_string() && p["name"].as_string() == name) return p.find("value");
    return nullptr;
}

// Tiled writes colours as "#RRGGBB" or "#AARRGGBB".
std::optional<math::Color> parse_colour(std::string_view s) {
    if (s.empty() || s[0] != '#' || (s.size() != 7 && s.size() != 9)) return std::nullopt;
    std::uint32_t v = 0;
    for (char c : s.substr(1)) {
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0) return std::nullopt;
        v = (v << 4) | static_cast<std::uint32_t>(d);
    }
    const auto ch = [&](int shift) { return static_cast<float>((v >> shift) & 0xFFu) / 255.0f; };
    return math::Color{ch(16), ch(8), ch(0), s.size() == 9 ? ch(24) : 1.0f};
}

// ---- encoded layer data ----------------------------------------------------------------------

Result<std::vector<std::uint8_t>> inflate(std::span<const std::uint8_t> in, std::size_t expected, bool zlib_header) {
    if (in.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        expected > static_cast<std::size_t>(std::numeric_limits<int>::max()) - 1)
        return bad("a compressed block is too large");
    // One spare byte tells "exactly expected" apart from "more than expected".
    std::vector<std::uint8_t> out(expected + 1);
#ifdef __clang_analyzer__
    // stb's fixed-buffer path never allocates (see engine/terrain/src/heightmap_io.cpp).
    (void)zlib_header;
    const int n = -1;
#else
    const auto* src = reinterpret_cast<const char*>(in.data());
    auto* dst = reinterpret_cast<char*>(out.data());
    const int n = zlib_header
                      ? stbi_zlib_decode_buffer(dst, static_cast<int>(out.size()), src, static_cast<int>(in.size()))
                      : stbi_zlib_decode_noheader_buffer(dst, static_cast<int>(out.size()), src, static_cast<int>(in.size()));
#endif
    if (n < 0 || static_cast<std::size_t>(n) != expected) return bad("compressed tile data does not expand to the layer's size");
    out.resize(expected);
    return out;
}

// RFC 1952 member: header, raw deflate, CRC-32 and size of the original.
Result<std::vector<std::uint8_t>> gunzip(std::span<const std::uint8_t> in, std::size_t expected) {
    if (in.size() < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8) return bad("gzip tile data has no gzip header");
    const std::uint8_t flags = in[3];
    std::size_t at = 10;
    if (flags & 0x04u) {
        if (at + 2 > in.size()) return bad("gzip header is truncated");
        at += 2 + (static_cast<std::size_t>(in[at]) | (static_cast<std::size_t>(in[at + 1]) << 8));
    }
    for (std::uint8_t text_flag : {std::uint8_t{0x08}, std::uint8_t{0x10}})
        if (flags & text_flag) {
            while (at < in.size() && in[at] != 0) ++at;
            ++at;
        }
    if (flags & 0x02u) at += 2;
    if (at + 8 > in.size()) return bad("gzip header is truncated");
    auto out = inflate(in.subspan(at, in.size() - at - 8), expected, false);
    if (!out) return out;
    const auto le32 = [&](std::size_t i) {
        return static_cast<std::uint32_t>(in[i]) | (static_cast<std::uint32_t>(in[i + 1]) << 8) |
               (static_cast<std::uint32_t>(in[i + 2]) << 16) | (static_cast<std::uint32_t>(in[i + 3]) << 24);
    };
    if (le32(in.size() - 8) != zip::crc32(std::span<const std::uint8_t>(*out))) return bad("gzip tile data fails its CRC check");
    return out;
}

// The `count` gids of a layer or chunk's "data".
Result<std::vector<std::uint32_t>> decode_gids(const json::Value& data, std::string_view encoding, std::string_view compression,
                                               std::size_t count) {
    std::vector<std::uint32_t> gids;
    if (encoding.empty() || encoding == "csv") {
        if (!data.is_array()) return bad("tile data is not an array");
        if (data.size() != count) return bad(std::format("tile data has {} entries, expected {}", data.size(), count));
        gids.reserve(count);
        for (const auto& g : data.as_array()) {
            auto v = whole(g, std::numeric_limits<std::uint32_t>::max());
            if (!v) return bad("a tile id is not a whole number from 0 to 4294967295");
            gids.push_back(*v);
        }
        return gids;
    }
    if (encoding != "base64") return bad(std::format("unknown tile data encoding \"{}\"", encoding));
    if (!data.is_string()) return bad("base64 tile data is not a string");
    std::vector<std::uint8_t> raw;
    if (!base64_decode(data.as_string(), raw)) return bad("tile data is not valid base64");
    const std::size_t bytes = count * 4;
    if (compression == "zlib" || compression == "gzip") {
        auto out = compression == "zlib" ? inflate(raw, bytes, true) : gunzip(raw, bytes);
        if (!out) return out.error();
        raw = std::move(*out);
    } else if (compression == "zstd") {
        auto out = zstd_decompress(std::span<const std::uint8_t>(raw), bytes + 1);
        if (!out) return bad("zstd tile data does not decompress");
        raw.assign(out->begin(), out->end());
    } else if (!compression.empty()) {
        return bad(std::format("unknown tile data compression \"{}\"", compression));
    }
    if (raw.size() != bytes) return bad(std::format("tile data holds {} bytes, expected {}", raw.size(), bytes));
    gids.resize(count);
    for (std::size_t i = 0; i < count; ++i)
        gids[i] = static_cast<std::uint32_t>(raw[i * 4]) | (static_cast<std::uint32_t>(raw[i * 4 + 1]) << 8) |
                  (static_cast<std::uint32_t>(raw[i * 4 + 2]) << 16) | (static_cast<std::uint32_t>(raw[i * 4 + 3]) << 24);
    return gids;
}

// ---- tilesets --------------------------------------------------------------------------------

struct Source {
    TiledTileset info;
    std::string unusable; // why its tiles cannot be placed (collection of images, margins, ...)
    bool used{false};
};

std::optional<TileCollision> collision_property(const json::Value& owner, std::string_view where,
                                                std::vector<std::string>& warnings) {
    const json::Value* v = property(owner, "collision");
    if (!v) return std::nullopt;
    if (v->is_string())
        if (auto c = parse_collision(v->as_string())) return c;
    warn(warnings, std::format("{}: \"collision\" must be \"solid\", \"one_way\" or \"none\"; ignored", where));
    return std::nullopt;
}

Status read_tileset(const json::Value& ts, std::string_view folder, Source& out, std::vector<std::string>& warnings) {
    TiledTileset& info = out.info;
    info.name = ts["name"].as_string_or("tileset");
    const std::string where = std::format("tileset \"{}\"", info.name);
    if (!ts["image"].is_string() || ts["image"].as_string().empty()) {
        out.unusable = "it is a collection of images; Gamut tile sets are cut from one image";
        return {};
    }
    const auto tw = whole(ts["tilewidth"], 1u << 16), th = whole(ts["tileheight"], 1u << 16);
    const auto cols = whole(ts["columns"], kMaxTiles), iw = whole(ts["imagewidth"], 1u << 20),
               ih = whole(ts["imageheight"], 1u << 20), count = whole(ts["tilecount"], kMaxTiles);
    if (!tw || !th || *tw == 0 || *th == 0) return bad(where + ": tilewidth and tileheight must be positive");
    if (!cols || *cols == 0 || !iw || !ih || !count) return bad(where + ": columns, imagewidth, imageheight and tilecount are required");
    info.tile_width = *tw;
    info.tile_height = *th;
    info.image_width = *iw;
    info.image_height = *ih;
    info.tile_count = *count;
    info.image = (std::filesystem::path(folder) / ts["image"].as_string()).lexically_normal().generic_string();
    if (ts["margin"].as_number(0) != 0 || ts["spacing"].as_number(0) != 0) {
        out.unusable = "its image has a margin or spacing between tiles; export it without either";
        return {};
    }
    if (*iw != *cols * *tw || *ih % *th != 0) {
        out.unusable = std::format("its {}x{} image is not a whole grid of {}x{} tiles; crop it", *iw, *ih, *tw, *th);
        return {};
    }
    const std::uint32_t rows = *ih / *th;
    if (static_cast<std::uint64_t>(*cols) * rows > kMaxTiles || *count > *cols * rows)
        return bad(where + ": more tiles than its image holds");
    Tileset& t = info.tileset;
    t.columns = *cols;
    t.rows = rows;
    if (auto c = collision_property(ts, where, warnings)) t.default_collision = *c;
    if (const json::Value* tiles = ts.find("tiles"); tiles && tiles->is_array()) {
        for (const auto& tile : tiles->as_array()) {
            const auto id = whole(tile["id"], kMaxTiles - 1);
            if (!id || *id >= *count) return bad(where + ": a tile entry has no valid id");
            const std::string tile_where = std::format("{} tile {}", where, *id);
            const auto c = collision_property(tile, tile_where, warnings);
            if (c) t.collision[*id] = *c;
            if (const json::Value* anim = tile.find("animation"); anim && !anim->is_null()) {
                // Tiled frames: {"tileid": local tile, "duration": milliseconds} (ADR-2704).
                std::vector<TileFrame> frames;
                bool usable = anim->is_array() && anim->size() > 0 && anim->size() <= kMaxTileFrames;
                for (std::size_t i = 0; usable && i < anim->size(); ++i) {
                    const json::Value& f = anim->as_array()[i];
                    const auto frame_tile = whole(f["tileid"], kMaxTiles - 1);
                    const double ms = f["duration"].as_number(0.0);
                    usable = frame_tile && *frame_tile < *count && std::isfinite(ms) && ms > 0 &&
                             ms <= 1000.0 * kMaxTileFrameSeconds;
                    if (usable) frames.push_back({*frame_tile, static_cast<float>(ms / 1000.0)});
                }
                if (usable) t.animations[*id] = std::move(frames);
                else warn(warnings, std::format("{}: its animation has a frame without a valid tile or duration; the "
                                                "tile is not animated",
                                                tile_where));
            }
            if (tile.find("objectgroup") && !c)
                warn(warnings, std::format("{}: collision shapes drawn in Tiled are ignored; give tiles a \"collision\" "
                                           "property (\"solid\" or \"one_way\") instead",
                                           where));
        }
    }
    return {};
}

// ---- layers ----------------------------------------------------------------------------------

struct Inherited {
    std::string prefix;
    bool visible{true};
    math::Color tint{1, 1, 1, 1};
    double offset_x{0}, offset_y{0};
};

struct Importer {
    const TiledImportOptions& options;
    TiledMap& out;
    std::vector<Source>& sources; // sorted by first_gid
    math::Vec2 cell_size;
    std::uint64_t cells_read{0};
    std::int32_t order{0};

    // Tileset index and local tile of a gid without flags, or nullopt.
    std::optional<std::pair<std::size_t, std::uint32_t>> resolve(std::uint32_t gid) const {
        std::optional<std::pair<std::size_t, std::uint32_t>> hit;
        for (std::size_t i = 0; i < sources.size() && sources[i].info.first_gid <= gid; ++i)
            hit = std::pair{i, gid - sources[i].info.first_gid};
        // Tiles of an unusable tileset resolve so the import can say why they were skipped.
        if (hit && sources[hit->first].unusable.empty() && hit->second >= sources[hit->first].info.tile_count)
            return std::nullopt;
        return hit;
    }

    Status place(const json::Value& data, std::string_view encoding, std::string_view compression, std::int64_t x0,
                 std::int64_t row0, std::uint32_t w, std::uint32_t h, std::map<std::size_t, TilemapComponent>& maps,
                 const std::string& where) {
        const std::uint64_t count = static_cast<std::uint64_t>(w) * h;
        if (count > options.max_cells || cells_read + count > options.max_cells)
            return bad(std::format("{}: the map has more than {} cells", where, options.max_cells));
        cells_read += count;
        auto gids = decode_gids(data, encoding, compression, static_cast<std::size_t>(count));
        if (!gids) return make_error(gids.error().code, std::format("{} ({})", gids.error().message, where));
        for (std::size_t i = 0; i < gids->size(); ++i) {
            const std::uint32_t raw = (*gids)[i];
            const std::uint32_t gid = raw & kGidMask;
            if (gid == 0) continue;
            const std::int64_t x = x0 + static_cast<std::int64_t>(i % w);
            const std::int64_t y = -1 - (row0 + static_cast<std::int64_t>(i / w));
            if (x < -kMaxCoordinate || x > kMaxCoordinate || y < -kMaxCoordinate || y > kMaxCoordinate)
                return bad(std::format("{}: a tile lies further than {} cells from the origin", where, kMaxCoordinate));
            if (raw & kRotateHex) warn(out.warnings, where + ": hexagonal 120-degree rotations are ignored");
            const auto hit = resolve(gid);
            if (!hit) {
                warn(out.warnings, std::format("{}: tile ids that no tileset defines were skipped", where));
                continue;
            }
            Source& src = sources[hit->first];
            if (!src.unusable.empty()) {
                warn(out.warnings, std::format("{}: tiles from tileset \"{}\" were skipped because {}", where, src.info.name,
                                               src.unusable));
                continue;
            }
            src.used = true;
            const TileOrientation o = canonical(orientation_from_tiled((raw & kFlipH) != 0, (raw & kFlipV) != 0, (raw & kFlipD) != 0));
            (void)set_tile(maps[hit->first], static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                           static_cast<std::int32_t>(hit->second), o.flip_x, o.flip_y, o.rotation);
        }
        return {};
    }

    Status tile_layer(const json::Value& layer, const Inherited& in, const std::string& name) {
        const std::string where = std::format("layer \"{}\"", name);
        const std::string encoding = layer["encoding"].as_string_or("csv");
        const std::string compression = layer["compression"].as_string_or("");
        // Whole-tile offsets move the cells; anything finer is rounded.
        const double ox = in.offset_x / out.tile_width, oy = in.offset_y / out.tile_height;
        const std::int64_t shift_x = std::llround(ox), shift_row = std::llround(oy);
        if (ox != static_cast<double>(shift_x) || oy != static_cast<double>(shift_row))
            warn(out.warnings, where + ": an offset that is not whole tiles was rounded to the nearest cell");
        if (layer["parallaxx"].as_number(1) != 1 || layer["parallaxy"].as_number(1) != 1)
            warn(out.warnings, where + ": parallax factors are ignored");
        if (layer.find("properties")) warn(out.warnings, where + ": custom layer properties are not imported");

        std::map<std::size_t, TilemapComponent> maps;
        if (const json::Value* chunks = layer.find("chunks")) {
            if (!chunks->is_array()) return bad(where + ": \"chunks\" is not an array");
            for (const auto& chunk : chunks->as_array()) {
                const auto cx = signed_whole(chunk["x"]), cy = signed_whole(chunk["y"]);
                const auto cw = whole(chunk["width"], kMaxSide), ch = whole(chunk["height"], kMaxSide);
                if (!cx || !cy || !cw || !ch) return bad(where + ": a chunk needs whole x, y, width and height");
                if (auto st = place(chunk["data"], encoding, compression, *cx + shift_x, *cy + shift_row, *cw, *ch, maps, where); !st)
                    return st;
            }
        } else {
            const auto lw = whole(layer["width"], kMaxSide), lh = whole(layer["height"], kMaxSide);
            const auto lx = layer["x"].is_null() ? std::optional<std::int64_t>{0} : signed_whole(layer["x"]);
            const auto ly = layer["y"].is_null() ? std::optional<std::int64_t>{0} : signed_whole(layer["y"]);
            if (!lw || !lh || !lx || !ly) return bad(where + ": width and height must be whole numbers");
            if (auto st = place(layer["data"], encoding, compression, *lx + shift_x, *ly + shift_row, *lw, *lh, maps, where); !st)
                return st;
        }

        math::Color tint = in.tint;
        if (const json::Value* tc = layer.find("tintcolor")) {
            const auto c = tc->is_string() ? parse_colour(tc->as_string()) : std::nullopt;
            if (c) tint = {tint.r * c->r, tint.g * c->g, tint.b * c->b, tint.a * c->a};
            else warn(out.warnings, where + ": \"tintcolor\" is not a #RRGGBB or #AARRGGBB colour; ignored");
        }
        tint.a *= std::clamp(layer["opacity"].as_float(1.0f), 0.0f, 1.0f);
        const bool visible = in.visible && layer["visible"].as_bool(true);
        const std::int32_t layer_order = order++;
        for (auto& [index, map] : maps) {
            map.cell_size = cell_size;
            map.tint = tint;
            map.layer = layer_order;
            map.visible = visible;
            map.revision = 0;
            TiledLayer l;
            l.name = maps.size() > 1 ? std::format("{} ({})", name, sources[index].info.name) : name;
            l.tileset = index;
            l.map = std::move(map);
            out.layers.push_back(std::move(l));
        }
        return {};
    }

    Status layers(const json::Value& list, const Inherited& in, int depth) {
        if (!list.is_array()) return bad("\"layers\" is not an array");
        if (depth > 64) return bad("group layers are nested more than 64 deep");
        for (const auto& layer : list.as_array()) {
            if (!layer.is_object()) return bad("a layer is not an object");
            const std::string type = layer["type"].as_string_or("");
            const std::string name = in.prefix + layer["name"].as_string_or("Layer");
            if (type == "tilelayer") {
                Inherited here = in;
                here.offset_x += layer["offsetx"].as_number(0);
                here.offset_y += layer["offsety"].as_number(0);
                if (auto st = tile_layer(layer, here, name); !st) return st;
            } else if (type == "group") {
                Inherited here = in;
                here.prefix = name + "/";
                here.visible = in.visible && layer["visible"].as_bool(true);
                here.tint.a *= std::clamp(layer["opacity"].as_float(1.0f), 0.0f, 1.0f);
                if (const json::Value* tc = layer.find("tintcolor"); tc && tc->is_string())
                    if (const auto c = parse_colour(tc->as_string()))
                        here.tint = {here.tint.r * c->r, here.tint.g * c->g, here.tint.b * c->b, here.tint.a * c->a};
                here.offset_x += layer["offsetx"].as_number(0);
                here.offset_y += layer["offsety"].as_number(0);
                if (auto st = layers(layer["layers"], here, depth + 1); !st) return st;
            } else if (type == "objectgroup") {
                warn(out.warnings, std::format("object layer \"{}\" was skipped (objects are not imported)", name));
            } else if (type == "imagelayer") {
                warn(out.warnings, std::format("image layer \"{}\" was skipped (image layers are not imported)", name));
            } else {
                return bad(std::format("layer \"{}\" has unknown type \"{}\"", name, type));
            }
        }
        return {};
    }
};

} // namespace

Result<TiledMap> import_tiled_map(const json::Value& map, const TiledImportOptions& options) {
    if (!map.is_object()) return bad("the document is not a JSON object");
    if (map["type"].is_string() && map["type"].as_string() != "map") return bad("the document is not a map (type is not \"map\")");
    const std::string orientation = map["orientation"].as_string_or("orthogonal");
    if (orientation != "orthogonal")
        return bad(std::format("{} maps are not supported; Gamut tilemaps are orthogonal", orientation));
    TiledMap out;
    const auto tw = whole(map["tilewidth"], 1u << 16), th = whole(map["tileheight"], 1u << 16);
    if (!tw || !th || *tw == 0 || *th == 0) return bad("tilewidth and tileheight must be positive whole numbers");
    out.tile_width = *tw;
    out.tile_height = *th;
    out.infinite = map["infinite"].as_bool(false);
    out.width = whole(map["width"], kMaxSide).value_or(0);
    out.height = whole(map["height"], kMaxSide).value_or(0);
    const float ppu = options.pixels_per_unit > 0 && std::isfinite(options.pixels_per_unit) ? options.pixels_per_unit
                                                                                            : static_cast<float>(*tw);

    std::vector<Source> sources;
    if (const json::Value* list = map.find("tilesets")) {
        if (!list->is_array()) return bad("\"tilesets\" is not an array");
        for (const auto& entry : list->as_array()) {
            if (!entry.is_object()) return bad("a tileset entry is not an object");
            Source s;
            const auto first = whole(entry["firstgid"], kGidMask);
            if (!first || *first == 0) return bad("a tileset has no valid firstgid");
            s.info.first_gid = *first;
            if (entry["source"].is_string()) {
                s.info.source = entry["source"].as_string();
                if (!options.load_tileset) return bad(std::format("external tileset \"{}\" cannot be read here", s.info.source));
                auto ext = options.load_tileset(s.info.source);
                if (!ext) return make_error(ext.error().code, std::format("tileset \"{}\": {}", s.info.source, ext.error().message));
                if (!ext->is_object()) return bad(std::format("tileset \"{}\" is not a JSON object", s.info.source));
                const std::string folder = std::filesystem::path(s.info.source).parent_path().generic_string();
                if (auto st = read_tileset(*ext, folder, s, out.warnings); !st) return st.error();
            } else if (auto st = read_tileset(entry, "", s, out.warnings); !st) {
                return st.error();
            }
            sources.push_back(std::move(s));
        }
    }
    std::sort(sources.begin(), sources.end(),
              [](const Source& a, const Source& b) { return a.info.first_gid < b.info.first_gid; });
    for (std::size_t i = 1; i < sources.size(); ++i)
        if (sources[i].info.first_gid == sources[i - 1].info.first_gid) return bad("two tilesets share a firstgid");

    Importer im{options, out, sources, {static_cast<float>(*tw) / ppu, static_cast<float>(*th) / ppu}};
    if (auto st = im.layers(map["layers"], {}, 0); !st) return st.error();

    // Keep only tilesets some layer uses, and renumber the layers' references.
    std::vector<std::size_t> remap(sources.size(), 0);
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (!sources[i].used) continue;
        remap[i] = out.tilesets.size();
        if (sources[i].info.tile_width != *tw || sources[i].info.tile_height != *th)
            warn(out.warnings, std::format("tileset \"{}\": its {}x{} tiles are stretched to the map's {}x{} cells",
                                           sources[i].info.name, sources[i].info.tile_width, sources[i].info.tile_height, *tw, *th));
        out.tilesets.push_back(std::move(sources[i].info));
    }
    for (auto& l : out.layers) l.tileset = remap[l.tileset];
    if (map.find("properties")) warn(out.warnings, "custom map properties are not imported");
    return out;
}

Result<TiledMap> load_tiled_map_file(const std::filesystem::path& path, TiledImportOptions options) {
    constexpr std::uint64_t kMaxFile = 256ull << 20;
    auto text = fs::read_text(path, kMaxFile);
    if (!text) return text.error();
    auto doc = json::parse(*text);
    if (!doc) return make_error(doc.error().code, std::format("{}: {}", path.generic_string(), doc.error().message));
    if (!options.load_tileset) {
        const std::filesystem::path folder = path.parent_path();
        options.load_tileset = [folder](std::string_view source) -> Result<json::Value> {
            auto t = fs::read_text(folder / std::filesystem::path(std::string(source)), kMaxFile);
            if (!t) return t.error();
            return json::parse(*t);
        };
    }
    return import_tiled_map(*doc, options);
}

} // namespace gamut::tilemap
