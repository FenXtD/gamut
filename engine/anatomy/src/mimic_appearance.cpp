// SPDX-License-Identifier: Apache-2.0
// MIMIC appearance for the Character Creator (M8): the look a design wears (skin look, scalp hair,
// texture size) as .gbody lines, one call that builds the dressed body, and vertex-colour preview
// helpers for viewports without material textures. Original Gamut code.
#include "gamut/anatomy/mimic.hpp"

#include "age_internal.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace gamut::anatomy::mimic {

namespace {

std::string number(float v) {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}

std::string_view trim(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
        v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r'))
        v.remove_suffix(1);
    return v;
}

std::vector<std::string_view> fields(std::string_view v) {
    std::vector<std::string_view> out;
    std::size_t at = 0;
    while (at < v.size()) {
        while (at < v.size() && (v[at] == ' ' || v[at] == '\t'))
            ++at;
        const std::size_t start = at;
        while (at < v.size() && v[at] != ' ' && v[at] != '\t')
            ++at;
        if (at > start) out.push_back(v.substr(start, at - start));
    }
    return out;
}

bool to_number(std::string_view s, float& out) {
    double d = 0;
    const auto [ptr, ec] = gamut::from_chars_double(s.data(), s.data() + s.size(), d);
    if (ec != std::errc{} || ptr != s.data() + s.size() || !std::isfinite(d)) return false;
    out = float(d);
    return true;
}

float srgb_to_linear(std::uint8_t c) {
    const float v = float(c) / 255.0f;
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

bool is_power_of_two(std::uint32_t v) { return v && (v & (v - 1)) == 0; }

std::string join_names(std::span<const std::string_view> names) {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) out += std::format("{}{}", i ? ", " : "", names[i]);
    return out;
}

} // namespace

bool valid_haircut_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > kHaircutNameMax) return false;
    return std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

std::string write_look(const Look& l) {
    const Look d;
    std::string out;
    const auto one = [&](std::string_view key, float v, float dv) {
        if (v != dv) out += std::format("{} {}\n", key, number(v));
    };
    const auto three = [&](std::string_view key, const std::array<float, 3>& v, const std::array<float, 3>& dv) {
        if (v != dv) out += std::format("{} {} {} {}\n", key, number(v[0]), number(v[1]), number(v[2]));
    };
    one("look.tone", l.skin.tone, d.skin.tone);
    one("look.warmth", l.skin.warmth, d.skin.warmth);
    one("look.flush", l.skin.flush, d.skin.flush);
    one("look.freckles", l.skin.freckles, d.skin.freckles);
    one("look.stubble", l.skin.stubble, d.skin.stubble);
    one("look.brows", l.skin.brows, d.skin.brows);
    one("look.pores", l.skin.pores, d.skin.pores);
    one("look.creases", l.skin.creases, d.skin.creases);
    one("look.moles", l.skin.moles, d.skin.moles);
    one("look.age", l.skin.age, d.skin.age);
    one("look.sheen", l.skin.sheen, d.skin.sheen);
    one("look.iris_size", l.skin.iris_size, d.skin.iris_size);
    one("look.fantasy", l.skin.fantasy, d.skin.fantasy);
    three("look.fantasy_color", l.skin.fantasy_color, d.skin.fantasy_color);
    if (l.skin.seed != d.skin.seed) out += std::format("look.seed {}\n", l.skin.seed);
    three("look.iris", l.skin.iris_color, d.skin.iris_color);
    three("look.hair_color", l.skin.hair_color, d.skin.hair_color);
    three("look.color", l.flat_color, d.flat_color);
    for (const MakeupControlInfo& c : makeup_controls())
        if (l.skin.makeup.*c.field != d.skin.makeup.*c.field)
            out += std::format("makeup.{} {}\n", c.name, number(l.skin.makeup.*c.field));
    three("makeup.liner_color", l.skin.makeup.liner_color, d.skin.makeup.liner_color);
    three("makeup.shadow_color", l.skin.makeup.shadow_color, d.skin.makeup.shadow_color);
    three("makeup.lip_color", l.skin.makeup.lip_color, d.skin.makeup.lip_color);
    three("makeup.blush_color", l.skin.makeup.blush_color, d.skin.makeup.blush_color);
    if (l.texture_size != d.texture_size) out += std::format("look.textures {}\n", l.texture_size);
    if (l.wrinkles != d.wrinkles) out += std::format("look.wrinkles {}\n", l.wrinkles ? 1 : 0);
    if (l.hair_style != d.hair_style)
        out += std::format("hair.style {}\n", hair_style_names()[std::size_t(l.hair_style)]);
    one("hair.length", l.hair_length, d.hair_length);
    one("hair.density", l.hair_density, d.hair_density);
    if (l.hair_seed != d.hair_seed) out += std::format("hair.seed {}\n", l.hair_seed);
    for (const HairControlInfo& c : hair_controls())
        if (l.hair.*c.field != d.hair.*c.field) out += std::format("hair.{} {}\n", c.name, number(l.hair.*c.field));
    if (valid_haircut_name(l.haircut)) out += std::format("hair.cut {}\n", l.haircut); // ADR-2671
    if (l.beard_style != d.beard_style)
        out += std::format("beard.style {}\n", beard_style_names()[std::size_t(l.beard_style)]);
    for (const BeardControlInfo& c : beard_controls())
        if (l.beard.*c.field != d.beard.*c.field) out += std::format("beard.{} {}\n", c.name, number(l.beard.*c.field));
    out += write_accessories(l.accessories);
    out += write_outfit(l.outfit); // ADR-0770
    if (!l.pose.base.empty()) out += std::format("pose {}\n", l.pose.base); // ADR-0772
    for (const PoseEdit::Turn& t : l.pose.turns) {
        const char* ax = t.axis == math::Vec3{1, 0, 0} ? "x" : t.axis == math::Vec3{0, 1, 0} ? "y" : t.axis == math::Vec3{0, 0, 1} ? "z" : nullptr;
        if (ax) out += std::format("pose.turn {} {} {}\n", t.joint, ax, number(t.degrees));
        else out += std::format("pose.turn {} {} {} {} {}\n", t.joint, number(t.axis.x), number(t.axis.y), number(t.axis.z), number(t.degrees));
    }
    for (const PoseEdit::Reach& r : l.pose.reach)
        out += std::format("pose.reach {} {} {} {} {} pole {} {} {}\n", r.effector, r.anchor, number(r.offset.x), number(r.offset.y),
                           number(r.offset.z), number(r.pole.x), number(r.pole.y), number(r.pole.z));
    return out;
}

Look random_look(std::uint64_t seed, const Look& keep) {
    // SplitMix64, the same stream as random() (platform independent).
    std::uint64_t s = seed ^ 0x4C6F6F6B5EEDull;
    const auto next = [&] {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    const auto uni = [&] { return float(double(next() >> 11) * (1.0 / 9007199254740992.0)); };
    const auto pick = [&](std::span<const float> w) {
        float total = 0;
        for (const float x : w)
            total += x;
        float u = uni() * total;
        for (std::size_t i = 0; i < w.size(); ++i)
            if ((u -= w[i]) < 0) return i;
        return w.size() - 1;
    };
    Look l;
    l.texture_size = keep.texture_size;
    l.wrinkles = keep.wrinkles;
    SkinLook& k = l.skin;
    k.seed = seed;
    k.tone = std::clamp(uni() * 0.81f + 0.16f, 0.0f, 1.0f);
    k.warmth = std::clamp(0.2f + 0.65f * uni(), 0.0f, 1.0f);
    k.flush = std::clamp(0.3f + 0.45f * uni() - 0.15f * k.tone, 0.0f, 1.0f);
    const float light = std::clamp(1.0f - (k.tone - 0.16f) * 2.6f, 0.0f, 1.0f); // 1 for the lightest, 0 from tone 0.54
    k.freckles = uni() < 0.35f * light ? 0.15f + 0.6f * uni() : 0.0f;
    k.stubble = uni() < 0.33f ? 0.2f + 0.6f * uni() : 0.0f;
    k.brows = 0.55f + 0.3f * uni();
    k.pores = 0.8f + 0.4f * uni();
    // Iris (linear RGB stroma): dark brown, brown, hazel, green, blue, grey.
    static constexpr std::array<std::array<float, 3>, 6> kIris{{{0.10f, 0.05f, 0.02f},
                                                                {0.25f, 0.14f, 0.06f},
                                                                {0.28f, 0.21f, 0.08f},
                                                                {0.16f, 0.22f, 0.10f},
                                                                {0.18f, 0.28f, 0.42f},
                                                                {0.27f, 0.29f, 0.31f}}};
    const std::array<float, 6> iw{
        0.25f + 0.6f * (1 - light), 0.3f, 0.1f + 0.1f * light, 0.15f * light, 0.4f * light, 0.1f * light};
    k.iris_color = kIris[pick(iw)];
    // Hair (linear RGB): black, dark brown, brown, light brown, blonde, red.
    static constexpr std::array<std::array<float, 3>, 6> kHair{{{0.018f, 0.015f, 0.014f},
                                                                {0.045f, 0.032f, 0.024f},
                                                                {0.09f, 0.06f, 0.045f},
                                                                {0.18f, 0.12f, 0.07f},
                                                                {0.42f, 0.30f, 0.16f},
                                                                {0.30f, 0.10f, 0.04f}}};
    const std::array<float, 6> hw{
        0.2f + 0.6f * (1 - light), 0.3f + 0.2f * (1 - light), 0.3f, 0.2f * light, 0.2f * light, 0.06f * light};
    k.hair_color = kHair[pick(hw)];
    for (float& c : k.hair_color)
        c *= 0.85f + 0.3f * uni();
    // Hair style (HairStyle order): none (rarely), crop, side part, bob, long, buzz, slicked back,
    // curly, afro, wavy, ponytail, pixie.
    const std::array<float, kHairStyleCount> sw{0.03f, 0.14f, 0.14f, 0.12f, 0.10f, 0.07f, 0.07f, 0.07f, 0.05f, 0.08f, 0.07f, 0.06f};
    l.hair_style = HairStyle(pick(sw));
    l.hair_length = 0.8f + 0.4f * uni();
    l.hair_density = 0.85f + 0.3f * uni();
    l.hair_seed = std::uint32_t(next() & 0x7FFFFFFFu) | 1u;
    // Groom (ADR-0638): a parting, some sweep, volume, layering and frizz; grey for about one in
    // eight, receding or thinning for about one in ten. Rounded to 0.01 so the text round-trips.
    const auto r2 = [](float v) { return std::round(v * 100.0f) / 100.0f; };
    l.hair.part = r2(0.6f * (uni() - 0.5f));
    l.hair.sweep = r2(0.5f * (uni() - 0.5f));
    l.hair.volume = r2(0.6f * (uni() - 0.5f));
    l.hair.layers = r2(0.5f * uni());
    l.hair.frizz = r2(0.3f * uni());
    l.hair.grey = uni() < 0.12f ? r2(0.2f + 0.7f * uni()) : 0.0f;
    l.hair.recession = uni() < 0.1f ? r2(0.2f + 0.6f * uni()) : 0.0f;
    l.hair.crown = uni() < 0.08f ? r2(0.2f + 0.5f * uni()) : 0.0f;
    // Facial hair for about one in five: moustache .. long beard.
    if (uni() < 0.2f) {
        const std::array<float, kBeardStyleCount - 1> bw{0.15f, 0.15f, 0.1f, 0.3f, 0.22f, 0.08f};
        l.beard_style = BeardStyle(1 + pick(bw));
        l.beard.length = r2(0.75f + 0.5f * uni());
        l.beard.density = r2(0.8f + 0.4f * uni());
        l.beard.grey = l.hair.grey > 0 ? r2(std::min(1.0f, l.hair.grey + 0.2f * uni())) : 0.0f;
    }
    l.flat_color = skin_base_color(k);
    return l;
}

LookResult parse_look(std::string_view text) {
    LookResult r;
    Look& l = r.look;
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        ++line_no;
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        line = trim(line);
        if (!line.starts_with("look.") && !line.starts_with("hair.") && !line.starts_with("beard.") && !line.starts_with("makeup.") &&
            !line.starts_with("accessory.") && !line.starts_with("wear ") && !line.starts_with("outfit") &&
            !line.starts_with("pose ") && !line.starts_with("pose."))
            continue;
        r.any = true;
        const auto f = fields(line);
        const std::string_view key = f[0];
        const auto warn = [&](const std::string& m) { r.warnings.push_back(std::format("line {}: {}", line_no, m)); };
        const auto one = [&](float& out, float lo, float hi) {
            float v = 0;
            if (f.size() != 2 || !to_number(f[1], v)) return warn(std::format("'{}' needs a number", key));
            if (v < lo || v > hi) warn(std::format("'{}' clamped to {} .. {}", key, lo, hi));
            out = std::clamp(v, lo, hi);
        };
        const auto three = [&](std::array<float, 3>& out) {
            std::array<float, 3> v{};
            if (f.size() != 4 || !to_number(f[1], v[0]) || !to_number(f[2], v[1]) || !to_number(f[3], v[2]))
                return warn(std::format("'{}' needs three numbers (linear RGB)", key));
            for (float& c : v)
                c = std::clamp(c, 0.0f, 1.0f);
            out = v;
        };
        const auto whole = [&](std::uint64_t& out, std::uint64_t hi) {
            // Parsed as an integer: through a float, seeds above 2^24 were silently rounded.
            std::uint64_t v = 0;
            const auto rc =
                f.size() == 2 ? std::from_chars(f[1].data(), f[1].data() + f[1].size(), v) : std::from_chars_result{};
            if (f.size() != 2 || rc.ec != std::errc{} || rc.ptr != f[1].data() + f[1].size() || v > hi)
                return warn(std::format("'{}' needs a whole number 0 .. {}", key, hi));
            out = v;
        };
        if (key == "pose" || key.starts_with("pose.")) { // ADR-0772
            std::vector<float> v;
            const auto nums = [&](std::size_t from, std::size_t count) {
                v.clear();
                for (std::size_t i = from; i < from + count; ++i) {
                    float x = 0;
                    if (i >= f.size() || !to_number(f[i], x)) return false;
                    v.push_back(x);
                }
                return true;
            };
            if (key == "pose") {
                const auto ps = poses();
                if (f.size() != 2 || std::none_of(ps.begin(), ps.end(), [&](const PoseInfo& p) { return p.id == f[1]; }))
                    warn(std::format("'pose' needs a pose preset id"));
                else l.pose.base = std::string(f[1]);
            } else if (key == "pose.turn") {
                PoseEdit::Turn t;
                if (f.size() == 4 && (f[2] == "x" || f[2] == "y" || f[2] == "z") && nums(3, 1)) {
                    t.axis = f[2] == "x" ? math::Vec3{1, 0, 0} : f[2] == "y" ? math::Vec3{0, 1, 0} : math::Vec3{0, 0, 1};
                    t.degrees = v[0];
                } else if (f.size() == 6 && nums(2, 4)) {
                    t.axis = {v[0], v[1], v[2]}, t.degrees = v[3];
                } else {
                    warn("'pose.turn' needs a joint, an axis (x, y, z or three numbers) and degrees");
                    continue;
                }
                t.joint = std::string(f[1]);
                l.pose.turns.push_back(std::move(t));
            } else if (key == "pose.reach") {
                PoseEdit::Reach rc;
                if (f.size() < 6 || !nums(3, 3) || (f.size() != 6 && (f.size() != 10 || f[6] != "pole"))) {
                    warn("'pose.reach' needs an effector joint, an anchor joint and dx dy dz [pole px py pz]");
                    continue;
                }
                rc.effector = std::string(f[1]), rc.anchor = std::string(f[2]), rc.offset = {v[0], v[1], v[2]};
                if (f.size() == 10) {
                    if (!nums(7, 3)) {
                        warn("'pose.reach ... pole' needs three numbers");
                        continue;
                    }
                    rc.pole = {v[0], v[1], v[2]};
                }
                l.pose.reach.push_back(std::move(rc));
            } else
                warn(std::format("unknown look '{}'", key));
            continue;
        }
        if (key.starts_with("accessory.")) { // ADR-0673
            std::vector<float> v;
            bool ok = f.size() >= 2;
            for (std::size_t i = 1; i < f.size() && ok; ++i) {
                float x = 0;
                ok = to_number(f[i], x);
                v.push_back(x);
            }
            if (!ok || !set_accessory(l.accessories, key, v)) warn(std::format("unknown accessory line '{}'", key));
            continue;
        }
        if (key == "look.tone")
            one(l.skin.tone, 0, 1);
        else if (key == "look.warmth")
            one(l.skin.warmth, 0, 1);
        else if (key == "look.flush")
            one(l.skin.flush, 0, 1);
        else if (key == "look.freckles")
            one(l.skin.freckles, 0, 1);
        else if (key == "look.stubble")
            one(l.skin.stubble, 0, 1);
        else if (key == "look.brows")
            one(l.skin.brows, 0, 1);
        else if (key == "look.pores")
            one(l.skin.pores, 0, 2);
        else if (key == "look.creases")
            one(l.skin.creases, 0, 2);
        else if (key == "look.moles")
            one(l.skin.moles, 0, 3);
        else if (key == "look.age")
            one(l.skin.age, 0, 1);
        else if (key == "look.sheen")
            one(l.skin.sheen, 0, 1);
        else if (key == "look.iris_size")
            one(l.skin.iris_size, 0, 1);
        else if (key == "look.fantasy")
            one(l.skin.fantasy, 0, 1);
        else if (key == "look.fantasy_color")
            three(l.skin.fantasy_color);
        else if (key == "look.seed")
            whole(l.skin.seed, 1ull << 53);
        else if (key == "look.iris")
            three(l.skin.iris_color);
        else if (key == "look.hair_color")
            three(l.skin.hair_color);
        else if (key == "look.color")
            three(l.flat_color);
        else if (key == "look.textures") {
            std::uint64_t v = l.texture_size;
            whole(v, 8192);
            if (v != 0 && (v < 256 || !is_power_of_two(std::uint32_t(v))))
                warn("'look.textures' needs 0 or a power of two 256 .. 8192");
            else
                l.texture_size = std::uint32_t(v);
        } else if (key == "look.wrinkles") {
            std::uint64_t v = l.wrinkles ? 1 : 0;
            whole(v, 1);
            l.wrinkles = v != 0;
        } else if (key == "hair.style") {
            const auto names = hair_style_names();
            const auto it = f.size() == 2 ? std::find(names.begin(), names.end(), f[1]) : names.end();
            if (it == names.end())
                warn(std::format("'hair.style' needs one of {}", join_names(names)));
            else
                l.hair_style = HairStyle(it - names.begin());
        } else if (key == "hair.cut") { // ADR-2671
            if (f.size() != 2 || !valid_haircut_name(f[1]))
                warn("'hair.cut' needs a haircut name (lowercase letters, digits and underscores)");
            else
                l.haircut = std::string(f[1]);
        } else if (key == "hair.length")
            one(l.hair_length, 0.3f, 2.0f);
        else if (key == "hair.density")
            one(l.hair_density, 0.25f, 2.0f);
        else if (key == "hair.seed") {
            std::uint64_t v = l.hair_seed;
            whole(v, 0xffffffffull);
            l.hair_seed = std::uint32_t(v);
        } else if (key == "beard.style") {
            const auto names = beard_style_names();
            const auto it = f.size() == 2 ? std::find(names.begin(), names.end(), f[1]) : names.end();
            if (it == names.end())
                warn(std::format("'beard.style' needs one of {}", join_names(names)));
            else
                l.beard_style = BeardStyle(it - names.begin());
        } else if (const int hi = key.starts_with("hair.") ? hair_control_index(key.substr(5)) : -1; hi >= 0) {
            const HairControlInfo& c = hair_controls()[std::size_t(hi)];
            one(l.hair.*c.field, c.min, c.max);
        } else if (const int bi = key.starts_with("beard.") ? beard_control_index(key.substr(6)) : -1; bi >= 0) {
            const BeardControlInfo& c = beard_controls()[std::size_t(bi)];
            one(l.beard.*c.field, c.min, c.max);
        } else if (key == "makeup.liner_color")
            three(l.skin.makeup.liner_color);
        else if (key == "makeup.shadow_color")
            three(l.skin.makeup.shadow_color);
        else if (key == "makeup.lip_color")
            three(l.skin.makeup.lip_color);
        else if (key == "makeup.blush_color")
            three(l.skin.makeup.blush_color);
        else if (key.starts_with("makeup.")) {
            const auto mc = makeup_controls();
            const auto it = std::find_if(mc.begin(), mc.end(), [&](const MakeupControlInfo& c) { return c.name == key.substr(7); });
            if (it == mc.end()) warn(std::format("unknown look '{}'", key));
            else one(l.skin.makeup.*it->field, it->min, it->max);
        } else if (key == "wear" || key.starts_with("outfit")) { // ADR-0770
            std::vector<std::string_view> rest(f.begin() + 1, f.end());
            if (const std::string e = parse_outfit_line(l.outfit, key, rest); !e.empty()) warn(e);
        } else
            warn(std::format("unknown look '{}'", key));
    }
    return r;
}

Body generate(const Design& design, const Look& look, bool textures) { return generate(design, look, textures, {}); }

HairOptions look_hair_options(const Body& body, const Look& look) {
    HairOptions h;
    h.style = look.hair_style;
    h.length_scale = look.hair_length;
    h.density = look.hair_density;
    h.color = look.skin.hair_color;
    h.seed = look.hair_seed;
    h.shape = look.hair;
    if (!look.pose.empty()) // ADR-0772: hang straight in the pose the character is shown in
        if (const std::optional<Pose> P = pose(body, look.pose)) {
            math::Quat wr{};
            std::vector<math::Quat> w(body.joints.size());
            for (std::size_t j = 0; j < body.joints.size(); ++j) {
                const int p = body.joints[j].parent;
                w[j] = p >= 0 ? w[std::size_t(p)] * P->rotation[j] : P->rotation[j];
                if (body.joints[j].name == "Head") wr = w[j] * body.joints[j].world_rotation.conjugate();
            }
            const math::Vec3 d = wr.conjugate().rotate(math::Vec3{0, -1, 0});
            h.down = {d.x, d.y, d.z};
        }
    return h;
}

Body generate(const Design& design, const Look& look, bool textures,
              const std::function<std::array<float, 3>(const Body&)>& hair_down) {
    Body body = generate(design.resolve());
    if (look.hair_style != HairStyle::None) {
        Look plain = look;
        if (hair_down) plain.pose = {}; // the caller's down replaces the pose's
        HairOptions h = look_hair_options(body, plain);
        if (hair_down) h.down = hair_down(body);
        (void)add_hair(body, h);
    }
    if (look.beard_style != BeardStyle::None) {
        BeardOptions b;
        b.style = look.beard_style;
        b.shape = look.beard;
        b.color = look.skin.hair_color;
        b.seed = look.hair_seed + 7u;
        (void)add_beard(body, b);
    }
    (void)apply_mascara(body, look.skin.makeup.mascara); // ADR-0671
    // ADR-2490: a child body is always dressed; with no outfit it wears the casual preset.
    const bool child = detail::mimic_is_child(body.age_years);
    if (!look.outfit.items.empty() || child) { // ADR-0770: garments before the jewellery laid over them
        Outfit o = look.outfit.items.empty() ? outfit_preset("casual") : look.outfit;
        if (!textures) o.texture_size = 0;
        (void)dress(body, o);
    }
    (void)add_accessories(body, look.accessories);      // ADR-0673
    if (textures && look.texture_size >= 256) {
        BakeOptions o;
        o.skin_size = look.texture_size;
        o.eye_size = std::min<std::uint32_t>(512, look.texture_size);
        o.mouth_size = std::min<std::uint32_t>(512, look.texture_size);
        o.wrinkles = look.wrinkles;
        if (bake_materials(body, look.skin, o)) return body;
    }
    // Untextured: flat skin, hair-coloured brows and (texture-free) iris.
    for (BodyPart& p : body.parts) {
        if (p.name == "skin")
            p.base_color = {look.flat_color[0], look.flat_color[1], look.flat_color[2], 1};
        else if (p.name == "eye_brows")
            p.base_color = {look.skin.hair_color[0], look.skin.hair_color[1], look.skin.hair_color[2], 1};
        else if (p.name == "eye_iris")
            p.base_color = {look.skin.iris_color[0], look.skin.iris_color[1], look.skin.iris_color[2], 1};
    }
    return body;
}

std::vector<std::array<float, 3>> preview_colors(const Body& body) {
    const std::size_t V = body.positions.size();
    std::vector<std::array<float, 3>> out(V, {0.8f, 0.8f, 0.8f});
    // Later parts win where vertices are shared (they are not, in MIMIC; parts own their vertices).
    for (const BodyPart& p : body.parts) {
        const Texture* tex = p.base_color_texture >= 0 && std::size_t(p.base_color_texture) < body.textures.size()
                                 ? &body.textures[std::size_t(p.base_color_texture)]
                                 : nullptr;
        if (tex &&
            (tex->width == 0 || tex->height == 0 || tex->rgba.size() < std::size_t(tex->width) * tex->height * 4))
            tex = nullptr;
        const std::uint32_t end =
            std::min<std::uint32_t>(p.first_index + p.index_count, std::uint32_t(body.indices.size()));
        // Hair cards (ADR-0638) carry their colour in a strand atlas whose card edges are
        // transparent: a vertex sample there is black, so they preview in the atlas's mean
        // opaque colour instead.
        std::array<float, 3> card_mean{};
        const bool cards = tex && p.alpha_cutoff > 0 && p.name.starts_with("hair_");
        if (cards) {
            double acc[3]{};
            std::size_t n = 0;
            for (std::size_t t = 0; t + 3 < tex->rgba.size(); t += 4 * 7)
                if (tex->rgba[t + 3] >= 128) {
                    for (int k = 0; k < 3; ++k) acc[k] += srgb_to_linear(tex->rgba[t + std::size_t(k)]);
                    ++n;
                }
            for (int k = 0; k < 3; ++k) card_mean[std::size_t(k)] = n ? float(acc[k] / double(n)) : 1.0f;
        }
        for (std::uint32_t i = p.first_index; i < end; ++i) {
            const std::uint32_t v = body.indices[i];
            if (v >= V) continue;
            std::array<float, 3> c{p.base_color[0], p.base_color[1], p.base_color[2]};
            if (cards) {
                for (int k = 0; k < 3; ++k) c[std::size_t(k)] *= card_mean[std::size_t(k)];
            } else if (tex && v < body.uvs.size()) {
                // Nearest texel at the vertex UV (row 0 = v 0, wrapped).
                const float u = body.uvs[v][0] - std::floor(body.uvs[v][0]),
                            w = body.uvs[v][1] - std::floor(body.uvs[v][1]);
                const std::uint32_t x = std::min(tex->width - 1, std::uint32_t(u * float(tex->width)));
                const std::uint32_t y = std::min(tex->height - 1, std::uint32_t(w * float(tex->height)));
                const std::uint8_t* px = &tex->rgba[(std::size_t(y) * tex->width + x) * 4];
                for (int k = 0; k < 3; ++k)
                    c[std::size_t(k)] *= srgb_to_linear(px[k]);
            }
            out[v] = c;
        }
    }
    return out;
}

std::vector<std::uint32_t> preview_indices(const Body& body, bool masked) {
    std::vector<std::uint32_t> out;
    out.reserve(body.indices.size());
    for (const BodyPart& p : body.parts) {
        if (p.hidden || p.base_color[3] < 1.0f) continue;
        if (p.alpha_cutoff > 0 && !masked) continue;
        const std::uint32_t end =
            std::min<std::uint32_t>(p.first_index + p.index_count, std::uint32_t(body.indices.size()));
        out.insert(out.end(), body.indices.begin() + p.first_index, body.indices.begin() + end);
    }
    return out;
}

// ADR-1570: hair colour from eumelanin and pheomelanin.
std::array<float, 3> hair_color_from_pigment(float melanin, float redness) noexcept {
    const float u = std::isfinite(melanin) ? std::clamp(melanin, 0.0f, 1.0f) : 0.0f;
    const float r = std::isfinite(redness) ? std::clamp(redness, 0.0f, 1.0f) : 0.0f;
    // d'Eon et al. 2011 / pbrt-v3 absorption per unit concentration.
    static constexpr std::array<float, 3> kEu{0.419f, 0.697f, 1.37f}, kPheo{0.187f, 0.4f, 1.05f};
    // Total concentration: a trace of pigment for platinum up to about 1 for jet black.
    const float conc = 0.015f + 0.97f * std::pow(u, 1.6f);
    // Chiang et al. 2016: albedo c gives sigma_a = (ln c / D(beta_n))^2, so c = exp(-D sqrt(sigma_a));
    // D = 5.888 at azimuthal roughness 0.3.
    constexpr float kD = 5.888f;
    std::array<float, 3> c{};
    for (std::size_t k = 0; k < 3; ++k)
        c[k] = std::exp(-kD * std::sqrt(conc * ((1.0f - r) * kEu[k] + r * kPheo[k])));
    // The fibre's single-scattering colour is more saturated than hair looks once its white
    // specular and multiple scattering are added, which MIMIC's hair shading does not model per
    // fibre, so the chroma is compressed in log space toward the luminance: about half for dark,
    // ashy hair, and none or slightly boosted for strongly red hair so ginger and auburn are reachable.
    // MIMIC's six reference colours are reachable: brown and blonde within about 15 % per channel,
    // and black and red within about 30 %. Jet black is close to neutral.
    const float lum = std::max(0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2], 1e-6f);
    const float sat = (0.5f + 0.5f * r + 0.9f * r * r * r) * (1.0f - 0.35f * u - 0.35f * u * u * u * u);
    for (float& v : c)
        v = std::clamp(lum * std::pow(std::max(v, 1e-7f) / lum, sat), 0.0f, 1.0f);
    return c;
}

HairPigment hair_pigment_from_color(const std::array<float, 3>& rgb) noexcept {
    const auto err = [&](float u, float r) {
        const std::array<float, 3> c = hair_color_from_pigment(u, r);
        float e = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            const float d = std::log(std::max(c[k], 1e-5f)) - std::log(std::max(std::isfinite(rgb[k]) ? rgb[k] : 0.0f, 1e-5f));
            e += d * d;
        }
        return e;
    };
    // A coarse grid, then two finer passes around the best cell.
    HairPigment best;
    float best_e = 1e30f;
    float step = 0.05f;
    float u0 = 0.0f, u1 = 1.0f, r0 = 0.0f, r1 = 1.0f;
    for (int pass = 0; pass < 3; ++pass) {
        for (float u = u0; u <= u1 + 1e-6f; u += step)
            for (float r = r0; r <= r1 + 1e-6f; r += step) {
                const float e = err(u, r);
                if (e < best_e) best_e = e, best = {u, r};
            }
        u0 = std::max(0.0f, best.melanin - step), u1 = std::min(1.0f, best.melanin + step);
        r0 = std::max(0.0f, best.redness - step), r1 = std::min(1.0f, best.redness + step);
        step *= 0.2f;
    }
    return best;
}

} // namespace gamut::anatomy::mimic
