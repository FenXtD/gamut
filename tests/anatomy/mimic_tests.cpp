// SPDX-License-Identifier: Apache-2.0
// MIMIC Human (ADR-0610): the MHR-derived base model on the starter layout.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <ostream>
#include <tuple>
#include <set>
#include <string>
#include <unordered_map>

using namespace gamut;

// Sanitizer builds run 10-50x slower; their timing budgets only guard against regressions in kind.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define GAMUT_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define GAMUT_TEST_SANITIZED 1
#endif
#endif
#ifndef GAMUT_TEST_SANITIZED
#define GAMUT_TEST_SANITIZED 0
#endif
using namespace gamut::anatomy;
using math::Vec3;

namespace {

float dist(Vec3 a, Vec3 b) {
    const Vec3 d = a - b;
    return std::sqrt(math::dot(d, d));
}
int joint(const Body& b, std::string_view name) {
    for (std::size_t i = 0; i < b.joints.size(); ++i)
        if (b.joints[i].name == name) return int(i);
    return -1;
}
float yextent(const Body& b, bool top) {
    float m = top ? -1e9f : 1e9f;
    for (const Vec3& p : b.positions) m = top ? std::max(m, p.y) : std::min(m, p.y);
    return m;
}
// Ray-parity inside test along +X with a small skew to avoid edge hits.
bool inside(const Body& b, Vec3 o) {
    const Vec3 d = math::normalize(Vec3{1.0f, 0.0123f, 0.0071f});
    int hits = 0;
    for (std::size_t t = 0; t + 2 < b.indices.size(); t += 3) {
        const Vec3 a = b.positions[b.indices[t]], e1 = b.positions[b.indices[t + 1]] - a, e2 = b.positions[b.indices[t + 2]] - a;
        const Vec3 p = math::cross(d, e2);
        const float det = math::dot(e1, p);
        if (std::fabs(det) < 1e-12f) continue;
        const float inv = 1.0f / det;
        const Vec3 s = o - a;
        const float u = math::dot(s, p) * inv;
        if (u < 0 || u > 1) continue;
        const Vec3 q = math::cross(s, e1);
        const float v = math::dot(d, q) * inv;
        if (v < 0 || u + v > 1) continue;
        if (math::dot(e2, q) * inv > 0) ++hits;
    }
    return hits % 2 == 1;
}
json::Value glb_json(const std::vector<std::uint8_t>& glb) {
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    return json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl)).value();
}

// Float accessor of a GLB (the anatomy writer only emits float animation data).
std::vector<float> accessor_floats(const std::vector<std::uint8_t>& glb, const json::Value& doc, std::int64_t index,
                                   int& components) {
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const std::uint8_t* bin = glb.data() + 20 + jl + 8;
    const json::Value& acc = doc["accessors"][std::size_t(index)];
    const json::Value& view = doc["bufferViews"][std::size_t(acc["bufferView"].as_int())];
    const std::string type = acc["type"].as_string_or("");
    components = type == "SCALAR" ? 1 : type == "VEC3" ? 3 : type == "VEC4" ? 4 : 0;
    REQUIRE(components > 0);
    REQUIRE(acc["componentType"].as_int() == 5126);
    const std::size_t count = std::size_t(acc["count"].as_int());
    const std::size_t stride = std::size_t(view["byteStride"].as_int(0)) ? std::size_t(view["byteStride"].as_int(0))
                                                                         : std::size_t(components) * 4;
    const std::uint8_t* base = bin + view["byteOffset"].as_int(0) + acc["byteOffset"].as_int(0);
    std::vector<float> out(count * std::size_t(components));
    for (std::size_t i = 0; i < count; ++i) std::memcpy(&out[i * std::size_t(components)], base + i * stride, std::size_t(components) * 4);
    return out;
}

// Closest distance from p to triangle abc (Ericson, Real-Time Collision Detection 5.1.5).
float point_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return dist(p, a);
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return dist(p, b);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return dist(p, a + ab * (d1 / (d1 - d3)));
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return dist(p, c);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return dist(p, a + ac * (d2 / (d2 - d6)));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return dist(p, b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))));
    const float den = 1.0f / (va + vb + vc);
    return dist(p, a + ab * (vb * den) + ac * (vc * den));
}
float surface_distance(const Body& b, Vec3 p) {
    float best = 1e9f;
    for (std::size_t t = 0; t + 2 < b.indices.size(); t += 3)
        best = std::min(best, point_triangle(p, b.positions[b.indices[t]], b.positions[b.indices[t + 1]], b.positions[b.indices[t + 2]]));
    return best;
}

} // namespace

TEST_CASE("MIMIC: the embedded model loads with the baked topology") {
    // First MIMIC call in this binary (tests run in file order): it parses the embedded asset.
    const auto t0 = std::chrono::steady_clock::now();
    const mimic::Info& i = mimic::info();
    const double load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("MIMIC asset load " << load_ms << " ms");
#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED
    CHECK(load_ms < 50.0);
#endif
    // 19,455 baked + forefoot (ADR-0642), fingertip (ADR-0643), navel and nipple (ADR-0646) and
    // chest (ADR-0687) and nostril (ADR-1511, ADR-1528) refinement
    CHECK(i.vertices == 32404);
    CHECK(i.positions == 31224);
    CHECK(i.triangles == 62444);
    CHECK(i.rest_height_m == doctest::Approx(1.7342).epsilon(0.001));
    CHECK(mimic::identity_names().size() == mimic::kIdentityCount);
    CHECK(mimic::facs_names().size() == mimic::kFacsCount);
    CHECK(mimic::facs_names()[24] == "jawDrop");
}

namespace {
// Clefts in the forefoot's section a metres ahead of the toe joint (along the foot, foot joint to
// toe joint, on the floor plane): dips of the section's height to under 80% of the toe on each side.
int toe_clefts(const Body& b, int side, float a0) {
    Vec3 f{}, t{};
    for (const Joint& j : b.joints) {
        if (j.name == (side ? "Foot.R" : "Foot.L")) f = j.world_position;
        if (j.name == (side ? "Toe.R" : "Toe.L")) t = j.world_position;
    }
    Vec3 fw{t.x - f.x, 0, t.z - f.z};
    const float n = std::sqrt(fw.x * fw.x + fw.z * fw.z);
    fw = {fw.x / n, 0, fw.z / n};
    const Vec3 lat{fw.z, 0, -fw.x};
    const auto along = [&](Vec3 p) { return (p.x - t.x) * fw.x + (p.z - t.z) * fw.z; };
    const auto across = [&](Vec3 p) { return (p.x - t.x) * lat.x + (p.z - t.z) * lat.z; };
    constexpr int kBins = 60; // 2 mm bins over +-6 cm
    std::vector<float> lo(kBins, 1.0f), hi(kBins, -1.0f);
    const auto& I = b.indices;
    const auto& P = b.positions;
    for (std::size_t q = 0; q + 2 < I.size(); q += 3)
        for (std::size_t k = 0; k < 3; ++k) {
            const Vec3 a = P[I[q + k]], c = P[I[q + (k + 1) % 3]];
            const float da = along(a) - a0, dc = along(c) - a0;
            if ((da > 0) == (dc > 0) || a.y > 0.06f) continue;
            const float u = da / (da - dc);
            const float l = across(a) + (across(c) - across(a)) * u, y = a.y + (c.y - a.y) * u;
            const int bi = int((l + 0.06f) / 0.002f);
            if (bi < 0 || bi >= kBins) continue;
            lo[std::size_t(bi)] = std::min(lo[std::size_t(bi)], y);
            hi[std::size_t(bi)] = std::max(hi[std::size_t(bi)], y);
        }
    int clefts = 0;
    bool in = false;
    for (int i = 0; i < kBins; ++i) {
        const auto th = [&](int j) { return hi[std::size_t(j)] > lo[std::size_t(j)] ? hi[std::size_t(j)] - lo[std::size_t(j)] : 0.0f; };
        if (th(i) < 0.004f) {
            in = false;
            continue;
        }
        float l = 0, r = 0;
        for (int j = std::max(0, i - 5); j < i; ++j) l = std::max(l, th(j));
        for (int j = i + 1; j < std::min(kBins, i + 6); ++j) r = std::max(r, th(j));
        const bool c = th(i) < 0.8f * l && th(i) < 0.8f * r;
        if (c && !in) ++clefts;
        in = c;
    }
    return clefts;
}
} // namespace

TEST_CASE("MIMIC: the feet have five sculpted toes (ADR-0642)") {
    // D1 of docs/MIMIC_FOUNDATION.md: the MHR base foot is a mitten. The forefoot is refined and
    // sculpted into five digits; sections through the toes show the clefts between them, and the
    // ball of the foot (behind the toe joint) stays one piece.
    for (const std::uint64_t seed : {0ull, 7ull}) {
        const Body b = mimic::generate((seed ? mimic::random(seed) : mimic::Design{}).resolve());
        for (int side = 0; side < 2; ++side) {
            CAPTURE(seed);
            CAPTURE(side);
            // The ball: 1 cm behind MHR's single toe joint (ADR-0647). With the MakeHuman forefoot the
            // metatarsal heads follow the real oblique line, the fifth 2-3 cm behind the second, so
            // the 4-5 cleft reaches the toe joint's own section.
            CHECK(toe_clefts(b, side, -0.010f) == 0);
            int most = 0;
            for (float a = 0.020f; a <= 0.047f; a += 0.003f) most = std::max(most, toe_clefts(b, side, a));
            CHECK(most >= 3);
        }
    }
}

TEST_CASE("MIMIC: each nostril opens under the nose between the columella and the alar rim (ADR-1528)") {
    // Through the middle of each naris (9.5 mm behind the tip, 6.5 mm out) the lowest skin is the
    // vestibule's roof, well above the columella at the midline and the columella's side, so the
    // opening lies on the nasal base, not in the side of the ala (the ADR-1511 carve sat 9 mm out).
    for (const char* id : {"average_female", "athletic_female", "average_male"}) {
        CAPTURE(id);
        const mimic::Preset* pr = mimic::find_preset(id);
        REQUIRE(pr);
        const Body b = mimic::generate(pr->design.resolve());
        math::Vec3 eyes{0, 0, 0};
        int ne = 0;
        for (const BodyPart& p : b.parts)
            if (p.name == "eye_sclera")
                for (std::uint32_t i = 0; i < p.index_count; ++i) eyes = eyes + b.positions[b.indices[p.first_index + i]], ++ne;
        REQUIRE(ne > 0);
        eyes = eyes * (1.0f / float(ne));
        const BodyPart& skin = b.parts[0];
        math::Vec3 tip{0, 0, -1e9f};
        for (std::uint32_t i = 0; i < skin.index_count; ++i) {
            const math::Vec3 q = b.positions[b.indices[skin.first_index + i]];
            if (std::abs(q.x - eyes.x) < 0.004f && q.y < eyes.y - 0.015f && q.y > eyes.y - 0.07f && q.z > tip.z) tip = q;
        }
        const auto lowest = [&](float dx) { // mm above the tip of the lowest skin in a 1.5 mm column
            float y = 1e9f;
            for (std::uint32_t i = 0; i < skin.index_count; ++i) {
                const math::Vec3 q = b.positions[b.indices[skin.first_index + i]];
                if (std::hypot(q.x - eyes.x - dx, q.z - (tip.z - 0.0095f)) < 0.0015f && q.y > tip.y - 0.025f && q.y < tip.y + 0.005f)
                    y = std::min(y, q.y);
            }
            return (y - tip.y) * 1e3f;
        };
        const float columella = lowest(0.0f);
        for (const float sx : {1.0f, -1.0f}) {
            CAPTURE(sx);
            const float naris = lowest(sx * 0.0065f), inner = lowest(sx * 0.004f);
            CHECK(naris - columella > 3.5f);
            CHECK(naris - inner > 2.0f);
        }
        CHECK(std::abs(lowest(0.0065f) - lowest(-0.0065f)) < 0.5f);
    }
}

TEST_CASE("MIMIC: fingertips carry glossy nail plates on the back, not the pad (ADR-0643)") {
    // D3 of docs/MIMIC_FOUNDATION.md: the skin bake paints a nail plate (low roughness) on the
    // dorsal side of every distal finger segment; the pad under it stays skin.
    Body b = mimic::generate(mimic::Design{}.resolve());
    mimic::BakeOptions o;
    o.skin_size = 1024;
    o.eye_size = 128;
    REQUIRE(mimic::bake_materials(b, {}, o));
    const BodyPart& skin = b.parts[0];
    const Texture& orm = b.textures[std::size_t(skin.orm_texture)];
    const auto rough = [&](std::array<float, 2> uv) {
        const std::uint32_t x = std::min(orm.width - 1, std::uint32_t(uv[0] * float(orm.width)));
        const std::uint32_t y = std::min(orm.height - 1, std::uint32_t(uv[1] * float(orm.height)));
        return float(orm.rgba[(std::size_t(y) * orm.width + x) * 4 + 1]) / 255.0f;
    };
    std::vector<std::uint8_t> is_skin(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < skin.index_count; ++i) is_skin[b.indices[skin.first_index + i]] = 1;
    for (const char* side : {".L", ".R"})
        for (const char* f : {"Thumb", "Index", "Middle", "Ring", "Pinky"}) {
            CAPTURE(f);
            CAPTURE(side);
            const Vec3 j2 = b.joints[std::size_t(joint(b, std::string(f) + "2" + side))].world_position;
            const Vec3 j3 = b.joints[std::size_t(joint(b, std::string(f) + "3" + side))].world_position;
            const Vec3 along = math::normalize(j3 - j2);
            int glossy = 0, matte = 0;
            for (std::size_t v = 0; v < b.positions.size(); ++v) {
                const Vec3 d = b.positions[v] - j3;
                if (!is_skin[v] || math::dot(d, along) < 0.004f || math::length(d) > 0.03f) continue;
                const float r = rough(b.uvs[v]);
                glossy += r < 0.4f;
                matte += r > 0.5f;
            }
            CHECK(glossy >= 4); // the plate
            CHECK(matte >= 4);  // the pad and the sides
        }
    // No plate on the palm or the back of the hand.
    for (const char* h : {"Hand.L", "Hand.R"}) {
        const Vec3 c = b.joints[std::size_t(joint(b, h))].world_position;
        int glossy = 0;
        for (std::size_t v = 0; v < b.positions.size(); ++v)
            if (is_skin[v] && math::length(b.positions[v] - c) < 0.04f) glossy += rough(b.uvs[v]) < 0.4f;
        CHECK(glossy == 0);
    }
}

TEST_CASE("MIMIC: the default body is valid, closed and on the starter layout") {
    const Body b = mimic::generate();
    CHECK(b.model == Model::Mimic);
    const auto issues = validate(b);
    for (const auto& s : issues) MESSAGE(s);
    CHECK(issues.empty());
    CHECK(yextent(b, false) == doctest::Approx(0.0f).epsilon(1e-6));
    CHECK(b.height_m == doctest::Approx(mimic::info().rest_height_m).epsilon(1e-5));
    // Same joint names, parents and rest rotations as every other Gamut body, so the starter
    // clips, controllers and ragdolls apply unchanged.
    const auto ref = skeleton(BodyParams{});
    REQUIRE(b.joints.size() == ref.size());
    for (std::size_t j = 0; j < ref.size(); ++j) {
        CHECK(b.joints[j].name == ref[j].name);
        CHECK(b.joints[j].parent == ref[j].parent);
        const math::Quat a = b.joints[j].rotation, c = ref[j].rotation;
        CHECK(std::fabs(a.x * c.x + a.y * c.y + a.z * c.z + a.w * c.w) == doctest::Approx(1.0f).epsilon(1e-5));
    }
    // Local translations reproduce the world positions.
    for (const Joint& j : b.joints) {
        if (j.parent < 0) continue;
        const Joint& p = b.joints[std::size_t(j.parent)];
        CHECK(dist(p.world_position + p.world_rotation.rotate(j.translation), j.world_position) < 1e-5f);
    }
    CHECK(b.sockets.size() == 8);
    // Anatomical landmarks (metres): eyes in the head, hands at the hip, feet under the hips.
    const Vec3 eye = b.joints[std::size_t(joint(b, "Eye.L"))].world_position;
    CHECK(eye.x > 0.025f);
    CHECK(eye.x < 0.04f);
    CHECK(eye.y > 1.55f);
    const Vec3 hand = b.joints[std::size_t(joint(b, "Hand.L"))].world_position;
    CHECK(hand.y > 0.9f);
    CHECK(hand.y < 1.1f);
}

TEST_CASE("MIMIC: the C++ generator matches the float64 bake reference") {
    // Produced by tools/anatomy/bake_mimic.py's own reposed arrays (float64, before int16
    // quantisation) for this identity; see docs/MIMIC.md "Parity fixture".
    mimic::Params p;
    p.identity[0] = 1.5f;
    p.identity[3] = -1.0f;
    p.identity[20] = 2.0f;
    p.identity[41] = 1.0f;
    const Body b = mimic::generate(p);
    struct Ref {
        std::uint32_t i;
        Vec3 p;
    };
    const Ref verts[] = {
        {0, {0.079998f, 1.582272f, 0.037062f}},
        {1234, {0.055534f, 1.653334f, 0.112773f}},
        // Beside the nose: the bake reference plus the ADR-2635 GNM nose graft's displacement
        // here, (0.015, -0.005, -0.026) mm.
        {5000, {-0.007961f, 1.612770f, 0.147231f}},
        {9876, {0.571251f, 0.949483f, -0.045932f}},
        {12000, {0.147796f, 0.563330f, -0.024415f}},
        {15555, {-0.532351f, 0.967391f, -0.034461f}},
        // Forefoot sole vertex: the bake reference plus this position's ADR-0647 MakeHuman
        // forefoot displacement (-3.239, 0.109, 0.483) mm, which the generator adds at rest.
        {19000, {-0.139721f, 0.008231f, 0.158831f}},
    };
    for (const Ref& r : verts) CHECK(dist(b.positions[r.i], r.p) < 2e-5f);
    const Ref joints[] = {
        {0, {-0.000039f, 0.928875f, 0.001288f}}, {4, {0.0f, 1.539144f, 0.033622f}},
        {8, {0.514647f, 1.024047f, -0.032292f}}, {58, {0.034657f, 1.634341f, 0.104305f}},
    };
    for (const Ref& r : joints) CHECK(dist(b.joints[r.i].world_position, r.p) < 2e-5f);
    CHECK(b.height_m == doctest::Approx(1.743988f).epsilon(1e-4));
}

TEST_CASE("MIMIC: proportions match the float64 bake reference") {
    // tools/anatomy/bake_mimic.py --fixture, "proportion fixture": linear bases plus the exact
    // hand scale on top of the identity above (docs/MIMIC.md "Parity fixture").
    mimic::Params p;
    p.identity[0] = 1.5f;
    p.identity[3] = -1.0f;
    p.identity[20] = 2.0f;
    p.identity[41] = 1.0f;
    const auto set = [&](std::string_view n, float v) {
        const int i = mimic::proportion_index(n);
        REQUIRE(i >= 0);
        p.proportions[std::size_t(i)] = v;
    };
    set("uparms", 0.5f);
    set("uplegs", -0.3f);
    set("shoulder_width", 0.1f);
    set("l_index2_length", 0.2f);
    set("r_thumb1_length", -0.3f);
    set("r_hands", 0.15f);
    const Body b = mimic::generate(p);
    struct Ref {
        std::uint32_t i;
        Vec3 p;
    };
    const Ref verts[] = {
        {0, {0.079998f, 1.552346f, 0.037062f}},      {1234, {0.055534f, 1.623409f, 0.112773f}},
        {5000, {-0.007961f, 1.582845f, 0.147231f}},  {9876, {0.613387f, 0.881266f, -0.045841f}},
        {12000, {0.146935f, 0.56005f, -0.026092f}},  {15555, {-0.576414f, 0.892737f, -0.03435f}},
        {19000, {-0.138754f, 0.008231f, 0.156946f}}, // plus the ADR-0647 forefoot displacement
        // 5000 includes the ADR-2635 nose graft displacement, as in the test above.

    };
    for (const Ref& r : verts) CHECK(dist(b.positions[r.i], r.p) < 3e-5f);
    const Ref joints[] = {
        {7, {0.386853f, 1.162318f, -0.033656f}},  {12, {-0.556782f, 0.955829f, -0.032201f}},
        {14, {0.091424f, 0.494776f, 0.041008f}},  {28, {0.618759f, 0.854639f, -0.005933f}},
        {43, {-0.53872f, 0.893404f, 0.023879f}},  {48, {-0.615193f, 0.88596f, -0.03209f}},
    };
    for (const Ref& r : joints) CHECK(dist(b.joints[r.i].world_position, r.p) < 3e-5f);
    CHECK(b.height_m == doctest::Approx(1.714063f).epsilon(1e-4));
}

TEST_CASE("MIMIC: proportion controls lengthen the bones they name, per finger and per side") {
    const auto list = mimic::proportions();
    REQUIRE(list.size() == mimic::kProportionCount);
    for (std::size_t i = 0; i < list.size(); ++i) {
        CHECK(list[i].min <= 0.0f);
        CHECK(list[i].max >= 0.0f);
        CHECK(mimic::proportion_index(list[i].name) == int(i));
    }
    CHECK(mimic::proportion_index("nope") == -1);
    const auto info = [&](std::string_view n) { return list[std::size_t(mimic::proportion_index(n))]; };
    CHECK(info("eye_width").max == 0.0f); // MHR fixes these
    CHECK(info("uparms").max == doctest::Approx(1.0f));
    CHECK(info("r_index1_length").max == doctest::Approx(0.5f));

    const Body base = mimic::generate();
    const auto bone = [](const Body& b, std::string_view a, std::string_view c) {
        return dist(b.joints[std::size_t(joint(b, a))].world_position, b.joints[std::size_t(joint(b, c))].world_position);
    };
    const auto with = [](std::string_view n, float v) {
        mimic::Params p;
        p.proportions[std::size_t(mimic::proportion_index(n))] = v;
        return mimic::generate(p);
    };
    // Upper arm: MHR moves the elbow 10 cm per unit along the bone.
    const Body arms = with("uparms", 1.0f);
    CHECK(bone(arms, "UpperArm.L", "LowerArm.L") - bone(base, "UpperArm.L", "LowerArm.L") == doctest::Approx(0.10f).epsilon(0.02));
    CHECK(bone(arms, "UpperArm.R", "LowerArm.R") - bone(base, "UpperArm.R", "LowerArm.R") == doctest::Approx(0.10f).epsilon(0.02));
    CHECK(bone(arms, "LowerArm.L", "Hand.L") == doctest::Approx(bone(base, "LowerArm.L", "Hand.L")).epsilon(1e-4));
    // Clamped to MHR's limit.
    const Body over = with("uparms", 10.0f);
    CHECK(dist(over.joints[std::size_t(joint(over, "Hand.L"))].world_position,
               arms.joints[std::size_t(joint(arms, "Hand.L"))].world_position) < 1e-6f);
    // One phalanx of one finger on one side. MHR's "<finger>2_length" translates joint 2 along
    // its own axis, which points back toward the knuckle: +1 shortens the proximal phalanx
    // (knuckle 1 -> 2) by 1 cm and nothing else moves.
    const Body finger = with("l_index2_length", 0.25f);
    CHECK(bone(base, "Index1.L", "Index2.L") - bone(finger, "Index1.L", "Index2.L") == doctest::Approx(0.0025f).epsilon(0.02));
    CHECK(bone(finger, "Index2.L", "Index3.L") == doctest::Approx(bone(base, "Index2.L", "Index3.L")).epsilon(1e-4));
    CHECK(bone(finger, "Middle2.L", "Middle3.L") == doctest::Approx(bone(base, "Middle2.L", "Middle3.L")).epsilon(1e-4));
    CHECK(bone(finger, "Index2.R", "Index3.R") == doctest::Approx(bone(base, "Index2.R", "Index3.R")).epsilon(1e-4));
    float far = 0;
    for (std::size_t v = 0; v < base.positions.size(); ++v)
        if (base.positions[v].x < 0.3f) far = std::max(far, dist(base.positions[v], finger.positions[v]));
    CHECK(far < 1e-4f); // the other hand and the trunk are untouched (floor shift aside)
    // Hand scale is 2^s about the wrist, exactly.
    const Body hand = with("r_hands", 0.2f);
    CHECK(bone(hand, "Hand.R", "Middle1.R") / bone(base, "Hand.R", "Middle1.R") == doctest::Approx(std::exp2(0.2f)).epsilon(1e-4));
    CHECK(bone(hand, "Middle2.R", "Middle3.R") / bone(base, "Middle2.R", "Middle3.R") == doctest::Approx(std::exp2(0.2f)).epsilon(1e-4));
    CHECK(bone(hand, "Hand.L", "Middle1.L") == doctest::Approx(bone(base, "Hand.L", "Middle1.L")).epsilon(1e-4));
}

TEST_CASE("MIMIC: extreme proportions stay valid, closed and skinnable") {
    for (const bool high : {true, false}) {
        mimic::Params p;
        const auto list = mimic::proportions();
        for (std::size_t i = 0; i < list.size(); ++i) p.proportions[i] = high ? list[i].max : list[i].min;
        p.identity[0] = high ? 2.0f : -2.0f;
        const Body b = mimic::generate(p);
        INFO((high ? "all at max" : "all at min"));
        const auto issues = validate(b);
        for (const auto& s : issues) MESSAGE(s);
        CHECK(issues.empty());
        for (const Joint& j : b.joints) {
            if (j.name.starts_with("Eye")) continue;
            INFO("joint " << j.name);
            CHECK(inside(b, j.world_position));
        }
        for (const PoseInfo& pi : poses()) {
            const auto P = pose(b.joints, pi.id);
            REQUIRE(P.has_value());
            std::vector<Vec3> pos, nrm;
            skin(b, *P, pos, nrm);
            for (const Vec3& q : pos) CHECK(std::isfinite(q.x + q.y + q.z));
        }
    }
}

TEST_CASE("MIMIC: height scaling is exact and identities stay valid with joints inside") {
    for (const float h : {150.0f, 172.0f, 195.0f}) {
        mimic::Params p;
        p.height_cm = h;
        const Body b = mimic::generate(p);
        CHECK(yextent(b, true) == doctest::Approx(h * 0.01f).epsilon(1e-4));
        CHECK(b.model_scale == doctest::Approx(h * 0.01f / mimic::info().rest_height_m).epsilon(1e-4));
    }
    // A deterministic spread of identities two standard deviations out.
    std::uint32_t seed = 12345;
    const auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 8) / float(1u << 24) * 2.0f - 1.0f;
    };
    for (int k = 0; k < 4; ++k) {
        mimic::Params p;
        for (float& c : p.identity) c = 2.0f * rnd();
        const Body b = mimic::generate(p);
        const auto issues = validate(b);
        for (const auto& s : issues) MESSAGE(s);
        CHECK(issues.empty());
        for (const Joint& j : b.joints) {
            // Joints near the skin surface (eyes sit under the sculpted lids) are allowed to
            // touch it; the trunk, limb and finger joints must be inside the body.
            if (j.name.starts_with("Eye")) continue;
            INFO("identity " << k << " joint " << j.name);
            CHECK(inside(b, j.world_position));
        }
    }
}

TEST_CASE("MIMIC: identity components change the body they name") {
    const Body base = mimic::generate();
    mimic::Params p;
    p.identity[20] = 2.5f; // first head component
    const Body head = mimic::generate(p);
    float head_move = 0, foot_move = 0;
    const int head_j = joint(base, "Head");
    for (std::size_t v = 0; v < base.positions.size(); ++v) {
        const float d = dist(base.positions[v], head.positions[v]);
        if (base.joints[base.skin_joints[v][0]].name == base.joints[std::size_t(head_j)].name) head_move = std::max(head_move, d);
        if (base.positions[v].y < 0.1f) foot_move = std::max(foot_move, d);
    }
    CHECK(head_move > 0.004f);
    CHECK(foot_move < 0.002f);
}

TEST_CASE("MIMIC: ARKit expressions come from the FACS shapes and keep the surface closed") {
    const Body b = mimic::generate();
    const auto shapes = expressions(b);
    REQUIRE(shapes.size() == expression_names().size());
    for (std::size_t i = 0; i < shapes.size(); ++i) {
        CHECK(shapes[i].name == expression_names()[i]);
        CHECK(!mimic::arkit_recipe(shapes[i].name).empty());
        CHECK(!shapes[i].indices.empty());
        CHECK(std::is_sorted(shapes[i].indices.begin(), shapes[i].indices.end()));
        CHECK(shapes[i].position_deltas.size() == shapes[i].indices.size());
        CHECK(shapes[i].normal_deltas.size() == shapes[i].indices.size());
    }
    const auto find = [&](std::string_view n) -> const Expression& {
        for (const auto& e : shapes)
            if (e.name == n) return e;
        FAIL("missing shape");
        return shapes[0];
    };
    const auto peak = [](const Expression& e) {
        float m = 0;
        for (const Vec3& d : e.position_deltas) m = std::max(m, std::sqrt(math::dot(d, d)));
        return m;
    };
    const auto centroid_x = [&](const Expression& e) {
        double s = 0, w = 0;
        for (std::size_t k = 0; k < e.indices.size(); ++k) {
            const float m = std::sqrt(math::dot(e.position_deltas[k], e.position_deltas[k]));
            s += double(b.positions[e.indices[k]].x) * m;
            w += m;
        }
        return w > 0 ? float(s / w) : 0.0f;
    };
    CHECK(peak(find("jawOpen")) > 0.03f);       // MHR's jaw drop opens the mouth ~4 cm
    CHECK(peak(find("eyeBlinkLeft")) > 0.006f); // the upper lid travels most of the eye
    CHECK(centroid_x(find("eyeBlinkLeft")) > 0.02f);
    CHECK(centroid_x(find("eyeBlinkRight")) < -0.02f);
    CHECK(centroid_x(find("mouthSmileLeft")) > 0.015f);
    // Shapes stay on the head.
    for (const auto& e : shapes)
        for (std::size_t k = 0; k < e.indices.size(); ++k)
            if (dist(e.position_deltas[k], Vec3{0, 0, 0}) > 1e-4f) CHECK(b.positions[e.indices[k]].y > 1.35f);

    // A full-weight mix keeps a closed, finite surface.
    std::vector<float> w(shapes.size(), 0.0f);
    for (std::size_t i = 0; i < shapes.size(); ++i)
        if (shapes[i].name == "jawOpen" || shapes[i].name == "mouthSmileLeft" || shapes[i].name == "eyeBlinkRight") w[i] = 1.0f;
    Body expressed = b;
    apply_expressions(b, shapes, w, expressed.positions, expressed.normals);
    CHECK(validate(expressed).empty());

    // FACS shapes scale with the body.
    mimic::Params tall;
    tall.height_cm = 200;
    const Body t = mimic::generate(tall);
    const auto f = mimic::facs(t);
    REQUIRE(f.size() == mimic::kFacsCount);
    const auto fb = mimic::facs(b);
    CHECK(peak(f[24]) == doctest::Approx(peak(fb[24]) * t.model_scale).epsilon(1e-3));
}

TEST_CASE("MIMIC: starter poses skin cleanly") {
    const Body b = mimic::generate();
    for (const PoseInfo& pi : poses()) {
        const auto P = pose(b.joints, pi.id);
        REQUIRE(P.has_value());
        std::vector<Vec3> pos, nrm;
        skin(b, *P, pos, nrm);
        REQUIRE(pos.size() == b.positions.size());
        float ymin = 1e9f;
        for (const Vec3& q : pos) {
            CHECK(std::isfinite(q.x + q.y + q.z));
            ymin = std::min(ymin, q.y);
        }
        INFO("pose " << pi.id);
        CHECK(ymin > -0.06f);
    }
    // T-pose lifts the hands to shoulder height.
    const auto T = pose(b.joints, "t_pose");
    REQUIRE(T.has_value());
    const float hand_y = T->world_position[std::size_t(joint(b, "Hand.L"))].y;
    const float arm_y = T->world_position[std::size_t(joint(b, "UpperArm.L"))].y;
    CHECK(std::fabs(hand_y - arm_y) < 0.08f);
}

TEST_CASE("MIMIC: the GLB carries the model, its expressions and the starter clips") {
    const Body b = mimic::generate();
    std::vector<std::uint8_t> clips;
    {
        std::ifstream f(GAMUT_SOURCE_DIR "/engine/project/data/characters/gamut_mannequin_m.glb", std::ios::binary);
        clips.assign(std::istreambuf_iterator<char>(f), {});
    }
    REQUIRE(!clips.empty());
    const auto glb = write_glb(b, "MIMIC Human", clips);
    REQUIRE(glb.size() > 1000);
    const json::Value doc = glb_json(glb);
    // One primitive per material part (skin first, then the eyes), sharing the vertex streams
    // and, as glTF requires, the same morph targets.
    const auto& prims = (*doc.find("meshes")).as_array()[0].find("primitives")->as_array();
    REQUIRE(prims.size() == b.parts.size());
    REQUIRE(prims.size() == 19);
    const json::Value& prim = prims[0];
    const std::size_t pos = std::size_t(prim.find("attributes")->find("POSITION")->as_number());
    CHECK(doc.find("accessors")->as_array()[pos].find("count")->as_number() == double(b.positions.size()));
    REQUIRE(prim.find("targets"));
    CHECK(prim.find("targets")->as_array().size() == expression_names().size() + poses().size() - 1);
    // Pose correctives (ADR-0621): one morph target per non-rest preset after the expressions,
    // driven to 1 by its Pose_* clip (both keys, every other weight 0).
    const auto& names = (*doc.find("meshes")).as_array()[0].find("extras")->find("targetNames")->as_array();
    REQUIRE(names.size() == expression_names().size() + poses().size() - 1);
    const std::size_t squat_target = expression_names().size() + 4;
    CHECK(names[squat_target].as_string() == "corrective_squat");
    bool squat_clip = false;
    for (const json::Value& a : doc.find("animations")->as_array()) {
        if (a.find("name")->as_string() != "Pose_Squat") continue;
        for (const json::Value& ch : a.find("channels")->as_array()) {
            if (ch.find("target")->find("path")->as_string() != "weights") continue;
            CHECK(ch.find("target")->find("node")->as_number() == 1.0);
            const json::Value& smp = a.find("samplers")->as_array()[std::size_t(ch.find("sampler")->as_number())];
            int comps = 0;
            const std::vector<float> wv = accessor_floats(glb, doc, smp.find("output")->as_int(), comps);
            REQUIRE(wv.size() == names.size() * 2);
            for (std::size_t t = 0; t < wv.size(); ++t) CHECK(wv[t] == (t % names.size() == squat_target ? 1.0f : 0.0f));
            squat_clip = true;
        }
    }
    CHECK(squat_clip);
    const auto& mats = doc.find("materials")->as_array();
    REQUIRE(mats.size() == prims.size());
    CHECK(mats[0].find("name")->as_string() == "MIMIC Human_Skin");
    std::size_t index_sum = 0;
    for (std::size_t k = 0; k < prims.size(); ++k) {
        CHECK(std::size_t(prims[k].find("attributes")->find("POSITION")->as_number()) == pos);
        CHECK(std::size_t(prims[k].find("material")->as_number()) == k);
        REQUIRE(prims[k].find("targets"));
        CHECK(prims[k].find("targets")->as_array().size() == expression_names().size() + poses().size() - 1);
        index_sum += std::size_t(doc.find("accessors")->as_array()[std::size_t(prims[k].find("indices")->as_number())].find("count")->as_number());
    }
    CHECK(index_sum == b.indices.size());
    CHECK(mats[5].find("name")->as_string() == "MIMIC Human_EyeCornea");
    CHECK(mats[5].find("alphaMode")->as_string() == "BLEND");
    // Material profiles (ADR-0619): wet clearcoat on the cornea, diffuse transmission through skin
    // and teeth, declared as used (not required) extensions.
    const auto ext = [&](std::size_t k, const char* name) -> const json::Value* {
        const json::Value* e = mats[k].find("extensions");
        return e ? e->find(name) : nullptr;
    };
    REQUIRE(ext(5, "KHR_materials_clearcoat"));
    CHECK(ext(5, "KHR_materials_clearcoat")->find("clearcoatFactor")->as_number() == doctest::Approx(1.0));
    CHECK(ext(5, "KHR_materials_clearcoat")->find("clearcoatRoughnessFactor")->as_number() < 0.05);
    // ADR-1509: the cornea is a clear refracting lens for viewers that read transmission and IOR.
    REQUIRE(ext(5, "KHR_materials_transmission"));
    CHECK(ext(5, "KHR_materials_transmission")->find("transmissionFactor")->as_number() == doctest::Approx(1.0));
    REQUIRE(ext(5, "KHR_materials_ior"));
    CHECK(ext(5, "KHR_materials_ior")->find("ior")->as_number() == doctest::Approx(1.376));
    REQUIRE(ext(0, "KHR_materials_diffuse_transmission"));
    const auto& skin_tint = ext(0, "KHR_materials_diffuse_transmission")->find("diffuseTransmissionColorFactor")->as_array();
    CHECK(skin_tint[0].as_number() > skin_tint[1].as_number()); // red light travels furthest in skin
    CHECK(skin_tint[1].as_number() > skin_tint[2].as_number());
    std::size_t profiled = 0;
    for (std::size_t k = 0; k < mats.size(); ++k) {
        CHECK(!mats[k].find("extensionsRequired"));
        profiled += mats[k].find("extensions") != nullptr;
        if (b.parts[k].name.starts_with("teeth_")) CHECK(ext(k, "KHR_materials_diffuse_transmission"));
        if (b.parts[k].name == "tongue") CHECK(ext(k, "KHR_materials_clearcoat"));
        if (b.parts[k].name.starts_with("eye_occlusion") || b.parts[k].name == "eye_brows") CHECK(!mats[k].find("extensions"));
    }
    CHECK(profiled == 11);
    REQUIRE(doc.find("extensionsUsed"));
    CHECK(doc.find("extensionsUsed")->as_array().size() == 5);
    REQUIRE(ext(0, "KHR_materials_sheen")); // peach fuzz (ADR-1510)
    CHECK(ext(0, "KHR_materials_sheen")->find("sheenRoughnessFactor")->as_number() == doctest::Approx(0.35));
    CHECK(doc.find("skins")->as_array()[0].find("joints")->as_array().size() == 60);
    REQUIRE(doc.find("animations"));
    CHECK(doc.find("animations")->as_array().size() > 10);
}

namespace {
// The eye surface (ADR-0611) of a body: its eyeball triangles (sclera, iris, pupil, cornea),
// ray-cast from the eye joint. extent(u, yaw, pitch) is the farthest hit along unit u with the
// eye turned by (yaw, pitch) about the joint; 0 when the ray misses.
struct EyeProbe {
    Vec3 pivot;
    std::vector<Vec3> ball; // eyeball vertices relative to the pivot
    std::vector<std::array<Vec3, 3>> tris;
    [[nodiscard]] float extent(Vec3 u, float yaw, float pitch) const {
        // Turning the eye by R equals casting R^-1 u at the resting eye.
        const Vec3 q{u.x, u.y * std::cos(pitch) + u.z * std::sin(pitch), -u.y * std::sin(pitch) + u.z * std::cos(pitch)};
        const Vec3 d{q.x * std::cos(yaw) - q.z * std::sin(yaw), q.y, q.x * std::sin(yaw) + q.z * std::cos(yaw)};
        float best = 0;
        for (const auto& t : tris) { // Moller-Trumbore from the pivot (origin)
            const Vec3 e1 = t[1] - t[0], e2 = t[2] - t[0];
            const Vec3 pv = math::cross(d, e2);
            const float det = math::dot(e1, pv);
            if (std::fabs(det) < 1e-14f) continue;
            const Vec3 tv = Vec3{0, 0, 0} - t[0];
            const float a = math::dot(tv, pv) / det;
            if (a < 0 || a > 1) continue;
            const Vec3 qv = math::cross(tv, e1);
            const float c = math::dot(d, qv) / det;
            if (c < 0 || a + c > 1) continue;
            best = std::max(best, math::dot(e2, qv) / det);
        }
        return best;
    }
};
EyeProbe eye_probe(const Body& b, int side) {
    EyeProbe e;
    const int j = joint(b, side ? "Eye.R" : "Eye.L");
    e.pivot = b.joints[std::size_t(j)].world_position;
    for (std::size_t v = mimic::info().vertices; v < b.positions.size(); ++v)
        if (b.skin_joints[v][0] == j && b.skin_weights[v][0] > 0.99f) e.ball.push_back(b.positions[v] - e.pivot);
    for (std::size_t k = 2; k < b.parts.size(); ++k)
        for (std::uint32_t i = b.parts[k].first_index; i < b.parts[k].first_index + b.parts[k].index_count; i += 3) {
            const std::uint32_t v = b.indices[i];
            if (b.skin_joints[v][0] != j) continue;
            e.tris.push_back({b.positions[v] - e.pivot, b.positions[b.indices[i + 1]] - e.pivot, b.positions[b.indices[i + 2]] - e.pivot});
        }
    return e;
}
} // namespace

TEST_CASE("MIMIC: eyes are open, rigged to the eye joints, and the lids clear them") {
    for (const std::uint64_t seed : {0ull, 1ull, 4ull, 19ull}) {
        INFO("seed " << seed);
        const Body b = mimic::generate((seed ? mimic::random(seed) : mimic::Design{}).resolve());
        const auto issues = validate(b); // the socket keeps the whole surface closed
        for (const auto& m : issues) MESSAGE(m);
        CHECK(issues.empty());
        REQUIRE(b.parts.size() == 19);
        const char* names[] = {"skin",          "eye_socket",        "eye_sclera",          "eye_iris",  "eye_pupil",  "eye_cornea",   "mouth_bag",
                               "teeth_upper",   "teeth_lower",       "gum_upper",           "gum_lower", "tongue",     "eye_lashes",   "eye_tearline",
                               "eye_caruncle",  "eye_occlusion",     "eye_occlusion_mid",   "eye_occlusion_outer",     "eye_brows"};
        std::uint32_t at = 0;
        for (std::size_t k = 0; k < 19; ++k) {
            CHECK(b.parts[k].name == names[k]);
            CHECK(b.parts[k].first_index == at); // contiguous, covering every index once
            CHECK(b.parts[k].index_count % 3 == 0);
            CHECK(b.parts[k].index_count > 0);
            at += b.parts[k].index_count;
        }
        CHECK(at == b.indices.size());
        CHECK(b.parts[5].base_color[3] < 0.5f); // the cornea is clear
        // The covers are gone: the skin alone has three holes (eyes, mouth), each a single rim loop.
        CHECK(b.parts[0].index_count < 3 * mimic::info().triangles);
        const std::vector<Expression> ex = expressions(b);
        for (int side = 0; side < 2; ++side) {
            const EyeProbe e = eye_probe(b, side);
            REQUIRE(e.ball.size() == 1220); // sclera, iris, pupil, corneal lens (ADR-1509)
            float rmin = 1e9f, rmax = 0, zmax = -1e9f;
            for (const Vec3 p : e.ball) {
                rmin = std::min(rmin, std::sqrt(math::dot(p, p)));
                rmax = std::max(rmax, std::sqrt(math::dot(p, p)));
                zmax = std::max(zmax, p.z);
            }
            // Anatomical sizes (metres): sclera ~12 mm radius, cornea apex ~13-15 mm ahead.
            CHECK(rmax > 0.010f * b.model_scale);
            CHECK(rmax < 0.0155f * b.model_scale);
            CHECK(zmax > 0.012f * b.model_scale);
            // Lid skin near the eye, at rest and in every expression, never inside the eye.
            std::vector<std::uint32_t> near;
            for (std::uint32_t v = 0; v < mimic::info().vertices; ++v) {
                const Vec3 d = b.positions[v] - e.pivot;
                if (math::dot(d, d) < 0.02f * 0.02f) near.push_back(v); // ascending
            }
            REQUIRE(!near.empty());
            REQUIRE(e.tris.size() > 1500);
            const auto clearance = [&](Vec3 p, float yaw, float pitch) { // > 0: outside the eye
                const Vec3 d = p - e.pivot;
                const float l = std::sqrt(math::dot(d, d));
                return l - e.extent(d * (1.0f / l), yaw, pitch);
            };
            float worst = 1;
            for (const std::uint32_t v : near) worst = std::min(worst, clearance(b.positions[v], 0, 0));
            for (const Expression& x : ex)
                for (std::size_t k = 0; k < x.indices.size(); ++k) {
                    const std::uint32_t v = x.indices[k];
                    if (v >= mimic::info().vertices || !std::binary_search(near.begin(), near.end(), v)) continue;
                    worst = std::min(worst, clearance(b.positions[v] + x.position_deltas[k], 0, 0));
                }
            MESSAGE("eye " << side << ": closest lid clearance over rest and expressions " << worst * 1000 << " mm");
            CHECK(worst > 0.00025f);
            // Gaze 30 degrees in eight directions: the turned eye stays behind the resting lids.
            float gaze = 1;
            for (int g = 0; g < 8; ++g) {
                const float a = 0.785398f * float(g) + 0.13f; // off the generator's sample azimuths
                for (const std::uint32_t v : near) gaze = std::min(gaze, clearance(b.positions[v], 0.5236f * std::cos(a), 0.5236f * std::sin(a)));
            }
            MESSAGE("eye " << side << ": closest lid clearance at 30 degree gaze " << gaze * 1000 << " mm");
            CHECK(gaze > 0.0002f);
        }
    }
}

TEST_CASE("MIMIC: the lid margins rest on the eyeball and blinks close the eye") {
    // Lid margin = the open boundary of the skin part. On the mean body the central margin (the
    // middle 60 % of the opening's width) sits within 2 mm of the eye surface: the single skin
    // surface is the lid's front, and a real lid margin is 1-2 mm thick.
    const Body b = mimic::generate();
    std::vector<std::uint32_t> weld(b.positions.size());
    {
        std::vector<std::uint32_t> order(b.positions.size());
        for (std::uint32_t v = 0; v < order.size(); ++v) order[v] = v;
        auto key = [&](std::uint32_t v) {
            const Vec3 p = b.positions[v];
            return std::array<long, 3>{std::lround(p.x * 1e5f), std::lround(p.y * 1e5f), std::lround(p.z * 1e5f)};
        };
        std::sort(order.begin(), order.end(), [&](auto x, auto y) { return key(x) < key(y); });
        for (std::size_t i = 0; i < order.size(); ++i) weld[order[i]] = (i && key(order[i]) == key(order[i - 1])) ? weld[order[i - 1]] : order[i];
    }
    std::vector<std::uint64_t> edges;
    for (std::uint32_t t = 0; t + 2 < b.parts[0].index_count; t += 3)
        for (int k = 0; k < 3; ++k) edges.push_back(std::uint64_t(weld[b.indices[t + std::uint32_t(k)]]) << 32 | weld[b.indices[t + std::uint32_t((k + 1) % 3)]]);
    std::sort(edges.begin(), edges.end());
    std::vector<std::uint32_t> rim;
    for (const std::uint64_t e : edges)
        if (!std::binary_search(edges.begin(), edges.end(), (e & 0xffffffffu) << 32 | e >> 32)) rim.push_back(std::uint32_t(e >> 32));
    CHECK(rim.size() == 120); // two eye loops of 41 and the mouth loop of 38
    const std::vector<Expression> ex = expressions(b);
    for (int side = 0; side < 2; ++side) {
        const EyeProbe e = eye_probe(b, side);
        std::vector<std::uint32_t> mine;
        float xl = 1e9f, xh = -1e9f;
        for (const std::uint32_t v : rim) {
            const Vec3 d = b.positions[v] - e.pivot;
            if (math::dot(d, d) > 0.025f * 0.025f) continue;
            mine.push_back(v);
            xl = std::min(xl, d.x);
            xh = std::max(xh, d.x);
        }
        CHECK(mine.size() == 41);
        float central = 0;
        for (const std::uint32_t v : mine) {
            const Vec3 d = b.positions[v] - e.pivot;
            const float l = std::sqrt(math::dot(d, d));
            if (std::fabs(d.x - 0.5f * (xl + xh)) < 0.3f * (xh - xl)) central = std::max(central, l - e.extent(d * (1.0f / l), 0, 0));
        }
        MESSAGE("eye " << side << ": central lid margin gap " << central * 1000 << " mm");
        CHECK(central < 0.002f);
        // A full blink closes the opening: the upper central margin comes down to the lower one
        // (the upper lid may overlap it in front by a little, as MHR's blink does).
        const std::string_view blink = side ? "eyeBlinkRight" : "eyeBlinkLeft";
        const auto it = std::find_if(ex.begin(), ex.end(), [&](const Expression& x) { return x.name == blink; });
        REQUIRE(it != ex.end());
        float top = 1e9f, bottom = -1e9f; // the lowest upper-margin and highest lower-margin points near the centre
        for (const std::uint32_t v : mine) {
            Vec3 p = b.positions[v];
            const auto k = std::lower_bound(it->indices.begin(), it->indices.end(), v);
            if (k != it->indices.end() && *k == v) p = p + it->position_deltas[std::size_t(k - it->indices.begin())];
            const Vec3 d = b.positions[v] - e.pivot;
            if (std::fabs(d.x - 0.5f * (xl + xh)) > 0.15f * (xh - xl)) continue;
            if (d.y > 0) top = std::min(top, p.y);
            else bottom = std::max(bottom, p.y);
        }
        MESSAGE("eye " << side << ": blink opening " << (top - bottom) * 1000 << " mm");
        CHECK(top - bottom < 0.0005f);
        CHECK(top - bottom > -0.003f);
    }
}

namespace {
// Ray-parity count along a near-vertical ray from o over the triangles of the given parts,
// positions P (bbox-culled: only triangles whose XZ box contains the ray's footprint).
int ray_hits(const Body& b, const std::vector<Vec3>& P, Vec3 o, std::initializer_list<std::size_t> parts) {
    const Vec3 d = math::normalize(Vec3{0.0123f, 1.0f, 0.0071f});
    int hits = 0;
    for (const std::size_t pi : parts) {
        const BodyPart& part = b.parts[pi];
        for (std::uint32_t t = part.first_index; t < part.first_index + part.index_count; t += 3) {
            const Vec3 a = P[b.indices[t]], b1 = P[b.indices[t + 1]], c = P[b.indices[t + 2]];
            const float lx = std::min({a.x, b1.x, c.x}), hx = std::max({a.x, b1.x, c.x});
            const float lz = std::min({a.z, b1.z, c.z}), hz = std::max({a.z, b1.z, c.z});
            if (std::max({a.y, b1.y, c.y}) < o.y || hx < o.x - 0.01f || lx > o.x + 0.01f || hz < o.z - 0.01f || lz > o.z + 0.01f) continue;
            const Vec3 e1 = b1 - a, e2 = c - a, pv = math::cross(d, e2);
            const float det = math::dot(e1, pv);
            if (std::fabs(det) < 1e-14f) continue;
            const Vec3 s = o - a;
            const float u = math::dot(s, pv) / det;
            if (u < 0 || u > 1) continue;
            const Vec3 q = math::cross(s, e1);
            const float v = math::dot(d, q) / det;
            if (v < 0 || u + v > 1) continue;
            if (math::dot(e2, q) / det > 0) ++hits;
        }
    }
    return hits;
}
std::vector<std::uint32_t> part_vertices(const Body& b, std::size_t pi) {
    std::vector<std::uint32_t> v(b.indices.begin() + b.parts[pi].first_index, b.indices.begin() + b.parts[pi].first_index + b.parts[pi].index_count);
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}
} // namespace

TEST_CASE("MIMIC: the mouth has teeth, gums and a tongue that stay out of the lips and cheeks") {
    // ADR-0612. Parts 6..11: the cavity (closing the skin's mouth opening) and the dentition.
    // "In flesh" = inside the closed outer surface (skin + eye sockets + mouth cavity).
    for (const std::uint64_t seed : {0ull, 19ull}) {
        INFO("seed " << seed);
        const Body b = mimic::generate((seed ? mimic::random(seed) : mimic::Design{}).resolve());
        REQUIRE(b.parts.size() == 19);
        const int head = joint(b, "Head"), jaw = joint(b, "Jaw");
        // Rigid binding: upper teeth/gum to the head, lower teeth/gum and tongue to the jaw.
        for (std::size_t pi = 7; pi < 12; ++pi)
            for (const std::uint32_t v : part_vertices(b, pi)) {
                CHECK(b.skin_weights[v][0] == 1.0f);
                CHECK(b.skin_joints[v][0] == ((pi == 7 || pi == 9) ? head : jaw));
            }
        // Dimensions: the upper arch is 50-65 mm wide at the molars and the teeth sit inside the mouth.
        float w = 0;
        for (const std::uint32_t v : part_vertices(b, 7)) w = std::max(w, std::fabs(b.positions[v].x));
        CHECK(2 * w / b.model_scale > 0.045f);
        CHECK(2 * w / b.model_scale < 0.065f);
        const std::vector<Expression> ex = expressions(b);
        for (const char* name : {"rest", "jawOpen", "jawForward", "jawLeft", "mouthSmileLeft", "mouthFunnel"}) {
            INFO(std::string(name));
            std::vector<Vec3> P = b.positions;
            const Expression* x = nullptr;
            for (const Expression& e : ex)
                if (e.name == name) x = &e;
            if (x)
                for (std::size_t k = 0; k < x->indices.size(); ++k) P[x->indices[k]] = P[x->indices[k]] + x->position_deltas[k];
            std::size_t bad = 0, total = 0;
            for (std::size_t pi = 7; pi < 12; ++pi)
                for (const std::uint32_t v : part_vertices(b, pi)) {
                    ++total;
                    if (ray_hits(b, P, P[v], {0, 1, 6}) % 2 == 1) ++bad;
                }
            MESSAGE(name << ": dental vertices in flesh " << bad << " / " << total);
            CHECK(bad * 200 <= total); // <= 0.5 % (measured: 0 except jawLeft ~0.07 %)
        }
        // jawOpen drops the lower incisors ~2 cm and leaves the upper teeth still.
        const auto jo = std::find_if(ex.begin(), ex.end(), [](const Expression& e) { return e.name == "jawOpen"; });
        REQUIRE(jo != ex.end());
        float low = 0, up = 0;
        const std::vector<std::uint32_t> tl = part_vertices(b, 8), tu = part_vertices(b, 7);
        for (std::size_t k = 0; k < jo->indices.size(); ++k) {
            const std::uint32_t v = jo->indices[k];
            const float l = std::sqrt(math::dot(jo->position_deltas[k], jo->position_deltas[k]));
            if (std::binary_search(tl.begin(), tl.end(), v)) low = std::max(low, l);
            if (std::binary_search(tu.begin(), tu.end(), v)) up = std::max(up, l);
        }
        MESSAGE("jawOpen: lower teeth move up to " << low * 1000 << " mm");
        CHECK(low / b.model_scale > 0.015f);
        CHECK(up == 0.0f);
    }
}

TEST_CASE("MIMIC: every exported clip frame skins without exploding and sockets sit on the body") {
    const Body b = mimic::generate();
    std::vector<std::uint8_t> clips;
    {
        std::ifstream f(GAMUT_SOURCE_DIR "/engine/project/data/characters/gamut_mannequin_m.glb", std::ios::binary);
        clips.assign(std::istreambuf_iterator<char>(f), {});
    }
    REQUIRE(!clips.empty());
    // Sockets: inside the body or within 5 mm of its surface (none float in the air); see Back below.
    for (const Socket& s : b.sockets) {
        Vec3 w = s.translation;
        if (s.parent >= 0) {
            const Joint& J = b.joints[std::size_t(s.parent)];
            w = J.world_position + J.world_rotation.rotate(s.translation);
        }
        if (s.name == "Socket.Root") continue; // the character origin, on the floor between the feet
        const bool in = inside(b, w);
        const float d = surface_distance(b, w);
        INFO("socket " << s.name << " inside " << in << " surface distance " << d * 1000 << " mm");
        // Socket.Back rests on the plane across the shoulder blades, which stand proud of the spine
        // groove it faces at the midline (the mannequin's sits 2 cm behind its back plate).
        CHECK((in || d < (s.name == "Socket.Back" ? 0.025f : 0.005f)));
    }

    const auto glb = write_glb(b, "MIMIC Human", clips);
    const json::Value doc = glb_json(glb);
    const json::Value& nodes = doc["nodes"];
    std::vector<int> node_joint(nodes.size(), -1);
    for (std::size_t n = 0; n < nodes.size(); ++n) {
        const std::string nm = nodes[n]["name"].as_string_or("");
        node_joint[n] = joint(b, nm);
    }
    const std::size_t nj = b.joints.size();
    // Dominant joint per vertex, for the "no exploded vertices" bound.
    std::vector<std::uint16_t> dom(b.positions.size());
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        int k = 0;
        for (int i = 1; i < 4; ++i)
            if (b.skin_weights[v][std::size_t(i)] > b.skin_weights[v][std::size_t(k)]) k = i;
        dom[v] = b.skin_joints[v][std::size_t(k)];
    }
    const json::Value& anims = doc["animations"];
    REQUIRE(anims.size() >= 41);
    const int step = GAMUT_TEST_SANITIZED ? 6 : 1;
    std::size_t frames = 0;
    float worst = 0;
    std::vector<Vec3> pos, nrm;
    for (std::size_t a = 0; a < anims.size(); ++a) {
        const json::Value& A = anims[a];
        struct Track {
            int joint;
            bool rot;
            std::string interp;
            std::vector<float> t, v;
            int comps;
        };
        std::vector<Track> tracks;
        float end = 0;
        for (std::size_t c = 0; c < A["channels"].size(); ++c) {
            const json::Value& C = A["channels"][c];
            const int j = node_joint[std::size_t(C["target"]["node"].as_int())];
            if (j < 0) continue;
            const json::Value& S = A["samplers"][std::size_t(C["sampler"].as_int())];
            Track tr;
            tr.joint = j;
            tr.rot = C["target"]["path"].as_string_or("") == "rotation";
            tr.interp = S["interpolation"].as_string_or("LINEAR");
            int one = 0;
            tr.t = accessor_floats(glb, doc, S["input"].as_int(), one);
            tr.v = accessor_floats(glb, doc, S["output"].as_int(), tr.comps);
            REQUIRE(tr.interp != "CUBICSPLINE");
            REQUIRE(tr.v.size() == tr.t.size() * std::size_t(tr.comps));
            end = std::max(end, tr.t.empty() ? 0.0f : tr.t.back());
            tracks.push_back(std::move(tr));
        }
        const std::string clip = A["name"].as_string_or("");
        const int n_frames = int(std::floor(end * 30.0f)) + 1;
        for (int f = 0; f < n_frames; f += step) {
            const float time = float(f) / 30.0f;
            Pose P;
            P.rotation.resize(nj);
            P.translation.resize(nj);
            for (std::size_t j = 0; j < nj; ++j) {
                P.rotation[j] = b.joints[j].rotation;
                P.translation[j] = b.joints[j].translation;
            }
            for (const Track& tr : tracks) {
                std::size_t k = 0;
                while (k + 1 < tr.t.size() && tr.t[k + 1] <= time) ++k;
                const std::size_t k1 = std::min(k + 1, tr.t.size() - 1);
                float u = 0;
                if (k1 != k && tr.interp == "LINEAR") u = std::clamp((time - tr.t[k]) / (tr.t[k1] - tr.t[k]), 0.0f, 1.0f);
                const float* x0 = &tr.v[k * std::size_t(tr.comps)];
                const float* x1 = &tr.v[k1 * std::size_t(tr.comps)];
                if (tr.rot)
                    P.rotation[std::size_t(tr.joint)] = math::slerp(math::Quat{x0[0], x0[1], x0[2], x0[3]},
                                                                    math::Quat{x1[0], x1[1], x1[2], x1[3]}, u);
                else
                    P.translation[std::size_t(tr.joint)] = Vec3{x0[0], x0[1], x0[2]} * (1 - u) + Vec3{x1[0], x1[1], x1[2]} * u;
            }
            std::vector<math::Quat> wr(nj);
            P.world_position.resize(nj);
            for (std::size_t j = 0; j < nj; ++j) {
                const int pj = b.joints[j].parent;
                if (pj < 0) {
                    wr[j] = P.rotation[j];
                    P.world_position[j] = P.translation[j];
                } else {
                    wr[j] = wr[std::size_t(pj)] * P.rotation[j];
                    P.world_position[j] = P.world_position[std::size_t(pj)] + wr[std::size_t(pj)].rotate(P.translation[j]);
                }
            }
            skin(b, P, pos, nrm);
            ++frames;
            for (std::size_t v = 0; v < pos.size(); ++v) {
                const std::size_t j = dom[v];
                const math::Quat d = math::normalize(wr[j] * b.joints[j].world_rotation.conjugate());
                const Vec3 rigid = P.world_position[j] + d.rotate(b.positions[v] - b.joints[j].world_position);
                const float e = dist(pos[v], rigid);
                if (!std::isfinite(e) || e > worst) {
                    worst = std::isfinite(e) ? e : 1e9f;
                    if (e > 0.25f || !std::isfinite(e)) FAIL_CHECK("clip " << clip << " frame " << f << " vertex " << v << " off by " << e);
                }
            }
        }
    }
    MESSAGE(anims.size() << " clips, " << frames << " frames, worst deviation from the dominant bone " << worst * 100 << " cm");
    CHECK(frames > 500 / step);
    CHECK(worst < 0.25f);
}

TEST_CASE("MIMIC: tape measurements are plausible on the scan body") {
    const Measurements m = measure(mimic::generate());
    const auto rows = m.rows();
    REQUIRE(rows.size() == mimic::kMeasureCount);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(rows[i].first == mimic::measure_name(mimic::Measure(i)));
        CHECK(rows[i].second == mimic::measurement(m, mimic::Measure(i)));
    }
    // Adult ranges (ISO 8559-1 style tape measurements). The limb girths only see the limb's own
    // triangles: before that the upper-arm slice merged with the torso at the armpit (142 cm).
    CHECK(m.chest_cm > 80.0f);
    CHECK(m.chest_cm < 130.0f);
    CHECK(m.waist_cm > 60.0f);
    CHECK(m.waist_cm < m.chest_cm);
    CHECK(m.hips_cm > 80.0f);
    CHECK(m.hips_cm < 130.0f);
    CHECK(m.neck_cm > 28.0f);
    CHECK(m.neck_cm < 48.0f);
    CHECK(m.upper_arm_cm > 22.0f);
    CHECK(m.upper_arm_cm < 45.0f);
    CHECK(m.wrist_cm > 12.0f);
    CHECK(m.wrist_cm < 22.0f);
    CHECK(m.thigh_cm > 40.0f);
    CHECK(m.thigh_cm < 75.0f);
    CHECK(m.calf_cm > 28.0f);
    CHECK(m.calf_cm < m.thigh_cm);
    CHECK(m.ankle_cm > 17.0f);
    CHECK(m.ankle_cm < m.calf_cm);
    CHECK(m.inside_leg_cm > 0.45f * m.height_cm);
    CHECK(m.inside_leg_cm < 0.6f * m.height_cm);
}

TEST_CASE("MIMIC: pinned measurements solve like MetaHuman's body params") {
    using mimic::Measure;
    const Measurements base = measure(mimic::generate());
    const auto t0 = std::chrono::steady_clock::now();
    // One pin: the solve meets it and correlated measurements follow it.
    {
        const mimic::Constraint pins[] = {{Measure::Waist, base.waist_cm + 8.0f}};
        const auto r = mimic::solve(pins);
        CHECK(r.converged);
        CHECK(std::fabs(r.achieved.waist_cm - (base.waist_cm + 8.0f)) < 0.25f);
        CHECK(r.achieved.hips_cm > base.hips_cm + 1.0f);
        CHECK(r.achieved.chest_cm > base.chest_cm + 1.0f);
        CHECK(std::fabs(r.achieved.height_cm - base.height_cm) < 3.0f);
        const auto issues = validate(mimic::generate(r.params));
        CHECK(issues.empty());
    }
    // Several pins with an exact height.
    {
        const mimic::Constraint pins[] = {{Measure::Height, 165.0f}, {Measure::Chest, 90.0f}, {Measure::Waist, 70.0f}, {Measure::Hips, 100.0f}};
        const auto r = mimic::solve(pins);
        CHECK(r.converged);
        CHECK(r.worst_error_cm < 0.25f);
        CHECK(r.achieved.height_cm == doctest::Approx(165.0f).epsilon(1e-4));
        CHECK(r.params.height_cm == 165.0f);
    }
    // A pin holds a measurement still while another one moves (Muscularity changes Fat unless
    // Fat is pinned, in MetaHuman's words).
    {
        const mimic::Constraint pins[] = {{Measure::Waist, base.waist_cm + 8.0f}, {Measure::Hips, base.hips_cm}};
        const auto r = mimic::solve(pins);
        CHECK(r.converged);
        CHECK(std::fabs(r.achieved.hips_cm - base.hips_cm) < 0.25f);
        CHECK(std::fabs(r.achieved.waist_cm - (base.waist_cm + 8.0f)) < 0.25f);
    }
    // Out of the space MHR spans: the closest valid body, reported as not converged.
    {
        const mimic::Constraint pins[] = {{Measure::Waist, 300.0f}};
        const auto r = mimic::solve(pins);
        CHECK_FALSE(r.converged);
        CHECK(r.achieved.waist_cm > base.waist_cm);
        for (const float c : r.params.identity) CHECK(std::fabs(c) <= 3.0f);
        CHECK(validate(mimic::generate(r.params)).empty());
    }
    // Limb tapes beyond what identity spans are met by the local girths; the full measure of the
    // result agrees with the masked one the solver iterates on.
    {
        const mimic::Constraint pins[] = {{Measure::UpperArm, base.upper_arm_cm + 6.0f}, {Measure::Thigh, base.thigh_cm - 5.0f}, {Measure::Calf, base.calf_cm + 4.0f}};
        const auto r = mimic::solve(pins);
        CHECK(r.converged);
        for (const auto& c : pins) CHECK(std::fabs(mimic::measurement(r.achieved, c.measure) - c.target_cm) < 0.25f);
        CHECK(validate(mimic::generate(r.params)).empty());
    }
    // Many pins far from the mean, some identity components ending at their limit (the step holds
    // a variable at a limit instead of letting the clamp cancel it).
    {
        const mimic::Constraint pins[] = {{Measure::Height, 195.0f}, {Measure::Chest, 120.0f}, {Measure::Waist, 90.0f}, {Measure::Hips, 105.0f},
                                          {Measure::Neck, 42.0f},    {Measure::ArmLength, 66.0f}, {Measure::InsideLeg, 90.0f}};
        const auto r = mimic::solve(pins);
        CHECK(r.converged);
        for (const auto& c : pins) CHECK(std::fabs(mimic::measurement(r.achieved, c.measure) - c.target_cm) < 0.25f);
    }
    MESSAGE("six MIMIC measurement solves "
            << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() << " ms");
    // No pins: the mean body; anchored to the start, the start is kept as is.
    mimic::Params start;
    start.identity[0] = 1.0f;
    start.identity[20] = 2.0f;
    CHECK(mimic::solve({}, start).params.identity[0] == 0.0f);
    CHECK(mimic::solve({}, start).params.identity[20] == 2.0f); // the head is not a solve variable
    mimic::SolveOptions keep;
    keep.anchor_to_start = true;
    CHECK(mimic::solve({}, start, keep).params == start);
}

TEST_CASE("MIMIC: measurement sliders move their own tape measurement and hold the rest") {
    mimic::prepare_sliders();
    const Measurements m0 = measure(mimic::generate());
    const auto list = mimic::sliders();
    REQUIRE(list.size() == mimic::kSliderCount);
    for (std::size_t m = 1; m < mimic::kMeasureCount; ++m) {
        const auto which = mimic::Measure(m);
        const int si = mimic::slider_index(mimic::measure_name(which));
        REQUIRE(si >= 0);
        CHECK(list[std::size_t(si)].unit == "cm");
        const bool height_follows = which == mimic::Measure::InsideLeg || which == mimic::Measure::TorsoLength;
        for (const float sign : {1.0f, -1.0f}) {
            const float cm = sign * std::min(5.0f, list[std::size_t(si)].max);
            mimic::Sliders sl;
            sl.value[std::size_t(si)] = cm;
            const Body b = mimic::generate(mimic::from_sliders(sl));
            const Measurements mb = measure(b);
            INFO(mimic::measure_name(which) << " " << cm << " cm");
            const float own = mimic::measurement(mb, which) - mimic::measurement(m0, which);
            CHECK(std::fabs(own - cm) <= 0.06f * std::fabs(cm)); // documented amount
            for (std::size_t k = 0; k < mimic::kMeasureCount; ++k) {
                if (k == m) continue;
                const float d = mimic::measurement(mb, mimic::Measure(k)) - mimic::measurement(m0, mimic::Measure(k));
                INFO("other " << mimic::measure_name(mimic::Measure(k)) << " moved " << d);
                if (height_follows && mimic::Measure(k) == mimic::Measure::Height)
                    CHECK(std::fabs(d - cm) < 0.05f); // a longer leg or torso makes a taller body
                else // 16 %: the closest cases are shoulder width -4 cm on the upper arm (0.61 cm) and torso
                     // length -5 cm on the chest (0.78 cm, lengths do not hold girths); 0.60 and 0.74 before
                     // the chest smoothing (ADR-0724)
                    CHECK(std::fabs(d) < 0.16f * std::fabs(cm));
            }
            CHECK(validate(b).empty());
        }
    }
}

TEST_CASE("MIMIC: local girths are local and leave the skeleton alone") {
    const Body base = mimic::generate();
    for (std::size_t g = 0; g < mimic::kGirthCount; ++g) {
        mimic::Params p;
        p.girth[g] = 0.3f;
        const Body b = mimic::generate(p);
        INFO("girth " << g);
        CHECK(validate(b).empty());
        for (std::size_t j = 0; j < b.joints.size(); ++j)
            CHECK(dist(b.joints[j].world_position, base.joints[j].world_position) < 1e-5f);
        // Vertices with no weight on the limb chain do not move; the far side of the body stays put.
        // The bust reaches round to the mid-axillary line (z about 0 at the chest's side), not the back.
        // Its wider base (ADR-0685) moves the side of the chest 1-3 cm behind it by under 0.1 mm.
        std::size_t moved = 0, far_moved = 0;
        for (std::size_t v = 0; v < b.positions.size(); ++v) {
            const float d = dist(b.positions[v], base.positions[v]);
            if (d > 1e-5f) ++moved;
            const Vec3 q = base.positions[v];
            const bool far = g == std::size_t(mimic::Girth::Bust)    ? q.y < 0.95f || q.y > 1.45f || q.z < -0.03f
                             : g == std::size_t(mimic::Girth::Neck)  ? q.y < 1.2f
                             : g <= std::size_t(mimic::Girth::Wrist) ? q.y < 0.7f
                                                                     : q.y > 1.1f;
            if (far && d > 1e-5f) ++far_moved;
        }
        CHECK(moved > 50);
        CHECK(far_moved == 0);
    }
    mimic::Params p;
    p.girth[std::size_t(mimic::Girth::Calf)] = 9.0f; // clamped to 0.5
    mimic::Params q;
    q.girth[std::size_t(mimic::Girth::Calf)] = 0.5f;
    CHECK(mimic::generate(p).positions == mimic::generate(q).positions);
}

TEST_CASE("MIMIC: face shapes sculpt their feature, symmetrically, and leave the eyes and skeleton alone") {
    const Body base = mimic::generate();
    const auto fs = mimic::face_shapes();
    REQUIRE(fs.size() == mimic::kFaceShapeCount);
    const int eye_l = joint(base, "Eye.L"), eye_r = joint(base, "Eye.R"), head = joint(base, "Head");
    REQUIRE(eye_l >= 0);
    REQUIRE(eye_r >= 0);
    const Vec3 el = base.joints[std::size_t(eye_l)].world_position, er = base.joints[std::size_t(eye_r)].world_position;
    const float cx = 0.5f * (el.x + er.x), scale = std::abs(el.x - er.x) / 0.063f;
    const BodyPart& skin = base.parts[0];
    std::vector<char> is_skin(base.positions.size(), 0);
    for (std::uint32_t i = 0; i < skin.index_count; ++i)
        is_skin[base.indices[skin.first_index + i]] = 1;
    for (std::size_t f = 0; f < fs.size(); ++f) {
        CHECK(mimic::face_shape_index(fs[f].name) == int(f));
        for (const float k : {-1.0f, 1.0f}) {
            mimic::Params p;
            p.face[f] = k;
            const Body b = mimic::generate(p);
            INFO(fs[f].name << " at " << k);
            // The eye-region shapes (ADR-0631) move the eye joints and are checked separately.
            const bool eyes = fs[f].group == "Eyes" || fs[f].group == "Eyelids" || // ADR-0734 shapes the lid skin
                              fs[f].name == "eye_scale"; // ADR-0686 scales the eyeballs
            CHECK(validate(b).empty());
            REQUIRE(b.positions.size() == base.positions.size());
            for (std::size_t j = 0; j < b.joints.size(); ++j)
                if (!eyes || (int(j) != eye_l && int(j) != eye_r))
                    CHECK(dist(b.joints[j].world_position, base.joints[j].world_position) < 1e-6f);
            float side_max[2] = {0, 0};
            std::size_t far_moved = 0;
            for (std::size_t v = 0; v < b.positions.size(); ++v) {
                if (!is_skin[v]) continue;
                const float d = dist(b.positions[v], base.positions[v]);
                const Vec3 q = base.positions[v];
                // Midline vertices count for both sides.
                if (q.x >= cx - 0.001f) side_max[0] = std::max(side_max[0], d);
                if (q.x <= cx + 0.001f) side_max[1] = std::max(side_max[1], d);
                // Below the chin, behind the ears and inside the eye sockets nothing moves; the ear
                // shapes (ADR-0733) move the ears and nothing from 4 cm behind the eyes forward.
                const bool ears = fs[f].group == "Ears";
                const bool far = q.y < el.y - 0.16f * scale ||
                                 (ears ? q.z > el.z - 0.04f * scale
                                       : q.z < base.joints[std::size_t(head)].world_position.z - 0.04f * scale) ||
                                 (!eyes && std::min(dist(q, el), dist(q, er)) < 0.018f * scale);
                if (far && d > 1e-6f) ++far_moved;
            }
            CHECK(far_moved == 0);
            // The documented peak displacement, the same on both sides.
            const float peak = std::max(side_max[0], side_max[1]);
            CHECK(peak > 0.75f * fs[f].mm * 1e-3f * scale);
            CHECK(peak < 1.3f * fs[f].mm * 1e-3f * scale);
            CHECK(std::abs(side_max[0] - side_max[1]) < 0.15f * peak + 1e-5f);
            // Smooth: no skin triangle turns over.
            std::size_t flipped = 0;
            for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
                const std::uint32_t a = base.indices[skin.first_index + t], c1 = base.indices[skin.first_index + t + 1],
                                    c2 = base.indices[skin.first_index + t + 2];
                const Vec3 n0 =
                    math::cross(base.positions[c1] - base.positions[a], base.positions[c2] - base.positions[a]);
                const Vec3 n1 = math::cross(b.positions[c1] - b.positions[a], b.positions[c2] - b.positions[a]);
                const float l0 = std::sqrt(math::dot(n0, n0)), l1 = std::sqrt(math::dot(n1, n1));
                // eye_open (ADR-0679) re-lays the lid margins on the eyeball, which turns the few
                // sliver triangles of the margin (under 0.1 mm², ADR-0651); larger ones must not turn.
                if ((f == std::size_t(mimic::FaceShape::EyeOpen) || f == std::size_t(mimic::FaceShape::LidFold)) &&
                    0.5f * l0 < 1e-7f * scale * scale)
                    continue;
                if (l0 > 1e-12f && (l1 < 1e-12f || math::dot(n0, n1) / (l0 * l1) < 0.5f)) ++flipped;
            }
            CHECK(flipped == 0);
            // The eyeballs (and every other non-skin part fitted to the head) keep their place
            // relative to the eye joints, which do not move.
            for (const BodyPart& part : b.parts) {
                if (eyes || (part.name != "eye_sclera" && part.name != "eye_iris")) continue;
                float worst = 0;
                for (std::uint32_t i = 0; i < part.index_count; ++i) {
                    const std::uint32_t v = b.indices[part.first_index + i];
                    worst = std::max(worst, dist(b.positions[v], base.positions[v]));
                }
                CHECK(worst < 1e-6f);
            }
        }
    }
    // Feature directions: projection forward, length down, width out, lips forward.
    const auto moved = [&](mimic::FaceShape f, auto&& measure) {
        mimic::Params p;
        p.face[std::size_t(f)] = 1.0f;
        const Body b = mimic::generate(p);
        Vec3 best{0, 0, 0};
        float bl = 0;
        for (std::size_t v = 0; v < b.positions.size(); ++v) {
            if (!is_skin[v]) continue;
            const Vec3 d = b.positions[v] - base.positions[v];
            if (const float l = std::sqrt(math::dot(d, d)); l > bl) bl = l, best = d;
        }
        return measure(best);
    };
    CHECK(moved(mimic::FaceShape::NoseProjection, [](Vec3 d) { return d.z; }) > 0.003f);
    CHECK(moved(mimic::FaceShape::ChinProjection, [](Vec3 d) { return d.z; }) > 0.003f);
    CHECK(moved(mimic::FaceShape::NoseLength, [](Vec3 d) { return d.y; }) < -0.003f);
    CHECK(moved(mimic::FaceShape::ChinHeight, [](Vec3 d) { return d.y; }) < -0.003f);
    CHECK(moved(mimic::FaceShape::UpperLip, [](Vec3 d) { return d.z; }) > 0.0015f);
    CHECK(moved(mimic::FaceShape::JawWidth, [](Vec3 d) { return std::abs(d.x); }) > 0.003f);
    // Out-of-range values clamp to +/-1.
    mimic::Params p, q;
    p.face[std::size_t(mimic::FaceShape::NoseWidth)] = 7.0f;
    q.face[std::size_t(mimic::FaceShape::NoseWidth)] = 1.0f;
    CHECK(mimic::generate(p).positions == mimic::generate(q).positions);
    CHECK(mimic::parse_text("model mimic\nface.nose_width 3\n").design.raw.face[0] == 1.0f);
}

TEST_CASE("MIMIC: girth_side makes the left and right limbs differ") {
    mimic::prepare_sliders();
    // Each side matches a symmetric body at girth +/- girth_side (+x is the body's left). The
    // thighs share groin vertices skinned to both legs, so there the two sides blend.
    for (std::size_t g = 1; g < mimic::kGirthCount; ++g) {
        mimic::Params a, left, right;
        a.girth[g] = 0.1f;
        a.girth_side[g] = 0.08f;
        left.girth[g] = 0.18f;
        right.girth[g] = 0.02f;
        const Body ba = mimic::generate(a), bl = mimic::generate(left), br = mimic::generate(right);
        float dev_left = 0, dev_right = 0;
        for (std::size_t v = 0; v < ba.positions.size(); ++v) {
            const Vec3 q = ba.positions[v];
            // Vertices on the midline belong to both halves (the navel, the jugular notch), so
            // they cannot match two different symmetric bodies at once (ADR-0646).
            if (std::fabs(q.x) < 1e-4f) continue;
            if (q.x > 0.0f) dev_left = std::max(dev_left, dist(q, bl.positions[v]));
            else dev_right = std::max(dev_right, dist(q, br.positions[v]));
        }
        INFO(mimic::girth_names()[g]);
        const float tol = g == std::size_t(mimic::Girth::Thigh) ? 0.015f : 1e-6f;
        CHECK(dev_left < tol);
        CHECK(dev_right < tol);
        CHECK(validate(ba).empty());
    }
    // The neck has no sides; girth_side is clamped to +/-0.2 and each side to -0.3 .. 0.5.
    mimic::Params neck;
    neck.girth_side[std::size_t(mimic::Girth::Neck)] = 0.2f;
    CHECK(mimic::generate(neck).positions == mimic::generate().positions);
    mimic::Params big, clamped;
    big.girth[std::size_t(mimic::Girth::Calf)] = 0.45f;
    big.girth_side[std::size_t(mimic::Girth::Calf)] = 5.0f;
    clamped.girth[std::size_t(mimic::Girth::Calf)] = 0.45f;
    clamped.girth_side[std::size_t(mimic::Girth::Calf)] = 0.2f;
    CHECK(mimic::generate(big).positions == mimic::generate(clamped).positions);
    // The asymmetry sliders give their left-minus-right difference (the right side's tape is the
    // left tape of the mirrored setting).
    using mimic::Measure;
    for (const auto& [name, which] : {std::pair{"upper_arm_side", Measure::UpperArm}, std::pair{"thigh_side", Measure::Thigh},
                                      std::pair{"calf_side", Measure::Calf}}) {
        const int si = mimic::slider_index(name);
        REQUIRE(si >= 0);
        CHECK(mimic::sliders()[std::size_t(si)].group == "Asymmetry");
        mimic::Sliders s;
        s.value[std::size_t(si)] = 3.0f;
        const float l = mimic::measurement(measure(mimic::generate(mimic::from_sliders(s))), which);
        s.value[std::size_t(si)] = -3.0f;
        const float r = mimic::measurement(measure(mimic::generate(mimic::from_sliders(s))), which);
        INFO(name);
        CHECK(std::fabs((l - r) - 3.0f) < 0.15f);
    }
    mimic::Sliders hs;
    hs.value[std::size_t(mimic::Slider::HandSide)] = 8.0f;
    const mimic::Params hp = mimic::from_sliders(hs);
    CHECK(std::exp2(hp.proportions[std::size_t(mimic::proportion_index("l_hands"))]) == doctest::Approx(1.04f));
    CHECK(std::exp2(hp.proportions[std::size_t(mimic::proportion_index("r_hands"))]) == doctest::Approx(0.96f));
}

// Mean distance from the bone axis of the skin vertices a limb joint clearly owns.
static float limb_radius(const Body& b, std::string_view from, std::string_view twist, std::string_view to) {
    const int j = joint(b, from), k = joint(b, to), tw = joint(b, twist);
    const Vec3 a = b.joints[std::size_t(j)].world_position, c = b.joints[std::size_t(k)].world_position;
    const Vec3 ax = c - a;
    const float l2 = math::dot(ax, ax);
    double sum = 0;
    int n = 0;
    const BodyPart& skin = b.parts[0];
    std::vector<char> seen(b.positions.size(), 0);
    for (std::uint32_t i = skin.first_index; i < skin.first_index + skin.index_count; ++i) {
        const std::uint32_t v = b.indices[i];
        if (seen[v]) continue;
        seen[v] = 1;
        float w = 0;
        for (std::size_t s = 0; s < 4; ++s)
            if (int(b.skin_joints[v][s]) == j || int(b.skin_joints[v][s]) == tw) w += b.skin_weights[v][s];
        if (w < 0.9f) continue;
        const float t = math::dot(b.positions[v] - a, ax) / l2;
        if (t < 0.2f || t > 0.8f) continue;
        sum += dist(b.positions[v], a + ax * t);
        ++n;
    }
    return n ? float(sum / n) : 0.0f;
}

TEST_CASE("MIMIC: natural asymmetry breaks the mirror by a typical adult amount (ADR-0648)") {
    // Strength 0 (the default) stays mirror-symmetric; Params{} is unchanged by the seed.
    mimic::Params off;
    off.asymmetry_seed = 99;
    CHECK(mimic::generate(off).positions == mimic::generate().positions);
    int right_dominant = 0;
    for (std::uint32_t seed = 1; seed <= 12; ++seed) {
        mimic::Params p;
        p.asymmetry = 1.0f;
        p.asymmetry_seed = seed;
        const Body b = mimic::generate(p);
        INFO("seed " << seed);
        const auto issues = validate(b);
        for (const auto& m : issues) MESSAGE(m);
        CHECK(issues.empty());
        // Face: closest-point distance to the mirrored face (healthy adults measure 0.6-1.1 mm RMS
        // and 1-3 mm at single landmarks).
        const Vec3 e = b.joints[std::size_t(joint(b, "Eye.L"))].world_position;
        std::vector<Vec3> face;
        const BodyPart& skin = b.parts[0];
        std::vector<char> seen(b.positions.size(), 0);
        for (std::uint32_t i = skin.first_index; i < skin.first_index + skin.index_count; ++i) {
            const std::uint32_t v = b.indices[i];
            if (seen[v]) continue;
            seen[v] = 1;
            const Vec3 q = b.positions[v];
            if (q.y > e.y - 0.10f && q.y < e.y + 0.05f && q.z > e.z - 0.02f && std::fabs(q.x) < 0.075f) face.push_back(q);
        }
        double s2 = 0;
        for (std::size_t i = 0; i < face.size(); i += 3) {
            const Vec3 m{-face[i].x, face[i].y, face[i].z};
            float best = 1e9f;
            for (const Vec3& q : face) best = std::min(best, math::dot(q - m, q - m));
            s2 += best;
        }
        const float rms_mm = float(std::sqrt(s2 / double((face.size() + 2) / 3))) * 1000.0f;
        MESSAGE("seed " << seed << ": face RMS asymmetry " << rms_mm << " mm");
        CHECK(rms_mm > 0.4f);
        CHECK(rms_mm < 1.4f);
        const float eye_dy = std::fabs(e.y - b.joints[std::size_t(joint(b, "Eye.R"))].world_position.y) * 1000.0f;
        CHECK(eye_dy < 3.0f);
        if (limb_radius(b, "UpperArm.R", "UpperArmTwist.R", "LowerArm.R") > limb_radius(b, "UpperArm.L", "UpperArmTwist.L", "LowerArm.L"))
            ++right_dominant;
        // Same seed, same body; another seed, another body.
        if (seed == 1) {
            CHECK(mimic::generate(p).positions == b.positions);
            mimic::Params q = p;
            q.asymmetry_seed = 2;
            CHECK(!(mimic::generate(q).positions == b.positions));
        }
    }
    CHECK(right_dominant >= 9); // right-dominant in about 9 of 10 patterns
    // The strongest setting on a far-off body stays valid; Generate turns asymmetry on.
    mimic::Design d = mimic::random(5);
    CHECK(d.raw.asymmetry == 1.0f);
    d.raw.asymmetry = 2.0f;
    CHECK(validate(mimic::generate(d.resolve())).empty());
    d.raw.asymmetry = 7.0f;
    mimic::Design two = d;
    two.raw.asymmetry = 2.0f;
    CHECK(mimic::generate(d.resolve()).positions == mimic::generate(two.resolve()).positions); // clamped
}

TEST_CASE("MIMIC: the bust control projects two symmetric mounds") {
    const Body base = mimic::generate();
    const Measurements m0 = measure(base);
    mimic::Params p;
    p.girth[std::size_t(mimic::Girth::Bust)] = 0.5f;
    const Body b = mimic::generate(p);
    const Measurements m = measure(b);
    CHECK(validate(b).empty());
    CHECK(m.chest_cm - m0.chest_cm > 4.0f);                   // MHR's identity manages about 1 cm
    CHECK(std::fabs(m.waist_cm - m0.waist_cm) < 0.5f);
    CHECK(std::fabs(m.upper_arm_cm - m0.upper_arm_cm) < 0.2f); // the arms are masked out
    // The most forward point moves forward 4-7 cm, and the two sides match within 2 mm.
    const auto front = [](const Body& body, float sx) {
        float z = -1;
        for (const Vec3& q : body.positions)
            if (q.x * sx > 0.05f && q.x * sx < 0.14f && q.y > 1.19f && q.y < 1.33f) z = std::max(z, q.z);
        return z;
    };
    for (float sx : {1.0f, -1.0f}) {
        const float d = front(b, sx) - front(base, sx);
        CHECK(d > 0.04f);
        CHECK(d < 0.07f);
    }
    CHECK(std::fabs(front(b, 1.0f) - front(b, -1.0f)) < 0.002f);
    // Negative flattens; the slider and the feminine side of frame drive it.
    p.girth[std::size_t(mimic::Girth::Bust)] = -0.3f;
    CHECK(front(mimic::generate(p), 1.0f) < front(base, 1.0f));
    mimic::Sliders s;
    s.value[mimic::slider_index("bust")] = 1;
    CHECK(mimic::from_sliders(s).girth[std::size_t(mimic::Girth::Bust)] > 0.4f);
    s = {};
    s.value[mimic::slider_index("frame")] = -1;
    CHECK(mimic::from_sliders(s).girth[std::size_t(mimic::Girth::Bust)] > 0.1f);
    s.value[mimic::slider_index("frame")] = 1;
    CHECK(mimic::from_sliders(s).girth[std::size_t(mimic::Girth::Bust)] == 0.0f);
}

TEST_CASE("MIMIC: female presets carry a breast projection in the published range (ADR-0644)") {
    // Breast projection of young adult women is about 4.3 +- 1.1 cm (ADR-0644). Measured here as the
    // most forward point 5-14 cm off the midline against the sternum at the same height.
    const auto projection = [](const Body& b, float sx) {
        Vec3 apex{0, 0, -1};
        for (const Vec3& q : b.positions)
            if (q.x * sx > 0.05f && q.x * sx < 0.14f && q.y > 1.0f && q.y < 1.45f && q.z > apex.z) apex = q;
        float st = -1;
        for (const Vec3& q : b.positions)
            if (std::fabs(q.x) < 0.01f && std::fabs(q.y - apex.y) < 0.01f) st = std::max(st, q.z);
        return apex.z - st;
    };
    for (const char* id : {"average_female", "slim_female", "athletic_female"}) {
        const Body b = mimic::generate(mimic::find_preset(id)->design.resolve());
        INFO(id);
        CHECK(validate(b).empty());
        const float l = projection(b, 1.0f), r = projection(b, -1.0f);
        CHECK(l > 0.035f);
        CHECK(l < 0.055f);
        CHECK(std::fabs(l - r) < 0.002f);
    }
    // Masculine frames get no mound.
    CHECK(projection(mimic::generate(mimic::find_preset("average_male")->design.resolve()), 1.0f) < 0.025f);
}

TEST_CASE("MIMIC: lean bodies show surface landmarks that fade on heavy ones (ADR-0645)") {
    // The jugular notch: how far the midline above the sternum sits behind the skin 2.5-3.5 cm to
    // either side at the same height (the sternocleidomastoid heads). Before ADR-0645 this was
    // 1.5-3 mm on every preset; heavy bodies keep their soft, filled-in neck.
    const auto notch = [](const Body& b) {
        const Vec3 n = b.joints[std::size_t(joint(b, "Neck"))].world_position;
        const auto front = [&](float x0, float x1) {
            float z = -1;
            for (const Vec3& q : b.positions)
                if (q.x > x0 && q.x < x1 && q.y > n.y - 0.01f && q.y < n.y) z = std::max(z, q.z);
            return z;
        };
        return 0.5f * (front(0.025f, 0.035f) + front(-0.035f, -0.025f)) - front(-0.006f, 0.006f);
    };
    for (const char* id : {"mean", "slim_female", "athletic_male"}) {
        const Body b = mimic::generate(mimic::find_preset(id)->design.resolve());
        INFO(id);
        CHECK(validate(b).empty());
        CHECK(notch(b) > 0.006f);
        CHECK(notch(b) < 0.02f);
    }
    CHECK(notch(mimic::generate(mimic::find_preset("heavy_female")->design.resolve())) < 0.001f);
    CHECK(notch(mimic::generate(mimic::find_preset("heavy_male")->design.resolve())) < 0.001f);
}

TEST_CASE("MIMIC: the body has a navel and nipple-areola complexes driven by the detail sliders (ADR-0646)") {
    // Navel depth: the deepest midline point 5-17 cm above the hips against the mean depth of the
    // skin 15-25 mm around it. Published navels average about 15 mm deep; before ADR-0646 the
    // abdomen had no navel (under 1 mm).
    const auto navel = [](const Body& b) {
        const Vec3 h = b.joints[std::size_t(joint(b, "Hips"))].world_position;
        std::vector<Vec3> near;
        for (const Vec3& q : b.positions)
            if (std::fabs(q.x) < 0.04f && q.y > h.y + 0.02f && q.y < h.y + 0.2f && q.z > 0) near.push_back(q);
        float best = 0;
        for (const Vec3& q : near) {
            if (std::fabs(q.x) > 0.006f || q.y < h.y + 0.05f || q.y > h.y + 0.17f) continue;
            float s = 0;
            int n = 0;
            for (const Vec3& r : near)
                if (const float d = std::hypot(r.x - q.x, r.y - q.y); d > 0.015f && d < 0.025f) s += r.z, ++n;
            if (n) best = std::max(best, s / float(n) - q.z);
        }
        return best;
    };
    // How far the nipple slider moves the chest skin on one side (the nipple tip, along its normal).
    const auto lift = [](const Body& hi, const Body& lo, float sx) {
        float m = 0;
        for (std::size_t v = 0; v < hi.positions.size(); ++v)
            if (hi.positions[v].x * sx > 0.03f && hi.positions[v].y > 1.0f && hi.positions[v].y < 1.5f)
                m = std::max(m, dist(hi.positions[v], lo.positions[v]));
        return m;
    };
    for (const char* id : {"average_male", "average_female", "athletic_male", "slim_female"}) {
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        INFO(std::string(id));
        const Body b = mimic::generate(p);
        CHECK(validate(b).empty());
        CHECK(navel(b) > 0.006f);
        CHECK(navel(b) < 0.02f);
        // The nipple slider moves the tip forward and back, more on the feminine form (nipple
        // height 2.7 mm masculine, 7-9 mm feminine).
        p.detail.nipple = 1;
        const Body hi = mimic::generate(p);
        p.detail.nipple = -1;
        const Body lo = mimic::generate(p);
        const bool fem = std::string_view(id).ends_with("female");
        REQUIRE(hi.positions.size() == lo.positions.size());
        for (float sx : {1.0f, -1.0f}) {
            const float d = lift(hi, lo, sx);
            CHECK(d > (fem ? 0.005f : 0.002f));
            CHECK(d < (fem ? 0.012f : 0.0045f));
        }
        CHECK(std::fabs(lift(hi, lo, 1.0f) - lift(hi, lo, -1.0f)) < 0.0005f);
    }
    // Navel slider: deeper and shallower; areola slider changes the surface but not the topology.
    mimic::Sliders s;
    const float base = navel(mimic::generate(mimic::from_sliders(s)));
    s.value[std::size_t(mimic::slider_index("navel"))] = 1;
    CHECK(navel(mimic::generate(mimic::from_sliders(s))) > base + 0.003f);
    s.value[std::size_t(mimic::slider_index("navel"))] = -1;
    CHECK(navel(mimic::generate(mimic::from_sliders(s))) < base - 0.003f);
    s = {};
    s.value[std::size_t(mimic::slider_index("areola"))] = 1;
    const Body wide = mimic::generate(mimic::from_sliders(s)), plain = mimic::generate();
    REQUIRE(wide.positions.size() == plain.positions.size());
    float moved = 0;
    for (std::size_t v = 0; v < wide.positions.size(); ++v)
        moved = std::max(moved, dist(wide.positions[v], plain.positions[v]));
    CHECK(moved > 0.0003f);
    CHECK(moved < 0.005f);
    // Frame drives the form; values clamp; the design text round-trips.
    s = {};
    s.value[std::size_t(mimic::slider_index("frame"))] = -1;
    CHECK(mimic::from_sliders(s).detail.form == -1.0f);
    CHECK(mimic::SkinDetail{5, -5, std::nanf(""), 0.5f, 0}.clamped() == mimic::SkinDetail{1, -1, 0, 0.5f, 0});
    mimic::Design d;
    d.raw.detail = {0, 0.5f, -0.25f, 0.75f, -1};
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("detail.navel 0.75") != std::string::npos);
    CHECK(mimic::parse_text(txt).design.raw.detail == d.raw.detail);
    CHECK(mimic::write_text(mimic::Design{}).find("detail.") == std::string::npos);
}

TEST_CASE("MIMIC: length sliders are positive-is-longer in centimetres") {
    const Body base = mimic::generate();
    const auto reach = [](const Body& b, std::string_view from, std::string_view tip_joint) {
        const int a = joint(b, from), d = joint(b, tip_joint);
        float best = 0;
        for (std::size_t v = 0; v < b.positions.size(); ++v) {
            std::size_t k = 0;
            for (std::size_t s = 1; s < 4; ++s)
                if (b.skin_weights[v][s] > b.skin_weights[v][k]) k = s;
            if (int(b.skin_joints[v][k]) == d) best = std::max(best, dist(b.positions[v], b.joints[std::size_t(a)].world_position));
        }
        return best * 100.0f;
    };
    const auto slider = [](std::string_view n, float v) {
        mimic::Sliders s;
        s.value[std::size_t(mimic::slider_index(n))] = v;
        return mimic::generate(mimic::from_sliders(s));
    };
    for (const char* finger : {"Thumb", "Index", "Middle", "Ring", "Pinky"}) {
        std::string name = finger;
        name[0] = char(std::tolower(name[0]));
        name += "_length";
        const Body b = slider(name, 0.6f);
        for (const char* side : {".L", ".R"}) {
            const std::string root = std::string(finger) + "1" + side, tip = std::string(finger) + "3" + side;
            INFO(name << side);
            CHECK(reach(b, root, tip) - reach(base, root, tip) == doctest::Approx(0.6f).epsilon(0.25));
            const std::string other = std::string(finger) == "Index" ? "Middle" : "Index";
            CHECK(std::fabs(reach(b, other + "1" + side, other + "3" + side) - reach(base, other + "1" + side, other + "3" + side)) < 0.02f);
        }
    }
    {
        const Body b = slider("hand_size", 10.0f);
        for (const char* side : {".L", ".R"}) {
            const int w = joint(b, std::string("Hand") + side), t = joint(b, std::string("Middle3") + side);
            const float before = dist(base.joints[std::size_t(t)].world_position, base.joints[std::size_t(w)].world_position);
            const float after = dist(b.joints[std::size_t(t)].world_position, b.joints[std::size_t(w)].world_position);
            CHECK(after / before == doctest::Approx(1.10f).epsilon(0.002));
        }
    }
    {
        const auto foot = [](const Body& b) {
            float lo = 1e9f, hi = -1e9f;
            for (const Vec3& q : b.positions)
                if (q.x > 0.03f && q.y < 0.12f) {
                    lo = std::min(lo, q.z);
                    hi = std::max(hi, q.z);
                }
            return (hi - lo) * 100.0f;
        };
        for (const float cm : {0.8f, -0.8f}) {
            const Body b = slider("foot_length", cm);
            INFO("foot " << cm);
            CHECK(foot(b) - foot(base) == doctest::Approx(cm).epsilon(0.15));
            const int ankle = joint(b, "Foot.L");
            CHECK(std::fabs(b.joints[std::size_t(ankle)].world_position.y - base.joints[std::size_t(ankle)].world_position.y) < 0.001f);
        }
    }
}

TEST_CASE("MIMIC: body sliders follow their meaning and every slider extreme is valid") {
    const auto at = [](std::string_view n, float v) {
        mimic::Sliders s;
        s.value[std::size_t(mimic::slider_index(n))] = v;
        return measure(mimic::generate(mimic::from_sliders(s)));
    };
    const Measurements fem = at("frame", -1), masc = at("frame", 1);
    CHECK(masc.shoulder_width_cm > fem.shoulder_width_cm + 5.0f);
    CHECK(fem.hips_cm > masc.hips_cm + 10.0f);
    const Measurements thin = at("fullness", -1), full = at("fullness", 1);
    CHECK(full.waist_cm > thin.waist_cm + 50.0f);
    CHECK(full.thigh_cm > thin.thigh_cm + 20.0f);
    const Measurements weak = at("muscle", -1), strong = at("muscle", 1);
    CHECK(strong.waist_cm < weak.waist_cm);
    CHECK(strong.shoulder_width_cm > weak.shoulder_width_cm);

    CHECK(mimic::from_sliders({}) == mimic::Params{});
    mimic::Params base;
    base.height_cm = 190;
    base.identity[3] = 1;
    CHECK(mimic::from_sliders({}, base) == base);
    mimic::Sliders nan;
    nan.value.fill(std::nanf(""));
    CHECK(mimic::from_sliders(nan) == mimic::Params{});

    // Every slider at both ends at once (a hard case) and each alone stays a valid, closed body.
    const auto list = mimic::sliders();
    for (const bool high : {true, false}) {
        mimic::Sliders all;
        for (std::size_t i = 0; i < list.size(); ++i) all.value[i] = high ? list[i].max : list[i].min;
        const Body b = mimic::generate(mimic::from_sliders(all));
        INFO((high ? "all max" : "all min"));
        const auto issues = validate(b);
        for (const auto& s : issues) MESSAGE(s);
        CHECK(issues.empty());
    }
    for (std::size_t i = 0; i < list.size(); ++i)
        for (const bool high : {true, false}) {
            mimic::Sliders one;
            one.value[i] = high ? list[i].max : list[i].min;
            INFO(list[i].name << (high ? " max" : " min"));
            CHECK(validate(mimic::generate(mimic::from_sliders(one))).empty());
        }
}

TEST_CASE("MIMIC (ADR-0665): the leading man preset is a lean V-shape with a designed face") {
    const mimic::Preset* lead = mimic::find_preset("leading_male");
    REQUIRE(lead != nullptr);
    const Body b = mimic::generate(lead->design.resolve());
    CHECK(validate(b).empty());
    const Measurements m = measure(b);
    const Measurements avg = measure(mimic::generate(mimic::find_preset("average_male")->design.resolve()));
    // Athletic V-shape: chest at least 1.3x the waist (average_male is about 1.14x), waist well
    // under the average man's, shoulders broader than his.
    CHECK(m.chest_cm > 1.3f * m.waist_cm);
    CHECK(m.waist_cm < avg.waist_cm - 15.0f);
    CHECK(m.shoulder_width_cm > avg.shoulder_width_cm + 1.5f);
    // The face is designed, not the mean: head identity and face shapes are set and in range.
    float head = 0, face = 0;
    for (std::size_t i = 20; i < 40; ++i) head += std::fabs(lead->design.raw.identity[i]);
    for (const float f : lead->design.raw.face) {
        CHECK(std::fabs(f) <= 1.0f);
        face += std::fabs(f);
    }
    CHECK(head > 5.0f);
    CHECK(face > 5.0f);
    // A .gbody round trip keeps the design.
    CHECK(mimic::parse_text(mimic::write_text(lead->design)).design == lead->design);
}

TEST_CASE("MIMIC (ADR-0665): the leading woman preset is a toned hourglass with a designed face") {
    const mimic::Preset* lead = mimic::find_preset("leading_female");
    REQUIRE(lead != nullptr);
    const Body b = mimic::generate(lead->design.resolve());
    CHECK(validate(b).empty());
    const Measurements m = measure(b);
    const Measurements avg = measure(mimic::generate(mimic::find_preset("average_female")->design.resolve()));
    CHECK(m.waist_cm < 0.72f * m.hips_cm); // average_female is about 0.78
    CHECK(m.waist_cm < avg.waist_cm - 10.0f);
    CHECK(m.neck_cm > 29.0f);
    float head = 0;
    for (std::size_t i = 20; i < 40; ++i) head += std::fabs(lead->design.raw.identity[i]);
    CHECK(head > 1.5f);
    for (const float f : lead->design.raw.face) CHECK(std::fabs(f) <= 1.0f);
    CHECK(mimic::parse_text(mimic::write_text(lead->design)).design == lead->design);
}

TEST_CASE("MIMIC: presets and seeded Generate give valid, distinct bodies") {
    const auto list = mimic::presets();
    REQUIRE(list.size() >= 10);
    for (std::size_t i = 0; i < list.size(); ++i) {
        INFO(list[i].id);
        CHECK(mimic::find_preset(list[i].id) == &list[i]);
        for (std::size_t j = 0; j < i; ++j) CHECK(list[j].id != list[i].id);
        const Body b = mimic::generate(list[i].design.resolve());
        const auto issues = validate(b);
        for (const auto& m : issues) MESSAGE(m);
        CHECK(issues.empty());
        if (list[i].design.raw.height_cm > 0) CHECK(b.height_m * 100.0f == doctest::Approx(list[i].design.raw.height_cm).epsilon(1e-4));
    }
    CHECK(mimic::find_preset("nope") == nullptr);
    const Measurements m = measure(mimic::generate(mimic::find_preset("average_male")->design.resolve()));
    const Measurements f = measure(mimic::generate(mimic::find_preset("average_female")->design.resolve()));
    CHECK(m.shoulder_width_cm > f.shoulder_width_cm);
    const Measurements heavy = measure(mimic::generate(mimic::find_preset("heavy_male")->design.resolve()));
    const Measurements slim = measure(mimic::generate(mimic::find_preset("slim_male")->design.resolve()));
    CHECK(heavy.waist_cm > slim.waist_cm + 20.0f);

    CHECK(mimic::random(7) == mimic::random(7));
    CHECK(!(mimic::random(7) == mimic::random(8)));
    CHECK(mimic::random(7, 0.0f) == mimic::Design{});
    // Platform-independent stream: pin the first draws.
    const mimic::Design r = mimic::random(42);
    CHECK(r.raw.identity[0] == doctest::Approx(0.705799f).epsilon(1e-5));
    CHECK(r.raw.proportions[std::size_t(mimic::proportion_index("uparms"))] == doctest::Approx(0.0435961f).epsilon(1e-5));
    float spread = 0;
    for (std::uint64_t seed = 1; seed <= 24; ++seed) {
        const mimic::Design d = mimic::random(seed);
        INFO("seed " << seed);
        for (const float c : d.raw.identity) CHECK(std::fabs(c) <= 2.5f);
        for (const float c : d.raw.face)
            CHECK(std::fabs(c) <= 0.8f);
        CHECK(d.raw.brows == d.raw.brows.clamped());
        CHECK(!(d.raw.brows == BrowShape{}));
        spread += std::fabs(d.raw.identity[0]);
        const auto ri = mimic::proportion_index("r_hands"), li = mimic::proportion_index("l_hands");
        CHECK(d.raw.proportions[std::size_t(ri)] == d.raw.proportions[std::size_t(li)]);
        CHECK(validate(mimic::generate(d.resolve())).empty());
    }
    CHECK(spread / 24.0f > 0.3f); // actually random, not the mean
}

TEST_CASE("MIMIC: .gbody text round-trips every parameter exactly") {
    for (std::uint64_t seed = 1; seed <= 8; ++seed) {
        mimic::Design d = mimic::random(seed);
        d.raw.height_cm = 160.0f + float(seed) * 3.3f;
        d.raw.girth[std::size_t(mimic::Girth::Calf)] = 0.123f;
        d.raw.girth_side[std::size_t(mimic::Girth::Thigh)] = -0.0625f;
        d.raw.face[std::size_t(mimic::FaceShape::ChinHeight)] = 0.375f - 0.05f * float(seed);
        d.raw.proportions[std::size_t(mimic::proportion_index("l_index2_length"))] = -0.2f;
        d.raw.asymmetry = 0.25f * float(seed % 5);
        const auto sl = mimic::sliders();
        for (std::size_t i = 0; i < sl.size(); ++i) d.sliders.value[i] = sl[i].min + (sl[i].max - sl[i].min) * float((i * 7 + seed) % 11) / 10.0f;
        const std::string text = mimic::write_text(d);
        CHECK(mimic::is_mimic_text(text));
        const mimic::TextResult back = mimic::parse_text(text);
        INFO(text);
        CHECK(back.warnings.empty());
        CHECK(back.design == d);
        CHECK(mimic::write_text(back.design) == text);
    }
    CHECK(mimic::parse_text(mimic::write_text({})).design == mimic::Design{});
    const mimic::TextResult bad = mimic::parse_text("# x\nmodel mimic\nidentity.body99 1\nslider.waist 99\nheight tall\npreset petite\nproportion.uparms 0.5\n");
    CHECK(bad.warnings.size() == 3);
    CHECK(bad.design.sliders.value[std::size_t(mimic::Slider::HandSize)] == mimic::find_preset("petite")->design.sliders.value[std::size_t(mimic::Slider::HandSize)]);
    CHECK(bad.design.raw.proportions[std::size_t(mimic::proportion_index("uparms"))] == 0.5f);
    CHECK(mimic::parse_text("slider.waist 99\nmodel mimic").design.sliders.value[std::size_t(mimic::Slider::Waist)] == 15.0f);
    // Mannequin .gbody files are not MIMIC files and still parse as before.
    CHECK(!mimic::is_mimic_text("# body\nheight 180\nmuscle 0.3\n"));
    CHECK(!mimic::is_mimic_text(write_params(BodyParams{})));
    CHECK(parse_params(write_params(BodyParams{})).warnings.empty());
    CHECK(mimic::parse_text("height 180\n").warnings.size() == 1); // missing model line
}

TEST_CASE("MIMIC: generation and expressions fit the interactive budget") {
    using clock = std::chrono::steady_clock;
    (void)mimic::generate(); // first call parses the embedded asset
    mimic::Params p;
    p.identity[0] = 1.0f;
    p.identity[25] = -1.0f;
    // Best of three: one sample measures the scheduler as much as the code.
    Body b;
    double gen_ms = 1e9;
    for (int i = 0; i < 3; ++i) {
        const auto t0 = clock::now();
        b = mimic::generate(p);
        gen_ms = std::min(gen_ms, std::chrono::duration<double, std::milli>(clock::now() - t0).count());
    }
    const auto t1 = clock::now();
    const auto e = expressions(b);
    const double expr_ms = std::chrono::duration<double, std::milli>(clock::now() - t1).count();
    MESSAGE("MIMIC generate " << gen_ms << " ms, 52 ARKit expressions " << expr_ms << " ms");
    CHECK(!e.empty());
#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED
    // MSVC builds run slower than GCC and Clang ones on the shared Windows CI runners (generate
    // 58 to 73 ms against about 44 ms on Linux; expressions 550 ms in one release run), so they
    // get their own, wider budgets.
#if defined(_MSC_VER) && !defined(__clang__)
    CHECK(gen_ms < 100.0);
    CHECK(expr_ms < 900.0);
#else
    CHECK(gen_ms < 50.0);
    CHECK(expr_ms < 400.0);
#endif
#endif
}

TEST_CASE("MIMIC: baked materials texture the skin and eyes and embed in the GLB") {
    Body b = mimic::generate(mimic::Design{}.resolve());
    mimic::BakeOptions small;
    small.skin_size = 512;
    small.eye_size = 128;
    // Rejects bad sizes and non-MIMIC bodies, leaving the body untouched.
    mimic::BakeOptions bad = small;
    bad.skin_size = 500;
    CHECK_FALSE(mimic::bake_materials(b, {}, bad));
    CHECK(b.textures.empty());
    Body mannequin = generate(find_preset("average_female")->params);
    CHECK_FALSE(mimic::bake_materials(mannequin, {}, small));

    REQUIRE(mimic::bake_materials(b, {}, small));
    REQUIRE(b.textures.size() == 12); // + EyeOcclusionFade (ADR-1901)
    for (const Texture& t : b.textures) CHECK(t.rgba.size() == std::size_t(t.width) * t.height * 4);
    CHECK(b.textures[0].width == 512);
    CHECK(b.textures[3].width == 128);
    const BodyPart& skin = b.parts[0];
    CHECK(skin.base_color_texture == 0);
    CHECK(skin.normal_texture == 1);
    CHECK(skin.orm_texture == 2);
    int eye_parts = 0;
    for (const BodyPart& p : b.parts)
        if (p.name == "eye_iris" || p.name == "eye_sclera") eye_parts += p.base_color_texture == 3;
    CHECK(eye_parts == 2);
    // ADR-1509: the iris and sclera share an EyeNormal relief map, appended after the mouth maps.
    for (const BodyPart& p : b.parts)
        if (p.name == "eye_iris" || p.name == "eye_sclera") CHECK(p.normal_texture == 10);

    // Every skin texel the triangles touch is filled (no black holes in the atlas): sample at
    // each skin vertex's UV.
    const Texture& col = b.textures[0];
    const auto texel = [&](const Texture& t, std::array<float, 2> uv) {
        const std::uint32_t x = std::min(t.width - 1, std::uint32_t(uv[0] * float(t.width)));
        const std::uint32_t y = std::min(t.height - 1, std::uint32_t(uv[1] * float(t.height)));
        const std::uint8_t* p = &t.rgba[(std::size_t(y) * t.width + x) * 4];
        return std::array<int, 4>{p[0], p[1], p[2], p[3]};
    };
    int black = 0, checked = 0;
    for (std::uint32_t i = 0; i < skin.index_count; i += 97) {
        const auto c = texel(col, b.uvs[b.indices[skin.first_index + i]]);
        black += c[0] + c[1] + c[2] < 30;
        ++checked;
    }
    CHECK(black == 0);
    CHECK(checked > 500);

    // Lips are redder than the forehead: compare red/green at the mouth rim with a skin point
    // well above the eyes near the midline.
    const BodyPart* bag = nullptr;
    const BodyPart* sclera = nullptr;
    for (const BodyPart& p : b.parts) {
        if (p.name == "mouth_bag") bag = &p;
        if (p.name == "eye_sclera") sclera = &p;
    }
    REQUIRE(bag);
    REQUIRE(sclera);
    float eye_y = -1e9f;
    for (std::uint32_t i = 0; i < sclera->index_count; ++i) eye_y = std::max(eye_y, b.positions[b.indices[sclera->first_index + i]].y);
    std::vector<std::uint8_t> is_skin(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < skin.index_count; ++i) is_skin[b.indices[skin.first_index + i]] = 1;
    double lip_ratio = 0;
    int lip_n = 0;
    for (std::uint32_t i = 0; i < bag->index_count; ++i) {
        const std::uint32_t v = b.indices[bag->first_index + i];
        if (!is_skin[v]) continue;
        const auto c = texel(col, b.uvs[v]);
        lip_ratio += double(c[0]) / std::max(1, c[1]);
        ++lip_n;
    }
    REQUIRE(lip_n > 8);
    lip_ratio /= lip_n;
    double brow_ratio = 0;
    int brow_n = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const Vec3 p = b.positions[v];
        if (!is_skin[v] || std::abs(p.x) > 0.01f || p.y < eye_y + 0.045f || p.y > eye_y + 0.06f || b.normals[v].z < 0.5f) continue;
        const auto c = texel(col, b.uvs[v]);
        brow_ratio += double(c[0]) / std::max(1, c[1]);
        ++brow_n;
    }
    REQUIRE(brow_n > 0);
    brow_ratio /= brow_n;
    CHECK(lip_ratio > brow_ratio * 1.12);

    // Normal map is a valid tangent-space map (z up, near-flat on average).
    const Texture& nrm = b.textures[1];
    double nz = 0;
    for (std::size_t i = 0; i < nrm.rgba.size(); i += 4) nz += nrm.rgba[i + 2];
    CHECK(nz / double(nrm.rgba.size() / 4) > 240);

    // Deterministic for the same look; a different seed changes the pattern.
    Body b2 = mimic::generate(mimic::Design{}.resolve());
    REQUIRE(mimic::bake_materials(b2, {}, small));
    CHECK(b2.textures[0].rgba == b.textures[0].rgba);
    CHECK(b2.textures[1].rgba == b.textures[1].rgba);
    mimic::SkinLook other;
    other.seed = 7;
    REQUIRE(mimic::bake_materials(b2, other, small));
    CHECK(b2.textures[1].rgba != b.textures[1].rgba);
    // A deeper tone is darker overall.
    mimic::SkinLook deep;
    deep.tone = 0.8f;
    REQUIRE(mimic::bake_materials(b2, deep, small));
    const auto mean = [](const Texture& t) {
        double s = 0;
        for (std::size_t i = 0; i < t.rgba.size(); i += 4) s += t.rgba[i] + t.rgba[i + 1] + t.rgba[i + 2];
        return s;
    };
    CHECK(mean(b2.textures[0]) < 0.7 * mean(b.textures[0]));

    // GLB: images, textures and material slots, PNG payloads, skin factor left white.
    const std::vector<std::uint8_t> glb = write_glb(b, "Tex", {}, {0.62f, 0.60f, 0.58f}, false, {}, false);
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl));
    REQUIRE(doc);
    const json::Value* images = doc->find("images");
    REQUIRE(images);
    REQUIRE(images->as_array().size() == 12);
    const std::uint8_t* bin = glb.data() + 20 + jl + 8;
    const json::Value* views = doc->find("bufferViews");
    REQUIRE(views);
    for (const json::Value& img : images->as_array()) {
        const json::Value& view = views->as_array()[std::size_t(img.find("bufferView")->as_int())];
        const std::size_t off = std::size_t(view.find("byteOffset")->as_int());
        CHECK(std::memcmp(bin + off, "\x89PNG", 4) == 0);
    }
    REQUIRE(doc->find("textures"));
    CHECK(doc->find("textures")->as_array().size() == 12);
    const json::Value& m0 = doc->find("materials")->as_array()[0];
    const json::Value* pbr = m0.find("pbrMetallicRoughness");
    REQUIRE(pbr);
    CHECK(pbr->find("baseColorTexture"));
    CHECK(pbr->find("metallicRoughnessTexture"));
    CHECK(m0.find("normalTexture"));
    CHECK(m0.find("occlusionTexture"));
    CHECK(pbr->find("baseColorFactor")->as_array()[0].as_float() == doctest::Approx(1.0f));
}

TEST_CASE("MIMIC: eyelashes grow from the lid margins, clear the eyes and turn with a blink") {
    for (const std::uint64_t seed : {0ull, 19ull}) {
        CAPTURE(seed);
        Body b = mimic::generate(seed ? mimic::random(seed).resolve() : mimic::Design{}.resolve());
        const BodyPart* lashes = nullptr;
        const BodyPart* sclera = nullptr;
        for (const BodyPart& p : b.parts) {
            if (p.name == "eye_lashes") lashes = &p;
            if (p.name == "eye_sclera") sclera = &p;
        }
        REQUIRE(lashes);
        REQUIRE(sclera);
        CHECK(lashes->double_sided);
        CHECK(lashes->index_count == 2u * 160u * 8u * 3u);
        CHECK(validate(b).empty());
        std::uint32_t v0 = ~0u, v1 = 0;
        for (std::uint32_t i = 0; i < lashes->index_count; ++i) {
            v0 = std::min(v0, b.indices[lashes->first_index + i]);
            v1 = std::max(v1, b.indices[lashes->first_index + i]);
        }
        CHECK(v1 + 1 - v0 == 2u * 160u * 10u);
        // Eye centres and radius from the sclera (front-most and back-most z per side).
        Vec3 c[2]{};
        float r[2]{};
        for (int side = 0; side < 2; ++side) {
            Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
            for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
                const Vec3 p = b.positions[b.indices[sclera->first_index + i]];
                if ((p.x >= 0) != (side == 0)) continue;
                lo = math::min(lo, p), hi = math::max(hi, p);
            }
            c[side] = (lo + hi) * 0.5f;
            r[side] = 0.5f * (hi.y - lo.y);
        }
        const auto inside_eye = [&](const std::vector<Vec3>& pos) {
            int bad = 0;
            for (std::uint32_t v = v0; v <= v1; ++v) {
                const int side = pos[v].x >= 0 ? 0 : 1;
                bad += math::length(pos[v] - c[side]) < r[side];
            }
            return bad;
        };
        CHECK(inside_eye(b.positions) == 0);
        // Upper lashes reach 7-14 mm from their root on the mean body and point forward.
        float longest = 0;
        for (std::uint32_t v = v0; v + 9 <= v1; v += 10) longest = std::max(longest, math::length(b.positions[v + 8] - b.positions[v]));
        CHECK(longest > 0.007f);
        CHECK(longest < 0.016f);
        const std::vector<Expression> ex = expressions(b);
        for (const char* name : {"eyeBlinkLeft", "eyeBlinkRight", "eyeWideLeft", "eyeSquintRight"}) {
            CAPTURE(name);
            const Expression* x = nullptr;
            for (const Expression& e : ex)
                if (e.name == name) x = &e;
            REQUIRE(x);
            CHECK(std::is_sorted(x->indices.begin(), x->indices.end()));
            std::vector<Vec3> moved = b.positions;
            int lash_rows = 0;
            for (std::size_t i = 0; i < x->indices.size(); ++i) {
                moved[x->indices[i]] = moved[x->indices[i]] + x->position_deltas[i];
                lash_rows += x->indices[i] >= v0 && x->indices[i] <= v1;
            }
            CHECK(lash_rows > 500);
            CHECK(inside_eye(moved) == 0);
        }
        // A closed upper lid turns its lashes down: the mean tip-minus-root y goes negative.
        const Expression* blink = nullptr;
        for (const Expression& e : ex)
            if (e.name == "eyeBlinkLeft") blink = &e;
        REQUIRE(blink);
        std::vector<Vec3> moved = b.positions;
        for (std::size_t i = 0; i < blink->indices.size(); ++i) moved[blink->indices[i]] = moved[blink->indices[i]] + blink->position_deltas[i];
        // Side of the left eye: the one whose upper lashes move most.
        float rest_dy[2]{}, closed_dy[2]{};
        for (int side = 0; side < 2; ++side)
            for (int l = 0; l < 120; ++l) {
                const std::uint32_t v = v0 + std::uint32_t(side * 1600 + l * 10);
                rest_dy[side] += b.positions[v + 8].y - b.positions[v].y;
                closed_dy[side] += moved[v + 8].y - moved[v].y;
            }
        const int s = std::abs(closed_dy[0] - rest_dy[0]) > std::abs(closed_dy[1] - rest_dy[1]) ? 0 : 1;
        CHECK(rest_dy[s] > 0);
        CHECK(closed_dy[s] < 0.3f * rest_dy[s]);
    }
}

TEST_CASE("MIMIC: tear line, caruncle and eye occlusion sit on the eye, clear it and follow the lids") {
    for (const std::uint64_t seed : {0ull, 19ull}) {
        CAPTURE(seed);
        const Body b = mimic::generate(seed ? mimic::random(seed).resolve() : mimic::Design{}.resolve());
        const BodyPart *tear = nullptr, *car = nullptr, *sclera = nullptr;
        for (const BodyPart& p : b.parts) {
            if (p.name == "eye_tearline") tear = &p;
            if (p.name == "eye_caruncle") car = &p;
            if (p.name == "eye_sclera") sclera = &p;
        }
        REQUIRE(tear);
        REQUIRE(car);
        REQUIRE(sclera);
        CHECK(tear->double_sided);
        CHECK(car->double_sided);
        CHECK(tear->base_color[3] < 0.2f); // a wet film: mostly specular
        CHECK(tear->roughness < 0.1f);
        CHECK(car->base_color[0] > car->base_color[1] + 0.2f); // pink
        CHECK(validate(b).empty());
        const auto range = [&](const BodyPart& p) {
            std::uint32_t lo = ~0u, hi = 0;
            for (std::uint32_t i = 0; i < p.index_count; ++i) lo = std::min(lo, b.indices[p.first_index + i]), hi = std::max(hi, b.indices[p.first_index + i]);
            return std::pair{lo, hi};
        };
        const auto [t0, t1] = range(*tear);
        const auto [k0, k1] = range(*car);
        CHECK(t1 + 1 == k0);
        CHECK(k1 + 1 - k0 == 2u * 49u);
        Vec3 c[2]{};
        float r[2]{};
        for (int side = 0; side < 2; ++side) {
            Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
            for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
                const Vec3 p = b.positions[b.indices[sclera->first_index + i]];
                if ((p.x >= 0) != (side == 0)) continue;
                lo = math::min(lo, p), hi = math::max(hi, p);
            }
            c[side] = (lo + hi) * 0.5f;
            r[side] = 0.5f * (hi.y - lo.y);
        }
        // Outside the eye (no closer to its centre than the sclera radius) and near it.
        const auto count = [&](const std::vector<Vec3>& pos, std::uint32_t v0, std::uint32_t v1, float lo_gap, float hi_gap) {
            int out = 0;
            for (std::uint32_t v = v0; v <= v1; ++v) {
                const int side = pos[v].x >= 0 ? 0 : 1;
                const float d = math::length(pos[v] - c[side]) - r[side];
                out += d < lo_gap || d > hi_gap;
            }
            return out;
        };
        CHECK(count(b.positions, t0, t1, 0.0f, 0.004f) == 0);
        // The caruncle clears the eye at every gaze in the 30-degree cone, so in the inner corner it
        // stands up to about 2.5 mm off the resting eye (the lids keep the same envelope).
        CHECK(count(b.positions, k0, k1, 0.0f, 0.0035f) == 0);
        // The caruncle sits in the inner corner: nearer the midline than the iris, within a few mm
        // of the eye's medial extreme.
        for (int side = 0; side < 2; ++side) {
            const float sgn = side == 0 ? 1.0f : -1.0f;
            const std::uint32_t apex = k0 + std::uint32_t(side * 49);
            CHECK(sgn * (b.positions[apex].x - c[side].x) < -0.6f * r[side]);
        }
        // Eye occlusion (ADR-0618): three dark translucent bands fading away from the lid margin,
        // over one strip per eye right after the caruncle, lying on the eye.
        const BodyPart* occ[3] = {};
        for (const BodyPart& p : b.parts)
            for (int k = 0; k < 3; ++k)
                if (p.name == std::array<const char*, 3>{"eye_occlusion", "eye_occlusion_mid", "eye_occlusion_outer"}[std::size_t(k)]) occ[k] = &p;
        REQUIRE(occ[0]);
        REQUIRE(occ[1]);
        REQUIRE(occ[2]);
        for (int k = 0; k < 3; ++k) {
            CHECK(occ[k]->double_sided);
            CHECK(occ[k]->base_color[0] < 0.2f);
            CHECK(occ[k]->index_count == occ[0]->index_count);
            if (k) CHECK(occ[k]->base_color[3] < occ[k - 1]->base_color[3]);
        }
        CHECK(occ[0]->base_color[3] < 0.7f);
        CHECK(occ[2]->base_color[3] > 0.0f);
        std::uint32_t o0 = ~0u, o1 = 0;
        for (const BodyPart* p : occ) {
            const auto [lo, hi] = range(*p);
            o0 = std::min(o0, lo), o1 = std::max(o1, hi);
        }
        CHECK(o0 == k1 + 1);
        CHECK(count(b.positions, o0, o1, 0.0f, 0.004f) == 0);
        const std::vector<Expression> ex = expressions(b);
        for (const char* name : {"eyeBlinkLeft", "eyeWideRight", "eyeLookUpLeft", "eyeLookDownRight"}) {
            CAPTURE(name);
            const Expression* x = nullptr;
            for (const Expression& e : ex)
                if (e.name == name) x = &e;
            REQUIRE(x);
            std::vector<Vec3> moved = b.positions;
            int rows = 0;
            for (std::size_t i = 0; i < x->indices.size(); ++i) {
                moved[x->indices[i]] = moved[x->indices[i]] + x->position_deltas[i];
                rows += x->indices[i] >= o0 && x->indices[i] <= o1;
            }
            CHECK(rows > 40);
            CHECK(count(moved, o0, o1, 0.0f, 0.006f) == 0);
        }
        for (const char* name : {"eyeBlinkLeft", "eyeBlinkRight", "eyeWideLeft", "eyeSquintRight"}) {
            CAPTURE(name);
            const Expression* x = nullptr;
            for (const Expression& e : ex)
                if (e.name == name) x = &e;
            REQUIRE(x);
            CHECK(std::is_sorted(x->indices.begin(), x->indices.end()));
            std::vector<Vec3> moved = b.positions;
            int rows = 0;
            for (std::size_t i = 0; i < x->indices.size(); ++i) {
                moved[x->indices[i]] = moved[x->indices[i]] + x->position_deltas[i];
                rows += x->indices[i] >= t0 && x->indices[i] <= t1;
            }
            CHECK(rows > 40);
            CHECK(count(moved, t0, t1, 0.0f, 0.006f) == 0);
        }
    }
}

TEST_CASE("MIMIC: eyebrow hairs are planted on the brow skin, lie along it and move with it") {
    for (const std::uint64_t seed : {0ull, 19ull}) {
        CAPTURE(seed);
        const Body b = mimic::generate(seed ? mimic::random(seed).resolve() : mimic::Design{}.resolve());
        const BodyPart *brows = nullptr, *sclera = nullptr;
        for (const BodyPart& p : b.parts) {
            if (p.name == "eye_brows") brows = &p;
            if (p.name == "eye_sclera") sclera = &p;
        }
        REQUIRE(brows);
        REQUIRE(sclera);
        CHECK(brows->double_sided);
        const std::uint32_t per = std::uint32_t(std::max(1L, std::lround(650.0f * b.brows.density)));
        CHECK(per == (seed ? per : 650u));
        CHECK(brows->index_count == 2u * per * 6u * 3u);
        CHECK(validate(b).empty());
        std::uint32_t v0 = ~0u, v1 = 0;
        for (std::uint32_t i = 0; i < brows->index_count; ++i)
            v0 = std::min(v0, b.indices[brows->first_index + i]), v1 = std::max(v1, b.indices[brows->first_index + i]);
        CHECK(v1 + 1 == b.positions.size());
        CHECK(v1 + 1 - v0 == 2u * per * 8u);
        Vec3 eye[2]{};
        int n[2]{};
        for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
            const Vec3 p = b.positions[b.indices[sclera->first_index + i]];
            eye[p.x >= 0 ? 0 : 1] = eye[p.x >= 0 ? 0 : 1] + p, ++n[p.x >= 0 ? 0 : 1];
        }
        eye[0] = eye[0] / float(n[0]), eye[1] = eye[1] / float(n[1]);
        const float mm = std::abs(eye[0].x - eye[1].x) / 63.0f;
        // Roots (vertex pairs 0/1 of each hair) sit 8-26 mm above the eye centre, within the arc
        // from 22 mm medial to 30 mm lateral, and on the skin: the nearest skin vertex within 3 mm.
        const BodyPart& skin = b.parts[0];
        std::vector<Vec3> skin_v;
        for (std::uint32_t i = 0; i < skin.index_count; ++i) skin_v.push_back(b.positions[b.indices[skin.first_index + i]]);
        int off = 0, far = 0, flat = 0, hairs = 0;
        for (std::uint32_t v = v0; v + 7 <= v1; v += 8, ++hairs) {
            const Vec3 r = (b.positions[v] + b.positions[v + 1]) * 0.5f, tip = (b.positions[v + 6] + b.positions[v + 7]) * 0.5f;
            const int side = r.x >= 0 ? 0 : 1;
            const float xl = (r.x - eye[side].x) * (side == 0 ? 1.0f : -1.0f) / mm, yl = (r.y - eye[side].y) / mm;
            off += xl < -22 || xl > 30 || yl < 8 || yl > 26;
            if (hairs % 25 == 0) {
                float best = 1e9f;
                for (const Vec3& s : skin_v) best = std::min(best, math::length(s - r));
                far += best > 0.003f;
            }
            // Hairs lie along the skin: the tip is no more than 3 mm further forward than the root.
            flat += tip.z - r.z > 0.003f;
        }
        CHECK(hairs == int(2 * per));
        CHECK(off == 0);
        CHECK(far == 0);
        CHECK(flat == 0);
        const std::vector<Expression> ex = expressions(b);
        const Expression* up = nullptr;
        for (const Expression& e : ex)
            if (e.name == "browInnerUp") up = &e;
        REQUIRE(up);
        CHECK(std::is_sorted(up->indices.begin(), up->indices.end()));
        int rows = 0;
        float rise = 0;
        for (std::size_t i = 0; i < up->indices.size(); ++i)
            if (up->indices[i] >= v0) ++rows, rise += up->position_deltas[i].y;
        CHECK(rows > int(per) * 3 / 4);
        CHECK(rise > 0); // raising the inner brows lifts the hairs
    }
}

TEST_CASE("MIMIC (ADR-0679): eye_open widens the lid aperture and leaves the eyes and canthi put") {
    const Body base = mimic::generate();
    const int eye_l = joint(base, "Eye.L"), eye_r = joint(base, "Eye.R");
    REQUIRE(eye_l >= 0);
    REQUIRE(eye_r >= 0);
    const Vec3 el = base.joints[std::size_t(eye_l)].world_position, er = base.joints[std::size_t(eye_r)].world_position;
    const float cx = 0.5f * (el.x + er.x), mm = std::abs(el.x - er.x) / 63.0f;
    REQUIRE(mimic::face_shapes()[std::size_t(mimic::FaceShape::EyeOpen)].name == "eye_open");
    for (const float k : {-1.0f, 1.0f}) {
        mimic::Params p;
        p.face[std::size_t(mimic::FaceShape::EyeOpen)] = k;
        const Body b = mimic::generate(p);
        INFO("eye_open " << k);
        REQUIRE(b.positions.size() == base.positions.size());
        CHECK(dist(b.joints[std::size_t(eye_l)].world_position, el) < 1e-6f);
        CHECK(dist(b.joints[std::size_t(eye_r)].world_position, er) < 1e-6f);
        const BodyPart& skin = b.parts[0];
        std::vector<char> on_skin(b.positions.size(), 0);
        for (std::uint32_t i = 0; i < skin.index_count; ++i) on_skin[b.indices[skin.first_index + i]] = 1;
        // Mean vertical move of the lid skin above and below each pupil, and the largest move far
        // from the eyes.
        double up[2]{}, down[2]{};
        int nu[2]{}, nd[2]{};
        float far = 0;
        for (std::size_t v = 0; v < base.positions.size(); ++v) {
            if (!on_skin[v]) continue;
            const Vec3 q = base.positions[v];
            const int s = q.x >= cx ? 0 : 1;
            const Vec3 e = s == 0 ? el : er, d = b.positions[v] - q;
            const float x = (q.x - e.x) / mm, y = (q.y - e.y) / mm, z = (q.z - e.z) / mm;
            if (std::abs(x) < 4 && z > 6) {
                if (y > 3 && y < 9) up[s] += d.y / mm, ++nu[s];
                if (y < -3 && y > -9) down[s] += d.y / mm, ++nd[s];
            }
            if (std::min(dist(q, el), dist(q, er)) > 0.035f * (63.0f * mm / 0.063f) && std::abs(q.y - el.y) < 0.15f)
                far = std::max(far, std::sqrt(math::dot(d, d)));
        }
        for (int s = 0; s < 2; ++s) {
            REQUIRE(nu[s] > 0);
            REQUIRE(nd[s] > 0);
            up[s] /= nu[s], down[s] /= nd[s];
            MESSAGE("side " << s << " at " << k << ": upper lid " << up[s] << " mm, lower lid " << down[s] << " mm");
            CHECK(up[s] * double(k) > 0.4);
            CHECK(down[s] * double(k) < -0.2);
        }
        CHECK(std::abs(up[0] - up[1]) < 0.25); // symmetric
        CHECK(far < 1e-5f);
    }
}

TEST_CASE("MIMIC: eye-region shapes move each eye with its lids and socket, symmetrically") {
    const Body base = mimic::generate();
    const int eye_l = joint(base, "Eye.L"), eye_r = joint(base, "Eye.R");
    REQUIRE(eye_l >= 0);
    REQUIRE(eye_r >= 0);
    const Vec3 el = base.joints[std::size_t(eye_l)].world_position, er = base.joints[std::size_t(eye_r)].world_position;
    const float cx = 0.5f * (el.x + er.x), scale = std::abs(el.x - er.x) / 0.063f;
    const auto expect = [&](mimic::FaceShape f, float k, int side, Vec3 q) {
        const Vec3 e = side == 0 ? el : er;
        const float sx = side == 0 ? 1.0f : -1.0f, m = 0.003f * scale * k;
        switch (f) {
        case mimic::FaceShape::EyeSpacing:
            return Vec3{sx * m, 0, 0};
        case mimic::FaceShape::EyeHeight:
            return Vec3{0, m, 0};
        case mimic::FaceShape::EyeDepth:
            return Vec3{0, 0, -m};
        case mimic::FaceShape::EyeSize:
            return (q - e) * (0.08f * k);
        default: {
            const float a = sx * k / 6.0f, x = q.x - e.x, y = q.y - e.y;
            return Vec3{x * std::cos(a) - y * std::sin(a) - x, x * std::sin(a) + y * std::cos(a) - y, 0};
        }
        }
    };
    for (const mimic::FaceShape f : {mimic::FaceShape::EyeSpacing, mimic::FaceShape::EyeHeight,
                                     mimic::FaceShape::EyeDepth, mimic::FaceShape::EyeTilt, mimic::FaceShape::EyeSize})
        for (const float k : {-1.0f, 1.0f}) {
            mimic::Params p;
            p.face[std::size_t(f)] = k;
            const Body b = mimic::generate(p);
            INFO(mimic::face_shapes()[std::size_t(f)].name << " at " << k);
            REQUIRE(b.positions.size() == base.positions.size());
            // The joints move as documented (tilt turns about the joint, which stays put).
            for (int s = 0; s < 2; ++s) {
                const int j = s == 0 ? eye_l : eye_r;
                const Vec3 want = (s == 0 ? el : er) + expect(f, k, s, s == 0 ? el : er);
                CHECK(dist(b.joints[std::size_t(j)].world_position, want) < 2e-5f);
            }
            // The skin within 15 mm of an eye (lids, lid margins, inner socket) moves with it as one
            // piece; the eyeball rides the joint.
            float worst = 0, far = 0;
            const BodyPart& skin = b.parts[0];
            std::vector<char> on_skin(b.positions.size(), 0);
            for (std::uint32_t i = 0; i < skin.index_count; ++i)
                on_skin[b.indices[skin.first_index + i]] = 1;
            for (std::size_t v = 0; v < base.positions.size(); ++v) {
                if (!on_skin[v]) continue; // the brows and lashes are regrown from the moved skin
                const Vec3 q = base.positions[v];
                const int s = q.x >= cx ? 0 : 1;
                const float r = dist(q, s == 0 ? el : er);
                const Vec3 d = b.positions[v] - q;
                // Eye size grows with the distance, so the 17 mm falloff shows sooner: check 12 mm.
                const float inner = f == mimic::FaceShape::EyeSize ? 0.012f : 0.015f;
                if (r < inner * scale) worst = std::max(worst, dist(d, expect(f, k, s, q)));
                // The nasal midline and anything 35 mm from both eyes stay put.
                if (std::min(dist(q, el), dist(q, er)) > 0.035f * scale && std::abs(q.y - el.y) < 0.15f)
                    far = std::max(far, std::sqrt(math::dot(d, d)));
            }
            CHECK(worst < 1.5e-4f);
            CHECK(far < 1e-5f);
            if (f == mimic::FaceShape::EyeSize)
                for (const BodyPart& part : b.parts) {
                    // The eyeball grows with the region: its radius is 8 % larger at +1.
                    if (part.name != "eye_sclera") continue;
                    const auto radius = [&](const Body& body, int j) {
                        const Vec3 c = body.joints[std::size_t(j)].world_position;
                        float r = 0;
                        for (std::uint32_t i = 0; i < part.index_count; ++i) {
                            const Vec3 q = body.positions[body.indices[part.first_index + i]];
                            if ((q.x >= cx) == (j == eye_l)) r = std::max(r, dist(q, c));
                        }
                        return r;
                    };
                    for (const int j : {eye_l, eye_r})
                        CHECK(radius(b, j) / radius(base, j) == doctest::Approx(1.0f + 0.08f * k).epsilon(0.02));
                }
            if (f != mimic::FaceShape::EyeTilt && f != mimic::FaceShape::EyeSize)
                for (const BodyPart& part : b.parts) {
                    if (part.name != "eye_sclera") continue;
                    float off = 0;
                    for (std::uint32_t i = 0; i < part.index_count; ++i) {
                        const std::uint32_t v = b.indices[part.first_index + i];
                        const int s = base.positions[v].x >= cx ? 0 : 1;
                        off =
                            std::max(off, dist(b.positions[v] - base.positions[v], expect(f, k, s, base.positions[v])));
                    }
                    CHECK(off < 2e-5f);
                }
            // The lids still clear the eyeballs in every expression (validate covers closure).
            CHECK(validate(b).empty());
        }
    // Spacing changes the interpupillary distance by 6 mm at +1.
    mimic::Params wide;
    wide.face[std::size_t(mimic::FaceShape::EyeSpacing)] = 1.0f;
    const Body w = mimic::generate(wide);
    const float ipd0 = dist(el, er),
                ipd1 = dist(w.joints[std::size_t(eye_l)].world_position, w.joints[std::size_t(eye_r)].world_position);
    CHECK(ipd1 - ipd0 == doctest::Approx(0.006f * scale).epsilon(0.02));
}

TEST_CASE("MIMIC: the mouth cavity stays behind the chin when face shapes thin the soft tissue") {
    // Seed 1's random face has a retruded chin; chin_projection -1 and lower_lip -1 are the extremes.
    std::vector<mimic::Params> cases{mimic::random(1).resolve(), mimic::random(9).resolve()};
    for (const float lip : {0.0f, -1.0f}) {
        mimic::Params p;
        p.face[std::size_t(mimic::FaceShape::ChinProjection)] = -1.0f;
        p.face[std::size_t(mimic::FaceShape::LowerLip)] = lip;
        cases.push_back(p);
    }
    for (std::size_t c = 0; c < cases.size(); ++c) {
        CAPTURE(c);
        const Body b = mimic::generate(cases[c]);
        const BodyPart* bag = nullptr;
        for (const BodyPart& q : b.parts)
            if (q.name == "mouth_bag") bag = &q;
        REQUIRE(bag);
        // The lowest lip-rim vertex: the bag's rim ring is its skin-shared vertices.
        float rim_lo = 1e9f, zmax = -1e9f;
        for (std::uint32_t i = 0; i < bag->index_count; ++i)
            zmax = std::max(zmax, b.positions[b.indices[bag->first_index + i]].z);
        const BodyPart& skin = b.parts[0];
        std::vector<char> on_skin(b.positions.size(), 0);
        for (std::uint32_t i = 0; i < skin.index_count; ++i)
            on_skin[b.indices[skin.first_index + i]] = 1;
        for (std::uint32_t i = 0; i < bag->index_count; ++i)
            if (const std::uint32_t v = b.indices[bag->first_index + i]; on_skin[v])
                rim_lo = std::min(rim_lo, b.positions[v].y);
        // Skin triangles of the lower face, for +z rays.
        std::vector<std::array<Vec3, 3>> tris;
        for (std::uint32_t i = 0; i + 2 < skin.index_count; i += 3) {
            const std::array<Vec3, 3> t{b.positions[b.indices[skin.first_index + i]],
                                        b.positions[b.indices[skin.first_index + i + 1]],
                                        b.positions[b.indices[skin.first_index + i + 2]]};
            if (std::max({t[0].y, t[1].y, t[2].y}) > rim_lo - 0.12f &&
                std::min({t[0].y, t[1].y, t[2].y}) < rim_lo + 0.005f &&
                std::max({t[0].z, t[1].z, t[2].z}) > zmax - 0.06f)
                tris.push_back(t);
        }
        const auto covered = [&](Vec3 o) {
            for (const auto& t : tris) {
                const Vec3 e1 = t[1] - t[0], e2 = t[2] - t[0], d{0, 0, 1};
                const Vec3 pv = math::cross(d, e2);
                const float det = math::dot(e1, pv);
                if (std::fabs(det) < 1e-12f) continue;
                const Vec3 tv = o - t[0];
                const float u = math::dot(tv, pv) / det;
                if (u < 0 || u > 1) continue;
                const Vec3 qv = math::cross(tv, e1);
                const float v = math::dot(d, qv) / det;
                if (v < 0 || u + v > 1) continue;
                if (math::dot(e2, qv) / det > 0) return true;
            }
            return false;
        };
        // Every bag triangle centroid and edge midpoint more than 3 mm below the lip line is under skin.
        int tested = 0, exposed = 0;
        for (std::uint32_t i = 0; i < bag->index_count; i += 3) {
            const Vec3 a0 = b.positions[b.indices[bag->first_index + i]],
                       a1 = b.positions[b.indices[bag->first_index + i + 1]],
                       a2 = b.positions[b.indices[bag->first_index + i + 2]];
            for (const Vec3 q :
                 {(a0 + a1 + a2) * (1.0f / 3.0f), (a0 + a1) * 0.5f, (a1 + a2) * 0.5f, (a0 + a2) * 0.5f}) {
                if (q.y > rim_lo - 0.003f || std::fabs(q.x) > 0.02f) continue;
                ++tested;
                exposed += !covered(q);
            }
        }
        CHECK(tested > 20);
        CHECK(exposed == 0);
    }
}

TEST_CASE("MIMIC: the brow groom sets hair count, arch, thickness, length, height and tail and leaves the skin alone") {
    struct Stats {
        std::size_t hairs{0}, first{0};
        float peak{0}, spread{0}, length{0};
        std::size_t up_rows{0};
    };
    const auto stats = [](const Body& b) {
        const BodyPart *brows = nullptr, *sclera = nullptr;
        for (const BodyPart& p : b.parts) {
            if (p.name == "eye_brows") brows = &p;
            if (p.name == "eye_sclera") sclera = &p;
        }
        REQUIRE(brows);
        REQUIRE(sclera);
        Stats st;
        std::uint32_t v0 = ~0u;
        for (std::uint32_t i = 0; i < brows->index_count; ++i)
            v0 = std::min(v0, b.indices[brows->first_index + i]);
        st.first = v0;
        st.hairs = (b.positions.size() - v0) / 8;
        float ey = 0, ex = 0;
        int n = 0;
        for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
            const Vec3 q = b.positions[b.indices[sclera->first_index + i]];
            if (q.x >= 0) ey += q.y, ex += q.x, ++n;
        }
        ey /= float(n), ex /= float(n);
        const float mm = 2.0f * ex / 63.0f;
        // Mid-arc roots (5 .. 12 mm lateral of the eye centre): mean height and its spread.
        float sum = 0, lo = 1e9f, hi = -1e9f, len = 0;
        int m = 0;
        for (std::size_t v = v0; v + 7 < b.positions.size(); v += 8) {
            const Vec3 r = (b.positions[v] + b.positions[v + 1]) * 0.5f,
                       tip = (b.positions[v + 6] + b.positions[v + 7]) * 0.5f;
            len += math::length(tip - r);
            if (r.x < 0) continue;
            const float xl = (r.x - ex) / mm, yl = (r.y - ey) / mm;
            if (xl < 5 || xl > 12) continue;
            sum += yl, lo = std::min(lo, yl), hi = std::max(hi, yl), ++m;
        }
        REQUIRE(m > 10);
        st.peak = sum / float(m), st.spread = hi - lo, st.length = len / float(st.hairs) / mm;
        for (const Expression& e : expressions(b))
            if (e.name == "browInnerUp")
                for (const std::uint32_t i : e.indices)
                    st.up_rows += i >= v0;
        CHECK(validate(b).empty());
        return st;
    };
    const Body base = mimic::generate(mimic::Design{}.resolve());
    CHECK(base.brows == BrowShape{});
    const Stats s0 = stats(base);
    CHECK(s0.hairs == 1300);
    mimic::Params p;
    p.brows = {0.5f, 1.3f, 1.0f, 1.4f};
    const Body groomed = mimic::generate(p);
    CHECK(groomed.brows == p.brows);
    const Stats s1 = stats(groomed);
    CHECK(s1.hairs == 650);
    CHECK(s1.first == s0.first);
    // The skin and everything before the brows is untouched.
    CHECK(std::equal(base.positions.begin(), base.positions.begin() + std::ptrdiff_t(s0.first),
                     groomed.positions.begin()));
    CHECK(s1.peak > s0.peak + 1.5f);     // higher arch
    CHECK(s1.spread > s0.spread * 1.1f); // thicker brow
    CHECK(s1.length > s0.length * 1.25f);
    CHECK(s1.up_rows > 200); // the hairs still follow the brow expressions
    p.brows = {0.2f, 0.5f, -1.0f, 0.6f};
    const Stats s2 = stats(mimic::generate(p));
    CHECK(s2.hairs == 260);
    CHECK(s2.peak < s0.peak - 1.0f);
    CHECK(s2.length < s0.length * 0.8f);
    // ADR-0690: height lowers the whole brow (-1 = 5 mm down), tail lowers the lateral end.
    mimic::Params lo;
    lo.brows.height = -1.0f;
    const Stats s3 = stats(mimic::generate(lo));
    CHECK(s3.hairs == s0.hairs);
    CHECK(s3.peak < s0.peak - 3.0f);
    CHECK(s3.peak > s0.peak - 7.0f);
    mimic::Params droop;
    droop.brows.tail = 1.0f;
    CHECK(stats(mimic::generate(droop)).peak < s0.peak - 0.5f); // mid-arc roots drop with the tail
    CHECK(BrowShape{1, 1, 0, 1, 5.0f, -5.0f}.clamped() == BrowShape{1, 1, 0, 1, 1.0f, -1.0f});
    mimic::Design hd;
    hd.raw.brows.height = -0.5f;
    CHECK(mimic::write_text(hd).find("brow.height -0.5") != std::string::npos);
    CHECK(mimic::parse_text(mimic::write_text(hd)).design.raw.brows == hd.raw.brows);
    // Clamping and the design text.
    mimic::Params wild, tame;
    wild.brows = {9.0f, -3.0f, 4.0f, 0.0f};
    tame.brows = {1.6f, 0.5f, 1.0f, 0.6f};
    CHECK(mimic::generate(wild).brows == tame.brows);
    CHECK(BrowShape{std::nanf(""), 1, 0, 1}.clamped() == BrowShape{});
    mimic::Design d;
    d.raw.brows = {0.75f, 1.2f, -0.5f, 1.25f};
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("brow.arch -0.5") != std::string::npos);
    CHECK(mimic::parse_text(txt).design.raw.brows == d.raw.brows);
    CHECK(mimic::write_text(mimic::Design{}).find("brow.") == std::string::npos);
    const auto r = mimic::parse_text("model mimic\nbrow.density 5\n");
    CHECK(r.design.raw.brows.density == 1.6f);
    CHECK(!r.warnings.empty());
}

TEST_CASE("MIMIC: the eye-look shapes turn the eyeballs inside the lids and tongueOut extends the tongue") {
    const Body b = mimic::generate(mimic::Design{}.resolve());
    const std::vector<Expression> ex = expressions(b);
    REQUIRE(ex.size() == 52);
    const auto find = [&](std::string_view n) -> const Expression& {
        for (const Expression& e : ex)
            if (e.name == n) return e;
        FAIL("missing " << n);
        return ex[0];
    };
    const auto centroid = [&](const char* part, int side, const Expression* x) {
        const BodyPart* p = nullptr;
        for (const BodyPart& q : b.parts)
            if (q.name == part) p = &q;
        REQUIRE(p);
        Vec3 c{0, 0, 0};
        int n = 0;
        for (std::uint32_t i = 0; i < p->index_count; ++i) {
            const std::uint32_t v = b.indices[p->first_index + i];
            if ((b.positions[v].x >= 0) != (side == 0)) continue;
            Vec3 q = b.positions[v];
            if (x) {
                const auto it = std::lower_bound(x->indices.begin(), x->indices.end(), v);
                if (it != x->indices.end() && *it == v) q = q + x->position_deltas[std::size_t(it - x->indices.begin())];
            }
            c = c + q, ++n;
        }
        return c * (1.0f / float(std::max(n, 1)));
    };
    std::set<std::uint32_t> sclera;
    for (const BodyPart& q : b.parts)
        if (q.name == "eye_sclera")
            for (std::uint32_t i = 0; i < q.index_count; ++i) sclera.insert(b.indices[q.first_index + i]);
    struct Case {
        std::string_view name;
        int side;
        float dx, dy; // expected sign of the pupil's motion (character's left = +x)
    };
    for (const Case& k : {Case{"eyeLookUpLeft", 0, 0, 1}, Case{"eyeLookDownLeft", 0, 0, -1}, Case{"eyeLookInLeft", 0, -1, 0},
                          Case{"eyeLookOutLeft", 0, 1, 0}, Case{"eyeLookUpRight", 1, 0, 1}, Case{"eyeLookDownRight", 1, 0, -1},
                          Case{"eyeLookInRight", 1, 1, 0}, Case{"eyeLookOutRight", 1, -1, 0}}) {
        CAPTURE(k.name);
        const Expression& x = find(k.name);
        CHECK(std::is_sorted(x.indices.begin(), x.indices.end()));
        const Vec3 d = centroid("eye_pupil", k.side, &x) - centroid("eye_pupil", k.side, nullptr);
        if (k.dx != 0) CHECK(d.x * k.dx > 0.004f);
        if (k.dy != 0) CHECK(d.y * k.dy > 0.0035f);
        // The other eye does not move.
        const Vec3 o = centroid("eye_pupil", 1 - k.side, &x) - centroid("eye_pupil", 1 - k.side, nullptr);
        CHECK(math::length(o) < 1e-6f);
        // The eyeball turns rigidly: distances between moved sclera vertices are preserved.
        std::vector<std::pair<Vec3, Vec3>> ball; // rest, moved
        for (std::size_t i = 0; i < x.indices.size(); ++i)
            if (sclera.count(x.indices[i])) ball.push_back({b.positions[x.indices[i]], b.positions[x.indices[i]] + x.position_deltas[i]});
        REQUIRE(ball.size() > 100);
        for (std::size_t i = 0; i + 13 < ball.size(); i += 5) {
            const float before = math::length(ball[i].first - ball[i + 13].first), after = math::length(ball[i].second - ball[i + 13].second);
            CHECK(std::abs(after - before) < 2e-5f);
        }
    }
    // tongueOut: the tongue tip reaches past the lower incisors (forward), the root stays put.
    const Expression& t = find("tongueOut");
    const Vec3 rest = centroid("tongue", 0, nullptr), moved = centroid("tongue", 0, &t);
    CHECK(moved.z - rest.z > 0.004f);
    const BodyPart* tongue = nullptr;
    const BodyPart* teeth = nullptr;
    for (const BodyPart& q : b.parts) {
        if (q.name == "tongue") tongue = &q;
        if (q.name == "teeth_lower") teeth = &q;
    }
    REQUIRE(tongue);
    REQUIRE(teeth);
    float tip = -1e9f, incisor = -1e9f;
    for (std::uint32_t i = 0; i < teeth->index_count; ++i) incisor = std::max(incisor, b.positions[b.indices[teeth->first_index + i]].z);
    for (std::uint32_t i = 0; i < tongue->index_count; ++i) {
        const std::uint32_t v = b.indices[tongue->first_index + i];
        const auto it = std::lower_bound(t.indices.begin(), t.indices.end(), v);
        const Vec3 p = b.positions[v] + (it != t.indices.end() && *it == v ? t.position_deltas[std::size_t(it - t.indices.begin())] : Vec3{0, 0, 0});
        tip = std::max(tip, p.z);
    }
    CHECK(tip > incisor + 0.005f);
    // The rest tongue has a broad, rounded tip: 4 mm behind it, it is at least 18 mm wide.
    float tip_z = -1e9f;
    for (std::uint32_t i = 0; i < tongue->index_count; ++i) tip_z = std::max(tip_z, b.positions[b.indices[tongue->first_index + i]].z);
    float half = 0;
    for (std::uint32_t i = 0; i < tongue->index_count; ++i) {
        const Vec3 p = b.positions[b.indices[tongue->first_index + i]];
        if (std::abs(p.z - (tip_z - 0.004f)) < 0.0012f) half = std::max(half, std::abs(p.x));
    }
    CHECK(half > 0.009f);
    // With the jaw half open, the protruded tongue passes over the lower incisors, not through them:
    // above the incisor crowns (their last 6 mm in depth, |x| < 8 mm) it stays above the incisal edge.
    const Expression& jaw = find("jawOpen");
    const auto moved_by = [&](const Expression& x, std::uint32_t v) {
        const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
        return it != x.indices.end() && *it == v ? x.position_deltas[std::size_t(it - x.indices.begin())] : Vec3{0, 0, 0};
    };
    float front = -1e9f, edge = -1e9f;
    for (std::uint32_t i = 0; i < teeth->index_count; ++i) {
        const std::uint32_t v = b.indices[teeth->first_index + i];
        const Vec3 p = b.positions[v] + moved_by(jaw, v) * 0.55f;
        if (std::abs(p.x) < 0.008f) front = std::max(front, p.z), edge = std::max(edge, p.y);
    }
    std::size_t over = 0;
    for (std::uint32_t i = 0; i < tongue->index_count; ++i) {
        const std::uint32_t v = b.indices[tongue->first_index + i];
        const Vec3 p = b.positions[v] + moved_by(jaw, v) * 0.55f + moved_by(t, v);
        if (std::abs(p.x) < 0.008f && p.z > front - 0.006f && p.z < front) {
            ++over;
            CHECK(p.y > edge);
        }
    }
    CHECK(over > 10);
}

TEST_CASE("MIMIC: baked LODs simplify every part within their error and export as MSFT_lod") {
    Body b = mimic::generate();
    // Without build_lods() nothing changes: no levels, no MSFT_lod in the GLB.
    {
        const json::Value doc = glb_json(write_glb(b, "MIMIC Human"));
        CHECK(doc.find("meshes")->as_array().size() == 1);
        const json::Value* used = doc.find("extensionsUsed");
        if (used)
            for (const json::Value& u : used->as_array()) CHECK(u.as_string() != "MSFT_lod");
    }
    const auto t0 = std::chrono::steady_clock::now();
    mimic::build_lods(b);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("MIMIC LODs built in " << ms << " ms");
#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED
    // Shared CI runners vary: the Windows release runner for v0.2.0-rc.3 took 5.3 s (its whole
    // anatomy suite ran at about twice the usual time), so CI gets 8 s.
    CHECK(ms < (std::getenv("CI") != nullptr ? 8000.0 : 4000.0));
#endif
    REQUIRE(b.lods.size() == 4);
    const auto part = [&](std::string_view name) {
        for (std::size_t k = 0; k < b.parts.size(); ++k)
            if (b.parts[k].name == name) return k;
        FAIL("missing part " << name);
        return std::size_t(0);
    };
    // Each level's part vertices come from the same part of LOD 0 (attributes and morph targets
    // are shared), ranges tile the index list, and no triangle is degenerate.
    std::vector<std::set<std::uint32_t>> part_verts(b.parts.size());
    for (std::size_t k = 0; k < b.parts.size(); ++k)
        for (std::uint32_t i = 0; i < b.parts[k].index_count; ++i) part_verts[k].insert(b.indices[b.parts[k].first_index + i]);
    const auto boundary_edges = [&](const std::vector<std::uint32_t>& idx, std::size_t first, std::size_t count) {
        std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
        for (std::size_t t = first; t + 2 < first + count; t += 3)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t u = idx[t + std::size_t(e)], v = idx[t + std::size_t((e + 1) % 3)];
                ++edges[{std::min(u, v), std::max(u, v)}];
            }
        std::size_t open = 0;
        for (const auto& [edge, n] : edges) open += n == 1;
        return open;
    };
    const std::size_t skin = part("skin");
    const std::size_t skin_open = boundary_edges(b.indices, b.parts[skin].first_index, b.parts[skin].index_count);
    std::size_t previous = b.indices.size();
    float previous_error = 0, previous_coverage = 1;
    for (std::size_t l = 0; l < b.lods.size(); ++l) {
        const BodyLod& lod = b.lods[l];
        CAPTURE(l);
        REQUIRE(lod.parts.size() == b.parts.size());
        std::size_t at = 0;
        for (std::size_t k = 0; k < b.parts.size(); ++k) {
            CHECK(lod.parts[k][0] == at);
            CHECK(lod.parts[k][1] % 3 == 0);
            CHECK(lod.parts[k][1] <= b.parts[k].index_count);
            for (std::uint32_t i = 0; i < lod.parts[k][1]; ++i) {
                const std::uint32_t v = lod.indices[lod.parts[k][0] + i];
                REQUIRE(v < b.positions.size());
                REQUIRE(part_verts[k].count(v));
            }
            at += lod.parts[k][1];
        }
        CHECK(at == lod.indices.size());
        for (std::size_t t = 0; t + 2 < lod.indices.size(); t += 3) {
            const Vec3 a = b.positions[lod.indices[t]], c = b.positions[lod.indices[t + 1]], d = b.positions[lod.indices[t + 2]];
            REQUIRE(math::length(math::cross(c - a, d - a)) > 0.0f);
        }
        // Borders and UV seams are locked, so the skin stays exactly as open as LOD 0.
        CHECK(boundary_edges(lod.indices, lod.parts[skin][0], lod.parts[skin][1]) == skin_open);
        CHECK(lod.indices.size() < previous);
        CHECK(lod.max_error >= previous_error);
        CHECK(lod.face_error <= lod.max_error);
        CHECK(lod.screen_coverage < previous_coverage);
        CHECK(lod.screen_coverage > 0.0f);
        previous = lod.indices.size();
        previous_error = lod.max_error;
        previous_coverage = lod.screen_coverage;
    }
    // Budgets (MetaHuman-style halving): LOD1 about half of LOD0, the last one under 6 %.
    CHECK(b.lods[0].indices.size() <= b.indices.size() * 55 / 100);
    CHECK(b.lods[1].indices.size() <= b.indices.size() * 30 / 100);
    CHECK(b.lods[2].indices.size() <= b.indices.size() * 13 / 100);
    CHECK(b.lods[3].indices.size() <= b.indices.size() * 6 / 100);
    // Error: near levels are sub-millimetre to millimetres, the face simplifies last.
    CHECK(b.lods[0].max_error < 0.0015f);
    CHECK(b.lods[0].face_error < 0.001f);
    CHECK(b.lods[1].max_error < 0.004f);
    CHECK(b.lods[1].face_error < 0.0025f);
    CHECK(b.lods[2].max_error < 0.012f);
    CHECK(b.lods[2].face_error < 0.005f);
    CHECK(b.lods[3].max_error < 0.03f); // ADR-0698: limb muscle relief raised it from about 19 to 26 mm
    CHECK(b.lods[3].face_error < 0.012f);
    // Independent brute-force check of the reported LOD1 error on sampled skin vertices.
    {
        const BodyLod& lod = b.lods[0];
        float worst = 0;
        const BodyPart& s = b.parts[skin];
        for (std::uint32_t i = 0; i < s.index_count; i += 97) {
            const Vec3 p = b.positions[b.indices[s.first_index + i]];
            float best = 1e9f;
            for (std::uint32_t t = lod.parts[skin][0]; t < lod.parts[skin][0] + lod.parts[skin][1]; t += 3)
                best = std::min(best, point_triangle(p, b.positions[lod.indices[t]], b.positions[lod.indices[t + 1]], b.positions[lod.indices[t + 2]]));
            worst = std::max(worst, best);
        }
        CHECK(worst <= lod.max_error + 1e-4f);
    }
    // Eyes stay to the last level, the cornea and strands go first; the mouth interior goes at LOD4.
    for (std::size_t l = 0; l < 4; ++l) {
        CHECK(b.lods[l].parts[part("eye_sclera")][1] > 0);
        CHECK(b.lods[l].parts[part("eye_iris")][1] > 0);
    }
    CHECK(b.lods[1].parts[part("eye_lashes")][1] > 0);
    CHECK(b.lods[1].parts[part("eye_lashes")][1] < b.parts[part("eye_lashes")].index_count);
    CHECK(b.lods[2].parts[part("eye_lashes")][1] == 0);
    CHECK(b.lods[3].parts[part("eye_cornea")][1] == 0);
    CHECK(b.lods[3].parts[part("teeth_upper")][1] == 0);

    // GLB: node 1 lists the LOD nodes (MSFT_lod) with decreasing screen coverage; each LOD node
    // instances its own mesh with skin 0 and lies outside the scene; meshes share LOD0's streams.
    std::vector<std::uint8_t> clips;
    {
        std::ifstream f(GAMUT_SOURCE_DIR "/engine/project/data/characters/gamut_mannequin_m.glb", std::ios::binary);
        clips.assign(std::istreambuf_iterator<char>(f), {});
    }
    const json::Value doc = glb_json(write_glb(b, "MIMIC Human", clips));
    bool declared = false;
    for (const json::Value& u : doc.find("extensionsUsed")->as_array()) declared |= u.as_string() == "MSFT_lod";
    CHECK(declared);
    CHECK(!doc.find("extensionsRequired"));
    const auto& nodes = doc.find("nodes")->as_array();
    const json::Value& body_node = nodes[1];
    REQUIRE(body_node.find("extensions"));
    const auto& ids = body_node.find("extensions")->find("MSFT_lod")->find("ids")->as_array();
    REQUIRE(ids.size() == 4);
    const auto& coverage = body_node.find("extras")->find("MSFT_screencoverage")->as_array();
    REQUIRE(coverage.size() == 5);
    for (std::size_t i = 1; i < coverage.size(); ++i) CHECK(coverage[i].as_number() < coverage[i - 1].as_number());
    CHECK(coverage[4].as_number() == 0.0);
    std::set<std::size_t> reachable;
    std::vector<std::size_t> stack{0};
    while (!stack.empty()) {
        const std::size_t n = stack.back();
        stack.pop_back();
        if (!reachable.insert(n).second) continue;
        if (const json::Value* ch = nodes[n].find("children"))
            for (const json::Value& c : ch->as_array()) stack.push_back(std::size_t(c.as_number()));
    }
    const auto& meshes = doc.find("meshes")->as_array();
    REQUIRE(meshes.size() == 5);
    const auto& accessors = doc.find("accessors")->as_array();
    const auto pos0 = meshes[0].find("primitives")->as_array()[0].find("attributes")->find("POSITION")->as_number();
    for (std::size_t l = 0; l < 4; ++l) {
        const std::size_t n = std::size_t(ids[l].as_number());
        CHECK(!reachable.count(n));
        CHECK(nodes[n].find("skin")->as_number() == 0);
        const std::size_t m = std::size_t(nodes[n].find("mesh")->as_number());
        CHECK(m == l + 1);
        std::size_t index_sum = 0;
        for (const json::Value& prim : meshes[m].find("primitives")->as_array()) {
            CHECK(prim.find("attributes")->find("POSITION")->as_number() == pos0);
            CHECK(prim.find("targets")->as_array().size() == expression_names().size() + poses().size() - 1);
            const std::size_t mat = std::size_t(prim.find("material")->as_number());
            const std::size_t count = std::size_t(accessors[std::size_t(prim.find("indices")->as_number())].find("count")->as_number());
            CHECK(count == b.lods[l].parts[mat][1]);
            index_sum += count;
        }
        CHECK(index_sum == b.lods[l].indices.size());
        CHECK(meshes[m].find("extras")->find("targetNames")->as_array().size() == expression_names().size() + poses().size() - 1);
    }
}

TEST_CASE("MIMIC: pose correctives match the bake reference, vanish at rest and keep a squat's volume") {
    const Body body = mimic::generate();
    const auto joint = [&](std::string_view n) {
        for (std::size_t j = 0; j < body.joints.size(); ++j)
            if (body.joints[j].name == n) return j;
        FAIL("missing joint");
        return std::size_t(0);
    };
    Pose P;
    for (const Joint& j : body.joints) {
        P.rotation.push_back(j.rotation);
        P.translation.push_back(j.translation);
        P.world_position.push_back(j.world_position);
    }
    std::vector<Vec3> off;
    REQUIRE(mimic::pose_correctives(body, P, off));
    REQUIRE(off.size() == body.positions.size());
    for (const Vec3& o : off) REQUIRE(math::length(o) == 0.0f);

    // tools/anatomy/bake_mimic_correctives.py --fixture: float64 network, int8 blendshapes.
    const struct {
        const char* name;
        Vec3 axis;
        float deg;
    } fixture_pose[] = {{"LowerLeg.L", {1, 0, 0}, 110}, {"UpperLeg.L", {1, 0, 0}, -70},
                        {"LowerArm.R", {-0.77f, 0, 0.64f}, 100}, {"Spine", {1, 0, 0}, 25}};
    for (const auto& d : fixture_pose) {
        const std::size_t j = joint(d.name);
        P.rotation[j] = body.joints[j].rotation * math::Quat::axis_angle(d.axis, d.deg * 3.14159265f / 180.0f);
    }
    REQUIRE(mimic::pose_correctives(body, P, off));
    const struct {
        std::uint32_t v;
        Vec3 d;
    } expect[] = {{0, {0, 0, 0}},
                  {6044, {0.0016967f, -0.0012412f, -0.0138191f}},
                  {11996, {0.0034684f, -0.0075873f, -0.0392581f}},
                  {12000, {0.0079094f, 0.0053341f, -0.0258606f}},
                  {12064, {0.0056304f, -0.0367263f, -0.0060595f}},
                  {14158, {-0.0158722f, -0.0005518f, 0.0151317f}},
                  {17000, {0, 0, 0}}};
    for (const auto& e : expect) {
        INFO("vertex " << e.v);
        CHECK(math::length(off[e.v] - e.d) < 2e-6f);
    }
    // Non-skin parts (eyes, mouth, hair cards) are not corrected.
    for (std::size_t v = mimic::info().vertices; v < off.size(); ++v) REQUIRE(math::length(off[v]) == 0.0f);

    // Offsets scale with the body (height fit).
    mimic::Params tall;
    tall.height_cm = body.height_m * 100.0f * 1.2f;
    const Body big = mimic::generate(tall);
    std::vector<Vec3> off_big;
    REQUIRE(mimic::pose_correctives(big, P, off_big));
    CHECK(math::length(off_big[11996]) == doctest::Approx(math::length(off[11996]) * big.model_scale).epsilon(1e-4));

    // Mannequin bodies are left alone.
    const Body mannequin = generate(BodyParams{});
    CHECK_FALSE(mimic::pose_correctives(mannequin, *pose(mannequin.joints, "squat"), off));

    // Every preset: bounded offsets, finite output, and the enclosed skin volume stays closer to
    // rest than plain linear blend skinning where LBS collapses (squat, T-pose).
    const BodyPart& skin_part = body.parts[0];
    REQUIRE(skin_part.name == "skin");
    const auto volume = [&](const std::vector<Vec3>& p) {
        double v = 0;
        for (std::uint32_t i = skin_part.first_index; i < skin_part.first_index + skin_part.index_count; i += 3)
            v += double(math::dot(p[body.indices[i]], math::cross(p[body.indices[i + 1]], p[body.indices[i + 2]]))) / 6.0;
        return v;
    };
    const double v0 = volume(body.positions);
    for (const PoseInfo& info : poses()) {
        INFO(info.id);
        const Pose Q = *pose(body.joints, info.id);
        REQUIRE(mimic::pose_correctives(body, Q, off));
        float most = 0;
        for (const Vec3& o : off) most = std::max(most, math::length(o));
        CHECK(most < 0.09f);
        std::vector<Vec3> lp, ln, cp, cn;
        skin(body, Q, lp, ln);
        mimic::skin_corrected(body, Q, cp, cn);
        for (std::size_t v = 0; v < cp.size(); ++v) {
            REQUIRE(std::isfinite(cp[v].x + cp[v].y + cp[v].z));
            REQUIRE(std::abs(math::length(cn[v]) - 1.0f) < 1e-3f);
        }
        const double lbs = std::abs(volume(lp) / v0 - 1.0), corr = std::abs(volume(cp) / v0 - 1.0);
        MESSAGE(info.id << ": volume change LBS " << lbs * 100 << "%, corrected " << corr * 100 << "%, max offset " << most * 1000 << " mm");
        if (info.id == "squat") {
            CHECK(lbs > 0.08);
            CHECK(corr < 0.04);
        }
        if (info.id == "t_pose") CHECK(corr < lbs * 0.5);
        if (info.id == "a_pose") CHECK(most == 0.0f);
    }
#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED
    const Pose squat = *pose(body.joints, "squat");
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) (void)mimic::pose_correctives(body, squat, off);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 20.0;
    MESSAGE("pose correctives: " << ms << " ms per pose");
    CHECK(ms < 5.0);
#endif
}

TEST_CASE("MIMIC: scalp hair cards grow on the scalp of any identity, stay outside the skin and export alpha-masked") {
    REQUIRE(mimic::hair_style_names().size() == mimic::kHairStyleCount);
    REQUIRE(mimic::hair_style_labels().size() == mimic::kHairStyleCount);
    CHECK(mimic::hair_style_names()[std::size_t(mimic::HairStyle::SidePart)] == "side_part");
    {
        Body none = mimic::generate();
        mimic::HairOptions o;
        o.style = mimic::HairStyle::None;
        CHECK_FALSE(mimic::add_hair(none, o));
        Body other = generate(BodyParams{}); // non-MIMIC bodies are refused
        CHECK_FALSE(mimic::add_hair(other));
    }
    for (const std::uint64_t seed : {0ull, 19ull}) {
        CAPTURE(seed);
        const Body base = mimic::generate(seed ? mimic::random(seed).resolve() : mimic::Design{}.resolve());
        const BodyPart* sclera = nullptr;
        for (const BodyPart& p : base.parts)
            if (p.name == "eye_sclera") sclera = &p;
        REQUIRE(sclera);
        Vec3 eye[2]{};
        int n[2]{};
        for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
            const Vec3 p = base.positions[base.indices[sclera->first_index + i]];
            eye[p.x >= 0 ? 0 : 1] = eye[p.x >= 0 ? 0 : 1] + p, ++n[p.x >= 0 ? 0 : 1];
        }
        eye[0] = eye[0] / float(n[0]), eye[1] = eye[1] / float(n[1]);
        const Vec3 ec = (eye[0] + eye[1]) * 0.5f;
        const float mm = std::abs(eye[0].x - eye[1].x) / 63.0f;

        // Scalp mask: 1 on the crown, 0 on the face and on the ears.
        const std::vector<float> mask = mimic::scalp_mask(base);
        REQUIRE(mask.size() == base.positions.size());
        std::uint32_t crown = 0, ear = 0;
        float ear_x = 0;
        int face_bad = 0;
        for (std::uint32_t v = 0; v < mimic::info().vertices; ++v) {
            const Vec3 q = (base.positions[v] - ec) / mm;
            if (base.positions[v].y > base.positions[crown].y) crown = v;
            if (q.y > -45 && q.y < 30 && q.z > -75 && q.z < 5 && std::abs(q.x) > ear_x) ear_x = std::abs(q.x), ear = v;
            if (q.z > 15 && q.y < 45 && q.y > -80 && mask[v] > 0) ++face_bad; // forehead below the hairline, eyes, nose, cheeks
        }
        CHECK(mask[crown] == doctest::Approx(1.0f));
        CHECK(mask[ear] == 0.0f);
        CHECK(face_bad == 0);
        for (std::size_t v = mimic::info().vertices; v < mask.size(); ++v) CHECK(mask[v] == 0.0f);

        float prev_low = 1e9f;
        for (const auto style : {mimic::HairStyle::Crop, mimic::HairStyle::SidePart, mimic::HairStyle::Bob, mimic::HairStyle::Long}) {
            CAPTURE(int(style));
            Body b = base;
            mimic::HairOptions o;
            o.style = style;
            o.texture_size = 256;
            const auto t0 = std::chrono::steady_clock::now();
            REQUIRE(mimic::add_hair(b, o));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            MESSAGE("hair style " << int(style) << " grown in " << ms << " ms");
#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED
            CHECK(ms < 2000.0);
#endif
            CHECK_FALSE(mimic::add_hair(b, o)); // once per body
            const BodyPart& hair = b.parts.back();
            CHECK(hair.name == "hair_scalp");
            CHECK(hair.double_sided);
            CHECK(hair.alpha_cutoff > 0.0f);
            REQUIRE(hair.base_color_texture >= 0);
            const Texture& tex = b.textures[std::size_t(hair.base_color_texture)];
            CHECK(tex.name == "HairCards");
            CHECK(tex.rgba.size() == std::size_t(tex.width) * tex.height * 4);
            CHECK(validate(b).empty());
            CHECK(b.positions.size() == b.skin_weights.size());
            // Deterministic.
            Body again = base;
            REQUIRE(mimic::add_hair(again, o));
            CHECK(again.positions == b.positions);
            CHECK(again.indices == b.indices);

            // Card layout: contiguous ribbons of vertex pairs; walk cards from the index list.
            const std::uint32_t v0 = b.indices[hair.first_index];
            std::vector<std::pair<std::uint32_t, int>> cards; // first vertex, segments
            for (std::uint32_t q = 0; q + 6 <= hair.index_count; q += 6) {
                const std::uint32_t a = b.indices[hair.first_index + q];
                if (!cards.empty() && a == cards.back().first + 2u * std::uint32_t(cards.back().second)) ++cards.back().second;
                else cards.emplace_back(a, 1);
            }
            CHECK(v0 == base.positions.size());
            CHECK(cards.size() > 800);
            const BodyPart& skin = b.parts[0];
            // Nearest skin triangle: distance and a signed offset along its outward normal.
            const auto nearest = [&](Vec3 p) {
                std::uint32_t best = 0;
                float bd = 1e9f;
                for (std::uint32_t t = 0; t < skin.index_count; t += 3) {
                    const std::uint32_t* ix = &b.indices[skin.first_index + t];
                    if (const float d = point_triangle(p, b.positions[ix[0]], b.positions[ix[1]], b.positions[ix[2]]); d < bd) bd = d, best = t;
                }
                const std::uint32_t* ix = &b.indices[skin.first_index + best];
                Vec3 fn = math::cross(b.positions[ix[1]] - b.positions[ix[0]], b.positions[ix[2]] - b.positions[ix[0]]);
                if (math::dot(fn, b.normals[ix[0]] + b.normals[ix[1]] + b.normals[ix[2]]) < 0) fn = fn * -1.0f;
                const float side = math::dot(p - b.positions[ix[0]], math::normalize(fn));
                const float m = std::max({mask[ix[0]], mask[ix[1]], mask[ix[2]]});
                return std::tuple{bd, side, m};
            };
            int off_scalp = 0, inside_skin = 0, checked = 0;
            float low = 1e9f;
            for (std::size_t c = 0; c < cards.size(); ++c) {
                const auto [first, seg] = cards[c];
                for (int r = 0; r <= seg; ++r) low = std::min(low, b.positions[first + 2u * std::uint32_t(r)].y);
                if (c % 23 != 0) continue;
                ++checked;
                // The root row sits on scalp skin (within 1.5 mm of a triangle the mask covers).
                const Vec3 root = (b.positions[first] + b.positions[first + 1]) * 0.5f;
                const auto [rd, rside, rm] = nearest(root);
                off_scalp += rd > 1.5f * mm || rm <= 0.0f;
                // Every other row is on the outside of the skin.
                for (int r = 1; r <= seg; ++r) {
                    const Vec3 p = (b.positions[first + 2u * std::uint32_t(r)] + b.positions[first + 2u * std::uint32_t(r) + 1]) * 0.5f;
                    const auto [d, side, m] = nearest(p);
                    (void)m;
                    if (d < 6.0f * mm && side < -0.3f * mm) {
                        ++inside_skin;
                        MESSAGE("inside " << d / mm << " row " << r << "/" << seg << " y " << (p - ec).y / mm << " z " << (p - ec).z / mm);
                    }
                }
            }
            CHECK(checked > 30);
            CHECK(off_scalp == 0);
            CHECK(inside_skin == 0);
            // Longer styles reach lower (the side part's nape can hang below the bob's cut).
            if (style != mimic::HairStyle::Bob) CHECK(low < prev_low);
            if (style != mimic::HairStyle::SidePart) prev_low = low;
            // A crop ends at the nape: since ADR-1540 the nape hairline sits at its real height,
            // a little below the earlobes (it stopped at the occiput before).
            if (style == mimic::HairStyle::Crop) CHECK(low > ec.y - 120.0f * mm);
            if (style == mimic::HairStyle::Long) CHECK(low < ec.y - 250.0f * mm); // past the shoulders
        }
    }

    // Materials keep the coloured atlas; LODs thin the cards; the GLB uses an alpha mask.
    Body b = mimic::generate();
    REQUIRE(mimic::add_hair(b));
    mimic::SkinLook look;
    look.hair_color = {0.3f, 0.2f, 0.1f};
    mimic::BakeOptions bo;
    bo.skin_size = 256, bo.eye_size = 64, bo.mouth_size = 64;
    REQUIRE(mimic::bake_materials(b, look, bo));
    const BodyPart& hair = b.parts.back();
    REQUIRE(hair.base_color_texture >= 0);
    CHECK(b.textures[std::size_t(hair.base_color_texture)].name == "HairCards");
    // ADR-0638: the RGB strand atlas carries the colour, so the factor stays white.
    CHECK(hair.base_color[0] == doctest::Approx(1.0f));
    mimic::build_lods(b);
    REQUIRE(!b.lods.empty());
    std::uint32_t prev = hair.index_count;
    for (const BodyLod& l : b.lods) {
        const std::uint32_t count = l.parts.back()[1];
        CHECK(count > 0);
        CHECK(count < prev);
        prev = count;
    }
    const json::Value doc = glb_json(write_glb(b, "MIMIC Human"));
    bool mask_found = false;
    for (const json::Value& m : doc.find("materials")->as_array())
        if (const json::Value* mode = m.find("alphaMode"); mode && mode->as_string() == "MASK") {
            mask_found = true;
            CHECK(m.find("alphaCutoff")->as_number() == doctest::Approx(0.35));
            CHECK(m.find("doubleSided")->as_bool());
        }
    CHECK(mask_found);
}

TEST_CASE("MIMIC: a hair parting is a narrow line and the cards shade as one mass") {
    // ADR-0637. Seen from above, the scalp along the parting is covered to within 3 mm of the
    // line (it was up to 8.5 mm), from the crown to the front of the head.
    const Body base = mimic::generate();
    Vec3 e[2];
    for (const auto& j : base.joints) {
        if (j.name == "Eye.L") e[0] = j.world_position;
        if (j.name == "Eye.R") e[1] = j.world_position;
    }
    const Vec3 mid = (e[0] + e[1]) * 0.5f;
    const float mm = std::abs(e[0].x - e[1].x) / 63.0f;
    const std::pair<mimic::HairStyle, float> styles[] = {
        {mimic::HairStyle::SidePart, 28.0f}, {mimic::HairStyle::Bob, 0.0f}, {mimic::HairStyle::Long, -8.0f}};
    for (const auto& [style, px] : styles) {
        CAPTURE(int(style));
        Body b = base;
        mimic::HairOptions o;
        o.style = style;
        REQUIRE(mimic::add_hair(b, o));
        const BodyPart& h = b.parts.back();
        std::vector<std::array<Vec3, 3>> tris;
        for (std::uint32_t i = 0; i + 2 < h.index_count; i += 3) {
            std::array<Vec3, 3> t;
            for (int k = 0; k < 3; ++k)
                t[std::size_t(k)] = (b.positions[b.indices[h.first_index + i + std::uint32_t(k)]] - mid) / mm;
            if (std::min({t[0].x, t[1].x, t[2].x}) < px + 12 && std::max({t[0].x, t[1].x, t[2].x}) > px - 12)
                tris.push_back(t);
        }
        const auto covered = [&](float x, float z) {
            for (const auto& [A, B, C] : tris) {
                const float d = (B.z - C.z) * (A.x - C.x) + (C.x - B.x) * (A.z - C.z);
                if (std::abs(d) < 1e-9f) continue;
                const float l1 = ((B.z - C.z) * (x - C.x) + (C.x - B.x) * (z - C.z)) / d;
                const float l2 = ((C.z - A.z) * (x - C.x) + (A.x - C.x) * (z - C.z)) / d;
                if (l1 >= 0 && l2 >= 0 && l1 + l2 <= 1) return true;
            }
            return false;
        };
        float worst = 0;
        for (float z = -30; z <= 0; z += 5) {
            int run = 0, longest = 0;
            for (float x = px - 10; x <= px + 10; x += 0.25f) {
                run = covered(x, z) ? 0 : run + 1;
                longest = std::max(longest, run);
            }
            worst = std::max(worst, 0.25f * float(longest));
        }
        CHECK(worst < 3.0f);
        // Over the skull (above the eye line) the card normals lean out from the skull centre.
        const Vec3 skull = mid + Vec3{0, 20.0f, -70.0f} * mm;
        std::size_t out = 0, n = 0;
        for (std::uint32_t i = 0; i < h.index_count; ++i) {
            const std::uint32_t v = b.indices[h.first_index + i];
            if (b.positions[v].y < mid.y) continue;
            ++n;
            if (math::dot(b.normals[v], b.positions[v] - skull) > 0) ++out;
        }
        CHECK(double(out) / double(n) > 0.97);
    }
}

// ---- ADR-0638: parametric groom and facial hair ---------------------------------------------
namespace {
const BodyPart* groom_part(const Body& b, std::string_view n) {
    for (const BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}
struct HeadFrame {
    Vec3 eyes;
    float mm;
};
HeadFrame head_frame(const Body& b) {
    Vec3 e[2]{};
    for (const Joint& j : b.joints) {
        if (j.name == "Eye.L") e[0] = j.world_position;
        if (j.name == "Eye.R") e[1] = j.world_position;
    }
    return {(e[0] + e[1]) * 0.5f, std::abs(e[0].x - e[1].x) / 63.0f};
}
// Lowest y, most forward z and mean |x| of a part's vertices.
struct Extent {
    float low{1e9f}, front{-1e9f}, wide{0};
};
Extent extent(const Body& b, const BodyPart& p) {
    Extent e;
    double sx = 0;
    for (std::uint32_t i = 0; i < p.index_count; ++i) {
        const Vec3 v = b.positions[b.indices[p.first_index + i]];
        e.low = std::min(e.low, v.y), e.front = std::max(e.front, v.z);
        sx += std::abs(v.x);
    }
    e.wide = float(sx / std::max<std::uint32_t>(p.index_count, 1));
    return e;
}
Body with_hair(const Body& base, mimic::HairStyle s, const HairShape& g = {}) {
    Body b = base;
    mimic::HairOptions o;
    o.style = s;
    o.shape = g;
    o.texture_size = 256;
    REQUIRE(mimic::add_hair(b, o));
    return b;
}
double mask_sum(const Body& b) {
    double s = 0;
    for (const float m : mimic::scalp_mask(b)) s += m;
    return s;
}
} // namespace

TEST_CASE("MIMIC groom (ADR-0638): every style grows, and the ponytail hangs from its tie") {
    const Body base = mimic::generate();
    const HeadFrame F = head_frame(base);
    for (std::size_t s = 1; s < mimic::kHairStyleCount; ++s) {
        CAPTURE(mimic::hair_style_names()[s]);
        const Body b = with_hair(base, mimic::HairStyle(s));
        const BodyPart* p = groom_part(b, "hair_scalp");
        REQUIRE(p);
        CHECK(p->index_count / 3 > 500);
        CHECK(p->alpha_cutoff > 0);
        if (mimic::HairStyle(s) == mimic::HairStyle::Ponytail) {
            const Extent e = extent(b, *p);
            CHECK(e.low < F.eyes.y - 150.0f * F.mm); // the tail, not a knot on top of the head
        }
    }
}

TEST_CASE("MIMIC groom (ADR-0638): controls change the hair measurably") {
    const Body base = mimic::generate();
    const HeadFrame F = head_frame(base);
    using HS = mimic::HairStyle;
    const auto part_of = [](const Body& b) { return *groom_part(b, "hair_scalp"); };
    {
        HairShape g;
        g.back = 0.4f, g.sides = 0.4f, g.top = 0.4f, g.fringe = 0.4f;
        const Body shortb = with_hair(base, HS::Long, g), longb = with_hair(base, HS::Long);
        CHECK(extent(shortb, part_of(shortb)).low > extent(longb, part_of(longb)).low + 60.0f * F.mm);
    }
    {
        HairShape g;
        g.sweep = -1;
        const Body fwd = with_hair(base, HS::Bob, g), plain = with_hair(base, HS::Bob);
        CHECK(extent(fwd, part_of(fwd)).front > extent(plain, part_of(plain)).front + 3.0f * F.mm); // bangs
    }
    {
        HairShape g;
        g.curl = 1;
        const Body curly = with_hair(base, HS::Long, g), straight = with_hair(base, HS::Long);
        CHECK(part_of(curly).index_count > part_of(straight).index_count); // curls need more rows
    }
    {
        const Body plain = with_hair(base, HS::Crop);
        HairShape r;
        r.recession = 1;
        HairShape c;
        c.crown = 1;
        HairShape hi;
        hi.hairline = 1;
        CHECK(mask_sum(with_hair(base, HS::Crop, r)) < 0.97 * mask_sum(plain));
        CHECK(mask_sum(with_hair(base, HS::Crop, c)) < 0.95 * mask_sum(plain));
        CHECK(mask_sum(with_hair(base, HS::Crop, hi)) < mask_sum(plain));
    }
    {
        HairShape g;
        g.part = 1;
        const Body moved = with_hair(base, HS::SidePart, g), plain = with_hair(base, HS::SidePart);
        CHECK_FALSE(moved.positions == plain.positions);
    }
    {
        // Grey strands: the atlas gets less saturated.
        const auto sat = [](const Body& b) {
            const Texture& t = b.textures[std::size_t(groom_part(b, "hair_scalp")->base_color_texture)];
            double s = 0;
            std::size_t n = 0;
            for (std::size_t i = 0; i + 3 < t.rgba.size(); i += 4)
                if (t.rgba[i + 3] > 128) s += double(t.rgba[i]) - double(t.rgba[i + 2]), ++n;
            return s / double(std::max<std::size_t>(n, 1));
        };
        HairShape g;
        g.grey = 1;
        CHECK(sat(with_hair(base, HS::Bob, g)) < 0.8 * sat(with_hair(base, HS::Bob)));
    }
}

TEST_CASE("MIMIC groom (ADR-0638): shapes clamp and the look text round-trips") {
    HairShape g;
    g.curl = 5, g.part = -9, g.top = std::numeric_limits<float>::quiet_NaN();
    const HairShape c = g.clamped();
    CHECK(c.curl == 1.0f);
    CHECK(c.part == -1.0f);
    CHECK(c.top == 1.0f);
    BeardShape bg;
    bg.length = 99, bg.moustache = std::numeric_limits<float>::infinity();
    CHECK(bg.clamped().length == 3.0f);
    CHECK(bg.clamped().moustache == 1.0f);
    CHECK(mimic::hair_control_index("recession") >= 0);
    CHECK(mimic::hair_control_index("nope") < 0);
    CHECK(mimic::beard_control_index("neck") >= 0);
    REQUIRE(mimic::beard_style_names().size() == mimic::kBeardStyleCount);
    REQUIRE(mimic::beard_style_labels().size() == mimic::kBeardStyleCount);

    mimic::Look l;
    l.hair_style = mimic::HairStyle::Ponytail;
    l.hair.sweep = -0.5f, l.hair.grey = 0.25f, l.hair.recession = 0.3f;
    l.beard_style = mimic::BeardStyle::Goatee;
    l.beard.length = 1.5f, l.beard.moustache = 0.0f;
    const std::string text = mimic::write_look(l);
    CHECK(text.find("hair.style ponytail") != std::string::npos);
    CHECK(text.find("hair.sweep -0.5") != std::string::npos);
    CHECK(text.find("beard.style goatee") != std::string::npos);
    CHECK(text.find("beard.moustache 0") != std::string::npos);
    const auto back = mimic::parse_look(text);
    CHECK(back.warnings.empty());
    CHECK(back.look == l);
    const auto bad = mimic::parse_look("hair.curl 4\nbeard.style braids\nhair.wiggle 1\n");
    CHECK(bad.look.hair.curl == 1.0f);
    CHECK(bad.warnings.size() == 3);
}

TEST_CASE("MIMIC facial hair (ADR-0638): every style grows on the lower face and rides the jaw") {
    const Body base = mimic::generate();
    const HeadFrame F = head_frame(base);
    {
        Body none = base;
        mimic::BeardOptions o;
        o.style = mimic::BeardStyle::None;
        CHECK_FALSE(mimic::add_beard(none, o));
        Body other = generate(BodyParams{});
        CHECK_FALSE(mimic::add_beard(other));
    }
    std::uint32_t short_tris = 0;
    for (std::size_t s = 1; s < mimic::kBeardStyleCount; ++s) {
        CAPTURE(mimic::beard_style_names()[s]);
        Body b = base;
        mimic::BeardOptions o;
        o.style = mimic::BeardStyle(s);
        o.texture_size = 256;
        REQUIRE(mimic::add_beard(b, o));
        CHECK_FALSE(mimic::add_beard(b, o)); // one beard per body
        const BodyPart* p = groom_part(b, "hair_beard");
        REQUIRE(p);
        REQUIRE(p->base_color_texture >= 0);
        CHECK(b.textures[std::size_t(p->base_color_texture)].name == "BeardCards");
        CHECK(p->index_count / 3 > 200);
        CHECK(b.beard_style == std::uint8_t(s));
        // On the lower face: below the eyes, in front of the ears, near the midline.
        const Extent e = extent(b, *p);
        CHECK(e.wide < 75.0f * F.mm);
        for (std::uint32_t i = 0; i < p->index_count; i += 97) {
            const Vec3 v = b.positions[b.indices[p->first_index + i]];
            CHECK(v.y < F.eyes.y);
        }
        if (mimic::BeardStyle(s) == mimic::BeardStyle::Short) short_tris = p->index_count;
        if (mimic::BeardStyle(s) == mimic::BeardStyle::Full) {
            // jawOpen carries the chin's beard down with the jaw; rows stay ascending.
            std::uint32_t v0 = ~0u;
            for (std::uint32_t i = 0; i < p->index_count; ++i) v0 = std::min(v0, b.indices[p->first_index + i]);
            const auto shapes = expressions(b);
            bool found = false;
            for (const Expression& x : shapes) {
                CHECK(std::is_sorted(x.indices.begin(), x.indices.end()));
                CHECK(std::adjacent_find(x.indices.begin(), x.indices.end()) == x.indices.end());
                if (x.name != "jawOpen") continue;
                found = true;
                int beard_rows = 0;
                double dy = 0;
                for (std::size_t k = 0; k < x.indices.size(); ++k)
                    if (x.indices[k] >= v0) ++beard_rows, dy += x.position_deltas[k].y;
                CHECK(beard_rows > 500);
                CHECK(dy / std::max(beard_rows, 1) < -2.0f * F.mm); // down with the jaw
            }
            CHECK(found);
        }
    }
    {
        Body b = base;
        mimic::BeardOptions o;
        o.style = mimic::BeardStyle::Short;
        o.texture_size = 256;
        o.shape.moustache = 0;
        REQUIRE(mimic::add_beard(b, o));
        CHECK(groom_part(b, "hair_beard")->index_count < short_tris); // a shaved upper lip
    }
    {
        mimic::Look l;
        l.beard_style = mimic::BeardStyle::Full;
        const Body g = mimic::generate(mimic::Design{}, l, false);
        CHECK(groom_part(g, "hair_beard"));
        // The untextured preview shows the beard in its hair colour, not black.
        const auto col = mimic::preview_colors(g);
        const BodyPart* p = groom_part(g, "hair_beard");
        const auto c = col[g.indices[p->first_index]];
        CHECK(c[0] + c[1] + c[2] > 0.02f);
    }
}

TEST_CASE("MIMIC: the face character slider makes a finer or broader face and leaves the body alone (ADR-0639)") {
    mimic::prepare_sliders();
    const int si = mimic::slider_index("face_character");
    REQUIRE(si == int(mimic::Slider::FaceCharacter));
    // Width of the skin across the jaw (between the mouth and the chin) and the eye-joint spacing.
    const auto jaw_width = [](const Body& b) {
        const Vec3 el = b.joints[std::size_t(joint(b, "Eye.L"))].world_position;
        const BodyPart& skin = b.parts[0];
        float lo = 1e9f, hi = -1e9f;
        for (std::uint32_t i = 0; i < skin.index_count; ++i) {
            const Vec3 q = b.positions[b.indices[skin.first_index + i]];
            if (q.y < el.y - 0.105f && q.y > el.y - 0.115f && q.z > b.joints[std::size_t(joint(b, "Head"))].world_position.z)
                lo = std::min(lo, q.x), hi = std::max(hi, q.x);
        }
        return hi - lo;
    };
    const Body mid = mimic::generate();
    mimic::Sliders fem, masc;
    fem.value[std::size_t(si)] = -1.0f;
    masc.value[std::size_t(si)] = 1.0f;
    const mimic::Params pf = mimic::from_sliders(fem), pm = mimic::from_sliders(masc);
    CHECK(pf.face[std::size_t(mimic::FaceShape::EyeSize)] > 0.5f);
    CHECK(pm.face[std::size_t(mimic::FaceShape::BrowRidge)] > 0.5f);
    CHECK(pf.brows.arch > 0.2f);
    const Body f = mimic::generate(pf), m = mimic::generate(pm);
    CHECK(validate(f).empty());
    CHECK(validate(m).empty());
    const float w0 = jaw_width(mid), wf = jaw_width(f), wm = jaw_width(m);
    MESSAGE("jaw width: feminine " << wf * 1000 << " mm, mean " << w0 * 1000 << " mm, masculine " << wm * 1000 << " mm");
    CHECK(wf < w0 - 0.004f);
    CHECK(wm > w0 + 0.002f);
    // The body below the neck keeps its tape measurements within a few millimetres.
    const Measurements a = measure(mid), bf = measure(f);
    for (const auto which : {mimic::Measure::Chest, mimic::Measure::Waist, mimic::Measure::Hips})
        CHECK(std::fabs(mimic::measurement(bf, which) - mimic::measurement(a, which)) < 1.0f);
    // Female presets carry part of it.
    const mimic::Preset* pr = mimic::find_preset("average_female");
    REQUIRE(pr);
    CHECK(pr->design.sliders.value[std::size_t(si)] < 0.0f);
}

TEST_CASE("MIMIC: the feminine face character keeps an adult head height and the pinned stature (ADR-2651)") {
    mimic::prepare_sliders();
    // Vertex (highest skin point) to menton: the pogonion is the most forward midline point 6 to 14 cm
    // below the eyes, the menton the lowest midline point less than 2 cm behind it.
    const auto head_height = [](const Body& b) {
        const float ex = 0.5f * (b.joints[std::size_t(joint(b, "Eye.L"))].world_position.x +
                                 b.joints[std::size_t(joint(b, "Eye.R"))].world_position.x);
        const float ey = b.joints[std::size_t(joint(b, "Eye.L"))].world_position.y;
        float top = -1e9f;
        Vec3 pog{0, 0, -1e9f};
        for (const Vec3& q : b.positions) {
            top = std::max(top, q.y);
            if (std::fabs(q.x - ex) < 0.005f && q.y < ey - 0.06f && q.y > ey - 0.14f && q.z > pog.z) pog = q;
        }
        float chin = 1e9f;
        for (const Vec3& q : b.positions)
            if (std::fabs(q.x - ex) < 0.006f && q.z > pog.z - 0.02f && q.y > ey - 0.17f && q.y < pog.y) chin = std::min(chin, q.y);
        return top - chin;
    };
    mimic::Design mean, fem;
    mean.raw.height_cm = fem.raw.height_cm = 164.0f;
    fem.sliders.value[std::size_t(mimic::Slider::FaceCharacter)] = -1.0f;
    const Body a = mimic::generate(mean.resolve()), b = mimic::generate(fem.resolve());
    const float ha = head_height(a), hb = head_height(b);
    MESSAGE("vertex-menton: mean " << ha * 1000 << " mm, face character -1 " << hb * 1000 << " mm");
    // Before ADR-2651 the feminine end was 182 mm against 206 mm at the mean (-12 %).
    CHECK(hb > 0.96f * ha);
    CHECK(b.height_m * 100.0f == doctest::Approx(164.0f).epsilon(1e-4));
    // The resolved parameters round-trip through .gbody text and stand just as tall.
    mimic::Design resolved;
    resolved.raw = fem.resolve();
    const auto back = mimic::parse_text(mimic::write_text(resolved));
    CHECK(back.design.raw.head_size_in_height);
    CHECK(mimic::generate(back.design.resolve()).height_m == doctest::Approx(b.height_m).epsilon(1e-4));
    // An explicit head size still makes the body taller (ADR-0681).
    mimic::Params big = mean.resolve();
    big.head_size = 0.5f;
    CHECK(mimic::generate(big).height_m > a.height_m + 0.005f);
}

TEST_CASE("MIMIC groom (ADR-0640): frame brings the side hair forward round the face") {
    const Body base = mimic::generate();
    const HeadFrame F = head_frame(base);
    // Hair vertices beside the cheeks: off the midline, below the brows, in front of the ears.
    const auto beside = [&](const Body& b) {
        const BodyPart& p = *groom_part(b, "hair_scalp");
        std::size_t n = 0;
        for (std::uint32_t i = 0; i < p.index_count; ++i) {
            const Vec3 q = (b.positions[b.indices[p.first_index + i]] - F.eyes) / F.mm;
            if (std::abs(q.x) > 40.0f && q.y < -15.0f && q.z > -40.0f) ++n;
        }
        return n;
    };
    HairShape fwd, back;
    fwd.frame = 1, back.frame = -1;
    const std::size_t nf = beside(with_hair(base, mimic::HairStyle::Bob, fwd)), nb = beside(with_hair(base, mimic::HairStyle::Bob, back));
    MESSAGE("hair beside the cheeks: framed " << nf << ", tucked " << nb);
    CHECK(nf > nb + nb / 4 + 200);
    CHECK(mimic::hair_control_index("frame") >= 0);
}

TEST_CASE("MIMIC groom (ADR-0676): clumping gathers the hanging hair into locks") {
    const Body base = mimic::generate();
    const HeadFrame F = head_frame(base);
    // Card tips (each card is a strip of vertex pairs; a tip pair has no row after it) below the
    // eyes: locks bring each tip close to its neighbours.
    const auto spread = [&](const Body& b) {
        const BodyPart& p = *groom_part(b, "hair_scalp");
        std::set<std::uint32_t> next; // v such that a triangle joins row v to row v + 2
        for (std::uint32_t i = 0; i + 5 < p.index_count; i += 6) next.insert(b.indices[p.first_index + i]); // {a, b, a + 2, ...}
        std::vector<Vec3> tips;
        for (const std::uint32_t v : next)
            if (!next.count(v + 2)) {
                const Vec3 q = ((b.positions[v + 2] + b.positions[v + 3]) * 0.5f - F.eyes) / F.mm;
                if (q.y < -10.0f) tips.push_back(q);
            }
        // Mean distance to the 6 nearest tips: locks pack their tips together.
        double sum = 0;
        for (std::size_t i = 0; i < tips.size(); ++i) {
            std::vector<float> d;
            for (std::size_t j = 0; j < tips.size(); ++j)
                if (j != i) d.push_back(math::length(tips[i] - tips[j]));
            std::partial_sort(d.begin(), d.begin() + 6, d.end());
            for (int k = 0; k < 6; ++k) sum += d[std::size_t(k)] / 6.0;
        }
        return tips.size() < 8 ? 0.0 : sum / double(tips.size());
    };
    HairShape loose, locks;
    locks.clump = 1;
    const double sl = spread(with_hair(base, mimic::HairStyle::Bob, loose)), sc = spread(with_hair(base, mimic::HairStyle::Bob, locks));
    MESSAGE("mean distance to the 6 nearest tips (head mm): loose " << sl << ", clumped " << sc);
    CHECK(sc < sl * 0.85);
    CHECK(mimic::hair_control_index("clump") >= 0);
}

TEST_CASE("MIMIC groom (ADR-0678): wispy ends taper the cut tips and break up the fringe") {
    const Body base = mimic::generate();
    // Mean tip width (the last vertex pair of each card): wisps narrow the cut ends.
    const auto tips = [&](const Body& b) {
        const BodyPart& p = *groom_part(b, "hair_scalp");
        std::set<std::uint32_t> next;
        for (std::uint32_t i = 0; i + 5 < p.index_count; i += 6) next.insert(b.indices[p.first_index + i]);
        double w = 0;
        std::size_t n = 0;
        for (const std::uint32_t v : next)
            if (!next.count(v + 2)) w += math::length(b.positions[v + 2] - b.positions[v + 3]), ++n;
        return std::pair{n ? w / double(n) : 0.0, n};
    };
    HairShape blunt, wispy;
    wispy.wisp = 1;
    const auto [wb, nb] = tips(with_hair(base, mimic::HairStyle::Bob, blunt));
    const auto [ww, nw] = tips(with_hair(base, mimic::HairStyle::Bob, wispy));
    MESSAGE("mean tip width: blunt " << wb << " (" << nb << " cards), wispy " << ww << " (" << nw << " cards)");
    CHECK(ww < wb * 0.9);
    CHECK(HairShape{}.wisp == 0.0f);
    CHECK(mimic::hair_control_index("wisp") >= 0);
}

namespace {
// Triangle-triangle test: Möller's (1997) plane rejection, then edge crossings; coplanar contact
// does not count.
bool rest_tri_tri(const std::array<math::Vec3, 3>& a, const std::array<math::Vec3, 3>& b) {
    using math::Vec3;
    const auto side = [](const std::array<Vec3, 3>& p, const std::array<Vec3, 3>& q, std::array<float, 3>& d) {
        const Vec3 n = math::cross(p[1] - p[0], p[2] - p[0]);
        // Distances from p[0], not from the origin: at 1 m from the origin float rounding is about
        // 0.1 um, which flips the side of nearly coplanar millimetre triangles.
        const float eps = math::length(n) * 1e-7f;
        for (std::size_t i = 0; i < 3; ++i) {
            const float s = math::dot(n, q[i] - p[0]);
            d[i] = std::fabs(s) < eps ? 0.0f : s;
        }
        return n;
    };
    const auto one = [](const std::array<float, 3>& d) { return (d[0] > 0 && d[1] > 0 && d[2] > 0) || (d[0] < 0 && d[1] < 0 && d[2] < 0); };
    // How far a triangle reaches through the other's plane on its shorter side, in metres. Under
    // 10 um is touching within float noise (one CI machine counted such a pair), not a crossing.
    const auto depth = [](const std::array<float, 3>& d, Vec3 n) {
        float pos = 0.0f, neg = 0.0f;
        for (const float x : d) pos = std::max(pos, x), neg = std::max(neg, -x);
        const float l = math::length(n);
        return l > 0.0f ? std::min(pos, neg) / l : 0.0f;
    };
    std::array<float, 3> db{}, da{};
    const Vec3 na = side(a, b, db);
    if (one(db) || depth(db, na) < 1e-5f) return false;
    const Vec3 nb = side(b, a, da);
    if (one(da) || (da[0] == 0 && da[1] == 0 && da[2] == 0) || depth(da, nb) < 1e-5f) return false;
    // The triangles straddle each other's planes, so they intersect if an edge of one passes through
    // the other. Projecting both onto the planes' intersection line instead (Moller's last step) is
    // unstable when neighbouring triangles are nearly parallel, where that line's direction is noise.
    (void)na, (void)nb;
    const auto crosses = [](Vec3 p, Vec3 q, const std::array<Vec3, 3>& t) {
        const Vec3 e1 = t[1] - t[0], e2 = t[2] - t[0], d = q - p, h = math::cross(d, e2);
        const float det = math::dot(e1, h);
        if (std::fabs(det) < 1e-20f) return false;
        const Vec3 s = p - t[0];
        const float u = math::dot(s, h) / det;
        if (u <= 0 || u >= 1) return false;
        const Vec3 qv = math::cross(s, e1);
        const float v = math::dot(d, qv) / det;
        if (v <= 0 || u + v >= 1) return false;
        const float w = math::dot(e2, qv) / det;
        return w > 0 && w < 1;
    };
    for (std::size_t i = 0; i < 3; ++i)
        if (crosses(a[i], a[(i + 1) % 3], b) || crosses(b[i], b[(i + 1) % 3], a)) return true;
    return false;
}

// Intersecting pairs of skin triangles that share no (welded) vertex. Vertices weld by distance
// (10 um), not by rounding to a 10 um grid: two copies of a seam vertex a float ulp apart can round
// to different cells, and their touching triangles then counted as crossing on some machines.
std::size_t rest_skin_intersections(const Body& body) {
    const BodyPart& skin = body.parts[0];
    const auto same_point = [&](std::uint32_t a, std::uint32_t b) {
        const math::Vec3 d = body.positions[a] - body.positions[b];
        return math::dot(d, d) < 1e-10f;
    };
    std::map<std::array<int, 3>, std::vector<std::uint32_t>> grid;
    const auto cell = [](float v) { return int(std::floor(v / 0.02f)); };
    for (std::uint32_t t = skin.first_index; t < skin.first_index + skin.index_count; t += 3) {
        math::Vec3 lo = body.positions[body.indices[t]], hi = lo;
        for (std::uint32_t k = 1; k < 3; ++k) lo = math::min(lo, body.positions[body.indices[t + k]]), hi = math::max(hi, body.positions[body.indices[t + k]]);
        for (int x = cell(lo.x); x <= cell(hi.x); ++x)
            for (int y = cell(lo.y); y <= cell(hi.y); ++y)
                for (int z = cell(lo.z); z <= cell(hi.z); ++z) grid[{x, y, z}].push_back(t);
    }
    std::set<std::pair<std::uint32_t, std::uint32_t>> hits;
    for (const auto& [c, list] : grid)
        for (std::size_t i = 0; i < list.size(); ++i)
            for (std::size_t j = i + 1; j < list.size(); ++j) {
                const std::uint32_t a = list[i], b = list[j];
                bool share = false;
                for (std::uint32_t u = 0; u < 3; ++u)
                    for (std::uint32_t w = 0; w < 3; ++w) share |= same_point(body.indices[a + u], body.indices[b + w]);
                if (share) continue;
                const std::array<math::Vec3, 3> A{body.positions[body.indices[a]], body.positions[body.indices[a + 1]], body.positions[body.indices[a + 2]]};
                const std::array<math::Vec3, 3> B{body.positions[body.indices[b]], body.positions[body.indices[b + 1]], body.positions[body.indices[b + 2]]};
                if (rest_tri_tri(A, B) && hits.insert({std::min(a, b), std::max(a, b)}).second && hits.size() <= 3)
                    MESSAGE("crossing skin triangles " << a / 3 << " and " << b / 3 << " near (" << A[0].x << ", " << A[0].y << ", "
                                                       << A[0].z << ")");
            }
    return hits.size();
}
} // namespace

TEST_CASE("MIMIC: rest bodies do not pass through themselves or weight the other side (ADR-0641)") {
    std::vector<std::pair<std::string, Body>> bodies;
    bodies.emplace_back("mean", mimic::generate());
    for (const std::uint64_t seed : {7ull, 123ull}) bodies.emplace_back("seed " + std::to_string(seed), mimic::generate(mimic::random(seed).resolve()));
    bodies.emplace_back("heavy_female", mimic::generate(mimic::find_preset("heavy_female")->design.resolve()));
    for (const auto& [name, body] : bodies) {
        const std::size_t x = rest_skin_intersections(body);
        std::size_t cross = 0;
        for (std::size_t v = 0; v < body.positions.size(); ++v)
            for (std::size_t k = 0; k < 4; ++k) {
                if (body.skin_weights[v][k] < 0.05f) continue;
                const std::string& j = body.joints[body.skin_joints[v][k]].name;
                if ((j.ends_with(".L") && body.positions[v].x < -0.04f) || (j.ends_with(".R") && body.positions[v].x > 0.04f)) {
                    ++cross;
                    break;
                }
            }
        MESSAGE(name << ": " << x << " intersecting skin triangle pairs at rest, " << cross << " vertices weighted to the other side");
        CHECK(x == 0);
        CHECK(cross == 0);
    }
}

TEST_CASE("MIMIC: hanging arms open to clear wide hips (ADR-0649)") {
    const auto angle = [](const Body& b, const Pose& A, const Pose& B, std::string_view side) {
        int u = -1, l = -1;
        for (std::size_t i = 0; i < b.joints.size(); ++i) {
            if (b.joints[i].name == std::string("UpperArm.") + std::string(side)) u = int(i);
            if (b.joints[i].name == std::string("LowerArm.") + std::string(side)) l = int(i);
        }
        const auto dir = [&](const Pose& P) {
            const math::Vec3 v = P.world_position[std::size_t(l)] - P.world_position[std::size_t(u)];
            return v * (1.0f / math::length(v));
        };
        return std::acos(std::min(1.0f, math::dot(dir(A), dir(B)))) * 57.29578f;
    };
    // Poses without hanging arms are unchanged.
    const Body mean = mimic::generate();
    for (const char* id : {"a_pose", "t_pose", "squat"}) {
        const Pose A = *pose(mean.joints, id), B = *pose(mean, id);
        for (std::size_t j = 0; j < A.world_position.size(); ++j)
            CHECK(math::length(A.world_position[j] - B.world_position[j]) < 1e-6f);
    }
    CHECK(angle(mean, *pose(mean.joints, "relaxed"), *pose(mean, "relaxed"), "L") < 4.0f);
    const mimic::Preset* heavy = mimic::find_preset("heavy_female");
    REQUIRE(heavy);
    const Body b = mimic::generate(heavy->design.resolve());
    const Pose fixed = *pose(b.joints, "relaxed"), fitted = *pose(b, "relaxed");
    const float open = angle(b, fixed, fitted, "L");
    MESSAGE("heavy_female relaxed arms open " << open << " degrees");
    CHECK(open > 4.0f);
    CHECK(open <= 20.5f);
    CHECK(angle(b, fixed, fitted, "R") == doctest::Approx(open).epsilon(0.05));
    // The left hand no longer sinks into the hip: compare each hand vertex with the outermost
    // non-arm vertex in its 1.5 cm (height, depth) cell.
    std::vector<math::Vec3> P, N;
    const auto sunk = [&](const Pose& Q) {
        skin(b, Q, P, N);
        std::vector<int> hand(b.joints.size(), 0), arm(b.joints.size(), 0);
        for (std::size_t j = 0; j < b.joints.size(); ++j)
            for (int a = int(j); a >= 0; a = b.joints[std::size_t(a)].parent) {
                const std::string& n = b.joints[std::size_t(a)].name;
                if (n == "Hand.L") hand[j] = 1;
                if (n == "UpperArm.L" || n == "UpperArm.R" || n.starts_with("Shoulder")) arm[j] = 1;
            }
        const auto dom = [&](std::size_t v) {
            int k = 0;
            for (int q = 1; q < 4; ++q)
                if (b.skin_weights[v][std::size_t(q)] > b.skin_weights[v][std::size_t(k)]) k = q;
            return std::size_t(b.skin_joints[v][std::size_t(k)]);
        };
        std::unordered_map<std::int64_t, float> outer;
        const auto key = [](math::Vec3 q) {
            return (std::int64_t(std::floor(q.y / 0.015f)) << 32) ^ (std::int64_t(std::floor(q.z / 0.015f)) & 0xffffffff);
        };
        for (std::size_t v = 0; v < P.size(); ++v) {
            if (arm[dom(v)] || hand[dom(v)]) continue;
            auto [it, fresh] = outer.try_emplace(key(P[v]), P[v].x);
            if (!fresh) it->second = std::max(it->second, P[v].x);
        }
        float worst = 0;
        for (std::size_t v = 0; v < P.size(); ++v) {
            if (!hand[dom(v)]) continue;
            const auto it = outer.find(key(P[v]));
            if (it != outer.end()) worst = std::max(worst, it->second - P[v].x);
        }
        return worst;
    };
    const float before = sunk(fixed), after = sunk(fitted);
    MESSAGE("left hand sunk into the hip: " << before * 1000 << " mm fixed, " << after * 1000 << " mm fitted");
    CHECK(before > 0.01f);
    CHECK(after < 0.003f);
}

TEST_CASE("MIMIC: the lower belly control flattens the front profile (ADR-0650)") {
    // Frontmost midline z (|x| < 2.5 cm) in a 2 cm band around height y.
    const auto front = [](const Body& b, float y) {
        float z = -1e9f;
        for (const math::Vec3& p : b.positions)
            if (std::fabs(p.x) < 0.025f && std::fabs(p.y - y) < 0.01f) z = std::max(z, p.z);
        return z;
    };
    const auto hips_y = [](const Body& b) {
        for (const auto& j : b.joints)
            if (j.name == "Hips") return j.world_position.y;
        return 0.0f;
    };
    const mimic::Preset* slim = mimic::find_preset("slim_female");
    REQUIRE(slim);
    mimic::Design flat = slim->design, none = slim->design;
    none.sliders.value[std::size_t(mimic::Slider::Belly)] = 0.0f;
    flat.sliders.value[std::size_t(mimic::Slider::Belly)] = -1.0f;
    const Body b0 = mimic::generate(none.resolve()), b1 = mimic::generate(flat.resolve());
    const float hy = hips_y(b0), navel = hy + 0.108f;
    const float before = front(b0, navel), after = front(b1, navel);
    MESSAGE("slim_female navel front " << before * 100 << " -> " << after * 100 << " cm");
    CHECK(after < before - 0.01f);
    // The belly no longer leads the lower ribs (hips + 26 cm) by more than 5 mm.
    CHECK(after - front(b1, hy + 0.26f) < 0.005f);
    const Measurements m0 = measure(b0), m1 = measure(b1);
    CHECK(std::fabs(m1.hips_cm - m0.hips_cm) < 1.0f);
    CHECK(std::fabs(m1.chest_cm - m0.chest_cm) < 0.5f);
    const auto issues = validate(b1);
    for (const auto& s : issues) MESSAGE(s);
    CHECK(issues.empty());
    // Zero leaves the body untouched; the heavy preset keeps its belly.
    mimic::Design mean;
    mean.sliders.value[std::size_t(mimic::Slider::Belly)] = 0.0f;
    CHECK(mimic::generate(mean.resolve()).positions == mimic::generate().positions);
    CHECK(mimic::find_preset("heavy_female")->design.sliders.value[std::size_t(mimic::Slider::Belly)] == 0.0f);
    // It round-trips through .gbody.
    mimic::Design raw;
    raw.raw.belly = -0.6f;
    const auto parsed = mimic::parse_text(mimic::write_text(raw));
    CHECK(parsed.design.raw.belly == -0.6f);
}

TEST_CASE("MIMIC: lid edges are spread so the eye corners carry few slivers (ADR-0651)") {
    const auto slivers = [](const Body& b, const math::Vec3& eye) {
        const BodyPart& s = b.parts[0];
        int n = 0;
        for (std::uint32_t t = s.first_index; t + 2 < s.first_index + s.index_count; t += 3) {
            const math::Vec3 V[3] = {b.positions[b.indices[t]], b.positions[b.indices[t + 1]], b.positions[b.indices[t + 2]]};
            if (math::length((V[0] + V[1] + V[2]) * (1.0f / 3.0f) - eye) > 0.03f) continue;
            float mn = 180;
            for (int k = 0; k < 3; ++k) {
                const math::Vec3 e1 = V[(k + 1) % 3] - V[k], e2 = V[(k + 2) % 3] - V[k];
                mn = std::min(mn, std::acos(std::clamp(math::dot(e1, e2) / (math::length(e1) * math::length(e2) + 1e-20f), -1.0f, 1.0f)) * 57.2958f);
            }
            n += mn < 5.0f;
        }
        return n;
    };
    for (const char* id : {"average_male", "average_female", "heavy_female"}) {
        const Body b = mimic::generate(mimic::find_preset(id)->design.resolve());
        int n = 0;
        for (const auto& j : b.joints)
            if (j.name == "Eye.L" || j.name == "Eye.R") n += slivers(b, j.world_position);
        MESSAGE(std::string(id) << ": " << n << " slivers within 3 cm of the eyes");
        CHECK(n <= 22); // 45-67 before the spread
    }
}

TEST_CASE("MIMIC: the breast has no ridge below the nipple (ADR-0652)") {
    // The bust's surface-distance gate trimmed the mound everywhere except along one line of edges
    // through the nipple, so a 45-58 degree ridge ran from the nipple to the fold. Edges 1-6 cm
    // below the nipple and within 1.5 cm of its vertical now bend by less than 30 degrees.
    for (const char* id : {"average_female", "slim_female", "athletic_female"}) {
        const Body b = mimic::generate(mimic::find_preset(id)->design.resolve());
        REQUIRE(b.nipples.vertex[0] < b.positions.size());
        const math::Vec3 c = b.positions[b.nipples.vertex[0]];
        const BodyPart& s = b.parts[0];
        std::map<std::tuple<long, long, long>, int> id_of;
        std::vector<math::Vec3> P;
        const auto weld = [&](std::uint32_t v) {
            const math::Vec3 q = b.positions[v];
            const auto k = std::make_tuple(std::lround(q.x * 1e6), std::lround(q.y * 1e6), std::lround(q.z * 1e6));
            const auto [it, added] = id_of.emplace(k, int(P.size()));
            if (added) P.push_back(q);
            return it->second;
        };
        std::map<std::pair<int, int>, std::vector<math::Vec3>> edges;
        for (std::uint32_t t = s.first_index; t + 2 < s.first_index + s.index_count; t += 3) {
            const int a[3] = {weld(b.indices[t]), weld(b.indices[t + 1]), weld(b.indices[t + 2])};
            const math::Vec3 n = math::normalize(math::cross(P[std::size_t(a[1])] - P[std::size_t(a[0])], P[std::size_t(a[2])] - P[std::size_t(a[0])]));
            for (int e = 0; e < 3; ++e)
                edges[{std::min(a[e], a[(e + 1) % 3]), std::max(a[e], a[(e + 1) % 3])}].push_back(n);
        }
        float worst = 0;
        for (const auto& [k, ns] : edges) {
            if (ns.size() != 2) continue;
            const math::Vec3 m = (P[std::size_t(k.first)] + P[std::size_t(k.second)]) * 0.5f - c;
            if (std::fabs(m.x) > 0.015f || m.y > -0.01f || m.y < -0.06f || m.z < -0.06f) continue;
            worst = std::max(worst, std::acos(std::clamp(math::dot(ns[0], ns[1]), -1.0f, 1.0f)) * 57.2958f);
        }
        MESSAGE(std::string(id) << ": sharpest edge below the nipple " << worst << " degrees");
        CHECK(worst < 35.0f); // 52-58 before
    }
}

TEST_CASE("MIMIC look: the areolae are pigmented (ADR-0652)") {
    for (const char* id : {"average_female", "average_male"}) {
        Body b = mimic::generate(mimic::find_preset(id)->design.resolve());
        REQUIRE(b.nipples.across > 0.008f);
        REQUIRE(b.nipples.up > 0.006f);
        mimic::BakeOptions o;
        o.skin_size = 1024;
        REQUIRE(mimic::bake_materials(b, {}, o));
        const BodyPart& sk = b.parts[0];
        REQUIRE(sk.base_color_texture >= 0);
        const Texture& t = b.textures[std::size_t(sk.base_color_texture)];
        const auto lum = [&](std::uint32_t v) {
            const int x = std::min(int(t.width) - 1, int(b.uvs[v][0] * float(t.width)));
            const int y = std::min(int(t.height) - 1, int(b.uvs[v][1] * float(t.height)));
            const std::uint8_t* px = &t.rgba[(std::size_t(y) * t.width + std::size_t(x)) * 4];
            return 0.3f * px[0] + 0.59f * px[1] + 0.11f * px[2];
        };
        for (int side = 0; side < 2; ++side) {
            const std::uint32_t nv = b.nipples.vertex[std::size_t(side)];
            REQUIRE(nv < b.positions.size());
            const math::Vec3 c = b.positions[nv];
            // Inside the areola (half its radius from the nipple's centre, outside the nipple) and
            // the breast skin 1.6-2.4 radii out.
            double in = 0, out = 0;
            int ni = 0, no = 0;
            for (std::uint32_t v = 0; v < b.positions.size() && v < b.uvs.size(); ++v) {
                const math::Vec3 d = b.positions[v] - c;
                if (d.z < -0.03f) continue;
                const float r = std::hypot(d.x, d.y) / b.nipples.across;
                if (r > 0.45f && r < 0.7f) in += lum(v), ++ni;
                if (r > 1.6f && r < 2.4f) out += lum(v), ++no;
            }
            REQUIRE(ni > 3);
            REQUIRE(no > 3);
            MESSAGE(std::string(id) << " side " << side << ": areola " << in / ni << ", breast " << out / no);
            CHECK(in / ni < 0.9 * (out / no));
        }
    }
}

TEST_CASE("MIMIC: the torso has a linea alba, costal margin and ASIS that fade with fat (ADR-0654)") {
    // How far the landmarks move the front skin inside a window (x, y relative to the hips) along z,
    // against the same body with the landmark slider at -1. A negative value is a groove.
    const auto shift = [](const char* id, float x0, float x1, float y0, float y1) {
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Body on = mimic::generate(p);
        p.detail.landmarks = -1;
        const Body off = mimic::generate(p);
        const Vec3 h = on.joints[std::size_t(joint(on, "Hips"))].world_position;
        float lo = 0, hi = 0;
        for (std::size_t v = 0; v < on.positions.size(); ++v) {
            const Vec3& q = on.positions[v];
            if (q.z <= h.z || q.x < x0 || q.x > x1 || q.y < h.y + y0 || q.y > h.y + y1) continue;
            const float d = q.z - off.positions[v].z;
            lo = std::min(lo, d), hi = std::max(hi, d);
        }
        return std::array<float, 2>{lo, hi};
    };
    for (const char* id : {"athletic_male", "slim_female", "average_male"}) {
        INFO(id);
        CHECK(validate(mimic::generate(mimic::find_preset(id)->design.resolve())).empty());
        CHECK(shift(id, -0.004f, 0.004f, 0.16f, 0.26f)[0] < -0.0012f); // linea alba
        CHECK(shift(id, 0.095f, 0.135f, 0.02f, 0.07f)[1] > 0.0012f);   // ASIS
    }
    // Fat hides the groove: the heavy body keeps less than half the athletic depth.
    CHECK(shift("heavy_female", -0.004f, 0.004f, 0.16f, 0.26f)[0] >
          0.5f * shift("athletic_male", -0.004f, 0.004f, 0.16f, 0.26f)[0]);
}

TEST_CASE("MIMIC: the breast is a round volume, not a cone (ADR-0685)") {
    // The forward projection the bust adds, along the nipple's column (max z in 1 cm rows within 1 cm
    // of the nipple's x). A cone falls off linearly from the apex; a volume keeps its projection
    // across the lower pole and most of the upper pole. The old teardrop profile held about 0.55 of
    // the apex 5 cm above it.
    mimic::Params p = mimic::find_preset("average_female")->design.resolve();
    p.girth[std::size_t(mimic::Girth::Bust)] = 0;
    const Body a = mimic::generate(p);
    p.girth[std::size_t(mimic::Girth::Bust)] = 0.5f;
    const Body b = mimic::generate(p);
    REQUIRE(b.nipples.vertex[0] < b.positions.size());
    const Vec3 c = b.positions[b.nipples.vertex[0]];
    const auto front = [&](const Body& body, float y) {
        float z = -1e9f;
        for (const Vec3& q : body.positions)
            if (std::fabs(q.x - c.x) < 0.01f && std::fabs(q.y - y) < 0.005f) z = std::max(z, q.z);
        return z;
    };
    const auto lift = [&](float dy) { return front(b, c.y + dy) - front(a, c.y + dy); };
    const float apex = lift(0.0f);
    MESSAGE("projection: apex " << apex << ", -4 cm " << lift(-0.04f) << ", +3 cm " << lift(0.03f) << ", +5 cm " << lift(0.05f));
    CHECK(apex > 0.04f);
    CHECK(lift(-0.04f) > 0.9f * apex); // a full lower pole
    CHECK(lift(0.03f) > 0.85f * apex);
    CHECK(lift(0.05f) > 0.7f * apex); // a full upper pole
    CHECK(validate(b).empty());
}

TEST_CASE("MIMIC: stylization face controls shrink the nose, shorten the lower face, taper the jaw, enlarge the eyes (ADR-0686)") {
    const Body base = mimic::generate();
    const Vec3 el = base.joints[std::size_t(joint(base, "Eye.L"))].world_position;
    const Vec3 er = base.joints[std::size_t(joint(base, "Eye.R"))].world_position;
    const float cx = 0.5f * (el.x + er.x), ey = el.y;
    const auto with = [](mimic::FaceShape f, float k) {
        mimic::Params p;
        p.face[std::size_t(f)] = k;
        return mimic::generate(p);
    };
    const BodyPart& skin = base.parts[0];
    const auto skin_max = [&](const Body& b, auto&& keep, auto&& value) {
        float best = -1e9f;
        for (std::uint32_t i = 0; i < skin.index_count; ++i) {
            const Vec3 q = b.positions[b.indices[skin.first_index + i]];
            if (keep(q)) best = std::max(best, value(q));
        }
        return best;
    };
    // The nose tip: the forward-most midline skin 2-6 cm below the eyes.
    const auto tip = [&](const Body& b) {
        return skin_max(b, [&](Vec3 q) { return std::fabs(q.x - cx) < 0.004f && q.y < ey - 0.02f && q.y > ey - 0.06f; },
                        [](Vec3 q) { return q.z; });
    };
    // The alae: the widest skin at the nostrils' height in front of the cheeks.
    const auto alar = [&](const Body& b) {
        const float t = tip(base);
        return skin_max(b, [&](Vec3 q) { return std::fabs(q.y - (ey - 0.045f)) < 0.004f && q.z > t - 0.025f; },
                        [&](Vec3 q) { return std::fabs(q.x - cx); });
    };
    const Body small = with(mimic::FaceShape::NoseSize, -1);
    MESSAGE("nose tip " << tip(base) << " -> " << tip(small) << ", alae " << alar(base) << " -> " << alar(small));
    CHECK(tip(small) < tip(base) - 0.005f);
    // 0.5 mm: since ADR-1562 the smoothed nasal base rounds the alae's widest point, and the small
    // nose narrows them by about 0.9 mm (1 mm before).
    CHECK(alar(small) < alar(base) - 0.0005f);
    // The chin: the lowest midline skin in front of the neck rises with a short lower face.
    const auto chin = [&](const Body& b) {
        return -skin_max(b, [&](Vec3 q) { return std::fabs(q.x - cx) < 0.004f && q.y > ey - 0.16f && q.z > el.z - 0.01f; },
                         [](Vec3 q) { return -q.y; });
    };
    const Body shortf = with(mimic::FaceShape::LowerFace, -1);
    MESSAGE("chin " << chin(base) << " -> " << chin(shortf));
    CHECK(chin(shortf) > chin(base) + 0.004f);
    // The jaw 9 cm below the eyes narrows with a V jaw.
    const auto jaw = [&](const Body& b) {
        return skin_max(b, [&](Vec3 q) { return std::fabs(q.y - (ey - 0.09f)) < 0.004f && q.z > el.z - 0.06f; },
                        [&](Vec3 q) { return std::fabs(q.x - cx); });
    };
    const Body v = with(mimic::FaceShape::JawTaper, 1);
    MESSAGE("jaw half-width " << jaw(base) << " -> " << jaw(v));
    CHECK(jaw(v) < jaw(base) - 0.003f);
    // Bigger eyeballs, still on their joints.
    const auto ball = [](const Body& b) {
        const EyeProbe e = eye_probe(b, 0);
        return e.extent({0, 0, 1}, 0, 0);
    };
    const Body big = with(mimic::FaceShape::EyeScale, 1);
    MESSAGE("eye radius " << ball(base) << " -> " << ball(big));
    CHECK(ball(big) > 1.1f * ball(base));
    for (const Body* b : {&small, &shortf, &v, &big}) CHECK(validate(*b).empty());
    // The .gbody fields round-trip.
    const auto doc = mimic::parse_text("model mimic\nface.nose_size -0.5\nface.jaw_taper 0.25\nface.eye_scale 1\nface.lower_face -1\n");
    CHECK(doc.design.raw.face[std::size_t(mimic::FaceShape::NoseSize)] == -0.5f);
    CHECK(doc.design.raw.face[std::size_t(mimic::FaceShape::JawTaper)] == 0.25f);
    CHECK(doc.design.raw.face[std::size_t(mimic::FaceShape::EyeScale)] == 1.0f);
    CHECK(doc.design.raw.face[std::size_t(mimic::FaceShape::LowerFace)] == -1.0f);
}

TEST_CASE("MIMIC: the ptosis control drops or lifts the breast and keeps the fold (ADR-0657)") {
    // The apex: the forward-most skin point 5-15 cm left of the midline between the hips and the neck.
    const auto apex = [](const Body& b) {
        const float hy = b.joints[std::size_t(joint(b, "Hips"))].world_position.y;
        const float ny = b.joints[std::size_t(joint(b, "Neck"))].world_position.y;
        Vec3 best{0, 0, -1};
        for (const Vec3& q : b.positions)
            if (q.x > 0.05f && q.x < 0.15f && q.y > hy + 0.15f && q.y < ny && q.z > best.z) best = q;
        return best;
    };
    for (const char* id : {"average_female", "slim_female"}) {
        INFO(id);
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Vec3 mid = apex(mimic::generate(p));
        p.detail.ptosis = 1;
        const Body fallen = mimic::generate(p);
        p.detail.ptosis = -1;
        const Body lifted = mimic::generate(p);
        CHECK(validate(fallen).empty());
        CHECK(validate(lifted).empty());
        CHECK(apex(fallen).y < mid.y - 0.004f);
        CHECK(apex(lifted).y > mid.y + 0.001f);
    }
    // The slider and the .gbody field reach the same parameter; a masculine chest ignores it.
    mimic::Sliders s;
    s.value[std::size_t(mimic::slider_index("ptosis"))] = 0.5f;
    CHECK(mimic::from_sliders(s).detail.ptosis == doctest::Approx(0.5f));
    mimic::Params m = mimic::find_preset("athletic_male")->design.resolve();
    const Body a = mimic::generate(m);
    m.detail.ptosis = 1;
    const Body b = mimic::generate(m);
    float moved = 0;
    for (std::size_t v = 0; v < a.positions.size(); ++v) moved = std::max(moved, dist(a.positions[v], b.positions[v]));
    CHECK(moved < 1e-5f);
}

TEST_CASE("MIMIC: cleavage pushes the breasts together and up, and keeps the sternum (ADR-0680)") {
    // The apex: the forward-most skin point 5-15 cm left of the midline between the hips and the neck.
    // The same vertex is followed into the other shapes.
    const auto apex = [](const Body& b) {
        const float hy = b.joints[std::size_t(joint(b, "Hips"))].world_position.y;
        const float ny = b.joints[std::size_t(joint(b, "Neck"))].world_position.y;
        std::size_t best = 0;
        for (std::size_t v = 0; v < b.positions.size(); ++v) {
            const Vec3& q = b.positions[v];
            if (q.x > 0.05f && q.x < 0.15f && q.y > hy + 0.15f && q.y < ny && q.z > b.positions[best].z) best = v;
        }
        return best;
    };
    for (const char* id : {"average_female", "slim_female"}) {
        INFO(id);
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Body mid = mimic::generate(p);
        p.detail.cleavage = 1;
        const Body together = mimic::generate(p);
        p.detail.cleavage = -1;
        const Body apart = mimic::generate(p);
        CHECK(validate(together).empty());
        CHECK(validate(apart).empty());
        const std::size_t ai = apex(mid);
        const Vec3 a0 = mid.positions[ai], a1 = together.positions[ai], a2 = apart.positions[ai];
        INFO(a0.x << " " << a0.y << " " << a1.x << " " << a1.y << " " << a2.x);
        CHECK(a1.x < a0.x - 0.004f);
        CHECK(a1.y > a0.y + 0.002f);
        CHECK(a2.x > a0.x + 0.004f);
        // The midline (within 5 mm) does not move.
        const float cx = mid.joints[std::size_t(joint(mid, "Chest"))].world_position.x;
        float moved = 0;
        for (std::size_t v = 0; v < mid.positions.size(); ++v)
            if (std::fabs(mid.positions[v].x - cx) < 0.005f) moved = std::max(moved, dist(mid.positions[v], together.positions[v]));
        CHECK(moved < 0.002f);
    }
    // The .gbody field round-trips; a masculine chest (no mound) ignores it.
    mimic::Design d;
    d.raw.detail.cleavage = 0.75f;
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("detail.cleavage 0.75") != std::string::npos);
    CHECK(mimic::parse_text(txt).design.raw.detail.cleavage == doctest::Approx(0.75f));
    mimic::Params m = mimic::find_preset("athletic_male")->design.resolve();
    const Body a = mimic::generate(m);
    m.detail.cleavage = 1;
    const Body b = mimic::generate(m);
    float moved = 0;
    for (std::size_t v = 0; v < a.positions.size(); ++v) moved = std::max(moved, dist(a.positions[v], b.positions[v]));
    CHECK(moved < 1e-5f);
}

TEST_CASE("MIMIC: bust_height moves the breast mound and its fold, not the sternum or the arms (ADR-0682)") {
    const auto apex = [](const Body& b) {
        const float hy = b.joints[std::size_t(joint(b, "Hips"))].world_position.y;
        const float ny = b.joints[std::size_t(joint(b, "Neck"))].world_position.y;
        std::size_t best = 0;
        for (std::size_t v = 0; v < b.positions.size(); ++v) {
            const Vec3& q = b.positions[v];
            if (q.x > 0.05f && q.x < 0.15f && q.y > hy + 0.15f && q.y < ny && q.z > b.positions[best].z) best = v;
        }
        return best;
    };
    for (const char* id : {"average_female", "slim_female"}) {
        INFO(id);
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Body mid = mimic::generate(p);
        p.detail.bust_height = 1;
        const Body up = mimic::generate(p);
        p.detail.bust_height = -1;
        const Body down = mimic::generate(p);
        CHECK(validate(up).empty());
        CHECK(validate(down).empty());
        const std::size_t ai = apex(mid);
        const float y0 = mid.positions[ai].y, y1 = up.positions[ai].y, y2 = down.positions[ai].y;
        INFO(y0 << " " << y1 << " " << y2);
        CHECK(y1 > y0 + 0.012f);
        CHECK(y2 < y0 - 0.012f);
        CHECK(std::fabs(up.positions[ai].x - mid.positions[ai].x) < 1e-3f);
        const float cx = mid.joints[std::size_t(joint(mid, "Chest"))].world_position.x;
        const int ua = joint(mid, "UpperArm.L");
        float moved = 0, arm = 0;
        for (std::size_t v = 0; v < mid.positions.size(); ++v) {
            const float d = dist(mid.positions[v], up.positions[v]);
            if (std::fabs(mid.positions[v].x - cx) < 0.005f) moved = std::max(moved, d);
            if (int(mid.skin_joints[v][0]) == ua && mid.skin_weights[v][0] > 0.9f) arm = std::max(arm, d);
        }
        CHECK(moved < 0.002f);
        CHECK(arm < 0.002f);
    }
    mimic::Design d;
    d.raw.detail.bust_height = -0.5f;
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("detail.bust_height -0.5") != std::string::npos);
    CHECK(mimic::parse_text(txt).design.raw.detail.bust_height == doctest::Approx(-0.5f));
    mimic::Params m = mimic::find_preset("athletic_male")->design.resolve();
    const Body a = mimic::generate(m);
    m.detail.bust_height = 1;
    const Body b = mimic::generate(m);
    float moved = 0;
    for (std::size_t v = 0; v < a.positions.size(); ++v) moved = std::max(moved, dist(a.positions[v], b.positions[v]));
    CHECK(moved < 1e-5f);
}

TEST_CASE("MIMIC: hair grows under HairOptions::down, and Nova's hangs straight in her pose (ADR-0684)") {
    const Body base = mimic::generate(mimic::find_preset("average_female")->design.resolve());
    const auto hair_x = [](const Body& b, float below_y) { // mean x of hair-card vertices below a height
        const BodyPart* hp = nullptr;
        for (const BodyPart& p : b.parts)
            if (p.name == "hair_scalp") hp = &p;
        REQUIRE(hp != nullptr);
        double sx = 0;
        int n = 0;
        for (std::uint32_t i = hp->first_index; i < hp->first_index + hp->index_count; ++i) {
            const Vec3& q = b.positions[b.indices[i]];
            if (q.y < below_y) sx += q.x, ++n;
        }
        REQUIRE(n > 100);
        return float(sx / n);
    };
    const float eye_y = base.joints[std::size_t(joint(base, "Head"))].world_position.y;
    mimic::HairOptions h;
    h.style = mimic::HairStyle(std::find(mimic::hair_style_names().begin(), mimic::hair_style_names().end(), std::string_view("bob")) -
                               mimic::hair_style_names().begin());
    Body a = base, b = base;
    REQUIRE(mimic::add_hair(a, h));
    const float s = std::sin(15.0f * 3.14159265f / 180.0f), c = std::cos(15.0f * 3.14159265f / 180.0f);
    h.down = {s, -c, 0.0f};
    REQUIRE(mimic::add_hair(b, h));
    CHECK(validate(b).empty());
    const float dx = hair_x(b, eye_y) - hair_x(a, eye_y);
    INFO(dx);
    CHECK(dx > 0.002f); // the hanging hair leans the way gravity points
}

TEST_CASE("MIMIC: head_size scales the head, its eyes and its expressions, and not the body (ADR-0681)") {
    mimic::Params p = mimic::find_preset("average_female")->design.resolve();
    // The preset's face character carries a head size of its own (ADR-2651); start from none.
    p.head_size = 0;
    p.head_size_in_height = false;
    const Body a = mimic::generate(p);
    p.head_size = 1;
    const Body b = mimic::generate(p);
    CHECK(validate(b).empty());
    CHECK(b.head_scale == doctest::Approx(1.15f));
    const auto jp = [](const Body& x, const char* n) { return x.joints[std::size_t(joint(x, n))].world_position; };
    // Eye spacing and the eye-to-chin distance grow by the head's factor; the Head joint, the hips
    // and the feet stay put.
    CHECK(dist(jp(b, "Eye.L"), jp(b, "Eye.R")) == doctest::Approx(1.15f * dist(jp(a, "Eye.L"), jp(a, "Eye.R"))).epsilon(0.01));
    CHECK(dist(jp(b, "Head"), jp(a, "Head")) < 1e-6f);
    CHECK(dist(jp(b, "Hips"), jp(a, "Hips")) < 1e-6f);
    CHECK(dist(jp(b, "Foot.L"), jp(a, "Foot.L")) < 1e-6f);
    float top_a = -1, top_b = -1, low_moved = 0;
    const float neck_y = jp(a, "Neck").y;
    for (std::size_t v = 0; v < a.positions.size(); ++v) {
        top_a = std::max(top_a, a.positions[v].y), top_b = std::max(top_b, b.positions[v].y);
        if (a.positions[v].y < neck_y - 0.05f) low_moved = std::max(low_moved, dist(a.positions[v], b.positions[v]));
    }
    CHECK(top_b > top_a + 0.015f);
    CHECK(low_moved < 1e-6f);
    CHECK(b.height_m == doctest::Approx(a.height_m + (top_b - top_a)).epsilon(0.001));
    // Expressions keep their size relative to the head: jawOpen's largest delta grows by about 1.15.
    const auto jaw = [](const Body& x) {
        for (const Expression& e : expressions(x))
            if (e.name == "jawOpen") {
                float m = 0;
                for (const Vec3& d : e.position_deltas) m = std::max(m, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z));
                return m;
            }
        return 0.0f;
    };
    CHECK(jaw(b) == doctest::Approx(1.15f * jaw(a)).epsilon(0.03));
    // The .gbody line round-trips and clamps.
    mimic::Design d;
    d.raw.head_size = 0.5f;
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("head_size 0.5") != std::string::npos);
    CHECK(mimic::parse_text(txt).design.raw.head_size == doctest::Approx(0.5f));
    CHECK(mimic::parse_text("model mimic\nhead_size 3\n").design.raw.head_size == doctest::Approx(1.0f));
}

TEST_CASE("MIMIC: lean abdomens show the tendinous intersections (ADR-0658)") {
    // The middle intersection: how far the landmarks push the rectus back 3-5 cm off the midline,
    // 19-21 cm above the hips, against the same body with the landmark slider at -1.
    const auto groove = [](const char* id) {
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Body on = mimic::generate(p);
        p.detail.landmarks = -1;
        const Body off = mimic::generate(p);
        const Vec3 h = on.joints[std::size_t(joint(on, "Hips"))].world_position;
        float lo = 0;
        for (std::size_t v = 0; v < on.positions.size(); ++v) {
            const Vec3& q = on.positions[v];
            if (q.z > h.z && q.x > 0.03f && q.x < 0.05f && q.y > h.y + 0.19f && q.y < h.y + 0.21f)
                lo = std::min(lo, q.z - off.positions[v].z);
        }
        return lo;
    };
    CHECK(groove("athletic_male") < -0.0015f);
    CHECK(groove("heavy_male") > 0.5f * groove("athletic_male"));
}

TEST_CASE("MIMIC: masculine necks carry a laryngeal prominence (ADR-0660)") {
    // How far the landmarks raise the front midline 1.5-4 cm above the neck joint.
    const auto lift = [](const char* id) {
        mimic::Params p = mimic::find_preset(id)->design.resolve();
        const Body on = mimic::generate(p);
        p.detail.landmarks = -1;
        const Body off = mimic::generate(p);
        const Vec3 n = on.joints[std::size_t(joint(on, "Neck"))].world_position;
        float hi = 0;
        for (std::size_t v = 0; v < on.positions.size(); ++v) {
            const Vec3& q = on.positions[v];
            if (q.z > n.z && std::fabs(q.x - n.x) < 0.004f && q.y > n.y + 0.015f && q.y < n.y + 0.04f)
                hi = std::max(hi, q.z - off.positions[v].z);
        }
        return hi;
    };
    CHECK(lift("athletic_male") > 0.003f);
    CHECK(lift("average_male") > 0.002f);
    CHECK(lift("average_female") < 0.001f);
}

TEST_CASE("MIMIC: the back of the hand carries a knuckle row (ADR-0661)") {
    // The outward lift on the dorsum near each metacarpal head, and the valley between two heads.
    mimic::Params p = mimic::find_preset("average_female")->design.resolve();
    const Body on = mimic::generate(p);
    p.detail.landmarks = -1;
    const Body off = mimic::generate(p);
    const auto lift_near = [&](Vec3 c) {
        float hi = 0;
        for (std::size_t v = 0; v < on.positions.size(); ++v) {
            const Vec3 q = off.positions[v];
            const float dy = q.y - c.y, dz = q.z - c.z;
            if (q.x > c.x && dy * dy + dz * dz < 0.004f * 0.004f) hi = std::max(hi, on.positions[v].x - q.x);
        }
        return hi;
    };
    const auto at = [&](const char* n) { return on.joints[std::size_t(joint(on, n))].world_position; };
    for (const char* n : {"Index1.L", "Middle1.L", "Ring1.L", "Pinky1.L"})
        CHECK(lift_near(at(n)) > 0.002f);
    const Vec3 a = at("Middle1.L"), b = at("Ring1.L");
    CHECK(lift_near((a + b) * 0.5f) < lift_near(a));
}

TEST_CASE("MIMIC: the normal map carries serratus slips and hand tendons (ADR-0662)") {
    // With the micro relief off, the skin normal map bends only at the nails, areolae and the
    // fine landmark relief. The serratus fades with the Landmarks slider; the tendons do not.
    const auto normal_map = [](float landmarks) {
        mimic::Params p = mimic::find_preset("athletic_male")->design.resolve();
        p.detail.landmarks = landmarks;
        Body b = mimic::generate(p);
        mimic::SkinLook look;
        look.pores = 0;
        mimic::BakeOptions opt;
        opt.skin_size = 512;
        REQUIRE(mimic::bake_materials(b, look, opt));
        REQUIRE(b.landmark_fade.ok);
        for (const Texture& t : b.textures)
            if (t.name == "SkinNormal") return t.rgba;
        return std::vector<std::uint8_t>{};
    };
    const std::vector<std::uint8_t> on = normal_map(0), off = normal_map(-1);
    REQUIRE(on.size() == off.size());
    std::size_t differ = 0, tilted_off = 0;
    for (std::size_t i = 0; i + 3 < on.size(); i += 4) {
        differ += std::abs(int(on[i]) - int(off[i])) + std::abs(int(on[i + 1]) - int(off[i + 1])) > 3;
        tilted_off += std::abs(int(off[i]) - 128) + std::abs(int(off[i + 1]) - 128) > 10;
    }
    CHECK(differ > 300);     // the serratus and oblique slips
    CHECK(tilted_off > 300); // tendons, nails and areolae remain
}

TEST_CASE("MIMIC: the chest is refined where the bust stretches it (ADR-0687)") {
    // A full bust stretched the template's 15-36 mm chest triangles to 50-77 mm edges, which read as
    // facets and as a saw-tooth wherever a garment boundary crossed them. Within 8 cm of either
    // nipple (front half) the skin edges now stay near the template's own density.
    mimic::Params p = mimic::find_preset("average_female")->design.resolve();
    p.girth[std::size_t(mimic::Girth::Bust)] = 1.0f;
    const Body b = mimic::generate(p);
    const BodyPart& skin = b.parts[0];
    std::vector<float> len;
    for (int n = 0; n < 2; ++n) {
        REQUIRE(b.nipples.vertex[n] < b.positions.size());
        const Vec3 c = b.positions[b.nipples.vertex[n]];
        for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3)
            for (std::uint32_t k = 0; k < 3; ++k) {
                const Vec3 a = b.positions[b.indices[skin.first_index + t + k]];
                const Vec3 q = b.positions[b.indices[skin.first_index + t + (k + 1) % 3]];
                if (math::length(a - c) < 0.08f && a.z > c.z - 0.06f) len.push_back(math::length(a - q));
            }
    }
    REQUIRE(len.size() > 1000);
    std::sort(len.begin(), len.end());
    const float p95 = len[len.size() * 95 / 100], longest = len.back();
    MESSAGE("breast skin edges: p95 " << p95 * 1000 << " mm, longest " << longest * 1000 << " mm");
    CHECK(p95 < 0.014f);     // 10.9 mm measured
    CHECK(longest < 0.030f); // 21.2 mm measured
    CHECK(validate(b).empty());
}

TEST_CASE("MIMIC: the refined chest is smooth, not MHR's template facets (ADR-0724)") {
    // refine_torso's midpoints lie on the template's flat 15-36 mm chest facets, so their normals
    // were facet normals and the old edges shaded as ridges across the breasts' lower poles. The
    // chest smoothing rounds them: each vertex normal against the mean of its neighbours' normals,
    // over the front chest away from the nipples (whose relief is meant to be sharp).
    for (const char* preset : {"average_female", "heavy_female", "average_male"}) {
        const Body b = mimic::generate(mimic::find_preset(preset)->design.resolve());
        const BodyPart& skin = b.parts[0];
        const Vec3 neck = b.joints[std::size_t(joint(b, "Neck"))].world_position;
        const Vec3 hips = b.joints[std::size_t(joint(b, "Hips"))].world_position;
        std::vector<Vec3> sum(b.positions.size(), Vec3{0, 0, 0});
        std::vector<char> seen(b.positions.size(), 0);
        for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3)
            for (std::uint32_t k = 0; k < 3; ++k) {
                const std::uint32_t v = b.indices[skin.first_index + t + k];
                for (std::uint32_t m = 1; m < 3; ++m) sum[v] = sum[v] + b.normals[b.indices[skin.first_index + t + (k + m) % 3]];
            }
        std::vector<float> angle;
        for (std::uint32_t t = 0; t < skin.index_count; ++t) {
            const std::uint32_t v = b.indices[skin.first_index + t];
            if (seen[v]) continue;
            seen[v] = 1;
            const Vec3 q = b.positions[v];
            const float ax = std::abs(q.x - hips.x), down = neck.y - q.y;
            if (ax < 0.03f || ax > 0.15f || down < 0.10f || down > 0.26f || q.z < 0.05f) continue;
            bool near_nipple = false;
            for (int n = 0; n < 2; ++n)
                near_nipple = near_nipple || (b.nipples.vertex[n] < b.positions.size() && math::length(q - b.positions[b.nipples.vertex[n]]) < 0.035f);
            if (near_nipple) continue;
            const float d = std::clamp(math::dot(math::normalize(sum[v]), b.normals[v]), -1.0f, 1.0f);
            angle.push_back(std::acos(d) * 57.2958f);
        }
        REQUIRE(angle.size() > 1000);
        std::sort(angle.begin(), angle.end());
        const float p50 = angle[angle.size() / 2], p90 = angle[angle.size() * 9 / 10];
        MESSAGE(std::string(preset) << ": normal deviation p50 " << p50 << " deg, p90 " << p90 << " deg");
        INFO(std::string(preset));
        // Measured 1.91, 1.76, 0.82 (2.45, 2.62, 1.44 without the smoothing).
        CHECK(p50 < (std::strcmp(preset, "average_male") == 0 ? 1.2f : 2.2f));
    }
}

// ADR-0740: tongueOut on a closed jaw (as captured ARKit tracks and the Expression layer send it)
// parts the lips around the tongue instead of pushing the tongue through them.
TEST_CASE("MIMIC: tongueOut parts the closed lips around the tongue") {
    for (const int seed : {0, 19}) {
        CAPTURE(seed);
        const Body b = seed == 0 ? mimic::generate() : mimic::generate(mimic::random(std::uint64_t(seed)).resolve());
        const std::vector<Expression> ex = expressions(b);
        const Expression* tongue_out = nullptr;
        const Expression* jaw = nullptr;
        for (const Expression& e : ex) {
            if (e.name == "tongueOut") tongue_out = &e;
            if (e.name == "jawOpen") jaw = &e;
        }
        REQUIRE(tongue_out);
        REQUIRE(jaw);
        CHECK(std::is_sorted(tongue_out->indices.begin(), tongue_out->indices.end()));
        const auto delta = [](const Expression& x, std::uint32_t v) {
            const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
            return it != x.indices.end() && *it == v ? x.position_deltas[std::size_t(it - x.indices.begin())] : Vec3{0, 0, 0};
        };
        const BodyPart* tongue = nullptr;
        for (const BodyPart& p : b.parts)
            if (p.name == "tongue") tongue = &p;
        REQUIRE(tongue);
        Vec3 centre{0, 0, 0};
        for (std::uint32_t i = 0; i < tongue->index_count; ++i) centre = centre + b.positions[b.indices[tongue->first_index + i]];
        centre = centre * (1.0f / float(tongue->index_count));
        for (const auto& [tw, jw] : {std::pair{1.0f, 0.0f}, std::pair{0.5f, 0.0f}, std::pair{1.0f, 0.2f}, std::pair{1.0f, 0.55f}}) {
            CAPTURE(tw);
            CAPTURE(jw);
            std::vector<Vec3> p(b.positions.size()), q(b.positions.size());
            for (std::size_t v = 0; v < p.size(); ++v) {
                q[v] = b.positions[v] + delta(*jaw, std::uint32_t(v)) * jw;
                p[v] = q[v] + delta(*tongue_out, std::uint32_t(v)) * tw;
            }
            std::vector<std::array<Vec3, 3>> tt;
            for (std::uint32_t k = tongue->first_index; k < tongue->first_index + tongue->index_count; k += 3)
                tt.push_back({p[b.indices[k]], p[b.indices[k + 1]], p[b.indices[k + 2]]});
            std::size_t crossing = 0, flipped = 0, near = 0;
            for (const BodyPart& part : b.parts) {
                if (part.name != "skin" && part.name != "mouth_bag") continue;
                for (std::uint32_t k = part.first_index; k + 2 < part.first_index + part.index_count; k += 3) {
                    const std::uint32_t i0 = b.indices[k], i1 = b.indices[k + 1], i2 = b.indices[k + 2];
                    const Vec3 c = b.positions[i0] - centre;
                    if (math::dot(c, c) > 0.07f * 0.07f) continue;
                    ++near;
                    const std::array<Vec3, 3> s{p[i0], p[i1], p[i2]};
                    // No skin or cavity triangle turns over against the same pose without the tongue.
                    if (math::dot(math::cross(q[i1] - q[i0], q[i2] - q[i0]), math::cross(p[i1] - p[i0], p[i2] - p[i0])) < 0) ++flipped;
                    for (const auto& t : tt)
                        if (rest_tri_tri(s, t)) {
                            ++crossing;
                            break;
                        }
                }
            }
            CHECK(near > 1000);
            CHECK(crossing == 0);
            CHECK(flipped == 0);
        }
        // The lips do part: within 8 mm of the midline, skin in front of the tongue's centre moves
        // up (upper lip) and down (lower lip) by more than the 1 mm margin.
        const BodyPart& skin = b.parts[0];
        float up = 0, down = 0;
        for (std::uint32_t k = skin.first_index; k < skin.first_index + skin.index_count; ++k) {
            const std::uint32_t v = b.indices[k];
            const Vec3 r = b.positions[v];
            if (std::fabs(r.x) > 0.008f || r.z < centre.z + 0.02f || std::fabs(r.y - centre.y) > 0.03f) continue;
            const float dy = delta(*tongue_out, v).y;
            up = std::max(up, dy), down = std::max(down, -dy);
        }
        MESSAGE("seed " << seed << ": upper lip up " << up * 1000 << " mm, lower lip down " << down * 1000 << " mm");
        CHECK(up + down > 0.003f);
    }
}

TEST_CASE("MIMIC: lip shapes over an open jaw keep the cavity out of the gums (ADR-0741)") {
    for (const int seed : {0, 7}) {
        CAPTURE(seed);
        const Body b = seed == 0 ? mimic::generate() : mimic::generate(mimic::random(std::uint64_t(seed)).resolve());
        const std::vector<Expression> ex = expressions(b);
        const Expression* jaw = nullptr;
        for (const Expression& e : ex)
            if (e.name == "jawOpen") jaw = &e;
        REQUIRE(jaw);
        const auto delta = [](const Expression& x, std::uint32_t v) {
            const auto it = std::lower_bound(x.indices.begin(), x.indices.end(), v);
            return it != x.indices.end() && *it == v ? x.position_deltas[std::size_t(it - x.indices.begin())] : Vec3{0, 0, 0};
        };
        struct Box {
            Vec3 lo, hi;
        };
        const auto box = [](const std::array<Vec3, 3>& t) {
            return Box{Vec3{std::min({t[0].x, t[1].x, t[2].x}), std::min({t[0].y, t[1].y, t[2].y}), std::min({t[0].z, t[1].z, t[2].z})},
                       Vec3{std::max({t[0].x, t[1].x, t[2].x}), std::max({t[0].y, t[1].y, t[2].y}), std::max({t[0].z, t[1].z, t[2].z})}};
        };
        const auto apart = [](const Box& a, const Box& c) {
            return a.lo.x > c.hi.x || a.hi.x < c.lo.x || a.lo.y > c.hi.y || a.hi.y < c.lo.y || a.lo.z > c.hi.z || a.hi.z < c.lo.z;
        };
        std::size_t shapes = 0;
        for (const Expression& lip : ex) {
            // mouthClose closes the lips over the open jaw; its bag edges still graze the gum fronts.
            if (!lip.name.starts_with("mouth") || lip.name == "mouthClose") continue;
            CAPTURE(lip.name);
            ++shapes;
            std::vector<Vec3> p(b.positions.size());
            for (std::size_t v = 0; v < p.size(); ++v)
                p[v] = b.positions[v] + delta(*jaw, std::uint32_t(v)) + delta(lip, std::uint32_t(v));
            std::vector<std::array<Vec3, 3>> dental;
            std::vector<Box> boxes;
            Box all{Vec3{1e9f, 1e9f, 1e9f}, Vec3{-1e9f, -1e9f, -1e9f}};
            for (const BodyPart& part : b.parts) {
                if (part.name != "teeth_upper" && part.name != "teeth_lower" && part.name != "gum_upper" && part.name != "gum_lower") continue;
                for (std::uint32_t k = part.first_index; k + 2 < part.first_index + part.index_count; k += 3) {
                    dental.push_back({p[b.indices[k]], p[b.indices[k + 1]], p[b.indices[k + 2]]});
                    boxes.push_back(box(dental.back()));
                    all.lo = Vec3{std::min(all.lo.x, boxes.back().lo.x), std::min(all.lo.y, boxes.back().lo.y), std::min(all.lo.z, boxes.back().lo.z)};
                    all.hi = Vec3{std::max(all.hi.x, boxes.back().hi.x), std::max(all.hi.y, boxes.back().hi.y), std::max(all.hi.z, boxes.back().hi.z)};
                }
            }
            REQUIRE(!dental.empty());
            std::size_t crossing = 0;
            for (const BodyPart& part : b.parts) {
                if (part.name != "skin" && part.name != "mouth_bag") continue;
                for (std::uint32_t k = part.first_index; k + 2 < part.first_index + part.index_count; k += 3) {
                    const std::array<Vec3, 3> s{p[b.indices[k]], p[b.indices[k + 1]], p[b.indices[k + 2]]};
                    const Box sb = box(s);
                    if (apart(sb, all)) continue;
                    for (std::size_t t = 0; t < dental.size(); ++t)
                        if (!apart(sb, boxes[t]) && rest_tri_tri(s, dental[t])) {
                            ++crossing;
                            break;
                        }
                }
            }
            CHECK(crossing == 0);
        }
        CHECK(shapes > 15);
    }
}

TEST_CASE("MIMIC: near LODs stay within their error in every expression (ADR-0745)") {
    const Body base = mimic::generate();
    const std::vector<Expression> shapes = expressions(base);
    const auto worst = [&](const Body& b, std::size_t level) {
        const std::vector<float> e = mimic::lod_expression_errors(b, shapes, level);
        REQUIRE(e.size() == shapes.size());
        std::size_t at = 0;
        for (std::size_t i = 1; i < e.size(); ++i)
            if (e[i] > e[at]) at = i;
        return std::pair<float, std::string_view>{e[at], shapes[at].name};
    };
    // Rest-only LODs (the default): expressions stretch collapsed edges well past the rest error.
    Body rest = base;
    mimic::build_lods(rest);
    REQUIRE(rest.lods.size() == 4);
    const auto [r1, r1n] = worst(rest, 0);
    // With the shapes, every collapse of LOD 1-3 also passes its distance gate in each expression.
    Body gated = base;
    mimic::LodOptions options;
    options.shapes = shapes;
    mimic::build_lods(gated, options);
    REQUIRE(gated.lods.size() == 4);
    float g[3];
    for (std::size_t l = 0; l < 3; ++l) {
        CAPTURE(l);
        const auto [e, n] = worst(gated, l);
        g[l] = e;
        MESSAGE("LOD" << l + 1 << ": worst expression " << n << " " << e * 1000 << " mm (rest error "
                      << gated.lods[l].max_error * 1000 << " mm, face " << gated.lods[l].face_error * 1000
                      << " mm), triangles " << gated.lods[l].indices.size() << " vs " << rest.lods[l].indices.size());
        // Same budgets as the rest-only bake (within 2 %).
        CHECK(gated.lods[l].indices.size() <= rest.lods[l].indices.size() * 102 / 100);
    }
    MESSAGE("rest-only LOD1: worst expression " << r1n << " " << r1 * 1000 << " mm");
    CHECK(r1 > 0.002f);  // the gap this closes
    CHECK(g[0] < 0.001f); // LOD1: about the face's rest error
    CHECK(g[1] < 0.0025f);
    CHECK(g[2] < 0.0055f);
    CHECK(g[0] < 0.3f * r1);
    // The rest-pose error bounds of the existing LOD case still hold.
    CHECK(gated.lods[0].max_error < 0.0015f);
    CHECK(gated.lods[0].face_error < 0.001f);
    CHECK(gated.lods[1].max_error < 0.004f);
    CHECK(gated.lods[2].max_error < 0.012f);
    CHECK(gated.lods[3].max_error < 0.03f);
    // A level the body does not have reports zeros.
    const std::vector<float> none = mimic::lod_expression_errors(gated, shapes, 9);
    CHECK(std::all_of(none.begin(), none.end(), [](float x) { return x == 0.0f; }));
}

// ADR-1384: scalp hair rides the expressed skin under it, fading out away from the skin.
TEST_CASE("MIMIC: scalp hair follows the expressions of the skin it lies on (ADR-1384)") {
    Body b = mimic::generate();
    const auto t_bare = std::chrono::steady_clock::now();
    const std::size_t bare_rows = expressions(b).size();
    const double bare_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_bare).count();
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Bob;
    o.texture_size = 256;
    REQUIRE(mimic::add_hair(b, o));
    const BodyPart* hair = groom_part(b, "hair_scalp");
    const BodyPart* skin = groom_part(b, "skin");
    REQUIRE(hair);
    REQUIRE(skin);
    std::vector<char> is_hair(b.positions.size(), 0), is_skin(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < hair->index_count; ++i) is_hair[b.indices[hair->first_index + i]] = 1;
    for (std::uint32_t i = 0; i < skin->index_count; ++i) is_skin[b.indices[skin->first_index + i]] = 1;
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<Expression> rows = expressions(b);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("expressions with bob hair: ", ms, " ms (bare body ", bare_ms, " ms)");
    REQUIRE(rows.size() == bare_rows);
    std::size_t moving_rows = 0;
    for (const Expression& x : rows) {
        CAPTURE(x.name);
        REQUIRE(std::is_sorted(x.indices.begin(), x.indices.end()));
        CHECK(std::adjacent_find(x.indices.begin(), x.indices.end()) == x.indices.end());
        float skin_max = 0, hair_max = 0;
        std::size_t hair_n = 0;
        for (std::size_t k = 0; k < x.indices.size(); ++k) {
            const float l = math::length(x.position_deltas[k]);
            if (is_skin[x.indices[k]]) skin_max = std::max(skin_max, l);
            if (is_hair[x.indices[k]]) hair_max = std::max(hair_max, l), ++hair_n;
        }
        // Never much more than the skin moves: turning with the skin (ADR-1498) swings hair up to 5 mm
        // off it a little further than the skin translates.
        CHECK(hair_max <= skin_max * 1.1f + 1e-6f);
        if (hair_n > 0) ++moving_rows;
    }
    // The bob lies on the temples, cheeks and jaw: jaw, smile and brow shapes all reach it.
    CHECK(moving_rows >= 5);
    // Hair standing well off the skin stays put: check a sample against the nearest skin vertex.
    const auto row_of = [&](std::string_view n) -> const Expression& {
        for (const Expression& x : rows)
            if (x.name == n) return x;
        return rows[0];
    };
    for (const std::string_view n : {"jawOpen", "browInnerUp"}) {
        const Expression& x = row_of(n);
        std::size_t checked = 0;
        for (std::size_t k = 0; k < x.indices.size(); k += 7) {
            const std::uint32_t v = x.indices[k];
            if (!is_hair[v]) continue;
            float best = 1e9f;
            for (std::size_t s = 0; s < b.positions.size(); ++s)
                if (is_skin[s]) best = std::min(best, math::length(b.positions[s] - b.positions[v]));
            CHECK(best < 0.0301f);
            if (++checked == 40) break;
        }
    }
}

// ADR-1498: hair is carried by the rotation of the skin patch under it, so hair lying on skin that
// turns (the jaw opening, the brow lifting) keeps its height above the skin and turns its normal,
// where copying the nearest skin vertex's translation shears it into or off the skin.
TEST_CASE("MIMIC: scalp hair turns with the skin it lies on (ADR-1498)") {
    Body b = mimic::generate();
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Bob;
    o.texture_size = 256;
    REQUIRE(mimic::add_hair(b, o));
    const BodyPart* hair = groom_part(b, "hair_scalp");
    const BodyPart* skin = groom_part(b, "skin");
    REQUIRE(hair);
    REQUIRE(skin);
    std::vector<char> is_hair(b.positions.size(), 0), is_skin(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < hair->index_count; ++i) is_hair[b.indices[hair->first_index + i]] = 1;
    for (std::uint32_t i = 0; i < skin->index_count; ++i) is_skin[b.indices[skin->first_index + i]] = 1;
    std::vector<std::uint32_t> skin_v;
    for (std::uint32_t v = 0; v < b.positions.size(); ++v)
        if (is_skin[v]) skin_v.push_back(v);
    const std::vector<Expression> rows = expressions(b);
    for (const std::string_view name : {"jawOpen", "browInnerUp"}) {
        CAPTURE(name);
        const Expression* x = nullptr;
        for (const Expression& r : rows)
            if (r.name == name) x = &r;
        REQUIRE(x);
        REQUIRE(x->normal_deltas.size() == x->indices.size());
        std::vector<Vec3> dp(b.positions.size(), Vec3{0, 0, 0}), dn(b.positions.size(), Vec3{0, 0, 0});
        for (std::size_t k = 0; k < x->indices.size(); ++k) dp[x->indices[k]] = x->position_deltas[k], dn[x->indices[k]] = x->normal_deltas[k];
        // Hair within 5 mm of skin (full weight) whose skin moves by at least 2 mm.
        double err_turned = 0, err_copied = 0;
        std::size_t n = 0, turned_normals = 0;
        for (std::uint32_t v = 0; v < b.positions.size() && n < 400; ++v) {
            if (!is_hair[v]) continue;
            float best = 1e9f;
            std::uint32_t at = 0;
            for (const std::uint32_t sv : skin_v) {
                const float d = math::length(b.positions[sv] - b.positions[v]);
                if (d < best) best = d, at = sv;
            }
            if (best > 0.005f || math::length(dp[at]) < 0.002f) continue;
            const Vec3 n0 = b.normals[at], n1 = math::normalize(n0 + dn[at]);
            const Vec3 s1 = b.positions[at] + dp[at];
            const float h0 = math::dot(b.positions[v] - b.positions[at], n0);
            err_turned += std::fabs(math::dot(b.positions[v] + dp[v] - s1, n1) - h0);
            err_copied += std::fabs(math::dot(b.positions[v] + dp[at] - s1, n1) - h0);
            turned_normals += math::length(dn[v]) > 1e-4f;
            ++n;
        }
        MESSAGE(name, ": ", n, " hair vertices on moving skin, height error ", err_turned / double(std::max<std::size_t>(n, 1)) * 1000.0,
                " mm turned vs ", err_copied / double(std::max<std::size_t>(n, 1)) * 1000.0, " mm copied, ", turned_normals, " normals turned");
        REQUIRE(n >= 10);
        CHECK(err_turned < 0.5 * err_copied);
        CHECK(turned_normals * 2 >= n);
    }
}

TEST_CASE("MIMIC: carry_hair moves a groom onto a reshaped body without regrowing it (ADR-1385)") {
    mimic::Params p = mimic::find_preset("average_female")->design.resolve();
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Bob;
    o.texture_size = 256;
    Body a = mimic::generate(p);
    REQUIRE(mimic::add_hair(a, o));
    mimic::Params q = p;
    q.height_cm = 185.0f;
    q.identity[20] += 2.0f; // a head component: a different skull
    q.identity[25] -= 1.5f;
    Body b = mimic::generate(q);
    Body grown = b;
    REQUIRE(mimic::add_hair(grown, o));
    CHECK_FALSE(mimic::carry_hair(b, grown)); // no hair to carry, and grown has hair already
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(mimic::carry_hair(a, b));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("carry_hair (bob): ", ms, " ms");
    CHECK_FALSE(mimic::carry_hair(a, b)); // once per body
    CHECK(validate(b).empty());
    CHECK(b.hair == a.hair);
    const BodyPart* ha = groom_part(a, "hair_scalp");
    const BodyPart* hb = groom_part(b, "hair_scalp");
    const BodyPart* hg = groom_part(grown, "hair_scalp");
    REQUIRE(ha);
    REQUIRE(hb);
    REQUIRE(hg);
    CHECK(hb->index_count == ha->index_count);
    REQUIRE(hb->base_color_texture >= 0);
    CHECK(b.textures[std::size_t(hb->base_color_texture)].name == "HairCards");
    const auto centre = [](const Body& x, const BodyPart& h) {
        Vec3 c{0, 0, 0};
        for (std::uint32_t i = 0; i < h.index_count; ++i) c = c + x.positions[x.indices[h.first_index + i]];
        return c * (1.0f / float(h.index_count));
    };
    const auto head = [](const Body& x) { return x.joints[std::size_t(joint(x, "Head"))].world_position; };
    const Vec3 moved = head(b) - head(a);
    INFO(moved.y);
    REQUIRE(moved.y > 0.05f); // the taller body's head is higher
    // The carried groom sits where a groom grown on the new body sits, within a centimetre, and
    // has moved with the head.
    const Vec3 cb = centre(b, *hb), cg = centre(grown, *hg), ca = centre(a, *ha);
    INFO(cb.x, cb.y, cb.z, cg.x, cg.y, cg.z);
    CHECK(math::length(cb - cg) < 0.01f);
    CHECK(math::length((cb - ca) - moved) < 0.03f); // the skull also changed shape about the joint
}

TEST_CASE("MIMIC: mascara stays on the lashes through blinks (ADR-1386)") {
    // Mean lash length (root to tip midpoints) at rest and with a row applied.
    const auto lengths = [](const Body& b, const Expression* x) {
        const BodyPart* lp = groom_part(b, "eye_lashes");
        REQUIRE(lp);
        std::uint32_t v0 = ~0u, v1 = 0;
        for (std::uint32_t i = 0; i < lp->index_count; ++i) v0 = std::min(v0, b.indices[lp->first_index + i]), v1 = std::max(v1, b.indices[lp->first_index + i] + 1);
        std::vector<Vec3> p(b.positions.begin() + v0, b.positions.begin() + v1);
        if (x)
            for (std::size_t k = 0; k < x->indices.size(); ++k)
                if (x->indices[k] >= v0 && x->indices[k] < v1) p[x->indices[k] - v0] = p[x->indices[k] - v0] + x->position_deltas[k];
        constexpr std::size_t kVerts = 10; // 2 * (4 segments + 1)
        double sum = 0;
        for (std::size_t l = 0; l + kVerts <= p.size(); l += kVerts)
            sum += math::length((p[l + kVerts - 2] + p[l + kVerts - 1]) * 0.5f - (p[l] + p[l + 1]) * 0.5f);
        return sum / double(p.size() / kVerts);
    };
    const auto blink_ratio = [&](float mascara) {
        Body b = mimic::generate();
        if (mascara > 0) REQUIRE(mimic::apply_mascara(b, mascara));
        CHECK(b.mascara == doctest::Approx(mascara));
        const std::vector<Expression> rows = expressions(b);
        const auto it = std::find_if(rows.begin(), rows.end(), [](const Expression& x) { return x.name == "eyeBlinkLeft"; });
        REQUIRE(it != rows.end());
        return lengths(b, &*it) / lengths(b, nullptr);
    };
    const double bare = blink_ratio(0.0f), coated = blink_ratio(1.0f);
    INFO(bare, " ", coated);
    // Only the left eye's lashes blink, so the mean moves half as far as one eye's would.
    CHECK(coated == doctest::Approx(bare).epsilon(0.03));
    CHECK(coated > 0.95);
}

TEST_CASE("MIMIC: Head Sculpt handles move their landmark and round-trip (ADR-1641)") {
    using mimic::kSculptHandleCount;
    const auto hs = mimic::sculpt_handles();
    REQUIRE(hs.size() == kSculptHandleCount);
    for (std::size_t i = 0; i < hs.size(); ++i) CHECK(mimic::sculpt_handle_index(hs[i].name) == int(i));
    // Text round-trip, with clamping.
    mimic::Design d;
    d.raw.sculpt[std::size_t(mimic::sculpt_handle_index("nose_tip"))] = {0.0f, -1.5f, 2.25f};
    d.raw.sculpt_side[std::size_t(mimic::sculpt_handle_index("jaw_angle"))] = {1.0f, 0.0f, -0.5f};
    const auto back = mimic::parse_text(mimic::write_text(d));
    CHECK(back.warnings.empty());
    CHECK(back.design.raw.sculpt == d.raw.sculpt);
    CHECK(back.design.raw.sculpt_side == d.raw.sculpt_side);
    const auto clamped = mimic::parse_text("model mimic\nsculpt.chin 40 0 0\nsculpt.nope 1 2 3\n");
    CHECK(clamped.design.raw.sculpt[std::size_t(mimic::sculpt_handle_index("chin"))][0] == mimic::kSculptLimitMm);
    CHECK(clamped.warnings.size() == 2);

    const Body base = mimic::generate();
    CHECK(base.positions == mimic::generate(mimic::Params{}).positions);
    const int eye_l = joint(base, "Eye.L"), eye_r = joint(base, "Eye.R");
    const Vec3 el = base.joints[std::size_t(eye_l)].world_position, er = base.joints[std::size_t(eye_r)].world_position;
    const float mm = std::abs(el.x - er.x) / 63.0f, cx = 0.5f * (el.x + er.x);
    const auto anchors = mimic::photo_landmarks();
    const auto lm = [&](const Body& b, std::size_t k) {
        Vec3 q{0, 0, 0};
        for (int c = 0; c < 3; ++c) q = q + b.positions[anchors[k].vertex[std::size_t(c)]] * anchors[k].weight[std::size_t(c)];
        return q;
    };
    {
        // The nose tip moves forward ~3 mm and the lower lip, a separate sheet, barely moves.
        mimic::Params p;
        p.sculpt[std::size_t(mimic::sculpt_handle_index("nose_tip"))] = {0, 0, 3};
        const Body b = mimic::generate(p);
        CHECK(validate(b).empty());
        const Vec3 dt = lm(b, 1) - lm(base, 1);
        CHECK(dt.z > 2.2f * mm);
        CHECK(dt.z < 3.3f * mm);
        CHECK(dist(lm(b, 17), lm(base, 17)) < 0.3f * mm);
    }
    {
        mimic::Params p;
        p.sculpt[std::size_t(mimic::sculpt_handle_index("upper_lip"))] = {0, 0, 2};
        const Body b = mimic::generate(p);
        CHECK(dist(lm(b, 0), lm(base, 0)) > 1.4f * mm);
        CHECK(dist(lm(b, 17), lm(base, 17)) < 0.6f * mm);
    }
    {
        // A paired handle without side offset is mirror-symmetric: cheekbone out by 2 mm.
        mimic::Params p;
        p.sculpt[std::size_t(mimic::sculpt_handle_index("cheekbone"))] = {2, 0, 0};
        const Body b = mimic::generate(p);
        float pos = 0, neg = 0;
        for (std::size_t v = 0; v < base.positions.size(); ++v) {
            const Vec3 dv = b.positions[v] - base.positions[v];
            if (base.positions[v].x > cx + 0.002f) pos = std::max(pos, dv.x);
            if (base.positions[v].x < cx - 0.002f) neg = std::max(neg, -dv.x);
        }
        CHECK(pos > 1.5f * mm);
        CHECK(std::abs(pos - neg) < 0.15f * pos);
        // Side offset +2 mm: the left cheekbone moves out (+x), the right one in (also +x).
        mimic::Params q;
        q.sculpt_side[std::size_t(mimic::sculpt_handle_index("cheekbone"))] = {2, 0, 0};
        const Body c = mimic::generate(q);
        pos = 0, neg = 0;
        for (std::size_t v = 0; v < base.positions.size(); ++v) {
            const Vec3 dv = c.positions[v] - base.positions[v];
            if (base.positions[v].x > cx + 0.002f) pos = std::max(pos, dv.x);
            if (base.positions[v].x < cx - 0.002f) neg = std::max(neg, dv.x);
        }
        CHECK(pos > 1.5f * mm);
        CHECK(neg > 1.5f * mm);
    }
}

TEST_CASE("MIMIC: the template's nose is registered onto GNM's mean nose without folds (ADR-2635)") {
    const mimic::NoseReport r = mimic::nose_report();
    REQUIRE(r.grafted);
    MESSAGE("nose graft: zone ", r.zone_vertices, ", moved ", r.moved_vertices, ", scale ", r.scale, ", residual mean ",
            r.mean_residual_mm, " mm, max ", r.max_residual_mm, " mm");
    CHECK(r.moved_vertices > 500);
    CHECK(r.mean_residual_mm < 0.5f);
    CHECK(r.max_residual_mm < 3.0f);
    CHECK(r.scale > 0.8f);
    CHECK(r.scale < 1.25f);
    // No skin triangle round the nose turns over or collapses.
    const Body b = mimic::generate();
    Vec3 el{}, er{};
    for (const Joint& j : b.joints) {
        if (j.name == "Eye.L") el = j.world_position;
        if (j.name == "Eye.R") er = j.world_position;
    }
    const Vec3 mid = (el + er) * 0.5f;
    int near = 0, bad = 0;
    for (std::size_t t = 0; t + 2 < b.indices.size(); t += 3) {
        const Vec3 a = b.positions[b.indices[t]], c1 = b.positions[b.indices[t + 1]], c2 = b.positions[b.indices[t + 2]];
        const Vec3 c = (a + c1 + c2) * (1.0f / 3.0f);
        if (std::abs(c.x - mid.x) > 0.025f || c.y > mid.y - 0.012f || c.y < mid.y - 0.058f || c.z < mid.z + 0.008f) continue;
        ++near;
        const Vec3 n = math::cross(c1 - a, c2 - a);
        const Vec3 vn = b.normals[b.indices[t]] + b.normals[b.indices[t + 1]] + b.normals[b.indices[t + 2]];
        if (math::length(n) < 1e-10f || math::dot(n, vn) <= 0) ++bad;
    }
    MESSAGE("nose triangles ", near, ", folded or degenerate ", bad);
    CHECK(near > 3000);
    // 12 of these (a strip on the midline 3-12 mm below the tip) are as many with the graft
    // switched off: MHR's midline seam, not the graft. The bound leaves no room for new ones.
    CHECK(bad <= near / 300);
}
