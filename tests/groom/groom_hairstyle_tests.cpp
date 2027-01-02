// SPDX-License-Identifier: Apache-2.0
// Procedural hairstyles (ADR-2663) grown on the replica face design: every preset grows a groom,
// partings keep their sides apart, cuts and undercuts end hair where they should, and gathered
// styles reach their band. GAMUT_HAIRSTYLE_LOOKDEV=<pixels> also renders each preset (or the
// comma-separated GAMUT_HAIRSTYLE list) through the look development renderer to
// test_output/hairstyle_<name>_{front,side,back}.ppm.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/groom.hpp"
#include "gamut/groom/hairstyle.hpp"
#include "gamut/groom/mimic.hpp"
#include "mimic_lookdev.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
namespace mimic = gamut::anatomy::mimic;
using math::Vec3;
using math::Vec4;

namespace {

const anatomy::Body& bald_replica() {
    static const anatomy::Body body = [] {
        std::ifstream f(std::filesystem::path(GAMUT_SOURCE_DIR) / "tools/anatomy/fit/replica_face.gbody");
        std::string text((std::istreambuf_iterator<char>(f)), {});
        const mimic::Design design = mimic::parse_text(text).design;
        mimic::Look look = mimic::parse_look(text).look;
        look.accessories = {};
        look.texture_size = 0;
        look.hair_style = mimic::HairStyle::None;
        return mimic::generate(design, look, false);
    }();
    return body;
}

struct Grown {
    MimicGroom groom;
    StrandBuffer sb;
};

Grown grow(const Hairstyle& hs, float strands_per_cm2 = 40.0f) {
    HairstyleOptions o;
    o.strands.strands_per_cm2 = strands_per_cm2;
    auto g = grow_hairstyle(bald_replica(), hs, {}, o);
    REQUIRE_MESSAGE(g.ok(), hs.name);
    Grown out{std::move(g).value(), {}};
    const Layer& l = out.groom.groom.layers[0];
    deform_strands(l, guide_points(l), {}, out.sb);
    return out;
}

float eye_y() { return bald_replica().height_m * 0.935f; }

} // namespace

TEST_CASE("ADR-2663: every hairstyle preset grows a groom of guides and strands on the MIMIC head") {
    for (const std::string_view name : hairstyle_names()) {
        auto hs = hairstyle_preset(name);
        REQUIRE(hs.ok());
        const Grown g = grow(hs.value(), 8.0f);
        const Layer& l = g.groom.groom.layers[0];
        // How far the hair stands off the head: the guides and the strands built from them.
        const Vec3 head{0, eye_y() + 0.03f, 0};
        float guide_out = 0, strand_out = 0;
        for (const Guide& gd : l.guides)
            for (const Vec3& p : gd.points) guide_out = std::max(guide_out, math::length(p - head));
        for (const Vec4& p : g.sb.points)
            if (p.w > 0) strand_out = std::max(strand_out, math::length(Vec3{p.x, p.y, p.z} - head));
        MESSAGE(name << ": " << l.guides.size() << " guides, " << g.sb.strands << " strands, reach " << guide_out << " / " << strand_out << " m");
        // Strands stay near the guides they follow: frizz and curls must not blow the style out.
        CHECK_MESSAGE(strand_out < guide_out + 0.03f, name);
        CHECK(l.guides.size() > 500);
        CHECK(g.sb.strands > 1000);
        for (const Vec4& p : g.sb.points) REQUIRE((std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)));
    }
    CHECK_FALSE(hairstyle_preset("not_a_style").ok());
}

TEST_CASE("ADR-2663: a centre parting keeps its two sides in separate interpolation groups") {
    Hairstyle hs = hairstyle_preset("center_part").value();
    const Grown g = grow(hs, 8.0f);
    const Layer& l = g.groom.groom.layers[0];
    std::size_t left = 0, right = 0, crossed = 0;
    for (const Guide& gd : l.guides) {
        if (gd.group == 1) ++left, crossed += gd.points.back().x < -0.02f; // the head's left is +x
        if (gd.group == 2) ++right, crossed += gd.points.back().x > 0.02f;
    }
    MESSAGE("left " << left << ", right " << right << ", crossed " << crossed);
    CHECK(left > 100);
    CHECK(right > 100);
    CHECK(crossed < (left + right) / 50);
    for (const Strand& s : l.strands)
        for (std::size_t k = 1; k < 3; ++k)
            if (s.weights[k] > 0) REQUIRE(l.guides[s.guides[k]].group == l.guides[s.guides[0]].group);
}

TEST_CASE("ADR-2663: a blunt bob ends at its cut line and a buzz cut stays on the scalp") {
    const Grown bob = grow(hairstyle_preset("bob").value(), 8.0f);
    float lowest = 1e9f;
    for (const Guide& gd : bob.groom.groom.layers[0].guides) lowest = std::min(lowest, gd.points.back().y);
    const float chin = eye_y() - 0.11f;
    MESSAGE("bob lowest tip " << lowest << ", chin about " << chin);
    CHECK(lowest > chin - 0.04f);
    const Grown buzz = grow(hairstyle_preset("buzz").value(), 8.0f);
    float longest = 0;
    for (const Guide& gd : buzz.groom.groom.layers[0].guides) longest = std::max(longest, math::length(gd.points.back() - gd.root));
    CHECK(longest < 0.012f);
}

TEST_CASE("ADR-2663: a ponytail gathers the hair to its band and hangs behind the head") {
    const Grown g = grow(hairstyle_preset("ponytail").value(), 8.0f);
    const Layer& l = g.groom.groom.layers[0];
    std::size_t tied = 0, behind = 0;
    for (const Guide& gd : l.guides) {
        tied += gd.tie > 0;
        behind += gd.points.back().z < -0.06f && gd.points.back().y < eye_y();
    }
    MESSAGE("tied " << tied << " of " << l.guides.size() << ", tips behind and below the eyes " << behind);
    CHECK(tied > l.guides.size() * 9 / 10);
    CHECK(behind > l.guides.size() * 8 / 10);
}

TEST_CASE("ADR-2663: hairstyle gallery (look development renders)") {
    const char* v = std::getenv("GAMUT_HAIRSTYLE_LOOKDEV");
    if (!v) return;
    const std::uint32_t n = std::clamp<std::uint32_t>(std::uint32_t(std::atoi(v)), 128, 4096);
    std::vector<std::string> names;
    if (const char* list = std::getenv("GAMUT_HAIRSTYLE")) {
        std::string s = list;
        for (std::size_t p = 0; p <= s.size();) {
            const std::size_t e = std::min(s.find(',', p), s.size());
            if (e > p) names.push_back(s.substr(p, e - p));
            p = e + 1;
        }
    } else {
        for (const std::string_view nm : hairstyle_names()) names.emplace_back(nm);
    }
    std::filesystem::create_directories("test_output");
    const anatomy::Body& body = bald_replica();
    const std::vector<float> mask = mimic::scalp_mask(body);
    const Vec3 t{0, eye_y() - 0.03f, 0.0f};
    std::vector<StrandBuffer> face;
    if (auto fg = mimic_face_groom(body); fg.ok())
        for (const Layer& l : fg.value().groom.layers) deform_strands(l, guide_points(l), {}, face.emplace_back());
    const std::string views = std::getenv("GAMUT_HAIRSTYLE_VIEWS") ? std::getenv("GAMUT_HAIRSTYLE_VIEWS") : "fsb";
    for (const std::string& nm : names) {
        auto hs = hairstyle_preset(nm);
        REQUIRE(hs.ok());
        Grown g = grow(hs.value(), 150.0f);
        if (const char* k = std::getenv("GAMUT_HAIRSTYLE_ROOTS")) { // draw only the first K points of each strand
            const auto keep = std::uint32_t(std::atoi(k));
            for (std::uint32_t s2 = 0; s2 < g.sb.strands; ++s2)
                for (std::uint32_t p = keep; p < g.sb.points_per_strand; ++p) g.sb.points[std::size_t(s2) * g.sb.points_per_strand + p].w = 0;
        }
        std::vector<StrandBuffer> layers{g.sb};
        layers.insert(layers.end(), face.begin(), face.end());
        const std::string base = "test_output/hairstyle_" + nm;
        if (views.find('f') != std::string::npos) lookdev_view::lookdev(body, mask, layers, t + Vec3{0, 0.02f, 0.8f}, t, n, base + "_front.ppm");
        if (views.find('s') != std::string::npos)
            lookdev_view::lookdev(body, mask, layers, t + Vec3{-0.85f, 0.02f, -0.03f}, t + Vec3{0, 0, -0.03f}, n, base + "_side.ppm");
        if (views.find('b') != std::string::npos)
            lookdev_view::lookdev(body, mask, layers, t + Vec3{-0.5f, 0.1f, -0.75f}, t + Vec3{0, -0.03f, -0.03f}, n, base + "_back.ppm");
    }
}
