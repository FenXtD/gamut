// SPDX-License-Identifier: Apache-2.0
#include "gamut/animation/sprite.hpp"
#include "gamut/animation/animation.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/log.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace gamut::animation {

using json::Value;
using scene::Entity;
using scene::Scene;

namespace {

Error bad(std::string_view what) { return make_error(ErrorCode::ParseError, std::format("sprite sheet: {}", what)); }

bool read_count(const Value& v, std::uint32_t& out) {
    if (!v.is_number()) return false;
    const double d = v.as_number();
    if (d < 1 || d > kMaxSpriteSheetFrames || d != std::floor(d)) return false;
    out = static_cast<std::uint32_t>(d);
    return true;
}

bool read_frame(const Value& v, std::uint32_t frames, std::uint32_t& out) {
    if (!v.is_number()) return false;
    const double d = v.as_number();
    if (d < 0 || d >= frames || d != std::floor(d)) return false;
    out = static_cast<std::uint32_t>(d);
    return true;
}

bool read_size(const Value& v, std::uint32_t& out) {
    if (!v.is_number()) return false;
    const double d = v.as_number();
    if (d < 1 || d > kMaxAtlasSize || d != std::floor(d)) return false;
    out = static_cast<std::uint32_t>(d);
    return true;
}

bool read_coord(const Value& v, std::uint32_t& out) {
    if (!v.is_number()) return false;
    const double d = v.as_number();
    if (d < 0 || d >= kMaxAtlasSize || d != std::floor(d)) return false;
    out = static_cast<std::uint32_t>(d);
    return true;
}

} // namespace

math::Vec4 SpriteSheet::frame_uv(std::uint32_t frame) const noexcept {
    if (packed()) {
        const SpriteFrame& f = frames[std::min<std::size_t>(frame, frames.size() - 1)];
        const float iw = 1.0f / static_cast<float>(std::max(width, 1u)), ih = 1.0f / static_cast<float>(std::max(height, 1u));
        const std::uint32_t fw = f.rotated ? f.h : f.w, fh = f.rotated ? f.w : f.h; // texture footprint
        return {static_cast<float>(f.x) * iw, static_cast<float>(f.y) * ih, static_cast<float>(f.x + fw) * iw,
                static_cast<float>(f.y + fh) * ih};
    }
    const std::uint32_t cols = std::max(columns, 1u), rws = std::max(rows, 1u);
    frame = std::min(frame, cols * rws - 1);
    const float c = static_cast<float>(frame % cols), r = static_cast<float>(frame / cols);
    const float w = 1.0f / static_cast<float>(cols), h = 1.0f / static_cast<float>(rws);
    return {c * w, r * h, (c + 1) * w, (r + 1) * h};
}

bool SpriteSheet::frame_rotated(std::uint32_t frame) const noexcept {
    return packed() && frames[std::min<std::size_t>(frame, frames.size() - 1)].rotated;
}

std::optional<math::Vec2> SpriteSheet::frame_size(std::uint32_t frame) const noexcept {
    if (!packed() || !(pixels_per_unit > 0)) return std::nullopt;
    const SpriteFrame& f = frames[std::min<std::size_t>(frame, frames.size() - 1)];
    return math::Vec2{static_cast<float>(f.w) / pixels_per_unit, static_cast<float>(f.h) / pixels_per_unit};
}

std::optional<math::Vec2> SpriteSheet::frame_pivot(std::uint32_t frame) const noexcept {
    if (!packed()) return std::nullopt;
    const SpriteFrame& f = frames[std::min<std::size_t>(frame, frames.size() - 1)];
    if (!f.has_pivot) return std::nullopt;
    return f.pivot;
}

bool SpriteSheet::repackable() const noexcept {
    return packed() && pack.present && std::all_of(frames.begin(), frames.end(), [](const SpriteFrame& f) { return !f.source.is_nil(); });
}

std::optional<std::uint32_t> SpriteSheet::find_frame(std::string_view name) const noexcept {
    if (name.empty()) return std::nullopt;
    for (std::size_t i = 0; i < frames.size(); ++i)
        if (frames[i].name == name) return static_cast<std::uint32_t>(i);
    return std::nullopt;
}

void apply_sprite_frame(const SpriteSheet& sheet, std::uint32_t frame, scene::SpriteComponent& sprite) noexcept {
    sprite.uv = sheet.frame_uv(frame);
    sprite.uv_rotated = sheet.frame_rotated(frame);
    if (const auto size = sheet.frame_size(frame)) sprite.size = *size;
    if (const auto pivot = sheet.frame_pivot(frame)) sprite.pivot = *pivot;
}

const SpriteClip* SpriteSheet::find(std::string_view clip) const noexcept {
    for (const auto& c : clips)
        if (c.name == clip) return &c;
    return nullptr;
}

Result<SpriteSheet> parse_sprite_sheet(const Value& doc) {
    if (!doc.is_object() || doc["format"].as_string_or("") != "gamut.spritesheet") return bad("not a gamut.spritesheet document");
    const std::int64_t version = doc["version"].as_int(0);
    if (version < 1 || version > kSpriteSheetVersion)
        return make_error(ErrorCode::VersionMismatch, std::format("sprite sheet: unsupported version {}", version));
    SpriteSheet s;
    if (const Value* t = doc.find("texture"); t && !t->is_null()) {
        if (!t->is_string() || !Uuid::parse(t->as_string(), s.texture)) return bad("'texture' must be a UUID string");
    }
    const Value* rects = doc.find("frames");
    if (rects && !rects->is_null()) {
        if (version < 2) return bad("'frames' needs version 2");
        if (!rects->is_array() || rects->size() == 0) return bad("'frames' must be a non-empty array");
        if (rects->size() > kMaxSpriteSheetFrames) return bad(std::format("more than {} frames", kMaxSpriteSheetFrames));
        if (!read_size(doc["width"], s.width) || !read_size(doc["height"], s.height))
            return bad(std::format("a packed sheet needs 'width' and 'height' in 1..{}", kMaxAtlasSize));
        if (const Value* ppu = doc.find("pixels_per_unit"); ppu && !ppu->is_null()) {
            if (!ppu->is_number() || ppu->as_number() < 0 || ppu->as_number() > 100000) return bad("'pixels_per_unit' must be in [0, 100000]");
            s.pixels_per_unit = ppu->as_float();
        }
        if (const Value* pk = doc.find("pack"); pk && !pk->is_null()) {
            if (!pk->is_object()) return bad("'pack' must be an object");
            SpritePackSettings& ps = s.pack;
            ps.present = true;
            const double pad = (*pk)["padding"].as_number(2), size = (*pk)["max_size"].as_number(4096), fps = (*pk)["fps"].as_number(10);
            if (!(pad >= 0 && pad <= 64)) return bad("'pack.padding' must be in [0, 64]");
            if (!(size >= 1 && size <= kMaxAtlasSize)) return bad(std::format("'pack.max_size' must be in [1, {}]", kMaxAtlasSize));
            if (!(fps > 0 && fps <= 1000)) return bad("'pack.fps' must be in (0, 1000]");
            ps.padding = static_cast<std::uint32_t>(pad);
            ps.max_size = static_cast<std::uint32_t>(size);
            ps.fps = static_cast<float>(fps);
            ps.extrude = (*pk)["extrude"].as_bool(true);
        }
        for (std::size_t i = 0; i < rects->size(); ++i) {
            const Value& f = (*rects)[i];
            if (!f.is_object()) return bad(std::format("frame {} must be an object", i));
            SpriteFrame fr;
            if (const Value* n = f.find("name"); n && !n->is_null()) {
                if (!n->is_string()) return bad(std::format("frame {}: 'name' must be a string", i));
                fr.name = n->as_string();
                if (!fr.name.empty() && s.find_frame(fr.name)) return bad(std::format("frame name '{}' is used twice", fr.name));
            }
            std::uint32_t x = 0, y = 0;
            if (!read_coord(f["x"], x) || !read_coord(f["y"], y) || !read_size(f["w"], fr.w) || !read_size(f["h"], fr.h))
                return bad(std::format("frame {} needs whole-number 'x', 'y', 'w' and 'h'", i));
            fr.x = x;
            fr.y = y;
            if (const Value* rot = f.find("rotated"); rot && !rot->is_null()) {
                if (version < 3) return bad(std::format("frame {}: 'rotated' needs version 3", i));
                if (!rot->is_bool()) return bad(std::format("frame {}: 'rotated' must be true or false", i));
                fr.rotated = rot->as_bool();
            }
            const std::uint32_t fw = fr.rotated ? fr.h : fr.w, fh = fr.rotated ? fr.w : fr.h; // texture footprint
            if (static_cast<std::uint64_t>(fr.x) + fw > s.width || static_cast<std::uint64_t>(fr.y) + fh > s.height)
                return bad(std::format("frame {} ({},{} {}x{}{}) is outside the {}x{} texture", i, fr.x, fr.y, fr.w, fr.h,
                                       fr.rotated ? ", rotated" : "", s.width, s.height));
            if (const Value* pv = f.find("pivot"); pv && !pv->is_null()) {
                if (!pv->is_array() || pv->size() != 2 || !(*pv)[0].is_number() || !(*pv)[1].is_number() ||
                    !std::isfinite((*pv)[0].as_float()) || !std::isfinite((*pv)[1].as_float())) // as floats (ADR-1318)
                    return bad(std::format("frame {}: 'pivot' must be [x, y]", i));
                fr.has_pivot = true;
                fr.pivot = {(*pv)[0].as_float(), (*pv)[1].as_float()};
            }
            if (const Value* src = f.find("source"); src && !src->is_null()) {
                if (!src->is_string() || !Uuid::parse(src->as_string(), fr.source)) return bad(std::format("frame {}: 'source' must be a UUID string", i));
            }
            s.frames.push_back(std::move(fr));
        }
    } else {
        if (!read_count(doc["columns"], s.columns)) return bad("'columns' must be a whole number from 1");
        if (!read_count(doc["rows"], s.rows)) return bad("'rows' must be a whole number from 1");
        if (static_cast<std::uint64_t>(s.columns) * s.rows > kMaxSpriteSheetFrames)
            return bad(std::format("grid {}x{} has more than {} frames", s.columns, s.rows, kMaxSpriteSheetFrames));
    }
    const std::uint32_t frames = s.frame_count();
    // Clip frames: an index, or (packed sheets) a frame name.
    const auto clip_frame = [&](const Value& f, std::uint32_t& out) {
        if (f.is_string()) {
            const auto idx = s.find_frame(f.as_string());
            if (!idx) return false;
            out = *idx;
            return true;
        }
        return read_frame(f, frames, out);
    };
    if (const Value* clips = doc.find("clips"); clips && !clips->is_null()) {
        if (!clips->is_object()) return bad("'clips' must be an object");
        for (const auto& [name, c] : clips->as_object()) {
            if (name.empty()) return bad("clip names must not be empty");
            if (!c.is_object()) return bad(std::format("clip '{}' must be an object", name));
            SpriteClip clip;
            clip.name = name;
            if (const Value* list = c.find("frames"); list) {
                if (!list->is_array() || list->size() == 0) return bad(std::format("clip '{}': 'frames' must be a non-empty array", name));
                for (const Value& f : list->as_array()) {
                    std::uint32_t idx = 0;
                    if (!clip_frame(f, idx))
                        return bad(std::format("clip '{}': frame {} is not in 0..{} or a frame name", name, json::stringify(f, false), frames - 1));
                    clip.frames.push_back(idx);
                }
            } else {
                std::uint32_t from = 0, to = 0;
                if (!clip_frame(c["from"], from) || !clip_frame(c["to"], to))
                    return bad(std::format("clip '{}' needs 'frames' or 'from'/'to' in 0..{}", name, frames - 1));
                if (from <= to)
                    for (std::uint32_t i = from; i <= to; ++i) clip.frames.push_back(i);
                else
                    for (std::uint32_t i = from + 1; i-- > to;) clip.frames.push_back(i);
            }
            if (const Value* fps = c.find("fps"); fps) {
                if (!fps->is_number() || !(fps->as_number() > 0) || fps->as_number() > 1000)
                    return bad(std::format("clip '{}': 'fps' must be in (0, 1000]", name));
                clip.fps = fps->as_float();
            }
            if (const Value* loop = c.find("loop"); loop) {
                if (!loop->is_bool()) return bad(std::format("clip '{}': 'loop' must be true or false", name));
                clip.loop = loop->as_bool();
            }
            if (s.find(name)) return bad(std::format("clip '{}' is defined twice", name));
            s.clips.push_back(std::move(clip));
        }
    }
    return s;
}

Value to_json(const SpriteSheet& s) {
    Value v = Value::object();
    v.set("format", "gamut.spritesheet");
    // Grid sheets stay version 1 and sheets without rotated frames version 2, so older builds
    // keep reading them (ADR-1523).
    const bool any_rotated = std::any_of(s.frames.begin(), s.frames.end(), [](const SpriteFrame& f) { return f.rotated; });
    v.set("version", !s.packed() ? std::int64_t{1} : any_rotated ? kSpriteSheetVersion : std::int64_t{2});
    v.set("texture", s.texture.is_nil() ? Value{} : Value(s.texture.to_string()));
    if (s.packed()) {
        v.set("width", s.width);
        v.set("height", s.height);
        if (s.pixels_per_unit > 0) v.set("pixels_per_unit", s.pixels_per_unit);
        Value list = Value::array();
        for (const SpriteFrame& f : s.frames) {
            Value fv = Value::object();
            if (!f.name.empty()) fv.set("name", f.name);
            fv.set("x", f.x);
            fv.set("y", f.y);
            fv.set("w", f.w);
            fv.set("h", f.h);
            if (f.rotated) fv.set("rotated", true);
            if (f.has_pivot) {
                Value pv = Value::array();
                pv.push(f.pivot.x);
                pv.push(f.pivot.y);
                fv.set("pivot", std::move(pv));
            }
            if (!f.source.is_nil()) fv.set("source", f.source.to_string());
            list.push(std::move(fv));
        }
        v.set("frames", std::move(list));
        if (s.pack.present) {
            Value pk = Value::object();
            pk.set("padding", s.pack.padding);
            pk.set("max_size", s.pack.max_size);
            pk.set("extrude", s.pack.extrude);
            pk.set("fps", s.pack.fps);
            v.set("pack", std::move(pk));
        }
    } else {
        v.set("columns", s.columns);
        v.set("rows", s.rows);
    }
    Value clips = Value::object();
    for (const auto& c : s.clips) {
        Value cv = Value::object();
        // Contiguous ascending runs are written as ranges, everything else as a frame list.
        bool range = c.frames.size() > 1;
        for (std::size_t i = 1; i < c.frames.size() && range; ++i) range = c.frames[i] == c.frames[i - 1] + 1;
        if (range) {
            cv.set("from", c.frames.front());
            cv.set("to", c.frames.back());
        } else {
            Value list = Value::array();
            for (const std::uint32_t f : c.frames) list.push(f);
            cv.set("frames", std::move(list));
        }
        cv.set("fps", c.fps);
        cv.set("loop", c.loop);
        clips.set(c.name, std::move(cv));
    }
    v.set("clips", std::move(clips));
    return v;
}

Result<SpriteSheet> load_sprite_sheet_file(const std::filesystem::path& path) {
    auto text = fs::read_text(path);
    if (!text) return std::move(text).error();
    auto doc = json::parse(*text);
    if (!doc) return make_error(ErrorCode::ParseError, std::format("{}: {}", path.filename().string(), doc.error().message));
    auto sheet = parse_sprite_sheet(*doc);
    if (!sheet) return make_error(sheet.error().code, std::format("{}: {}", path.filename().string(), sheet.error().message));
    return sheet;
}

Status save_sprite_sheet_file(const std::filesystem::path& path, const SpriteSheet& sheet) {
    return fs::write_text_atomic(path, json::stringify(to_json(sheet), true) + "\n");
}

std::uint32_t clip_frame_at(const SpriteClip& clip, float time) noexcept {
    const auto n = static_cast<std::int64_t>(clip.frames.size());
    if (n <= 1 || !(clip.fps > 0) || !std::isfinite(clip.fps) || !std::isfinite(time)) return 0;
    // In double and wrapped or clamped before the cast: time * fps can exceed int64 (ADR-1411).
    const double f = std::floor(static_cast<double>(time) * clip.fps);
    if (!std::isfinite(f)) return 0;
    if (clip.loop) {
        double w = std::fmod(f, static_cast<double>(n));
        if (w < 0) w += static_cast<double>(n);
        return static_cast<std::uint32_t>(std::clamp<std::int64_t>(static_cast<std::int64_t>(w), 0, n - 1));
    }
    return static_cast<std::uint32_t>(std::clamp(f, 0.0, static_cast<double>(n - 1)));
}

} // namespace gamut::animation
