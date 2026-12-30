// SPDX-License-Identifier: Apache-2.0
// Packed sprite atlases (ADR-0496): importing the JSON that Aseprite and TexturePacker write, and
// a skyline rectangle packer for building atlases from loose images.
#include "gamut/animation/sprite.hpp"

#include <algorithm>
#include <optional>
#include <map>
#include <cctype>
#include <cmath>
#include <format>
#include <numeric>

namespace gamut::animation {

using json::Value;

namespace {

Error bad(std::string_view what) { return make_error(ErrorCode::ParseError, std::format("atlas import: {}", what)); }

bool whole(const Value& v, double lo, double hi, std::uint32_t& out) {
    if (!v.is_number()) return false;
    const double d = v.as_number();
    if (!(d >= lo && d <= hi) || d != std::floor(d)) return false;
    out = static_cast<std::uint32_t>(d);
    return true;
}

// "run_01.png" -> "run_01"; "hero 3.aseprite" -> "hero 3".
std::string stem_of(std::string_view name) {
    const auto slash = name.find_last_of("/\\");
    if (slash != std::string_view::npos) name.remove_prefix(slash + 1);
    const auto dot = name.find_last_of('.');
    if (dot != std::string_view::npos && dot > 0) name = name.substr(0, dot);
    return std::string(name);
}

// "run_01" -> "run"; "walk3" -> "walk"; "idle" -> "" (no trailing number).
std::string sequence_prefix(const std::string& stem) {
    std::size_t end = stem.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(stem[end - 1]))) --end;
    if (end == stem.size() || end == 0) return {};
    std::size_t cut = end;
    while (cut > 0 && (stem[cut - 1] == '_' || stem[cut - 1] == '-' || stem[cut - 1] == ' ' || stem[cut - 1] == '.')) --cut;
    return cut == 0 ? std::string() : stem.substr(0, cut);
}

struct RawFrame {
    std::string name;
    const Value* v{nullptr};
};

// Aseprite slices (ADR-1524), from "Export Sprite Sheet" with Slices ticked or --list-slices:
//   "meta": { "slices": [ { "name": "feet", "keys": [ { "frame": 0, "bounds": {x, y, w, h},
//             "center": {...}, "pivot": {x, y} } ] } ] }
// Bounds are canvas pixels (top-left origin, y down); pivot is relative to the bounds. A key holds
// from its frame until the next key. The first slice that has a pivot sets the pivot of every
// frame its keys cover; every slice also becomes a named frame of its region in the frame of its
// first key. The 9-slice centre is not used.
void import_slices(const Value& meta, SpriteSheet& s, const std::vector<std::pair<float, float>>& trim_offsets,
                   AtlasImportReport& rep) {
    const Value* slices = meta.find("slices");
    if (!slices || !slices->is_array()) return;
    const auto count = static_cast<std::uint32_t>(trim_offsets.size());
    struct Key {
        std::uint32_t frame{0}, x{0}, y{0}, w{1}, h{1};
        bool has_pivot{false};
        float px{0}, py{0};
    };
    std::string pivot_slice;
    std::vector<SpriteFrame> regions;
    for (const Value& sl : slices->as_array()) {
        const std::string name = sl["name"].as_string_or("");
        const Value* keys = sl.find("keys");
        if (name.empty() || !keys || !keys->is_array() || keys->size() == 0) {
            rep.warnings.push_back(std::format("slice '{}' has no name or keys and is skipped", name));
            continue;
        }
        std::vector<Key> ks;
        bool valid = true;
        for (const Value& k : keys->as_array()) {
            Key key;
            const Value& b = k["bounds"];
            if (!k.is_object() || !whole(k["frame"], 0, count - 1.0, key.frame) || !whole(b["x"], 0, kMaxAtlasSize, key.x) ||
                !whole(b["y"], 0, kMaxAtlasSize, key.y) || !whole(b["w"], 1, kMaxAtlasSize, key.w) || !whole(b["h"], 1, kMaxAtlasSize, key.h)) {
                valid = false;
                break;
            }
            if (const Value* pv = k.find("pivot"); pv && pv->is_object()) {
                const Value& x = (*pv)["x"];
                const Value& y = (*pv)["y"];
                if (!x.is_number() || !y.is_number() || !std::isfinite(x.as_number()) || !std::isfinite(y.as_number()) ||
                    std::fabs(x.as_number()) > kMaxAtlasSize || std::fabs(y.as_number()) > kMaxAtlasSize) {
                    valid = false;
                    break;
                }
                key.has_pivot = true;
                key.px = x.as_float();
                key.py = y.as_float();
            }
            ks.push_back(key);
        }
        if (!valid) {
            rep.warnings.push_back(std::format("slice '{}' has a key without a frame in 0..{} and whole-number bounds; it is skipped", name, count - 1));
            continue;
        }
        std::stable_sort(ks.begin(), ks.end(), [](const Key& a, const Key& b) { return a.frame < b.frame; });
        ++rep.slices;

        // Pivot: the key in effect on each frame, from the first slice that has one.
        const bool pivots = std::any_of(ks.begin(), ks.end(), [](const Key& k) { return k.has_pivot; });
        if (pivots && !pivot_slice.empty()) {
            rep.warnings.push_back(std::format("slice '{}' also has a pivot; frames use the pivot of slice '{}'", name, pivot_slice));
        } else if (pivots) {
            pivot_slice = name;
            std::size_t ki = 0;
            for (std::uint32_t i = ks.front().frame; i < count; ++i) {
                while (ki + 1 < ks.size() && ks[ki + 1].frame <= i) ++ki;
                const Key& k = ks[ki];
                if (!k.has_pivot) continue;
                SpriteFrame& fr = s.frames[i];
                const float cx = static_cast<float>(k.x) + k.px - trim_offsets[i].first;
                const float cy = static_cast<float>(k.y) + k.py - trim_offsets[i].second;
                fr.has_pivot = true;
                fr.pivot = {cx / static_cast<float>(fr.w), 1.0f - cy / static_cast<float>(fr.h)};
                ++rep.slice_pivots;
            }
        }

        // Region: the first key's bounds within its frame, as a named frame of the atlas.
        const Key& k = ks.front();
        const SpriteFrame& host = s.frames[k.frame];
        if (host.rotated) {
            rep.warnings.push_back(std::format("slice '{}' lies on a rotated frame; it gives no region", name));
            continue;
        }
        const auto [ox, oy] = trim_offsets[k.frame];
        const double x0 = std::max(0.0, static_cast<double>(k.x) - ox), y0 = std::max(0.0, static_cast<double>(k.y) - oy);
        const double x1 = std::min<double>(host.w, static_cast<double>(k.x) + k.w - ox);
        const double y1 = std::min<double>(host.h, static_cast<double>(k.y) + k.h - oy);
        if (!(x1 > x0 && y1 > y0)) {
            rep.warnings.push_back(std::format("slice '{}' covers no pixels of frame {}; it gives no region", name, k.frame));
            continue;
        }
        if (x1 - x0 < k.w || y1 - y0 < k.h)
            rep.warnings.push_back(std::format("slice '{}' is cut to the trimmed pixels of frame {}", name, k.frame));
        SpriteFrame region;
        region.x = host.x + static_cast<std::uint32_t>(x0);
        region.y = host.y + static_cast<std::uint32_t>(y0);
        region.w = static_cast<std::uint32_t>(x1 - x0);
        region.h = static_cast<std::uint32_t>(y1 - y0);
        if (k.has_pivot) {
            region.has_pivot = true;
            const float cx = static_cast<float>(k.x) + k.px - ox - static_cast<float>(x0);
            const float cy = static_cast<float>(k.y) + k.py - oy - static_cast<float>(y0);
            region.pivot = {cx / static_cast<float>(region.w), 1.0f - cy / static_cast<float>(region.h)};
        }
        region.name = name;
        regions.push_back(std::move(region));
    }
    // Region frames come after the animation frames, so clip indices are unchanged; names that
    // clash with a frame get a numeric suffix.
    for (SpriteFrame& r : regions) {
        if (s.frames.size() >= kMaxSpriteSheetFrames) {
            rep.warnings.push_back(std::format("more than {} frames; slice regions from '{}' on are skipped", kMaxSpriteSheetFrames, r.name));
            break;
        }
        if (s.find_frame(r.name)) {
            int n = 2;
            while (s.find_frame(std::format("{}_{}", r.name, n))) ++n;
            r.name = std::format("{}_{}", r.name, n);
        }
        s.frames.push_back(std::move(r));
        ++rep.slice_regions;
    }
}


// Aseprite "Split Layers" sheets (ADR-1539): every layer's frames are listed one after another
// and tags still count the sprite's own frames. Each listed frame is matched to a layer of
// meta.layers by the "(Layer) N" in its file name: Aseprite's default "hero (Body) 0.aseprite",
// or a custom format keeping "({layer}) {frame}". Position is not used: a merged sheet that only
// lists its layers looks the same.
struct SplitLayers {
    std::vector<std::string> names;                // meta.layers, bottom to top
    std::vector<std::uint32_t> layer, frame;       // per listed frame: its layer and sprite frame
};

std::optional<SplitLayers> split_layers(const Value& meta, const std::vector<std::string>& raw_names, std::vector<std::string>& warnings) {
    const Value* ls = meta.find("layers");
    if (!ls || !ls->is_array() || ls->size() < 2) return std::nullopt;
    SplitLayers out;
    for (const Value& l : ls->as_array()) {
        const std::string n = l["name"].as_string_or("");
        if (n.empty() || std::find(out.names.begin(), out.names.end(), n) != out.names.end()) return std::nullopt;
        out.names.push_back(n);
    }
    const std::size_t count = raw_names.size(), layers = out.names.size();
    out.layer.assign(count, 0);
    out.frame.assign(count, 0);
    std::size_t named = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::string& raw = raw_names[i];
        std::size_t best = layers, best_at = std::string::npos, best_len = 0;
        for (std::size_t l = 0; l < layers; ++l) {
            const std::string tag = "(" + out.names[l] + ")";
            const std::size_t at = raw.rfind(tag);
            if (at != std::string::npos && tag.size() > best_len) {
                best = l;
                best_at = at;
                best_len = tag.size();
            }
        }
        if (best == layers) continue;
        std::size_t d = best_at + best_len;
        while (d < raw.size() && raw[d] == ' ') ++d;
        std::uint32_t n = 0;
        std::size_t digits = 0;
        for (; d < raw.size() && std::isdigit(static_cast<unsigned char>(raw[d])) && digits < 9; ++d, ++digits)
            n = n * 10 + static_cast<std::uint32_t>(raw[d] - '0');
        if (digits == 0) continue;
        out.layer[i] = static_cast<std::uint32_t>(best);
        out.frame[i] = n;
        ++named;
    }
    if (named == count) return out;
    // A merged sheet that only lists its layers (--list-layers) names none; say nothing then.
    if (named > 0)
        warnings.push_back(std::format("{} of {} frames name no layer of meta.layers; layers are not split", count - named, count));
    return std::nullopt;
}

} // namespace

Result<SpriteSheet> import_atlas_json(const Value& doc, const Uuid& texture, const AtlasImportOptions& options,
                                      AtlasImportReport* report) {
    AtlasImportReport rep;
    if (!doc.is_object()) return bad("not a JSON object");
    const Value& meta = doc["meta"];
    if (!meta.is_object()) return bad("missing 'meta' (export JSON from Aseprite or TexturePacker)");
    const std::string app = meta["app"].as_string_or("");
    rep.source = app.find("aseprite") != std::string::npos ? "aseprite" : "texturepacker";
    rep.image = meta["image"].as_string_or("");
    SpriteSheet s;
    s.texture = texture;
    if (!whole(meta["size"]["w"], 1, kMaxAtlasSize, s.width) || !whole(meta["size"]["h"], 1, kMaxAtlasSize, s.height))
        return bad(std::format("'meta.size' must hold w and h in 1..{}", kMaxAtlasSize));
    const Value* fs = doc.find("frames");
    if (!fs || !(fs->is_array() || fs->is_object()) || fs->size() == 0) return bad("'frames' must be a non-empty array or object");
    if (fs->size() > kMaxSpriteSheetFrames) return bad(std::format("more than {} frames", kMaxSpriteSheetFrames));
    std::vector<RawFrame> raw;
    if (fs->is_array()) {
        for (const Value& f : fs->as_array()) raw.push_back({f["filename"].as_string_or(""), &f});
    } else {
        for (const auto& [name, f] : fs->as_object()) raw.push_back({name, &f});
    }
    std::vector<float> durations;
    std::vector<std::pair<float, float>> trim_offsets; // per frame: where its rectangle starts in the canvas
    float tallest_source = 0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const Value& f = *raw[i].v;
        if (!f.is_object()) return bad(std::format("frame {} must be an object", i));
        SpriteFrame fr;
        // TexturePacker writes a rotated frame's upright size; it lies a quarter turn clockwise in
        // the image, covering h x w pixels (ADR-1523).
        fr.rotated = f["rotated"].is_bool() && f["rotated"].as_bool();
        const Value& r = f["frame"];
        if (!whole(r["x"], 0, kMaxAtlasSize - 1, fr.x) || !whole(r["y"], 0, kMaxAtlasSize - 1, fr.y) ||
            !whole(r["w"], 1, kMaxAtlasSize, fr.w) || !whole(r["h"], 1, kMaxAtlasSize, fr.h))
            return bad(std::format("frame {} needs a 'frame' rectangle with whole-number x, y, w, h", i));
        const std::uint32_t fw = fr.rotated ? fr.h : fr.w, fh = fr.rotated ? fr.w : fr.h;
        if (static_cast<std::uint64_t>(fr.x) + fw > s.width || static_cast<std::uint64_t>(fr.y) + fh > s.height)
            return bad(std::format("frame '{}'{} is outside the {}x{} image", raw[i].name, fr.rotated ? " (rotated)" : "", s.width, s.height));
        // Unique names: duplicates (or empty names) get a numeric suffix.
        std::string name = stem_of(raw[i].name);
        if (name.empty()) name = std::format("frame_{}", i);
        if (s.find_frame(name)) {
            int k = 2;
            while (s.find_frame(std::format("{}_{}", name, k))) ++k;
            name = std::format("{}_{}", name, k);
        }
        fr.name = std::move(name);
        // Source size and offset for trimmed frames; pivot (TexturePacker) is y-down in the source.
        float sw = static_cast<float>(fr.w), sh = static_cast<float>(fr.h), ox = 0, oy = 0;
        const bool trimmed = f["trimmed"].is_bool() && f["trimmed"].as_bool();
        if (trimmed) {
            std::uint32_t a = 0, b = 0, c = 0, d = 0;
            if (!whole(f["sourceSize"]["w"], 1, kMaxAtlasSize, a) || !whole(f["sourceSize"]["h"], 1, kMaxAtlasSize, b) ||
                !whole(f["spriteSourceSize"]["x"], 0, kMaxAtlasSize, c) || !whole(f["spriteSourceSize"]["y"], 0, kMaxAtlasSize, d))
                return bad(std::format("trimmed frame '{}' needs sourceSize and spriteSourceSize", fr.name));
            sw = static_cast<float>(a);
            sh = static_cast<float>(b);
            ox = static_cast<float>(c);
            oy = static_cast<float>(d);
            ++rep.trimmed;
        }
        tallest_source = std::max(tallest_source, sh);
        float px = 0.5f, py = 0.5f;
        bool explicit_pivot = false;
        if (const Value* pv = f.find("pivot"); pv && pv->is_object() && pv->find("x") && pv->find("y")) {
            px = pv->find("x")->as_float(0.5f);
            py = pv->find("y")->as_float(0.5f);
            explicit_pivot = std::fabs(px - 0.5f) > 1e-4f || std::fabs(py - 0.5f) > 1e-4f;
        }
        if (trimmed || explicit_pivot) {
            fr.has_pivot = true;
            fr.pivot = {(px * sw - ox) / static_cast<float>(fr.w), 1.0f - (py * sh - oy) / static_cast<float>(fr.h)};
        }
        durations.push_back(f["duration"].is_number() ? f["duration"].as_float(0) : 0.0f);
        trim_offsets.emplace_back(ox, oy);
        s.frames.push_back(std::move(fr));
    }
    s.pixels_per_unit = options.pixels_per_unit > 0 ? options.pixels_per_unit : (rep.trimmed > 0 ? std::max(tallest_source, 1.0f) : 0.0f);

    const auto fps_of = [&](const std::vector<std::uint32_t>& frames, const std::string& clip) {
        double sum = 0;
        float lo = 1e30f, hi = 0;
        for (const std::uint32_t f : frames) {
            sum += durations[f];
            lo = std::min(lo, durations[f]);
            hi = std::max(hi, durations[f]);
        }
        if (!(lo > 0)) return options.default_fps > 0 ? options.default_fps : 10.0f;
        if (hi - lo > 1.0f)
            rep.warnings.push_back(std::format("clip '{}' has frame durations from {} to {} ms; it plays at their mean rate", clip, lo, hi));
        return std::clamp(static_cast<float>(1000.0 * static_cast<double>(frames.size()) / sum), 0.01f, 1000.0f);
    };
    const auto add_clip = [&](std::string name, std::vector<std::uint32_t> frames, bool loop) {
        if (frames.empty()) return;
        if (s.find(name)) {
            rep.warnings.push_back(std::format("clip '{}' appears twice; the second copy is skipped", name));
            return;
        }
        SpriteClip c;
        c.fps = fps_of(frames, name);
        c.name = std::move(name);
        c.frames = std::move(frames);
        c.loop = loop;
        s.clips.push_back(std::move(c));
    };

    const auto count = static_cast<std::uint32_t>(s.frames.size());
    std::optional<SplitLayers> split;
    if (rep.source == "aseprite") {
        std::vector<std::string> raw_names;
        raw_names.reserve(raw.size());
        for (const RawFrame& r : raw) raw_names.push_back(r.name);
        split = split_layers(meta, raw_names, rep.warnings);
    }
    // ADR-1539: on a split-layer sheet a sprite frame range picks that layer's listed frames.
    std::uint32_t sprite_frames = count;
    std::vector<std::map<std::uint32_t, std::uint32_t>> by_layer; // per layer: sprite frame -> listed frame
    if (split) {
        rep.layers = static_cast<std::uint32_t>(split->names.size());
        by_layer.resize(split->names.size());
        sprite_frames = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            by_layer[split->layer[i]].emplace(split->frame[i], i);
            sprite_frames = std::max(sprite_frames, split->frame[i] + 1);
        }
    }
    // The listed frames a sprite frame range covers: itself, or one list per layer.
    const auto ranges = [&](std::uint32_t from, std::uint32_t to, const std::string& name) {
        std::vector<std::pair<std::string, std::vector<std::uint32_t>>> out;
        if (!split) {
            std::vector<std::uint32_t> frames;
            for (std::uint32_t i = from; i <= to; ++i) frames.push_back(i);
            out.emplace_back(name, std::move(frames));
            return out;
        }
        for (std::size_t l = 0; l < split->names.size(); ++l) {
            std::vector<std::uint32_t> frames;
            for (std::uint32_t i = from; i <= to; ++i)
                if (const auto it = by_layer[l].find(i); it != by_layer[l].end()) frames.push_back(it->second);
            if (frames.empty()) continue; // an empty layer there ("Ignore empty")
            if (frames.size() != to - from + 1)
                rep.warnings.push_back(std::format("layer '{}' has no image on {} of the frames of '{}'; its clip is shorter",
                                                   split->names[l], to - from + 1 - frames.size(), name.empty() ? "default" : name));
            out.emplace_back(name.empty() ? split->names[l] : split->names[l] + "/" + name, std::move(frames));
        }
        return out;
    };
    if (const Value* tags = meta.find("frameTags"); tags && tags->is_array() && tags->size() > 0) {
        for (const Value& t : tags->as_array()) {
            const std::string name = t["name"].as_string_or("");
            std::uint32_t from = 0, to = 0;
            if (name.empty() || !whole(t["from"], 0, sprite_frames - 1.0, from) || !whole(t["to"], 0, sprite_frames - 1.0, to) || to < from) {
                rep.warnings.push_back(std::format("tag '{}' has no valid frame range and is skipped", name));
                continue;
            }
            const std::string dir = t["direction"].as_string_or("forward");
            for (auto& [clip_name, listed] : ranges(from, to, name)) {
                std::vector<std::uint32_t> frames = std::move(listed);
                if (dir == "reverse") {
                    std::reverse(frames.begin(), frames.end());
                } else if (dir == "pingpong" || dir == "pingpong_reverse") {
                    if (dir == "pingpong_reverse") std::reverse(frames.begin(), frames.end());
                    // There and back without repeating the ends: 0 1 2 3 2 1.
                    for (std::size_t i = frames.size() - 1; i-- > 1;) frames.push_back(frames[i]);
                } else if (dir != "forward") {
                    rep.warnings.push_back(std::format("tag '{}': unknown direction '{}', playing forward", name, dir));
                }
                // Aseprite "repeat": a finite count means the clip does not loop forever.
                const std::string repeat = t["repeat"].is_string() ? t["repeat"].as_string() : std::string();
                add_clip(clip_name, std::move(frames), repeat.empty() || repeat == "0");
            }
        }
    } else if (split) {
        // No tags: one looping clip per layer over its frames, named after the layer.
        for (auto& [clip_name, frames] : ranges(0, sprite_frames - 1, std::string())) add_clip(clip_name, std::move(frames), true);
    } else {
        // No tags: numbered frame names ("run_01", "run_02") become clips; otherwise one clip.
        std::vector<std::pair<std::string, std::vector<std::uint32_t>>> groups;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::string prefix = sequence_prefix(s.frames[i].name);
            if (prefix.empty()) continue;
            auto it = std::find_if(groups.begin(), groups.end(), [&](const auto& g) { return g.first == prefix; });
            if (it == groups.end()) groups.push_back({prefix, {i}});
            else it->second.push_back(i);
        }
        std::erase_if(groups, [](const auto& g) { return g.second.size() < 2; });
        if (groups.empty()) {
            std::vector<std::uint32_t> all(count);
            std::iota(all.begin(), all.end(), 0u);
            add_clip("default", std::move(all), true);
        } else {
            for (auto& [name, frames] : groups) add_clip(name, std::move(frames), true);
        }
    }
    if (s.clips.empty()) {
        std::vector<std::uint32_t> all(count);
        std::iota(all.begin(), all.end(), 0u);
        add_clip("default", std::move(all), true);
    }
    import_slices(meta, s, trim_offsets, rep);
    if (report) *report = std::move(rep);
    return s;
}

namespace {

struct SkyNode {
    std::uint32_t x, y, w;
};

// Skyline bottom-left placement into a bin of w x h. False when a rect does not fit.
bool skyline_pack(std::span<const std::pair<std::uint32_t, std::uint32_t>> sizes, std::span<const std::size_t> order,
                  std::uint32_t bin_w, std::uint32_t bin_h, std::vector<PackedRect>& out) {
    std::vector<SkyNode> sky{{0, 0, bin_w}};
    for (const std::size_t idx : order) {
        const std::uint32_t w = sizes[idx].first, h = sizes[idx].second;
        std::size_t best = sky.size();
        std::uint32_t best_y = UINT32_MAX, best_waste_x = UINT32_MAX;
        for (std::size_t i = 0; i < sky.size(); ++i) {
            const std::uint32_t x = sky[i].x;
            if (x + w > bin_w) break;
            // Highest skyline under [x, x + w).
            std::uint32_t y = 0, covered = 0;
            for (std::size_t j = i; j < sky.size() && covered < w; ++j) {
                y = std::max(y, sky[j].y);
                covered = sky[j].x + sky[j].w - x;
            }
            if (covered < w || y + h > bin_h) continue;
            if (y < best_y || (y == best_y && x < best_waste_x)) {
                best = i;
                best_y = y;
                best_waste_x = x;
            }
        }
        if (best == sky.size()) return false;
        const std::uint32_t x = sky[best].x;
        out[idx] = {x, best_y};
        // Replace the covered span with the new top edge.
        const SkyNode top{x, best_y + h, w};
        std::size_t j = best;
        while (j < sky.size() && sky[j].x + sky[j].w <= x + w) ++j;
        std::vector<SkyNode> next(sky.begin(), sky.begin() + static_cast<std::ptrdiff_t>(best));
        next.push_back(top);
        if (j < sky.size()) {
            SkyNode rest = sky[j];
            if (rest.x < x + w) {
                rest.w -= x + w - rest.x;
                rest.x = x + w;
            }
            next.push_back(rest);
            next.insert(next.end(), sky.begin() + static_cast<std::ptrdiff_t>(j + 1), sky.end());
        }
        // Merge neighbours at the same height.
        sky.clear();
        for (const SkyNode& n : next) {
            if (!sky.empty() && sky.back().y == n.y) sky.back().w += n.w;
            else sky.push_back(n);
        }
    }
    return true;
}

} // namespace

Result<PackResult> pack_rectangles(std::span<const std::pair<std::uint32_t, std::uint32_t>> sizes, std::uint32_t padding,
                                   std::uint32_t max_size) {
    max_size = std::clamp<std::uint32_t>(max_size, 1, kMaxAtlasSize);
    if (sizes.empty()) return make_error(ErrorCode::InvalidArgument, "pack: no rectangles");
    if (sizes.size() > kMaxSpriteSheetFrames) return make_error(ErrorCode::LimitExceeded, std::format("pack: more than {} rectangles", kMaxSpriteSheetFrames));
    std::vector<std::pair<std::uint32_t, std::uint32_t>> padded;
    padded.reserve(sizes.size());
    std::uint64_t area = 0;
    std::uint32_t widest = 0, tallest = 0;
    for (const auto& [w, h] : sizes) {
        if (w == 0 || h == 0) return make_error(ErrorCode::InvalidArgument, "pack: rectangles need a positive size");
        const std::uint64_t pw = static_cast<std::uint64_t>(w) + padding, ph = static_cast<std::uint64_t>(h) + padding;
        if (pw + padding > max_size || ph + padding > max_size)
            return make_error(ErrorCode::LimitExceeded, std::format("pack: a {}x{} image does not fit a {} pixel atlas", w, h, max_size));
        padded.emplace_back(static_cast<std::uint32_t>(pw), static_cast<std::uint32_t>(ph));
        area += pw * ph;
        widest = std::max(widest, static_cast<std::uint32_t>(pw));
        tallest = std::max(tallest, static_cast<std::uint32_t>(ph));
    }
    // Tallest first, then widest: the usual order for skyline packing.
    std::vector<std::size_t> order(sizes.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return padded[a].second != padded[b].second ? padded[a].second > padded[b].second : padded[a].first > padded[b].first;
    });
    // Candidate power-of-two bins by area, squarer first.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> bins;
    for (std::uint32_t w = 1; w <= max_size; w *= 2)
        for (std::uint32_t h = 1; h <= max_size; h *= 2)
            if (static_cast<std::uint64_t>(w) * h >= area && w >= widest + padding && h >= tallest + padding) bins.emplace_back(w, h);
    std::sort(bins.begin(), bins.end(), [](const auto& a, const auto& b) {
        const std::uint64_t aa = static_cast<std::uint64_t>(a.first) * a.second, bb = static_cast<std::uint64_t>(b.first) * b.second;
        if (aa != bb) return aa < bb;
        const auto da = a.first > a.second ? a.first - a.second : a.second - a.first;
        const auto db = b.first > b.second ? b.first - b.second : b.second - b.first;
        return da != db ? da < db : a.first > b.first;
    });
    PackResult res;
    res.positions.resize(sizes.size());
    for (const auto& [w, h] : bins) {
        // The border padding sits on the left/top; each rect carries its own right/bottom padding.
        if (!skyline_pack(padded, order, w - padding, h - padding, res.positions)) continue;
        for (auto& p : res.positions) {
            p.x += padding;
            p.y += padding;
        }
        res.width = w;
        res.height = h;
        return res;
    }
    return make_error(ErrorCode::LimitExceeded, std::format("pack: {} images do not fit a {}x{} atlas", sizes.size(), max_size, max_size));
}

} // namespace gamut::animation
