// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC hair dye (ADR-1800): ombre, highlights and the face frame on cards, strand bundles,
// fibres and the engine strand groom's colours.
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {
const BodyPart* part_named(const Body& b, std::string_view n) {
    for (const BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}
float s2l(std::uint8_t c) {
    const float s = float(c) / 255.0f;
    return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
}
// Mean linear luminance of the covered texels of rows [y0, y1) and columns [x0, x1).
float mean_lum(const Texture& t, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1, Vec3* rgb = nullptr) {
    double acc = 0, r = 0, g = 0, b = 0, n = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::size_t o = (std::size_t(y) * t.width + x) * 4;
            if (t.rgba[o + 3] < 128) continue;
            const float R = s2l(t.rgba[o]), G = s2l(t.rgba[o + 1]), B = s2l(t.rgba[o + 2]);
            acc += 0.2126 * R + 0.7152 * G + 0.0722 * B, r += R, g += G, b += B, n += 1;
        }
    if (rgb && n > 0) *rgb = Vec3{float(r / n), float(g / n), float(b / n)};
    return n > 0 ? float(acc / n) : 0.0f;
}
Body with_hair(const Body& base, mimic::HairStyle s, const HairShape& g, std::array<float, 3> color = {0.02f, 0.015f, 0.012f}) {
    Body b = base;
    mimic::HairOptions o;
    o.style = s;
    o.shape = g;
    o.color = color;
    o.texture_size = 256;
    REQUIRE(mimic::add_hair(b, o));
    return b;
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
const Texture& atlas(const Body& b) { return b.textures[std::size_t(part_named(b, "hair_scalp")->base_color_texture)]; }
} // namespace

TEST_CASE("MIMIC hair dye: the ombre weight runs from root to tip about its shift (ADR-1800)") {
    CHECK(mimic::hair_ombre_weight(0.5f, 1.0f, 0.0f) == doctest::Approx(0.0f));
    CHECK(mimic::hair_ombre_weight(0.5f, 1.0f, 1.0f) == doctest::Approx(1.0f));
    CHECK(mimic::hair_ombre_weight(0.5f, 1.0f, 0.5f) == doctest::Approx(0.5f));
    CHECK(mimic::hair_ombre_weight(0.5f, 1.0f, 0.45f) < 0.05f); // a dip-dye line
    CHECK(mimic::hair_ombre_weight(0.5f, 0.0f, 0.35f) > 0.25f); // a soft blend
    float last = -1;
    for (int i = 0; i <= 20; ++i) {
        const float w = mimic::hair_ombre_weight(0.3f, 0.4f, float(i) / 20.0f);
        CHECK(w >= last);
        last = w;
    }
}

TEST_CASE("MIMIC hair dye: neutral dye controls leave the cards and atlas as they were (ADR-1800)") {
    const Body base = mimic::generate();
    HairShape g;
    const Body a = with_hair(base, mimic::HairStyle::Bob, g);
    g.ombre_r = 0.9f, g.highlight_g = 0.1f, g.ombre_shift = 0.2f; // colours without amounts do nothing
    const Body b = with_hair(base, mimic::HairStyle::Bob, g);
    CHECK(atlas(a).width == atlas(a).height);
    CHECK(atlas(a).rgba == atlas(b).rgba);
    CHECK(a.uvs == b.uvs);
    CHECK(a.positions == b.positions);
}

TEST_CASE("MIMIC hair dye: an ombre lightens the ends of near-black hair and leaves the roots (ADR-1800)") {
    const Body base = mimic::generate();
    HairShape g;
    const Body plain = with_hair(base, mimic::HairStyle::Long, g);
    g.ombre = 1, g.ombre_contrast = 0.8f, g.ombre_r = 0.6f, g.ombre_g = 0.45f, g.ombre_b = 0.25f;
    const Body dyed = with_hair(base, mimic::HairStyle::Long, g);
    const Texture &p = atlas(plain), &d = atlas(dyed);
    REQUIRE(p.height == d.height);
    CHECK(p.width == p.height);     // undyed: one atlas square of variants
    CHECK(d.width == 2 * d.height); // ombre: four card-length groups of strands, two squares wide
    const std::uint32_t H = d.height;
    const float root_p = mean_lum(p, 0, p.width, 0, H / 5), root_d = mean_lum(d, 0, d.width, 0, H / 5);
    const float tip_p = mean_lum(p, 0, p.width, 3 * H / 5, 4 * H / 5);
    Vec3 tip_rgb{};
    const float tip_d = mean_lum(d, 0, d.width, 3 * H / 5, 4 * H / 5, &tip_rgb);
    MESSAGE("root " << root_p << " -> " << root_d << ", tip " << tip_p << " -> " << tip_d);
    CHECK(root_d == doctest::Approx(root_p).epsilon(0.02));
    CHECK(tip_d > 8.0f * tip_p);
    CHECK(tip_rgb.x > tip_rgb.y); // the ombre's warm blonde, not grey
    CHECK(tip_rgb.y > tip_rgb.z);
    // Length groups: the shortest cards' group (a quarter of the style's length) ends before the
    // dye starts, so its staggered tips keep the root colour; the full-length group's are dyed.
    const std::uint32_t q = d.width / 4;
    const float short_tips = mean_lum(d, 0, q, 85 * H / 100, 95 * H / 100), long_tips = mean_lum(d, 3 * q, d.width, 85 * H / 100, 95 * H / 100);
    MESSAGE("tips of short cards " << short_tips << ", of long cards " << long_tips);
    CHECK(short_tips < 2.0f * tip_p + 0.002f);
    CHECK(long_tips > 8.0f * short_tips);
    // Strand bundles take the same gradient.
    g.strands = 0.5f;
    const Body sb = with_hair(base, mimic::HairStyle::Long, g);
    const BodyPart* sp = part_named(sb, "hair_strands");
    REQUIRE(sp);
    const Texture& st = sb.textures[std::size_t(sp->base_color_texture)];
    CHECK(mean_lum(st, 0, st.width, st.height - 8, st.height) > 8.0f * mean_lum(st, 0, st.width, 0, 8));
}

TEST_CASE("MIMIC hair dye: highlights dye whole sections, the face frame the front hairline (ADR-1800)") {
    const Body base = mimic::generate();
    const HeadFrame F = head_frame(base);
    const auto share = [&](const Body& b, float& front_share) {
        // Highlighted cards sample the right half of the double-width atlas.
        const BodyPart& hp = *part_named(b, "hair_scalp");
        std::size_t lit = 0, all = 0, lit_front = 0;
        // Each card's first vertex pair is its root.
        std::vector<char> seen(b.positions.size(), 0);
        for (std::uint32_t i = 0; i < hp.index_count; i += 6) {
            const std::uint32_t v = b.indices[hp.first_index + i];
            if (seen[v]) continue;
            seen[v] = 1;
            const bool l = b.uvs[v][0] > 0.5f;
            const Vec3 q = (b.positions[v] - F.eyes) / F.mm;
            ++all, lit += l;
            lit_front += l && q.z > -40.0f;
        }
        front_share = lit ? float(lit_front) / float(lit) : 0.0f;
        return float(lit) / float(std::max<std::size_t>(all, 1));
    };
    HairShape g;
    g.highlights = 0.3f, g.highlight_r = 0.5f, g.highlight_g = 0.35f, g.highlight_b = 0.2f;
    const Body hl = with_hair(base, mimic::HairStyle::Bob, g);
    const Texture& t = atlas(hl);
    CHECK(t.width == 2 * t.height);
    float front = 0;
    const float s = share(hl, front);
    MESSAGE("highlighted share " << s);
    CHECK(s > 0.12f);
    CHECK(s < 0.5f);
    // The right half is the highlight colour, the left the natural near-black.
    CHECK(mean_lum(t, t.height, t.width, 0, t.height / 2) > 10.0f * mean_lum(t, 0, t.height, 0, t.height / 2));
    // Coverage is the same in both halves (the same strands).
    for (std::uint32_t y = 0; y < t.height; y += 17)
        for (std::uint32_t x = 0; x < t.height; x += 13)
            CHECK(t.rgba[(std::size_t(y) * t.width + x) * 4 + 3] == t.rgba[(std::size_t(y) * t.width + x + t.height) * 4 + 3]);

    HairShape f;
    f.face_frame = 1;
    const Body ff = with_hair(base, mimic::HairStyle::Bob, f);
    float ffront = 0;
    const float fs = share(ff, ffront);
    MESSAGE("face frame share " << fs << ", in front " << ffront);
    CHECK(fs > 0.03f);
    CHECK(fs < 0.35f);
    CHECK(ffront > 0.8f);
}

TEST_CASE("MIMIC hair dye: fibres carry the highlight colour and an ombre tip colour (ADR-1800)") {
    const Body base = mimic::generate();
    mimic::HairOptions o;
    o.style = mimic::HairStyle::Bob;
    o.color = {0.02f, 0.015f, 0.012f};
    mimic::FibreOptions fo;
    fo.density = 0.05f;
    mimic::HairFibres plain;
    REQUIRE(mimic::grow_hair_fibres(base, o, plain, fo));
    CHECK(plain.tip_color.empty());
    o.shape.ombre = 0.8f, o.shape.ombre_shift = 0.4f;
    o.shape.highlights = 0.3f;
    mimic::HairFibres dyed;
    REQUIRE(mimic::grow_hair_fibres(base, o, dyed, fo));
    CHECK(dyed.points == plain.points); // colour only
    REQUIRE(dyed.tip_color.size() == dyed.fibres());
    CHECK(dyed.ombre_shift == doctest::Approx(0.4f));
    std::size_t lit = 0;
    for (std::size_t f = 0; f < dyed.fibres(); ++f) {
        lit += dyed.color[f][0] > 0.15f && dyed.color[f][0] < 0.7f && dyed.color[f][2] < dyed.color[f][0]; // the default highlight
        CHECK(dyed.tip_color[f][0] > dyed.color[f][0] * 0.99f);
    }
    MESSAGE("highlighted fibres " << lit << " of " << dyed.fibres());
    CHECK(lit > dyed.fibres() / 10);
    CHECK(lit < dyed.fibres() / 2);
}

TEST_CASE("MIMIC hair dye: hair.ombre and hair.highlights lines round-trip in .gbody (ADR-1800)") {
    mimic::Look l;
    l.hair_style = mimic::HairStyle::Long;
    l.hair.ombre = 0.7f, l.hair.ombre_shift = 0.3f, l.hair.ombre_r = 0.8f;
    l.hair.highlights = 0.25f, l.hair.face_frame = 0.5f, l.hair.highlight_b = 0.4f;
    const std::string text = mimic::write_look(l);
    CHECK(text.find("hair.ombre 0.7") != std::string::npos);
    CHECK(text.find("hair.face_frame 0.5") != std::string::npos);
    const auto back = mimic::parse_look(text);
    CHECK(back.warnings.empty());
    CHECK(back.look == l);
}
