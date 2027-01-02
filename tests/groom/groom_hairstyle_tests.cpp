// SPDX-License-Identifier: Apache-2.0
// Procedural hairstyles (ADR-2663) grown on the default MIMIC design: every preset grows a groom,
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
#include <cstring>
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

// The default MIMIC design, bald (GAMUT_HAIRSTYLE_BODY=<.gbody> picks another design instead).
const anatomy::Body& bald_head() {
    static const anatomy::Body body = [] {
        mimic::Design design;
        mimic::Look look;
        if (const char* file = std::getenv("GAMUT_HAIRSTYLE_BODY")) {
            std::ifstream f(std::filesystem::path(GAMUT_SOURCE_DIR) / file);
            std::string text((std::istreambuf_iterator<char>(f)), {});
            design = mimic::parse_text(text).design;
            look = mimic::parse_look(text).look;
        }
        look.accessories = {};
        look.texture_size = 0;
        look.hair_style = mimic::HairStyle::None;
        return mimic::generate(design, look, false);
    }();
    return body;
}

struct Grown {
    MimicGroom groom;
    StrandBuffer sb;                // the first (long hair) layer
    std::vector<StrandBuffer> more; // the rest (clipped sides, ADR-2668)
};

Grown grow(const Hairstyle& hs, float strands_per_cm2 = 40.0f) {
    HairstyleOptions o;
    o.strands.strands_per_cm2 = strands_per_cm2;
    auto g = grow_hairstyle(bald_head(), hs, {}, o);
    REQUIRE_MESSAGE(g.ok(), hs.name);
    Grown out{std::move(g).value(), {}};
    const Layer& l = out.groom.groom.layers[0];
    deform_strands(l, guide_points(l), {}, out.sb);
    for (std::size_t k = 1; k < out.groom.groom.layers.size(); ++k) {
        const Layer& lk = out.groom.groom.layers[k];
        deform_strands(lk, guide_points(lk), {}, out.more.emplace_back());
    }
    return out;
}

float eye_y() { return bald_head().height_m * 0.935f; }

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
        std::size_t guides = 0, strands = g.sb.strands;
        for (const Layer& lk : g.groom.groom.layers) guides += lk.guides.size();
        for (const StrandBuffer& b : g.more) strands += b.strands;
        CHECK(guides > 500);
        CHECK(strands > 1000);
        for (const Vec4& p : g.sb.points) REQUIRE((std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)));
        for (const StrandBuffer& b : g.more)
            for (const Vec4& p : b.points) REQUIRE((std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)));
    }
    CHECK_FALSE(hairstyle_preset("not_a_style").ok());
}

// Strand points hanging in front of the face: between the outer eye corners, from the brows to
// the chin, and in front of the eyes' plane.
std::size_t over_face(const StrandBuffer& sb) {
    const anatomy::Body& b = bald_head();
    float ez = 0;
    std::size_t nz = 0;
    for (const anatomy::BodyPart& part : b.parts)
        if (part.name.find("iris") != std::string::npos)
            for (std::uint32_t i = 0; i < part.index_count; ++i) ez += b.positions[b.indices[part.first_index + i]].z, ++nz;
    ez /= float(std::max<std::size_t>(nz, 1));
    std::size_t n = 0;
    for (const Vec4& p : sb.points)
        n += p.w > 0 && std::abs(p.x) < 0.04f && p.y > eye_y() - 0.1f && p.y < eye_y() + 0.01f && p.z > ez - 0.015f;
    return n;
}

TEST_CASE("hairstyles leave the face clear: no strands hang in front of the eyes, nose or mouth") {
    for (const std::string_view name : {"long_straight", "bob", "center_part", "side_part", "curly", "wavy"}) {
        const Grown g = grow(hairstyle_preset(name).value(), 20.0f);
        const std::size_t n = over_face(g.sb);
        MESSAGE(name << ": " << n << " strand points over the face of " << g.sb.points.size());
        CHECK_MESSAGE(n < g.sb.points.size() / 20000 + 5, name);
    }
}

TEST_CASE("ADR-2665: hairstyle colour follows melanin: warm brown, darker with eumelanin, redder with pheomelanin") {
    Hairstyle hs = hairstyle_preset("bob").value();
    const auto root = [&](float eu, float ph) {
        hs.eumelanin = eu, hs.pheomelanin = ph;
        const Grown g = grow(hs, 4.0f);
        return g.groom.groom.layers[0].style.root_color;
    };
    const Vec3 brown = root(1.1f, 0.1f), black = root(8.0f, 0.0f), blond = root(0.25f, 0.05f), red = root(0.6f, 1.5f);
    MESSAGE("brown " << brown.x << " " << brown.y << " " << brown.z << ", blond " << blond.x << " " << blond.y << " " << blond.z);
    // Melanin absorbs blue several times more than red: brown hair is saturated, not grey.
    CHECK(brown.x > 3.0f * brown.z);
    CHECK(black.x < brown.x * 0.1f);
    CHECK(blond.x > brown.x * 4.0f);
    CHECK(red.x / red.y > brown.x / brown.y);
    hs.eumelanin = -1, hs.root_color = {0.2f, 0.1f, 0.05f};
    CHECK(grow(hs, 4.0f).groom.groom.layers[0].style.root_color.x == doctest::Approx(0.2f));
}

TEST_CASE("ADR-2667: the graded hairline grows short, fine baby hairs instead of full-length strands") {
    Hairstyle hs = hairstyle_preset("long_straight").value();
    const auto short_fine = [&](float edge) {
        hs.edge_length = edge;
        const Grown g = grow(hs, 20.0f);
        std::size_t n = 0;
        for (const Strand& s : g.groom.groom.layers[0].strands) n += s.length < 0.15f && s.width < 0.8f;
        return std::pair{n, g.groom.groom.layers[0].strands.size()};
    };
    const auto [off, total] = short_fine(0.0f);
    const auto [on, total2] = short_fine(0.02f);
    MESSAGE("short fine strands: " << off << " of " << total << " without, " << on << " of " << total2 << " with baby hairs");
    CHECK(off == 0);
    CHECK(on > total2 / 400);
    CHECK(on < total2 / 5);
}

TEST_CASE("ADR-2668: a mohawk is a fan crest over unclumped clipped sides") {
    const Grown g = grow(hairstyle_preset("mohawk").value(), 8.0f);
    REQUIRE(g.groom.groom.layers.size() == 2);
    const Layer& crest = g.groom.groom.layers[0];
    const Layer& sides = g.groom.groom.layers[1];
    CHECK(sides.name == "scalp_clipped");
    CHECK(sides.style.clump == 0.0f);
    for (const Guide& gd : sides.guides) REQUIRE(math::length(gd.points.back() - gd.root) < 0.006f);
    // The crest fans along the midplane: its tips spread from in front of the crown to behind it,
    // and stay near the midplane.
    float zmin = 1e9f, zmax = -1e9f, xmax = 0;
    for (const Guide& gd : crest.guides) {
        const Vec3 t = gd.points.back();
        zmin = std::min(zmin, t.z), zmax = std::max(zmax, t.z), xmax = std::max(xmax, std::abs(t.x));
    }
    MESSAGE("crest tips z " << zmin << " .. " << zmax << ", |x| up to " << xmax << "; " << crest.guides.size() << " crest and " << sides.guides.size() << " side guides");
    CHECK(zmax - zmin > 0.15f);
    CHECK(xmax < 0.05f);
    // A style without clipped hair stays one layer.
    CHECK(grow(hairstyle_preset("bob").value(), 4.0f).groom.groom.layers.size() == 1);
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
    const anatomy::Body& body = bald_head();
    const std::vector<float> mask = mimic::scalp_mask(body);
    const Vec3 t{0, eye_y() - 0.03f, 0.0f};
    std::vector<StrandBuffer> face;
    if (auto fg = mimic_face_groom(body); fg.ok())
        for (const Layer& l : fg.value().groom.layers) deform_strands(l, guide_points(l), {}, face.emplace_back());
    const std::string views = std::getenv("GAMUT_HAIRSTYLE_VIEWS") ? std::getenv("GAMUT_HAIRSTYLE_VIEWS") : "fsb";
    for (const std::string& nm : names) {
        auto hs = hairstyle_preset(nm);
        REQUIRE(hs.ok());
        if (const char* m = std::getenv("GAMUT_HAIR_MELANIN")) { // "eumelanin,pheomelanin"
            hs.value().eumelanin = float(std::atof(m));
            if (const char* c = std::strchr(m, ',')) hs.value().pheomelanin = float(std::atof(c + 1));
        }
        Grown g = grow(hs.value(), 150.0f);
        if (const char* k = std::getenv("GAMUT_HAIRSTYLE_ROOTS")) { // draw only the first K points of each strand
            const auto keep = std::uint32_t(std::atoi(k));
            for (std::uint32_t s2 = 0; s2 < g.sb.strands; ++s2)
                for (std::uint32_t p = keep; p < g.sb.points_per_strand; ++p) g.sb.points[std::size_t(s2) * g.sb.points_per_strand + p].w = 0;
        }
        std::vector<StrandBuffer> layers{g.sb};
        layers.insert(layers.end(), g.more.begin(), g.more.end());
        layers.insert(layers.end(), face.begin(), face.end());
        const std::string base = "test_output/hairstyle_" + nm;
        if (views.find('f') != std::string::npos) lookdev_view::lookdev(body, mask, layers, t + Vec3{0, 0.02f, 0.8f}, t, n, base + "_front.ppm");
        if (views.find('s') != std::string::npos)
            lookdev_view::lookdev(body, mask, layers, t + Vec3{-0.85f, 0.02f, -0.03f}, t + Vec3{0, 0, -0.03f}, n, base + "_side.ppm");
        if (views.find('b') != std::string::npos)
            lookdev_view::lookdev(body, mask, layers, t + Vec3{-0.5f, 0.1f, -0.75f}, t + Vec3{0, -0.03f, -0.03f}, n, base + "_back.ppm");
    }
}

TEST_CASE("ADR-2671: a look's haircut grows as strands in the look's hair colour") {
    mimic::Design design;
    mimic::Look look;
    look.accessories = {};
    look.haircut = "bob";
    look.skin.hair_color = {0.30f, 0.08f, 0.03f}; // auburn
    MimicGroomOptions o;
    o.strands_per_cm2 = 20.0f;
    auto g = mimic_look_groom(design, look, "bob_hair", o, false);
    REQUIRE(g.ok());
    const Groom& groom = g.value().groom;
    CHECK(groom.name == "bob_hair");
    REQUIRE(!groom.layers.empty());
    CHECK(!groom.layers[0].guides.empty());
    // The body is bald: no scalp cards, since the haircut replaces them.
    for (const anatomy::BodyPart& p : g.value().body.parts) CHECK(p.name != "hair_scalp");
    // The colour is the look's, graded as the lock hair is: redder than it is blue at both ends.
    const Style& st = groom.layers[0].style;
    CHECK(st.root_color.x > st.root_color.z * 2.0f);
    CHECK(st.tip_color.x > st.tip_color.z * 2.0f);
    // Different from the same haircut's default melanin brown.
    auto plain = grow_hairstyle(g.value().body, hairstyle_preset("bob").value());
    REQUIRE(plain.ok());
    CHECK(plain.value().groom.layers[0].style.root_color.x != doctest::Approx(st.root_color.x));

    look.haircut = "no_such_cut";
    CHECK_FALSE(mimic_look_groom(design, look, "x", o, false).ok());
    look.haircut.clear();
    look.hair_style = mimic::HairStyle::None;
    CHECK_FALSE(mimic_look_groom(design, look, "x", o, false).ok());
}

namespace {

// Nearest distance from `p` to the polyline `c`.
float to_curve(Vec3 p, const std::vector<Vec3>& c) {
    float best = 1e9f;
    for (std::size_t i = 1; i < c.size(); ++i) {
        const Vec3 a = c[i - 1], ab = c[i] - a;
        const float t = std::clamp(math::dot(p - a, ab) / std::max(math::dot(ab, ab), 1e-12f), 0.0f, 1.0f);
        best = std::min(best, math::length(p - (a + ab * t)));
    }
    return best;
}

float arc_of(const std::vector<Vec3>& c) {
    float l = 0;
    for (std::size_t i = 1; i < c.size(); ++i) l += math::length(c[i] - c[i - 1]);
    return l;
}

} // namespace

TEST_CASE("ADR-2674: locs, box braids and cornrows grow as sectioned ropes that keep off the head and the face") {
    mimic::HairOptions ho;
    ho.style = mimic::HairStyle::Long;
    mimic::HairScalp scalp;
    REQUIRE(mimic::hair_scalp(bald_head(), ho, scalp, 6.0f));
    for (const std::string_view name : {"locs", "box_braids", "cornrows"}) {
        const Hairstyle hs = hairstyle_preset(name).value();
        const Grown g = grow(hs, 20.0f);
        REQUIRE(g.groom.groom.layers.size() == 1);
        const Layer& l = g.groom.groom.layers[0];
        // Every fibre rides its rope's core (ADR-1117), so a rope simulates as one.
        std::size_t cores = 0, fibres = 0, held = 0;
        float thickest = 0, deepest = 1e9f, ratio = 0;
        std::vector<float> row_span;
        for (const Guide& gd : l.guides) {
            // The scalp field measures the skin only near the head (it saturates further out).
            for (std::size_t i = 1; i < gd.points.size(); ++i)
                if (math::length(gd.points[i] - scalp.centre) < scalp.radius * 1.3f) deepest = std::min(deepest, scalp.distance(gd.points[i]));
            if (gd.leader == kNoLeader) {
                ++cores;
                continue;
            }
            ++fibres;
            held += gd.tie > 0;
            const auto& core = l.guides[gd.leader].points;
            // Past where it joins the rope (a fibre fed in across the scalp runs to it first).
            float s = 0;
            bool joined = false;
            for (std::size_t i = 1; i < gd.points.size(); ++i) {
                s += math::length(gd.points[i] - gd.points[i - 1]);
                const float dd = to_curve(gd.points[i], core);
                joined = joined || dd < hs.rope_radius;
                if (joined && s > 0.01f) thickest = std::max(thickest, dd);
            }
            ratio += arc_of(gd.points) / std::max(arc_of(core), 1e-4f);
        }
        ratio /= float(std::max<std::size_t>(fibres, 1));
        // The roots of each cornrow's fibres: how far along its row they are picked up.
        float span = 0;
        if (name == "cornrows") {
            std::vector<std::vector<Vec3>> roots(l.guides.size());
            for (const Guide& gd : l.guides)
                if (gd.leader != kNoLeader) roots[gd.leader].push_back(gd.root);
            std::size_t rows = 0;
            for (const auto& r : roots) {
                if (r.empty()) continue;
                float s = 0;
                for (const Vec3& a : r)
                    for (const Vec3& b : r) s = std::max(s, math::length(a - b));
                span += s, ++rows;
            }
            span /= float(std::max<std::size_t>(rows, 1));
        }
        const std::size_t face = over_face(g.sb);
        MESSAGE(name << ": " << g.groom.locks << " sections, " << cores << " cores, " << fibres << " fibres, " << g.sb.strands
                     << " strands; fibres at most " << thickest * 1000 << " mm off their core (rope radius " << hs.rope_radius * 1000
                     << " mm), " << ratio << "x the core's length, deepest guide point " << deepest * 1000 << " mm off the skin, "
                     << held << " fibres held to the head, " << face << " strand points over the face"
                     << (name == "cornrows" ? ", fibres picked up over " + std::to_string(span * 1000) + " mm of each row" : ""));
        CHECK(cores == g.groom.locks);
        CHECK(fibres > cores * 5);
        CHECK(deepest > -0.0015f);
        CHECK(face < g.sb.points.size() / 20000 + 5);
        // Fibres stay inside their rope: the loc's radius, a plait's crossing half-width plus a bundle.
        CHECK(thickest < hs.rope_radius * 1.6f + 0.002f);
        if (name == "locs") {
            CHECK(g.groom.locks > 50);
            CHECK(g.groom.locks < 400);
            CHECK(ratio > 1.05f); // each fibre coils round the core
        } else if (name == "box_braids") {
            CHECK(g.groom.locks > 80);
            CHECK(ratio > 1.02f); // woven: the bundles cross over the middle
        } else {
            CHECK(g.groom.locks >= 6);
            CHECK(g.groom.locks <= 14);
            CHECK(held > fibres * 3 / 4); // laid on the scalp
            CHECK(span > 0.08f);          // fed in along the row, not rooted in one spot
        }
        // The same head grows the same ropes.
        const Grown again = grow(hs, 20.0f);
        REQUIRE(again.groom.groom.layers[0].guides.size() == l.guides.size());
        CHECK(again.groom.groom.layers[0].guides.back().points == l.guides.back().points);
    }
}
