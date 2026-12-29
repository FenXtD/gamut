// SPDX-License-Identifier: Apache-2.0
// Packed sprite atlases (ADR-0496): importing the JSON that Aseprite and TexturePacker write, and
// a skyline rectangle packer for building atlases from loose images.
#include "gamut/animation/sprite.hpp"

#include <algorithm>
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
    if (const Value* tags = meta.find("frameTags"); tags && tags->is_array() && tags->size() > 0) {
        for (const Value& t : tags->as_array()) {
            const std::string name = t["name"].as_string_or("");
            std::uint32_t from = 0, to = 0;
            if (name.empty() || !whole(t["from"], 0, count - 1.0, from) || !whole(t["to"], 0, count - 1.0, to) || to < from) {
                rep.warnings.push_back(std::format("tag '{}' has no valid frame range and is skipped", name));
                continue;
            }
            const std::string dir = t["direction"].as_string_or("forward");
            std::vector<std::uint32_t> frames;
            for (std::uint32_t i = from; i <= to; ++i) frames.push_back(i);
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
            add_clip(name, std::move(frames), repeat.empty() || repeat == "0");
        }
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
