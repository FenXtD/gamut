// MIMIC soft tissue (ADR-0625): spring handles per region, spread over the skin after skinning.
// Original Gamut code; the method follows the idea of spring-decomposed skinning (Akyuerek and
// Sahillioglu, "Real-Time Secondary Animation with Spring Decomposed Skinning", CGF 44(5), 2025):
// simulate a few deformation handles instead of every vertex.
#include "gamut/anatomy/tissue.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_map>

namespace gamut::anatomy::tissue {

using math::Vec3;

namespace {

constexpr std::string_view kDefaultProfile = R"(tissue_profile 1
# Conservative secondary motion for the starter layout (ADR-0625). Every region uses the same
# modest response (tissue lags 0.6 of a bone's speed change); profile authors opt in to more. Depths are metres of tissue over the bone.
name conservative
quality medium
budget_ms 0.5
max_handles 128
teleport_distance 0.5
gravity 0 -1 0
# Fade out below 240 px of character height, stop under 60 px (ADR-0743; needs set_view_pixels).
view_pixels 60 240

region abdomen
  joints Spine
  # MIMIC skins the belly mostly to Hips (Spine reaches about 0.35): start low, share with pelvis.
  min_weight 0.15
  depth 0.025 0.08
  frequency 4.0
  damping 0.36
  max_offset 0.012
  sag 0.006
  handles 6
  collide upper_arm_l upper_arm_r thigh_l thigh_r
end
region pelvis
  joints Hips
  depth 0.03 0.09
  frequency 4.2
  damping 0.36
  max_offset 0.012
  sag 0.005
  handles 8
  collide thigh_l thigh_r
end
region chest
  joints Chest
  depth 0.025 0.08
  frequency 4.5
  damping 0.38
  max_offset 0.01
  sag 0.004
  handles 8
  collide upper_arm_l upper_arm_r
end
region thigh_l
  joints UpperLeg.L UpperLegTwist.L
  depth 0.03 0.08
  frequency 4.6
  damping 0.4
  max_offset 0.01
  sag 0.004
  handles 4
  collide thigh_r
end
region thigh_r
  joints UpperLeg.R UpperLegTwist.R
  depth 0.03 0.08
  frequency 4.6
  damping 0.4
  max_offset 0.01
  sag 0.004
  handles 4
  collide thigh_l
end
region calf_l
  joints LowerLeg.L
  depth 0.025 0.06
  frequency 6.0
  damping 0.45
  max_offset 0.006
  sag 0.002
  handles 2
  collide calf_r
end
region calf_r
  joints LowerLeg.R
  depth 0.025 0.06
  frequency 6.0
  damping 0.45
  max_offset 0.006
  sag 0.002
  handles 2
  collide calf_l
end
region upper_arm_l
  joints UpperArm.L UpperArmTwist.L
  depth 0.02 0.05
  frequency 5.2
  damping 0.4
  max_offset 0.008
  sag 0.004
  handles 3
  collide torso
end
region upper_arm_r
  joints UpperArm.R UpperArmTwist.R
  depth 0.02 0.05
  frequency 5.2
  damping 0.4
  max_offset 0.008
  sag 0.004
  handles 3
  collide torso
end
region jowls
  joints Jaw
  min_weight 0.4
  depth 0.012 0.035
  frequency 7.5
  damping 0.5
  max_offset 0.003
  sag 0.0015
  handles 3
end

# Colliders: tapered capsules fitted to the skin round each bone chain.
collider torso
  bone Spine Neck
end
collider thigh_l
  bone UpperLeg.L LowerLeg.L
end
collider thigh_r
  bone UpperLeg.R LowerLeg.R
end
collider calf_l
  bone LowerLeg.L Foot.L
end
collider calf_r
  bone LowerLeg.R Foot.R
end
collider upper_arm_l
  bone UpperArm.L LowerArm.L
end
collider upper_arm_r
  bone UpperArm.R LowerArm.R
end
)";

float smoothstep(float a, float b, float x) {
    if (b <= a) return x >= a ? 1.0f : 0.0f;
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

float dist_to_segment(Vec3 p, Vec3 a, Vec3 b) {
    const Vec3 ab = b - a;
    const float l2 = math::dot(ab, ab);
    const float t = l2 > 0 ? std::clamp(math::dot(p - a, ab) / l2, 0.0f, 1.0f) : 0.0f;
    return math::length(p - (a + ab * t));
}

// Contact range: a moving vertex looks for collider samples this close (times radius_scale).
constexpr float kContactRange = 0.012f;
// Contact smoothing: rings of skin around the pushed vertices, and rounds of projected smoothing.
constexpr std::size_t kContactRings = 4;
constexpr int kContactIterations = 4;
// Vertices that move less than this are not collision-tested (they cannot sink deeper than it).
constexpr float kContactSlop = 0.0005f;
// Collider samples are thinned to one per cell of this size.
constexpr float kSampleCell = 0.012f;
constexpr std::uint32_t kGridBuckets = 1024;

std::uint32_t grid_hash(std::int32_t x, std::int32_t y, std::int32_t z) {
    return (std::uint32_t(x) * 73856093u ^ std::uint32_t(y) * 19349663u ^ std::uint32_t(z) * 83492791u) &
           (kGridBuckets - 1);
}
std::uint32_t grid_bucket(Vec3 p, float cell) {
    const auto q = [cell](float x) { return std::int32_t(std::floor(x / cell)); };
    return grid_hash(q(p.x), q(p.y), q(p.z));
}

float quality_handle_scale(Quality q) {
    switch (q) {
    case Quality::Off:
        return 0;
    case Quality::Low:
        return 0.5f;
    case Quality::Medium:
        return 1;
    case Quality::High:
        return 2;
    }
    return 1;
}
float quality_rate(Quality q) {
    switch (q) {
    case Quality::Off:
        return 0;
    case Quality::Low:
        return 60;
    case Quality::Medium:
        return 120;
    case Quality::High:
        return 240;
    }
    return 120;
}

std::string fmt_float(float v) {
    std::string s = std::format("{:.6g}", double(v));
    return s;
}

std::vector<std::string_view> split_ws(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r'))
            ++i;
        std::size_t j = i;
        while (j < line.size() && line[j] != ' ' && line[j] != '\t' && line[j] != '\r')
            ++j;
        if (j > i) out.push_back(line.substr(i, j - i));
        i = j;
    }
    return out;
}

bool to_float(std::string_view s, float& out) {
    const auto r = gamut::from_chars_float(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(out);
}

} // namespace

std::string_view quality_name(Quality q) noexcept {
    switch (q) {
    case Quality::Off:
        return "off";
    case Quality::Low:
        return "low";
    case Quality::Medium:
        return "medium";
    case Quality::High:
        return "high";
    }
    return "medium";
}

std::string_view default_profile_text() noexcept { return kDefaultProfile; }

Profile default_profile() { return *parse_profile(kDefaultProfile).profile; }

std::string to_text(const Profile& p) {
    std::string out = "tissue_profile 1\n";
    out += "name " + p.name + "\n";
    out += std::format("quality {}\n", quality_name(p.quality));
    out += "budget_ms " + fmt_float(p.budget_ms) + "\n";
    out += std::format("max_handles {}\n", p.max_handles);
    out += "teleport_distance " + fmt_float(p.teleport_distance) + "\n";
    out += "gravity " + fmt_float(p.gravity.x) + " " + fmt_float(p.gravity.y) + " " + fmt_float(p.gravity.z) + "\n";
    if (p.view_full_px > 0) out += "view_pixels " + fmt_float(p.view_off_px) + " " + fmt_float(p.view_full_px) + "\n";
    if (p.budget_frames > 0) out += std::format("budget_frames {}\n", p.budget_frames);
    for (const Region& r : p.regions) {
        out += "\nregion " + r.name + "\n  joints";
        for (const std::string& j : r.joints)
            out += " " + j;
        out += "\n  min_weight " + fmt_float(r.min_weight);
        out += "\n  depth " + fmt_float(r.depth_min) + " " + fmt_float(r.depth_max);
        out += "\n  frequency " + fmt_float(r.frequency_hz);
        if (r.frequency_below > 0) out += "\n  frequency_below " + fmt_float(r.frequency_below);
        out += "\n  damping " + fmt_float(r.damping);
        out += "\n  max_offset " + fmt_float(r.max_offset);
        out += "\n  compression " + fmt_float(r.compression);
        out += "\n  mass " + fmt_float(r.mass);
        out += "\n  sag " + fmt_float(r.sag);
        out += std::format("\n  handles {}", r.handles);
        if (!r.mask.empty()) out += "\n  mask " + r.mask;
        if (!r.enabled) out += "\n  enabled 0";
        if (!r.collide.empty()) {
            out += "\n  collide";
            for (const std::string& c : r.collide)
                out += " " + c;
        }
        out += "\nend\n";
    }
    for (const Collider& c : p.colliders) {
        out += "\ncollider " + c.name + "\n  bone " + c.from + " " + c.to;
        out += "\n  radius_scale " + fmt_float(c.radius_scale) + "\nend\n";
    }
    return out;
}

ProfileResult parse_profile(std::string_view text) {
    ProfileResult res;
    Profile p;
    p.regions.clear();
    Region* region = nullptr;
    Collider* collider = nullptr;
    bool header = false;
    std::size_t line_no = 0, at = 0;
    const auto fail = [&](std::string msg) {
        res.error = std::format("line {}: {}", line_no, msg);
        return res;
    };
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        std::string_view line = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
        at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        ++line_no;
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        const auto f = split_ws(line);
        if (f.empty()) continue;
        const std::string_view key = f[0];
        if (!header) {
            if (key != "tissue_profile" || f.size() != 2 || f[1] != "1") return fail("expected 'tissue_profile 1'");
            header = true;
            continue;
        }
        const auto number = [&](std::size_t i, float lo, float hi, float& out) -> bool {
            return f.size() > i && to_float(f[i], out) && out >= lo && out <= hi;
        };
        if (collider) {
            if (key == "end") {
                if (collider->from.empty()) return fail(std::format("collider '{}' has no bone", collider->name));
                collider = nullptr;
            } else if (key == "bone") {
                if (f.size() != 3) return fail("bone needs two joint names (from, to)");
                collider->from = std::string(f[1]);
                collider->to = std::string(f[2]);
            } else if (key == "radius_scale") {
                if (!number(1, 0.5f, 1.5f, collider->radius_scale)) return fail("radius_scale needs 0.5 .. 1.5");
            } else {
                return fail(std::format("unknown collider key '{}'", key));
            }
            continue;
        }
        if (region) {
            if (key == "end") {
                if (region->joints.empty()) return fail(std::format("region '{}' has no joints", region->name));
                region = nullptr;
            } else if (key == "joints") {
                for (std::size_t i = 1; i < f.size(); ++i)
                    region->joints.emplace_back(f[i]);
            } else if (key == "min_weight") {
                if (!number(1, 0.0f, 1.0f, region->min_weight)) return fail("min_weight needs 0 .. 1");
            } else if (key == "depth") {
                if (!number(1, 0.0f, 1.0f, region->depth_min) || !number(2, 0.0f, 1.0f, region->depth_max) ||
                    region->depth_max < region->depth_min)
                    return fail("depth needs two distances in metres, min <= max");
            } else if (key == "frequency") {
                if (!number(1, 0.5f, 12.0f, region->frequency_hz)) return fail("frequency needs 0.5 .. 12 Hz");
            } else if (key == "frequency_below") {
                if (!number(1, 0.0f, 24.0f, region->frequency_below)) return fail("frequency_below needs 0 .. 24 Hz");
            } else if (key == "damping") {
                if (!number(1, 0.05f, 2.0f, region->damping)) return fail("damping needs 0.05 .. 2");
            } else if (key == "max_offset") {
                if (!number(1, 0.0f, 0.2f, region->max_offset)) return fail("max_offset needs 0 .. 0.2 m");
            } else if (key == "compression") {
                if (!number(1, 0.0f, 1.0f, region->compression)) return fail("compression needs 0 .. 1");
            } else if (key == "sag") {
                if (!number(1, 0.0f, 0.05f, region->sag)) return fail("sag needs 0 .. 0.05 m");
            } else if (key == "mass") {
                if (!number(1, 0.0f, 2.0f, region->mass)) return fail("mass needs 0 .. 2");
            } else if (key == "collide") {
                if (f.size() < 2) return fail("collide needs collider names");
                for (std::size_t i = 1; i < f.size(); ++i)
                    region->collide.emplace_back(f[i]);
            } else if (key == "mask") {
                if (f.size() != 2) return fail("mask needs one name");
                region->mask = std::string(f[1]);
            } else if (key == "enabled") {
                if (f.size() != 2 || (f[1] != "0" && f[1] != "1")) return fail("enabled needs 0 or 1");
                region->enabled = f[1] == "1";
            } else if (key == "handles") {
                float h = 0;
                if (!number(1, 1.0f, 64.0f, h) || h != std::floor(h))
                    return fail("handles needs a whole number 1 .. 64");
                region->handles = std::uint32_t(h);
            } else {
                return fail(std::format("unknown region key '{}'", key));
            }
            continue;
        }
        if (key == "name") {
            if (f.size() < 2) return fail("name needs a value");
            p.name = std::string(f[1]);
        } else if (key == "quality") {
            if (f.size() < 2) return fail("quality needs off, low, medium or high");
            if (f[1] == "off")
                p.quality = Quality::Off;
            else if (f[1] == "low")
                p.quality = Quality::Low;
            else if (f[1] == "medium")
                p.quality = Quality::Medium;
            else if (f[1] == "high")
                p.quality = Quality::High;
            else
                return fail(std::format("unknown quality '{}'", f[1]));
        } else if (key == "budget_ms") {
            if (!number(1, 0.0f, 100.0f, p.budget_ms)) return fail("budget_ms needs 0 .. 100");
        } else if (key == "max_handles") {
            float h = 0;
            if (!number(1, 0.0f, 4096.0f, h) || h != std::floor(h))
                return fail("max_handles needs a whole number 0 .. 4096");
            p.max_handles = std::uint32_t(h);
        } else if (key == "view_pixels") {
            if (f.size() != 3 || !number(1, 0.0f, 100000.0f, p.view_off_px) ||
                !number(2, 0.0f, 100000.0f, p.view_full_px) || !(p.view_full_px > p.view_off_px))
                return fail("view_pixels needs <off> <full> pixels with full > off");
        } else if (key == "budget_frames") {
            float n = 0;
            if (!number(1, 0.0f, 100000.0f, n) || n != std::floor(n))
                return fail("budget_frames needs a whole number 0 .. 100000");
            p.budget_frames = std::uint32_t(n);
        } else if (key == "teleport_distance") {
            if (!number(1, 0.01f, 1000.0f, p.teleport_distance)) return fail("teleport_distance needs 0.01 .. 1000 m");
        } else if (key == "gravity") {
            if (!number(1, -10.0f, 10.0f, p.gravity.x) || !number(2, -10.0f, 10.0f, p.gravity.y) ||
                !number(3, -10.0f, 10.0f, p.gravity.z) || f.size() != 4)
                return fail("gravity needs three numbers (world down at 1 g, each -10 .. 10)");
        } else if (key == "collider") {
            if (f.size() != 2) return fail("collider needs one name");
            if (p.colliders.size() >= 32) return fail("at most 32 colliders");
            for (const Collider& c : p.colliders)
                if (c.name == f[1]) return fail(std::format("collider '{}' is defined twice", f[1]));
            p.colliders.push_back(Collider{});
            collider = &p.colliders.back();
            collider->name = std::string(f[1]);
        } else if (key == "region") {
            if (f.size() != 2) return fail("region needs one name");
            p.regions.push_back(Region{});
            region = &p.regions.back();
            region->name = std::string(f[1]);
        } else {
            return fail(std::format("unknown key '{}'", key));
        }
    }
    if (!header) {
        res.error = "empty profile (expected 'tissue_profile 1')";
        return res;
    }
    if (region) {
        res.error = std::format("region '{}' is not closed with 'end'", region->name);
        return res;
    }
    if (collider) {
        res.error = std::format("collider '{}' is not closed with 'end'", collider->name);
        return res;
    }
    for (const Region& r : p.regions)
        for (const std::string& c : r.collide)
            if (std::none_of(p.colliders.begin(), p.colliders.end(), [&](const Collider& k) { return k.name == c; })) {
                res.error = std::format("region '{}' collides with unknown collider '{}'", r.name, c);
                return res;
            }
    res.profile = std::move(p);
    return res;
}

// ---- Masks (ADR-0742) ---------------------------------------------------------------------------

std::string to_text(const Mask& mask) {
    std::string out = "tissue_mask 1\nname " + mask.name + "\n";
    for (std::size_t i = 0; i < mask.vertices.size() && i < mask.weights.size(); ++i)
        out += std::format("v {} {}\n", mask.vertices[i], fmt_float(mask.weights[i]));
    return out;
}

MaskResult parse_mask(std::string_view text) {
    MaskResult res;
    Mask m;
    bool header = false, named = false;
    std::size_t line_no = 0, at = 0;
    const auto fail = [&](std::string msg) {
        res.error = std::format("line {}: {}", line_no, msg);
        return res;
    };
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        std::string_view line = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
        at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        ++line_no;
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        const auto f = split_ws(line);
        if (f.empty()) continue;
        if (!header) {
            if (f[0] != "tissue_mask" || f.size() != 2 || f[1] != "1") return fail("expected 'tissue_mask 1'");
            header = true;
        } else if (f[0] == "name") {
            if (f.size() != 2) return fail("name needs one value");
            m.name = std::string(f[1]);
            named = true;
        } else if (f[0] == "v") {
            // The index is read as an integer: through a float, indices above 2^24 (16777216) would
            // round to a neighbouring vertex (ADR-1419).
            std::uint32_t v = 0;
            float w = 0;
            const auto index_ok = [&] {
                const auto r = std::from_chars(f[1].data(), f[1].data() + f[1].size(), v);
                return r.ec == std::errc{} && r.ptr == f[1].data() + f[1].size();
            };
            if (f.size() != 3 || !index_ok() || !to_float(f[2], w) || w < 0 || w > 1)
                return fail("v needs a vertex index and a weight 0 .. 1");
            if (!m.vertices.empty() && v <= m.vertices.back()) return fail("vertex indices must ascend");
            m.vertices.push_back(v);
            m.weights.push_back(w);
        } else {
            return fail(std::format("unknown key '{}'", f[0]));
        }
    }
    if (!header) {
        res.error = "empty mask (expected 'tissue_mask 1')";
        return res;
    }
    if (!named) {
        res.error = "mask has no name";
        return res;
    }
    res.mask = std::move(m);
    return res;
}

Mask sphere_mask(const Body& body, std::string name, math::Vec3 centre, float radius, float feather) {
    Mask m;
    m.name = std::move(name);
    const std::size_t V = body.positions.size();
    std::vector<std::uint8_t> use(V, 0);
    bool found = false;
    for (const BodyPart& part : body.parts)
        if (part.name == "skin") {
            found = true;
            for (std::uint32_t i = part.first_index; i < part.first_index + part.index_count && i < body.indices.size(); ++i)
                if (body.indices[i] < V) use[body.indices[i]] = 1;
        }
    if (!found) std::fill(use.begin(), use.end(), std::uint8_t(1));
    radius = std::max(0.0f, radius);
    feather = std::max(0.0f, feather);
    for (std::size_t v = 0; v < V; ++v) {
        if (!use[v]) continue;
        const float d = math::length(body.positions[v] - centre);
        const float w = feather > 0 ? 1.0f - smoothstep(radius, radius + feather, d) : (d <= radius ? 1.0f : 0.0f);
        if (w <= 0) continue;
        m.vertices.push_back(std::uint32_t(v));
        m.weights.push_back(w);
    }
    return m;
}

// ---- Simulator ---------------------------------------------------------------------------------

Simulator::Simulator(const Body& body, const Profile& profile)
    : body_(&body), profile_(profile), quality_(profile.quality) {
    build();
}

Simulator::Simulator(const Body& body, const CharacterTissue& tissue)
    : Simulator(body, tissue.profile, tissue.masks) {}

Simulator::Simulator(const Body& body, const Profile& profile, std::span<const Mask> masks)
    : body_(&body), profile_(profile), masks_(masks.begin(), masks.end()), quality_(profile.quality) {
    build();
}

bool Simulator::set_region_enabled(std::string_view region, bool on) noexcept {
    bool found = false;
    for (RegionState& rs : regions_)
        if (profile_.regions[rs.profile_index].name == region) {
            rs.on = on;
            profile_.regions[rs.profile_index].enabled = on; // kept across set_quality rebuilds
            found = true;
        }
    return found;
}

bool Simulator::region_enabled(std::string_view region) const noexcept {
    for (const RegionState& rs : regions_)
        if (profile_.regions[rs.profile_index].name == region) return rs.on;
    return false;
}

void Simulator::set_quality(Quality q) {
    reset_budget();
    if (q == quality_) return;
    quality_ = q;
    build();
}

void Simulator::reset_budget() noexcept {
    budget_off_ = false;
    stats_.budget_off = false;
    stats_.over_budget = 0;
}

void Simulator::set_view_pixels(float pixels) noexcept {
    const float off = profile_.view_off_px, full = profile_.view_full_px;
    if (!(full > off) || !(pixels >= 0)) {
        view_off_ = false;
        view_sig_ = 1;
        return;
    }
    // Hysteresis: stop below `off`, start again only above 1.15 x `off`, so a character hovering at
    // the threshold does not restart (and reset) every frame.
    if (view_off_ && pixels > 1.15f * off) view_off_ = false;
    if (!view_off_ && pixels < off) view_off_ = true;
    const float t = std::clamp((pixels - off) / (full - off), 0.0f, 1.0f);
    view_sig_ = view_off_ ? 0.0f : t * t * (3 - 2 * t);
}

float projected_pixels(float height, float distance, float vertical_fov, float viewport_height) noexcept {
    const float t = std::tan(0.5f * vertical_fov);
    if (!(distance > 0) || !(t > 0)) return viewport_height;
    return viewport_height * height / (2 * distance * t);
}

void Simulator::build() {
    const Body& b = *body_;
    const std::size_t V = b.positions.size();
    handles_.clear();
    regions_.clear();
    vertex_.clear();
    start_.assign(1, 0);
    handle_of_.clear();
    weight_of_.clear();
    vertex_mobility_.clear();
    vertex_compression_.clear();
    mobility_all_.assign(V, 0.0f);
    offset_.assign(V, Vec3{0, 0, 0});
    colliders_.clear();
    grids_.clear();
    vertex_colliders_.clear();
    primed_ = false;
    have_velocity_ = false;
    accumulator_ = 0;
    stats_ = {};
    if (quality_ == Quality::Off || V == 0) return;

    // Skin vertices (the part named "skin"; every part when none is).
    std::vector<std::uint8_t> is_skin(V, 0);
    bool found = false;
    for (const BodyPart& part : b.parts)
        if (part.name == "skin") {
            found = true;
            for (std::uint32_t i = part.first_index; i < part.first_index + part.index_count && i < b.indices.size();
                 ++i)
                if (b.indices[i] < V) is_skin[b.indices[i]] = 1;
        }
    if (!found) std::fill(is_skin.begin(), is_skin.end(), std::uint8_t(1));

    // Tissue depth: distance to the nearest bone segment of the rest skeleton.
    std::vector<std::array<Vec3, 2>> bones;
    for (const Joint& j : b.joints)
        if (j.parent >= 0) bones.push_back({b.joints[std::size_t(j.parent)].world_position, j.world_position});
    std::vector<float> depth(V, 0.0f);
    for (std::size_t v = 0; v < V; ++v) {
        if (!is_skin[v]) continue;
        float best = std::numeric_limits<float>::max();
        for (const auto& s : bones)
            best = std::min(best, dist_to_segment(b.positions[v], s[0], s[1]));
        depth[v] = bones.empty() ? 1.0f : best;
    }

    // Skin edges, plus zero-length links between vertices split at UV seams (same position), so
    // the mobility ramp below never tears the skin open.
    struct Edge {
        std::uint32_t a, b;
        float length;
    };
    std::vector<Edge> edges;
    for (const BodyPart& part : b.parts) {
        if (found && part.name != "skin") continue;
        for (std::uint32_t t = part.first_index;
             t + 2 < part.first_index + part.index_count && t + 2 < b.indices.size(); t += 3)
            for (std::uint32_t e = 0; e < 3; ++e) {
                const std::uint32_t i = b.indices[t + e], j = b.indices[t + (e + 1) % 3];
                if (i < V && j < V && i < j) edges.push_back({i, j, math::length(b.positions[i] - b.positions[j])});
            }
    }
    if (!found)
        for (std::size_t t = 0; t + 2 < b.indices.size(); t += 3)
            for (std::size_t e = 0; e < 3; ++e) {
                const std::uint32_t i = b.indices[t + e], j = b.indices[t + (e + 1) % 3];
                if (i < V && j < V && i < j) edges.push_back({i, j, math::length(b.positions[i] - b.positions[j])});
            }
    {
        std::unordered_map<std::uint64_t, std::uint32_t> at;
        const auto key = [](Vec3 p) {
            const auto q = [](float x) { return std::uint64_t(std::int64_t(std::lround(x * 1e5f)) & 0x1fffff); };
            return q(p.x) | q(p.y) << 21 | q(p.z) << 42;
        };
        for (std::uint32_t v = 0; v < V; ++v) {
            if (!is_skin[v]) continue;
            const auto [it, fresh] = at.emplace(key(b.positions[v]), v);
            if (!fresh) edges.push_back({it->second, v, 0.0f});
        }
    }
    // Mobility may rise by at most 1 per kRamp metres across the skin: a distance-transform style
    // relaxation, so painted weights that switch joints within one edge still give a smooth edge.
    constexpr float kRamp = 0.08f;
    const auto limit_slope = [&](std::vector<float>& m) {
        for (int iter = 0; iter < 256; ++iter) {
            bool changed = false;
            for (const Edge& e : edges) {
                const float step = e.length / kRamp;
                if (m[e.a] > m[e.b] + step + 1e-6f) m[e.a] = m[e.b] + step, changed = true;
                if (m[e.b] > m[e.a] + step + 1e-6f) m[e.b] = m[e.a] + step, changed = true;
            }
            if (!changed) break;
        }
    };

    std::unordered_map<std::string, int> joint_index;
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        joint_index.emplace(b.joints[j].name, int(j));

    // Colliders: the skin weighted at least half to the chain (and its leaf twist joints) between
    // 2% and 98% along it, thinned to one sample per kSampleCell cell.
    std::vector<int> collider_slot(profile_.colliders.size(), -1);
    for (std::size_t c = 0; c < profile_.colliders.size(); ++c) {
        const Collider& col = profile_.colliders[c];
        const auto fi = joint_index.find(col.from), ti = joint_index.find(col.to);
        if (fi == joint_index.end() || ti == joint_index.end()) continue;
        std::vector<std::uint8_t> on_chain(b.joints.size(), 0);
        bool reached = false;
        for (int j = ti->second; j >= 0; j = b.joints[std::size_t(j)].parent) {
            if (j == fi->second) {
                reached = true;
                break;
            }
            on_chain[std::size_t(j)] = 1;
        }
        if (!reached) continue;
        // Leaf joints hanging off the chain (twist joints) are part of the limb too.
        {
            std::vector<std::uint8_t> has_child(b.joints.size(), 0);
            for (const Joint& jt : b.joints)
                if (jt.parent >= 0) has_child[std::size_t(jt.parent)] = 1;
            for (std::size_t j = 0; j < b.joints.size(); ++j) {
                const int par = b.joints[j].parent;
                if (par >= 0 && !has_child[j] && (on_chain[std::size_t(par)] || par == fi->second) &&
                    int(j) != ti->second)
                    on_chain[j] = 1;
            }
        }
        const Vec3 a = b.joints[std::size_t(fi->second)].world_position,
                   e = b.joints[std::size_t(ti->second)].world_position;
        const Vec3 ab = e - a;
        const float l2 = math::dot(ab, ab);
        if (l2 <= 1e-8f) continue;
        ColliderState cs;
        std::unordered_map<std::uint64_t, std::uint32_t> taken;
        for (std::uint32_t v = 0; v < V; ++v) {
            if (!is_skin[v]) continue;
            float w = 0;
            for (std::size_t k = 0; k < kSkinInfluences; ++k)
                if (const std::size_t jn = b.skin_joints[v][k];
                    jn < on_chain.size() && (on_chain[jn] || int(jn) == fi->second))
                    w += b.skin_weights[v][k];
            if (w < 0.5f) continue;
            const float t = math::dot(b.positions[v] - a, ab) / l2;
            if (t < 0.02f || t > 0.98f) continue;
            const Vec3 p = b.positions[v];
            const auto q = [](float x) { return std::uint64_t(std::int64_t(std::floor(x / kSampleCell)) & 0x1fffff); };
            if (taken.emplace(q(p.x) | q(p.y) << 21 | q(p.z) << 42, v).second) cs.samples.push_back(v);
        }
        if (cs.samples.size() < 16) continue;
        cs.range = kContactRange * col.radius_scale;
        collider_slot[c] = int(colliders_.size());
        colliders_.push_back(std::move(cs));
        grids_.emplace_back();
    }
    std::vector<std::uint32_t> vmask(V, 0);

    // Handle budget: scale every region's count so the total stays under max_handles.
    const float qs = quality_handle_scale(quality_);
    std::vector<std::uint32_t> wanted(profile_.regions.size());
    std::uint64_t total = 0;
    for (std::size_t r = 0; r < profile_.regions.size(); ++r) {
        wanted[r] = std::max(1u, std::uint32_t(std::lround(float(profile_.regions[r].handles) * qs)));
        total += wanted[r];
    }
    if (total > profile_.max_handles && total > 0) {
        const double k = double(profile_.max_handles) / double(total);
        for (auto& w : wanted)
            w = std::uint32_t(std::floor(double(w) * k));
    }

    // Per vertex: entries from every region, gathered then flattened.
    struct Entry {
        std::uint32_t handle;
        float weight;
    };
    std::vector<std::vector<Entry>> per_vertex(V);
    std::vector<float> mob_sum(V, 0.0f), comp_sum(V, 0.0f);
    for (std::size_t r = 0; r < profile_.regions.size(); ++r) {
        const Region& reg = profile_.regions[r];
        if (wanted[r] == 0) continue;
        std::vector<int> joints;
        for (const std::string& n : reg.joints)
            if (auto it = joint_index.find(n); it != joint_index.end()) joints.push_back(it->second);
        if (joints.empty()) continue;
        std::vector<std::uint32_t> verts;
        std::vector<float> mob;
        const float w_full = std::min(1.0f, reg.min_weight + 0.4f);
        std::vector<float> region_mob(V, 0.0f);
        // An authored mask (ADR-0742) scales the coverage before the slope limit, so its edge
        // stays as smooth as a joint-weight edge.
        std::vector<float> mask_w;
        if (!reg.mask.empty()) {
            const auto it = std::find_if(masks_.begin(), masks_.end(), [&](const Mask& m) { return m.name == reg.mask; });
            if (it == masks_.end()) {
                ++stats_.missing_masks;
                continue;
            }
            mask_w.assign(V, 0.0f);
            for (std::size_t i = 0; i < it->vertices.size() && i < it->weights.size(); ++i)
                if (it->vertices[i] < V) mask_w[it->vertices[i]] = std::clamp(it->weights[i], 0.0f, 1.0f);
        }
        for (std::size_t v = 0; v < V; ++v) {
            if (!is_skin[v] || (!mask_w.empty() && mask_w[v] <= 0)) continue;
            float w = 0;
            for (int k = 0; k < kSkinInfluences; ++k)
                if (b.skin_weights[v][std::size_t(k)] > 0 &&
                    std::find(joints.begin(), joints.end(), int(b.skin_joints[v][std::size_t(k)])) != joints.end())
                    w += b.skin_weights[v][std::size_t(k)];
            region_mob[v] = smoothstep(reg.min_weight, w_full, w) * smoothstep(reg.depth_min, reg.depth_max, depth[v]);
            if (!mask_w.empty()) region_mob[v] *= mask_w[v];
        }
        limit_slope(region_mob);
        for (std::size_t v = 0; v < V; ++v) {
            if (region_mob[v] <= 1e-3f) continue;
            verts.push_back(std::uint32_t(v));
            mob.push_back(region_mob[v]);
        }
        if (verts.empty()) continue;
        // Handles: farthest-point samples among the region's well-covered vertices, starting at the
        // vertex with the most tissue (deterministic: ties go to the lowest index).
        std::vector<std::uint32_t> core;
        for (std::size_t i = 0; i < verts.size(); ++i)
            if (mob[i] >= 0.5f) core.push_back(std::uint32_t(i));
        if (core.empty())
            for (std::size_t i = 0; i < verts.size(); ++i)
                core.push_back(std::uint32_t(i));
        std::uint32_t first = core[0];
        for (const std::uint32_t i : core)
            if (mob[i] > mob[first]) first = i;
        std::vector<std::uint32_t> picks{first};
        std::vector<float> dmin(core.size(), std::numeric_limits<float>::max());
        while (picks.size() < wanted[r] && picks.size() < core.size()) {
            const Vec3 last = b.positions[verts[picks.back()]];
            std::size_t best = 0;
            float best_d = -1;
            for (std::size_t c = 0; c < core.size(); ++c) {
                dmin[c] = std::min(dmin[c], math::length(b.positions[verts[core[c]]] - last));
                if (dmin[c] > best_d) best_d = dmin[c], best = c;
            }
            if (best_d <= 1e-4f) break;
            picks.push_back(core[best]);
        }
        // Spread: Gaussian falloff with the handle spacing as width, nearest four handles.
        float spacing = 0;
        for (std::size_t i = 0; i < picks.size(); ++i) {
            float nn = std::numeric_limits<float>::max();
            for (std::size_t k = 0; k < picks.size(); ++k)
                if (k != i)
                    nn = std::min(nn, math::length(b.positions[verts[picks[i]]] - b.positions[verts[picks[k]]]));
            if (picks.size() > 1) spacing += nn;
        }
        spacing = picks.size() > 1 ? spacing / float(picks.size()) : 0.1f;
        const float sigma = std::max(0.03f, 0.75f * spacing);
        const std::uint32_t h0 = std::uint32_t(handles_.size());
        for (const std::uint32_t pk : picks)
            handles_.push_back(Handle{verts[pk], std::uint32_t(regions_.size()), {}, {}, verts[pk], verts[pk], {}});
        const float omega = 2.0f * 3.14159265f * reg.frequency_hz;
        const float omega_below = reg.frequency_below > 0 ? 2.0f * 3.14159265f * reg.frequency_below : omega;
        std::uint32_t mask = 0;
        for (const std::string& cn : reg.collide)
            for (std::size_t c = 0; c < profile_.colliders.size(); ++c)
                if (profile_.colliders[c].name == cn && collider_slot[c] >= 0) mask |= 1u << collider_slot[c];
        regions_.push_back(RegionState{omega, reg.damping, reg.max_offset, reg.compression * reg.max_offset, reg.mass, reg.sag,
                                       omega_below, mask, std::uint32_t(r), reg.enabled, reg.enabled ? 1.0f : 0.0f});
        for (std::size_t i = 0; i < verts.size(); ++i) {
            const Vec3 p = b.positions[verts[i]];
            // The four nearest handles, plus the fifth's distance: each weight is the Gaussian
            // minus the fifth's, so a handle's weight reaches zero exactly where it drops out of
            // the nearest four and neighbouring vertices never jump (relative to the nearest, so
            // vertices far from every handle do not underflow).
            constexpr std::size_t K = 4;
            std::array<std::pair<float, std::uint32_t>, K + 1> near{};
            std::size_t n = 0;
            for (std::size_t k = 0; k < picks.size(); ++k) {
                const float d = math::length(p - b.positions[verts[picks[k]]]);
                std::size_t at;
                if (n < near.size())
                    at = n++;
                else if (d < near[K].first)
                    at = K;
                else
                    continue;
                while (at > 0 && near[at - 1].first > d) {
                    near[at] = near[at - 1];
                    --at;
                }
                near[at] = {d, std::uint32_t(k)};
            }
            const float inv_s2 = 1.0f / (sigma * sigma);
            const float d0 = n > 0 ? near[0].first * near[0].first : 0.0f;
            const float cut = n > K ? std::exp(-(near[K].first * near[K].first - d0) * inv_s2) : 0.0f;
            const std::size_t used = std::min(n, K);
            float wsum = 0;
            std::array<float, K> w{};
            for (std::size_t k = 0; k < used; ++k) {
                w[k] = std::max(0.0f, std::exp(-(near[k].first * near[k].first - d0) * inv_s2) - cut);
                wsum += w[k];
            }
            if (wsum <= 1e-12f) { // equidistant from the nearest five: share the nearest equally
                for (std::size_t k = 0; k < used; ++k)
                    w[k] = 1;
                wsum = float(used);
            }
            if (wsum <= 0) continue;
            for (std::size_t k = 0; k < used; ++k)
                per_vertex[verts[i]].push_back(Entry{h0 + near[k].second, mob[i] * w[k] / wsum});
            mob_sum[verts[i]] += mob[i];
            vmask[verts[i]] |= mask;
            comp_sum[verts[i]] += mob[i] * reg.compression * reg.max_offset;
        }
    }
    for (std::size_t v = 0; v < V; ++v) {
        if (per_vertex[v].empty()) continue;
        // Overlapping regions never add up to more than one region's motion.
        const float scale = mob_sum[v] > 1.0f ? 1.0f / mob_sum[v] : 1.0f;
        vertex_.push_back(std::uint32_t(v));
        for (const Entry& e : per_vertex[v]) {
            handle_of_.push_back(e.handle);
            weight_of_.push_back(e.weight * scale);
        }
        start_.push_back(std::uint32_t(handle_of_.size()));
        vertex_mobility_.push_back(std::min(1.0f, mob_sum[v]));
        vertex_compression_.push_back(comp_sum[v] / mob_sum[v]);
        vertex_colliders_.push_back(vmask[v]);
        mobility_all_[v] = std::min(1.0f, mob_sum[v]);
    }
    // Skin neighbours among the moving vertices, for spreading contact pushes.
    {
        std::vector<std::int32_t> local(V, -1);
        for (std::size_t i = 0; i < vertex_.size(); ++i)
            local[vertex_[i]] = std::int32_t(i);
        std::vector<std::vector<std::uint32_t>> nb(vertex_.size());
        for (const Edge& e : edges) {
            const std::int32_t la = local[e.a], lb = local[e.b];
            if (la < 0 || lb < 0) continue;
            nb[std::size_t(la)].push_back(std::uint32_t(lb));
            nb[std::size_t(lb)].push_back(std::uint32_t(la));
        }
        adj_start_.assign(1, 0);
        adj_.clear();
        for (const auto& n : nb) {
            adj_.insert(adj_.end(), n.begin(), n.end());
            adj_start_.push_back(std::uint32_t(adj_.size()));
        }
        smooth_.assign(vertex_.size(), Vec3{0, 0, 0});
        in_patch_.assign(vertex_.size(), 0);
        contact_list_.clear();
        patch_.clear();
    }
    // Surface frames for gravity: each anchor and the two skin neighbours that span the widest
    // angle (a triangle that turns with the skin; it needs no pose input).
    {
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> nbr;
        for (const Handle& hd : handles_)
            nbr.emplace(hd.anchor, std::vector<std::uint32_t>{});
        for (const Edge& e : edges) {
            if (e.length <= 0) continue;
            if (auto it = nbr.find(e.a); it != nbr.end()) it->second.push_back(e.b);
            if (auto it = nbr.find(e.b); it != nbr.end()) it->second.push_back(e.a);
        }
        const Vec3 g = profile_.gravity;
        for (Handle& hd : handles_) {
            const auto& n = nbr[hd.anchor];
            if (n.size() < 2) continue;
            const Vec3 p0 = b.positions[hd.anchor];
            float best = -1;
            for (std::size_t i = 0; i < n.size(); ++i)
                for (std::size_t j = i + 1; j < n.size(); ++j) {
                    const Vec3 c =
                        math::cross(math::normalize(b.positions[n[i]] - p0), math::normalize(b.positions[n[j]] - p0));
                    if (const float a = math::dot(c, c); a > best) best = a, hd.frame_a = n[i], hd.frame_b = n[j];
                }
            if (best < 1e-4f) {
                hd.frame_a = hd.frame_b = hd.anchor;
                continue;
            }
            const Vec3 e1 = math::normalize(b.positions[hd.frame_a] - p0);
            const Vec3 nn = math::normalize(math::cross(e1, b.positions[hd.frame_b] - p0));
            const Vec3 e2 = math::cross(nn, e1);
            hd.rest_down = Vec3{math::dot(e1, g), math::dot(e2, g), math::dot(nn, g)};
        }
    }
    prev_target_.assign(handles_.size(), Vec3{0, 0, 0});
    prev_velocity_.assign(handles_.size(), Vec3{0, 0, 0});
    stats_.handles = std::uint32_t(handles_.size());
    stats_.vertices = std::uint32_t(vertex_.size());
    stats_.colliders = std::uint32_t(colliders_.size());
    stats_.regions = std::uint32_t(regions_.size());
    stats_.memory_bytes =
        handles_.size() * (sizeof(Handle) + sizeof(Vec3) * 2) + regions_.size() * sizeof(RegionState) +
        (vertex_.size() + start_.size() + handle_of_.size()) * sizeof(std::uint32_t) +
        (weight_of_.size() + vertex_mobility_.size() + vertex_compression_.size() + mobility_all_.size()) *
            sizeof(float) +
        (vertex_colliders_.size() + adj_.size() + adj_start_.size()) * sizeof(std::uint32_t) +
        smooth_.size() * sizeof(Vec3) + in_patch_.size() + offset_.size() * sizeof(Vec3);
}

math::Vec3 Simulator::sag_target(const Handle& h, std::span<const math::Vec3> positions) const noexcept {
    const float sag = regions_[h.region].sag;
    if (sag <= 0 || h.frame_a == h.anchor) return Vec3{0, 0, 0};
    const Vec3 p0 = positions[h.anchor];
    const Vec3 a = positions[h.frame_a] - p0;
    const float la = math::length(a);
    const Vec3 c = math::cross(a, positions[h.frame_b] - p0);
    const float lc = math::length(c);
    if (la <= 1e-9f || lc <= 1e-12f) return Vec3{0, 0, 0};
    const Vec3 e1 = a * (1.0f / la), nn = c * (1.0f / lc), e2 = math::cross(nn, e1);
    // Rest "down" carried by the skin into this frame; the tissue hangs toward the true down.
    const Vec3 carried = e1 * h.rest_down.x + e2 * h.rest_down.y + nn * h.rest_down.z;
    Vec3 x = (profile_.gravity - carried) * sag;
    const float l = math::length(x), cap = regions_[h.region].max_offset;
    if (l > cap && l > 0) x = x * (cap / l);
    return x;
}

void Simulator::reset() noexcept {
    primed_ = false;
    have_velocity_ = false;
    accumulator_ = 0;
    for (Handle& h : handles_)
        h.x = h.v = Vec3{0, 0, 0};
}

void Simulator::set_significance(float s) noexcept { significance_ = std::clamp(s, 0.0f, 1.0f); }

std::vector<float> Simulator::mobility() const { return mobility_all_; }

void Simulator::step(float dt, std::span<math::Vec3> positions, std::span<const math::Vec3> normals) {
    const auto t0 = std::chrono::steady_clock::now();
    stats_.reset = false;
    stats_.substeps = 0;
    stats_.contacts = 0;
    const std::size_t V = body_->positions.size();
    for (const std::uint32_t v : vertex_)
        offset_[v] = Vec3{0, 0, 0};
    if (handles_.empty() || positions.size() < V || !(dt >= 0)) {
        stats_.last_ms = 0;
        return;
    }
    // Significance fades the output in and out over a quarter second.
    const float fade_rate = 4.0f;
    const float want = budget_off_ ? 0.0f : significance_ * view_sig_; // view policy, ADR-0743
    if (fresh_) fade_ = want;
    fresh_ = false;
    if (fade_ < want)
        fade_ = std::min(want, fade_ + fade_rate * dt);
    else
        fade_ = std::max(want, fade_ - fade_rate * dt);
    // Region enablement (ADR-0742) fades at the same rate.
    for (RegionState& rs : regions_)
        rs.gain = rs.on ? std::min(1.0f, rs.gain + fade_rate * dt) : std::max(0.0f, rs.gain - fade_rate * dt);
    if (fade_ <= 0) {
        // Not simulated; restart from rest when it becomes significant again.
        reset();
        stats_.last_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return;
    }

    // Targets: the anchors' skinned positions this frame.
    bool teleport = false, primed_now = false;
    if (primed_)
        for (std::size_t h = 0; h < handles_.size(); ++h)
            if (math::length(positions[handles_[h].anchor] - prev_target_[h]) > profile_.teleport_distance)
                teleport = true;
    if (!primed_ || teleport) {
        if (primed_ || teleport) reset();
        for (std::size_t h = 0; h < handles_.size(); ++h) {
            prev_target_[h] = positions[handles_[h].anchor];
            handles_[h].x = sag_target(handles_[h], positions); // start settled in this pose
        }
        primed_ = true;
        stats_.reset = true;
        primed_now = true;
    }

    // Colliders in this frame's pose: their samples' skinned positions, hashed (cell = range).
    const bool has_normals = normals.size() >= V;
    const bool use_colliders = has_normals && !colliders_.empty();
    std::uint32_t used = 0;
    for (const RegionState& rs : regions_)
        used |= rs.colliders;
    std::uint32_t contacts = 0;
    for (std::size_t c = 0; use_colliders && c < colliders_.size(); ++c) {
        if (!(used >> c & 1u)) continue;
        ColliderState& cs = colliders_[c];
        const float range = cs.range;
        Grid& g = grids_[c];
        g.head.assign(kGridBuckets, ~0u);
        g.next.resize(cs.samples.size());
        g.item.resize(cs.samples.size());
        cs.lo = Vec3{1e30f, 1e30f, 1e30f};
        cs.hi = Vec3{-1e30f, -1e30f, -1e30f};
        for (std::uint32_t k = 0; k < cs.samples.size(); ++k) {
            const Vec3 p = positions[cs.samples[k]];
            const std::uint32_t bkt = grid_bucket(p, 2 * range);
            g.item[k] = cs.samples[k];
            g.next[k] = g.head[bkt];
            g.head[bkt] = k;
            cs.lo = Vec3{std::min(cs.lo.x, p.x), std::min(cs.lo.y, p.y), std::min(cs.lo.z, p.z)};
            cs.hi = Vec3{std::max(cs.hi.x, p.x), std::max(cs.hi.y, p.y), std::max(cs.hi.z, p.z)};
        }
        cs.lo = cs.lo - Vec3{range, range, range};
        cs.hi = cs.hi + Vec3{range, range, range};
    }
    // Moves p + o back out of the colliders in `mask` so it is no deeper behind the nearest
    // collider sample's tangent plane than p is; returns the summed push normals (zero if none).
    const auto collide = [&](std::uint32_t mask, Vec3 p, Vec3& o) {
        Vec3 pushed{0, 0, 0};
        if (!use_colliders) return pushed;
        for (std::uint32_t m = mask; m; m &= m - 1) {
            const std::size_t c = std::size_t(std::countr_zero(m));
            const ColliderState& cs = colliders_[c];
            const Vec3 q = p + o;
            if (q.x < cs.lo.x || q.y < cs.lo.y || q.z < cs.lo.z || q.x > cs.hi.x || q.y > cs.hi.y || q.z > cs.hi.z)
                continue;
            const Grid& g = grids_[c];
            const float range = cs.range;
            const auto nearest = [&](Vec3 x) {
                float best = range * range;
                std::uint32_t hit = ~0u;
                // Cells are twice `range` wide, so every sample within range lies in the 2x2x2
                // block of cells on x's side of its own cell.
                const float inv = 0.5f / range;
                const float fx = x.x * inv, fy = x.y * inv, fz = x.z * inv;
                const std::int32_t cx = std::int32_t(std::floor(fx)), cy = std::int32_t(std::floor(fy)),
                                   cz = std::int32_t(std::floor(fz));
                const std::int32_t sx = fx - float(cx) < 0.5f ? -1 : 1, sy = fy - float(cy) < 0.5f ? -1 : 1,
                                   sz = fz - float(cz) < 0.5f ? -1 : 1;
                for (int cell = 0; cell < 8; ++cell) {
                    const std::uint32_t bkt =
                        grid_hash(cx + (cell & 1 ? sx : 0), cy + (cell & 2 ? sy : 0), cz + (cell & 4 ? sz : 0));
                    for (std::uint32_t k = g.head[bkt]; k != ~0u; k = g.next[k]) {
                        const Vec3 d = x - positions[g.item[k]];
                        if (const float d2 = math::dot(d, d); d2 < best) best = d2, hit = g.item[k];
                    }
                }
                return hit;
            };
            // The contact plane is taken where the tissue starts (its skinned position), so a large
            // offset cannot tunnel through to the far side of the other limb; the end point's
            // nearest sample is the fallback when the start is out of range.
            std::uint32_t hit = nearest(p);
            if (hit == ~0u) hit = nearest(q);
            if (hit == ~0u) continue;
            const Vec3 s = positions[hit], n = normals[hit];
            const float allowed = std::max(0.0f, -math::dot(p - s, n));
            const float depth = -math::dot(q - s, n);
            if (depth <= allowed + 1e-6f) continue;
            o = o + n * (depth - allowed);
            pushed = pushed + n;
        }
        return pushed;
    };

    const float g_len = math::length(profile_.gravity);
    const Vec3 g_dir = g_len > 0 ? profile_.gravity * (1.0f / g_len) : Vec3{0, 0, 0};
    // Fixed internal rate; a long hitch is clamped (the tissue catches up rather than exploding).
    const float rate = quality_rate(quality_);
    const float h = 1.0f / rate;
    const float frame = std::min(dt, 0.1f);
    // A priming step or dt == 0 only shows the current state.
    const bool advance = !primed_now && frame > 0;
    std::uint32_t steps = 0;
    if (advance) {
        accumulator_ += frame;
        steps = std::uint32_t(accumulator_ / h);
        accumulator_ -= float(steps) * h;
    }
    // The target moves linearly across the frame: x is the offset from it, so its velocity change
    // between frames is an impulse on x (inertia), and within the frame the spring pulls x home.
    for (std::size_t i = 0; advance && i < handles_.size(); ++i) {
        Handle& hd = handles_[i];
        const RegionState& rs = regions_[hd.region];
        const Vec3 target = positions[hd.anchor];
        const Vec3 vel = (target - prev_target_[i]) * (1.0f / frame);
        if (!rs.on && rs.gain <= 0) { // faded-out region: not simulated, restarts at rest
            hd.x = hd.v = Vec3{0, 0, 0};
            prev_velocity_[i] = vel;
            prev_target_[i] = target;
            continue;
        }
        // v is the tissue's velocity relative to its target. When the target speeds up by dv, the
        // tissue lags behind: v -= mass * dv. The first frame after a reset only learns the speed.
        if (have_velocity_) hd.v = hd.v - (vel - prev_velocity_[i]) * rs.mass;
        prev_velocity_[i] = vel;
        prev_target_[i] = target;
        const Vec3 rest_at = sag_target(hd, positions);
        for (std::uint32_t s = 0; s < steps; ++s) {
            const Vec3 d = hd.x - rest_at;
            Vec3 a = d * (-rs.omega * rs.omega) - hd.v * (2.0f * rs.zeta * rs.omega);
            // Piecewise stiffness (ADR-1751): the part hanging below rest along gravity is stiffer.
            if (rs.omega_below != rs.omega && g_len > 0)
                if (const float down = math::dot(d, g_dir); down > 0)
                    a = a - g_dir * (down * (rs.omega_below * rs.omega_below - rs.omega * rs.omega));
            hd.v = hd.v + a * h;
            hd.x = hd.x + hd.v * h;
            const float l = math::length(hd.x);
            if (l > rs.max_offset && l > 0) {
                const Vec3 n = hd.x * (1.0f / l);
                hd.x = n * rs.max_offset;
                const float out = math::dot(hd.v, n);
                if (out > 0) hd.v = hd.v - n * out;
            }
            // Contact is inelastic: the velocity into a collider is removed.
            if (rs.colliders) {
                const Vec3 dir = collide(rs.colliders, target, hd.x);
                if (const float dl = math::length(dir); dl > 0) {
                    const Vec3 n = dir * (1.0f / dl);
                    const float in = math::dot(hd.v, n);
                    if (in < 0) hd.v = hd.v - n * in;
                }
            }
        }
    }
    stats_.substeps = steps;
    if (advance) have_velocity_ = true;

    // Spread over the skin, then keep the tissue from sinking into the body.
    for (std::size_t i = 0; i < vertex_.size(); ++i) {
        Vec3 off{0, 0, 0};
        for (std::uint32_t k = start_[i]; k < start_[i + 1]; ++k)
            off = off + handles_[handle_of_[k]].x * (weight_of_[k] * regions_[handles_[handle_of_[k]].region].gain);
        off = off * fade_;
        const std::uint32_t v = vertex_[i];
        if (has_normals) {
            const float c = math::dot(off, normals[v]);
            const float limit = vertex_compression_[i];
            if (c < -limit) off = off - normals[v] * (c + limit);
        }
        // Low quality keeps contact on the handles only (the spread can then graze the other limb).
        if (vertex_colliders_[i] && quality_ >= Quality::Medium && math::dot(off, off) > kContactSlop * kContactSlop) {
            Vec3 pushed = off;
            collide(vertex_colliders_[i], positions[v], pushed);
            if (math::dot(pushed - off, pushed - off) > 1e-14f) {
                contact_list_.push_back(std::uint32_t(i));
                off = pushed;
            }
        }
        offset_[v] = off;
    }
    // Contact flattens the skin over a few centimetres, not one vertex: a few rounds of projected
    // smoothing over the contact neighbourhood (each offset moves halfway to its neighbours'
    // mean, then the contact constraint is applied again), so the pushed patch blends into the
    // free skin instead of creasing.
    contacts = std::uint32_t(contact_list_.size());
    if (contacts) {
        // The neighbourhood: kContactRings rings around the contacts.
        patch_.clear();
        for (const std::uint32_t i : contact_list_)
            if (!in_patch_[i]) in_patch_[i] = 1, patch_.push_back(i);
        for (std::size_t ring = 0, from = 0; ring < kContactRings; ++ring) {
            const std::size_t to = patch_.size();
            for (std::size_t k = from; k < to; ++k)
                for (std::uint32_t a = adj_start_[patch_[k]]; a < adj_start_[patch_[k] + 1]; ++a)
                    if (!in_patch_[adj_[a]]) in_patch_[adj_[a]] = 1, patch_.push_back(adj_[a]);
            from = to;
        }
        for (const std::uint32_t i : contact_list_)
            in_patch_[i] = 2; // constrained
        for (int iter = 0; iter < kContactIterations; ++iter) {
            for (const std::uint32_t i : patch_) {
                const std::uint32_t n0 = adj_start_[i], n1 = adj_start_[i + 1];
                if (n1 == n0) {
                    smooth_[i] = offset_[vertex_[i]];
                    continue;
                }
                Vec3 m{0, 0, 0};
                for (std::uint32_t a = n0; a < n1; ++a)
                    m = m + offset_[vertex_[adj_[a]]];
                m = m * (1.0f / float(n1 - n0));
                smooth_[i] = (offset_[vertex_[i]] + m) * 0.5f;
            }
            // The patch's outer ring keeps its offset, so the smoothing never spreads past it.
            for (const std::uint32_t i : patch_) {
                const std::uint32_t v = vertex_[i];
                bool edge = false;
                for (std::uint32_t a = adj_start_[i]; a < adj_start_[i + 1] && !edge; ++a)
                    edge = !in_patch_[adj_[a]];
                if (edge) continue;
                Vec3 o = smooth_[i];
                if (has_normals) {
                    const float c = math::dot(o, normals[v]);
                    if (c < -vertex_compression_[i]) o = o - normals[v] * (c + vertex_compression_[i]);
                }
                // Pushed vertices are re-projected every round, the rest of the patch on the last.
                if (vertex_colliders_[i] && (in_patch_[i] == 2 || iter + 1 == kContactIterations))
                    collide(vertex_colliders_[i], positions[v], o);
                offset_[v] = o;
            }
        }
        for (const std::uint32_t i : patch_)
            in_patch_[i] = 0;
        contact_list_.clear();
    }
    for (const std::uint32_t v : vertex_)
        positions[v] = positions[v] + offset_[v];
    stats_.contacts = contacts;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    stats_.last_ms = ms;
    stats_.over_budget = ms > double(profile_.budget_ms) ? stats_.over_budget + 1 : 0;
    if (profile_.budget_frames > 0 && stats_.over_budget >= profile_.budget_frames) budget_off_ = true;
    stats_.budget_off = budget_off_;
}

} // namespace gamut::anatomy::tissue
