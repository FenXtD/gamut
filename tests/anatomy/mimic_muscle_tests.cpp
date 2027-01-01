// MIMIC limb muscle definition (ADR-0698): bellies and grooves on the arms and legs.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {
struct Pair {
    Body on, off;
};
Pair build(const char* preset) {
    mimic::Params p = mimic::find_preset(preset)->design.resolve();
    p.detail.muscle = 1;
    Body on = mimic::generate(p);
    p.detail.muscle = -1;
    return {std::move(on), mimic::generate(p)};
}
const Pair& athletic() {
    static const Pair p = build("athletic_male");
    return p;
}
Vec3 at(const Body& b, std::string_view name) {
    for (const auto& j : b.joints)
        if (j.name == name) return j.world_position;
    FAIL("missing joint");
    return {};
}
float len(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
// Largest displacement of a vertex within `r` of the segment a-b.
float moved_near(const Pair& p, Vec3 a, Vec3 b, float r) {
    float hi = 0;
    const Vec3 ab{b.x - a.x, b.y - a.y, b.z - a.z};
    const float l2 = ab.x * ab.x + ab.y * ab.y + ab.z * ab.z;
    for (std::size_t v = 0; v < p.off.positions.size(); ++v) {
        const Vec3 q = p.off.positions[v];
        const Vec3 aq{q.x - a.x, q.y - a.y, q.z - a.z};
        const float t = std::clamp((aq.x * ab.x + aq.y * ab.y + aq.z * ab.z) / l2, 0.0f, 1.0f);
        const Vec3 c{a.x + t * ab.x - q.x, a.y + t * ab.y - q.y, a.z + t * ab.z - q.z};
        if (len(c) > r) continue;
        const Vec3 o = p.on.positions[v];
        hi = std::max(hi, len(Vec3{o.x - q.x, o.y - q.y, o.z - q.z}));
    }
    return hi;
}
} // namespace

TEST_CASE("MIMIC muscles: the slider shapes the upper arm and calf, not the torso") {
    const Pair& p = athletic();
    REQUIRE(p.on.positions.size() == p.off.positions.size());
    const Body& b = p.off;
    CHECK(moved_near(p, at(b, "UpperArm.L"), at(b, "LowerArm.L"), 0.07f) > 0.003f);
    CHECK(moved_near(p, at(b, "LowerLeg.L"), at(b, "Foot.L"), 0.09f) > 0.003f);
    // The navel area (well away from every limb) does not move.
    const Vec3 h = at(b, "Hips");
    float torso = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const Vec3 q = b.positions[v];
        if (std::fabs(q.x - h.x) < 0.06f && q.y > h.y + 0.08f && q.y < h.y + 0.25f && q.z > h.z) {
            const Vec3 o = p.on.positions[v];
            torso = std::max(torso, len(Vec3{o.x - q.x, o.y - q.y, o.z - q.z}));
        }
    }
    CHECK(torso < 1e-4f);
}

TEST_CASE("MIMIC muscles: left and right limbs mirror") {
    const Pair& p = athletic();
    const Body& b = p.off;
    const float l = moved_near(p, at(b, "UpperLeg.L"), at(b, "LowerLeg.L"), 0.1f);
    const float r = moved_near(p, at(b, "UpperLeg.R"), at(b, "LowerLeg.R"), 0.1f);
    CHECK(l > 0.002f);
    CHECK(r == doctest::Approx(l).epsilon(0.1));
}

TEST_CASE("MIMIC muscles: detail.muscle round-trips and clamps") {
    mimic::Design d;
    d.raw.detail.muscle = 0.5f;
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("detail.muscle 0.5") != std::string::npos);
    CHECK(mimic::parse_text(txt).design.raw.detail.muscle == doctest::Approx(0.5f));
    mimic::SkinDetail s;
    s.muscle = 4;
    CHECK(s.clamped().muscle == doctest::Approx(1.0f));
}

TEST_CASE("MIMIC muscles: the back carries the latissimus and teres (ADR-0699)") {
    // How far the landmarks push the side of the back out (backwards) 20-28 cm below the neck joint,
    // 10-13 cm off the midline, against the same body with the landmark slider at -1.
    const auto lift = [](const char* id) {
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Body on = mimic::generate(p);
        p.detail.landmarks = -1;
        const Body off = mimic::generate(p);
        const Vec3 n = at(on, "Neck");
        float hi = 0;
        for (std::size_t v = 0; v < on.positions.size(); ++v) {
            const Vec3 q = off.positions[v];
            if (q.z < n.z - 0.02f && q.x > n.x + 0.10f && q.x < n.x + 0.13f && q.y < n.y - 0.20f && q.y > n.y - 0.28f)
                hi = std::max(hi, q.z - on.positions[v].z);
        }
        return hi;
    };
    CHECK(lift("athletic_male") > 0.002f);
    CHECK(lift("heavy_male") < lift("athletic_male"));
}

TEST_CASE("MIMIC landmarks: relief on the coarse lower back is smooth across triangles (ADR-0722)") {
    // Landmark relief narrower than MHR's 1-2 cm back triangles used to show them as a hard V and a
    // ridge over the sacrum. Across every back-facing skin edge longer than 10 mm, the relief
    // (landmarks on minus off) changes along all but the steepest 2 % of those edges by under 0.25 mm per mm.
    mimic::Params p = mimic::find_preset("athletic_male")->design.resolve();
    const Body on = mimic::generate(p);
    p.detail.landmarks = -1;
    const Body off = mimic::generate(p);
    REQUIRE(on.positions.size() == off.positions.size());
    const auto& skin = off.parts[0];
    const float hips = at(off, "Hips").y;
    std::vector<float> slopes;
    std::size_t edges = 0;
    for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t a = off.indices[skin.first_index + t + std::uint32_t(e)];
            const std::uint32_t b = off.indices[skin.first_index + t + std::uint32_t((e + 1) % 3)];
            const Vec3 pa = off.positions[a], pb = off.positions[b];
            if (off.normals[a].z > -0.6f || off.normals[b].z > -0.6f) continue;
            if (pa.y < hips - 0.02f || pa.y > hips + 0.2f) continue;
            const float l = len(Vec3{pa.x - pb.x, pa.y - pb.y, pa.z - pb.z});
            if (l < 0.010f) continue;
            const Vec3 da{on.positions[a].x - pa.x, on.positions[a].y - pa.y, on.positions[a].z - pa.z};
            const Vec3 db{on.positions[b].x - pb.x, on.positions[b].y - pb.y, on.positions[b].z - pb.z};
            slopes.push_back(len(Vec3{da.x - db.x, da.y - db.y, da.z - db.z}) / l);
            ++edges;
        }
    REQUIRE(edges > 50);
    std::sort(slopes.begin(), slopes.end());
    const float p98 = slopes[slopes.size() * 98 / 100];
    MESSAGE("lower-back edges ", edges, " 98th percentile relief slope ", p98, " max ", slopes.back());
    CHECK(p98 < 0.25f); // 0.37 without the smoothing, 0.18 with it
}
