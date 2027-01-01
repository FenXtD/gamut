// SPDX-License-Identifier: Apache-2.0
// MIMIC makeup (ADR-0671) and the swept-bangs / tuck groom controls (ADR-0672).
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
const BodyPart* part(const Body& b, std::string_view n) {
    for (const BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}
math::Vec3 joint(const Body& b, std::string_view n) {
    for (const Joint& j : b.joints)
        if (j.name == n) return j.world_position;
    return {};
}
std::vector<std::uint32_t> part_vertices(const Body& b, const BodyPart& p) {
    std::vector<std::uint32_t> v;
    for (std::uint32_t i = 0; i < p.index_count; ++i) v.push_back(b.indices[p.first_index + i]);
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}
// Linear-ish texel colour of the skin map at a vertex (0..1 sRGB bytes).
std::array<float, 3> skin_at(const Body& b, std::uint32_t v) {
    const Texture& t = b.textures[std::size_t(b.parts[0].base_color_texture)];
    const int x = std::min(int(t.width) - 1, int(b.uvs[v][0] * float(t.width)));
    const int y = std::min(int(t.height) - 1, int(b.uvs[v][1] * float(t.height)));
    const std::uint8_t* p = &t.rgba[(std::size_t(y) * t.width + std::size_t(x)) * 4];
    return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
}
} // namespace

TEST_CASE("MIMIC makeup: liner darkens the lash line, lipstick colours the lips, the forehead is untouched") {
    const Body base = mimic::generate();
    mimic::BakeOptions o;
    o.skin_size = 1024;
    Body bare = base, made = base;
    REQUIRE(mimic::bake_materials(bare, {}, o));
    mimic::SkinLook look;
    look.makeup.liner = 1;
    look.makeup.wing = 0.6f;
    look.makeup.lipstick = 1;
    look.makeup.lip_color = {0.6f, 0.02f, 0.02f};
    REQUIRE(mimic::bake_materials(made, look, o));
    const math::Vec3 eye = joint(base, "Eye.L"), head = joint(base, "Head");
    std::vector<std::uint8_t> skin(base.positions.size(), 0);
    for (std::uint32_t v : part_vertices(base, base.parts[0])) skin[v] = 1;
    // The darkest skin near the left eye: liner reaches near black; bare skin does not.
    float dark_bare = 1, dark_made = 1;
    double fore_diff = 0;
    int nf = 0;
    for (std::uint32_t v = 0; v < base.positions.size(); ++v) {
        if (!skin[v]) continue;
        const math::Vec3 p = base.positions[v];
        if (math::length(p - eye) < 0.022f && p.y > eye.y && p.z > eye.z - 0.005f) {
            const auto a = skin_at(bare, v), c = skin_at(made, v);
            dark_bare = std::min(dark_bare, (a[0] + a[1] + a[2]) / 3);
            dark_made = std::min(dark_made, (c[0] + c[1] + c[2]) / 3);
        }
        if (std::abs(p.x) < 0.02f && p.y > head.y + 0.07f && p.y < head.y + 0.09f && p.z > 0.07f) {
            const auto a = skin_at(bare, v), c = skin_at(made, v);
            fore_diff += std::abs(a[0] - c[0]) + std::abs(a[1] - c[1]) + std::abs(a[2] - c[2]), ++nf;
        }
    }
    MESSAGE("darkest lid texel: bare " << dark_bare << ", with liner " << dark_made);
    CHECK(dark_made < 0.12f);
    CHECK(dark_bare > dark_made + 0.25f);
    REQUIRE(nf > 8);
    CHECK(fore_diff / nf < 1e-6);
    // Lipstick: the mouth rim is redder (red over green) than bare lips.
    const BodyPart* bag = part(base, "mouth_bag");
    REQUIRE(bag);
    double rg_bare = 0, rg_made = 0;
    int nr = 0;
    for (std::uint32_t v : part_vertices(base, *bag)) {
        if (!skin[v]) continue;
        const auto a = skin_at(bare, v), c = skin_at(made, v);
        rg_bare += a[0] / std::max(a[1], 0.01f), rg_made += c[0] / std::max(c[1], 0.01f), ++nr;
    }
    REQUIRE(nr > 8);
    CHECK(rg_made / nr > 1.5 * rg_bare / nr);
}

// ADR-1900: the painted upper vermilion reaches past the lip's crest onto its upper slope, as the
// border does on real lips, and follows the lip's own shape. Walks the skin map up the midline from
// the upper lip's most forward vertex to the philtrum and measures how far the lip colour goes.
namespace {
struct UpperLipWalk {
    float lip_share{0}; // part of the crest-to-philtrum path still lip coloured (0..1)
    std::vector<float> redness, luma; // R/G and mean RGB (0..1) along the path (ADR-1902)
};
UpperLipWalk walk_upper_lip(const Body& b) {
    UpperLipWalk w;
    const BodyPart* bag = part(b, "mouth_bag");
    if (!bag) return w;
    std::vector<std::uint8_t> skin(b.positions.size(), 0);
    for (std::uint32_t v : part_vertices(b, b.parts[0])) skin[v] = 1;
    float lip_y = -1e9f;
    for (std::uint32_t v : part_vertices(b, *bag))
        if (skin[v] && std::abs(b.positions[v].x) < 0.004f) lip_y = std::max(lip_y, b.positions[v].y);
    // Crest: the most forward midline skin vertex within 12 mm above the lip line; philtrum: the
    // midline vertex nearest 9 mm above the crest.
    std::uint32_t crest = 0, phil = 0;
    float best = -1e9f, near = 1e9f;
    for (std::uint32_t v = 0; v < b.positions.size(); ++v) {
        const math::Vec3 p = b.positions[v];
        if (!skin[v] || std::abs(p.x) > 0.002f || p.y < lip_y || p.y > lip_y + 0.012f) continue;
        if (p.z > best) best = p.z, crest = v;
    }
    for (std::uint32_t v = 0; v < b.positions.size(); ++v) {
        const math::Vec3 p = b.positions[v];
        if (!skin[v] || std::abs(p.x) > 0.002f || p.z < best - 0.02f) continue;
        const float d = std::abs(p.y - (b.positions[crest].y + 0.009f));
        if (d < near) near = d, phil = v;
    }
    const Texture& t = b.textures[std::size_t(b.parts[0].base_color_texture)];
    const auto rg = [&](float u, float vv) {
        const int x = std::clamp(int(u * float(t.width)), 0, int(t.width) - 1);
        const int y = std::clamp(int(vv * float(t.height)), 0, int(t.height) - 1);
        const std::uint8_t* q = &t.rgba[(std::size_t(y) * t.width + std::size_t(x)) * 4];
        return float(q[0]) / std::max(float(q[1]), 1.0f);
    };
    const auto& a = b.uvs[crest];
    const auto& c = b.uvs[phil];
    const float lip = rg(a[0], a[1]), skin_rg = rg(c[0], c[1]), mid = 0.5f * (lip + skin_rg);
    const auto luma = [&](float u, float vv) {
        const int x = std::clamp(int(u * float(t.width)), 0, int(t.width) - 1);
        const int y = std::clamp(int(vv * float(t.height)), 0, int(t.height) - 1);
        const std::uint8_t* q = &t.rgba[(std::size_t(y) * t.width + std::size_t(x)) * 4];
        return (float(q[0]) + float(q[1]) + float(q[2])) / (3.0f * 255.0f);
    };
    constexpr int kSteps = 64;
    int red = 0;
    bool inside = true;
    for (int i = 0; i < kSteps; ++i) {
        const float f = (float(i) + 0.5f) / float(kSteps);
        const float u = a[0] + (c[0] - a[0]) * f, vv = a[1] + (c[1] - a[1]) * f;
        w.redness.push_back(rg(u, vv));
        w.luma.push_back(luma(u, vv));
        if (inside && w.redness.back() > mid) ++red;
        else inside = false;
    }
    w.lip_share = float(red) / float(kSteps);
    return w;
}
} // namespace

TEST_CASE("MIMIC skin: the upper vermilion reaches past the lip's crest and follows the lip's shape (ADR-1900)") {
    mimic::BakeOptions o;
    o.skin_size = 1024;
    Body mean = mimic::generate();
    REQUIRE(mimic::bake_materials(mean, {}, o));
    const UpperLipWalk m = walk_upper_lip(mean);
    mimic::Params full;
    full.face[std::size_t(mimic::FaceShape::UpperLip)] = 1.0f;
    Body fuller = mimic::generate(full);
    REQUIRE(mimic::bake_materials(fuller, {}, o));
    const UpperLipWalk f = walk_upper_lip(fuller);
    MESSAGE("upper vermilion past the crest: mean " << m.lip_share << ", fuller upper lip " << f.lip_share);
    // Before ADR-1900 the border sat at the crest on the mean body (0.09 of the way up when measured).
    CHECK(m.lip_share > 0.2f);
    CHECK(m.lip_share < 0.7f); // and stops well below the philtrum
    CHECK(f.lip_share > 0.2f);
}

// ADR-1902: natural vermilion pales over its outer quarter toward the border, and the white roll
// (a pale ridge of skin) lies just outside the border instead of on it.
TEST_CASE("MIMIC skin: the natural vermilion pales toward its border, edged by the white roll (ADR-1902)") {
    mimic::BakeOptions o;
    o.skin_size = 1024;
    Body mean = mimic::generate();
    REQUIRE(mimic::bake_materials(mean, {}, o));
    const UpperLipWalk w = walk_upper_lip(mean);
    const int n = int(w.redness.size());
    const int border = int(std::lround(w.lip_share * float(n)));
    REQUIRE(border > 8);
    REQUIRE(border + 20 < n);
    float inner = 0, outer = 0;
    for (int i = 0; i < border / 3; ++i) inner = std::max(inner, w.redness[std::size_t(i)]);
    for (int i = border - 3; i < border; ++i) outer += w.redness[std::size_t(i)] / 3.0f;
    float roll = 0, beyond = 0;
    // The roll is a local brightness peak between the border and the philtrum, above the skin at
    // the far end of the walk.
    for (int i = border; i < n; ++i) roll = std::max(roll, w.luma[std::size_t(i)]);
    for (int i = n - 10; i < n; ++i) beyond += w.luma[std::size_t(i)] / 10.0f;
    // Sharpest fall in R/G between neighbouring texels anywhere along the walk.
    float sharpest = 0;
    for (int i = 1; i < n; ++i) sharpest = std::max(sharpest, w.redness[std::size_t(i - 1)] - w.redness[std::size_t(i)]);
    MESSAGE("sharpest R/G fall per texel " << sharpest);
    MESSAGE("vermilion R/G inner " << inner << ", at the border " << outer << "; skin luma at the roll " << roll << ", beyond " << beyond);
    float skin_rg = 0;
    for (int i = n - 10; i < n; ++i) skin_rg += w.redness[std::size_t(i)] / 10.0f;
    MESSAGE("skin R/G above the lip " << skin_rg);
    // Paler (less red) at the border than inside the lip, by a fifth of the lip's own contrast
    // against the skin (ADR-1921 calibrated the vermilion to measured lip colour, so the absolute
    // R/G range is smaller than ADR-1902's 0.08).
    CHECK(inner > skin_rg + 0.1f);
    // ADR-1921: no more saturated than measured lips. Lip and cheek colorimetry put the vermilion's
    // sRGB R/G about 1.11x the cheek's; the old salmon mix was 1.27x (1.71 against 1.35).
    CHECK(inner < skin_rg * 1.2f);
    CHECK(outer < inner - 0.2f * (inner - skin_rg));
    CHECK(roll > beyond * 1.03f); // the roll is lighter than the skin above it
    // The border is a soft transition, not a painted outline: before ADR-1902 R/G fell by 0.20
    // between two neighbouring texels of a 1024 map at the border; now by under 0.08.
    CHECK(sharpest < 0.12f);
}

TEST_CASE("MIMIC makeup: .gbody makeup lines round-trip and the design parser skips them") {
    mimic::Look l;
    l.skin.makeup.liner = 0.8f;
    l.skin.makeup.wing = 0.4f;
    l.skin.makeup.mascara = 1;
    l.skin.makeup.lip_color = {0.5f, 0.1f, 0.08f};
    const std::string text = mimic::write_text(mimic::random(3, 1.0f)) + mimic::write_look(l);
    CHECK(text.find("makeup.liner 0.8") != std::string::npos);
    CHECK(text.find("makeup.lip_color") != std::string::npos);
    const auto back = mimic::parse_look(text);
    CHECK(back.warnings.empty());
    CHECK(back.look == l);
    CHECK(mimic::parse_text(text).warnings.empty());
    const auto bad = mimic::parse_look("makeup.liner 3\nmakeup.sparkle 1\n");
    CHECK(bad.look.skin.makeup.liner == 1.0f);
    CHECK(bad.warnings.size() == 2);
}

TEST_CASE("MIMIC makeup: mascara widens and lengthens the lashes") {
    Body b = mimic::generate();
    const BodyPart* lp = part(b, "eye_lashes");
    REQUIRE(lp);
    const auto lv = part_vertices(b, *lp);
    const auto extent = [&](const Body& x) {
        double w = 0, l = 0;
        for (std::size_t i = 0; i + 10 <= lv.size(); i += 10) {
            w += math::length(x.positions[lv[i + 1]] - x.positions[lv[i]]);
            l += math::length((x.positions[lv[i + 8]] + x.positions[lv[i + 9]]) - (x.positions[lv[i]] + x.positions[lv[i + 1]])) * 0.5;
        }
        return std::pair{w, l};
    };
    const auto [w0, l0] = extent(b);
    Body m = b;
    CHECK_FALSE(mimic::apply_mascara(m, 0.0f));
    REQUIRE(mimic::apply_mascara(m, 1.0f));
    const auto [w1, l1] = extent(m);
    CHECK(w1 > 2.0 * w0);
    CHECK(l1 == doctest::Approx(1.35 * l0).epsilon(0.02));
    Body bald = mimic::generate();
    bald.parts.erase(std::remove_if(bald.parts.begin(), bald.parts.end(), [](const BodyPart& p) { return p.name == "eye_lashes"; }), bald.parts.end());
    CHECK_FALSE(mimic::apply_mascara(bald, 1.0f));
}

TEST_CASE("MIMIC groom: bangs fall to the chosen side and a tuck clears the front of that ear") {
    const Body base = mimic::generate();
    const math::Vec3 eyes = (joint(base, "Eye.L") + joint(base, "Eye.R")) * 0.5f;
    const auto grow = [&](float bang_side, float tuck) {
        Body b = base;
        mimic::HairOptions h;
        h.style = mimic::HairStyle::Bob;
        h.shape.sweep = -0.8f;
        h.shape.bang_side = bang_side;
        h.shape.tuck = tuck;
        REQUIRE(mimic::add_hair(b, h));
        return b;
    };
    // Bang tips: hair over the forehead below the brows' height.
    const auto bangs_x = [&](const Body& b) {
        const BodyPart* hp = part(b, "hair_scalp");
        double sx = 0;
        int n = 0;
        for (std::uint32_t v : part_vertices(b, *hp)) {
            const math::Vec3 p = b.positions[v] - eyes;
            if (p.z > 0.0f && p.y < 0.025f && p.y > -0.01f && std::abs(p.x) < 0.05f) sx += p.x, ++n;
        }
        return n ? sx / n : 0.0;
    };
    const Body right = grow(-0.8f, 0), left = grow(0.8f, 0);
    MESSAGE("bang centre: right-swept " << bangs_x(right) << " m, left-swept " << bangs_x(left) << " m");
    CHECK(bangs_x(right) < -0.004);
    CHECK(bangs_x(left) > 0.004);
    // Tuck behind the character's left (+x) ear: fewer hair vertices just in front of that ear.
    const auto in_front_of_ear = [&](const Body& b, float side) {
        const BodyPart* hp = part(b, "hair_scalp");
        int n = 0;
        for (std::uint32_t v : part_vertices(b, *hp)) {
            const math::Vec3 p = b.positions[v] - eyes;
            if (p.x * side > 0.055f && p.y < 0.01f && p.y > -0.04f && p.z > -0.075f && p.z < -0.04f) ++n;
        }
        return n;
    };
    const Body plain = grow(0, 0), tucked = grow(0, 1.0f);
    MESSAGE("hair in front of the left ear: " << in_front_of_ear(plain, 1) << " -> " << in_front_of_ear(tucked, 1));
    CHECK(in_front_of_ear(tucked, 1) * 10 < in_front_of_ear(plain, 1) * 6); // short temple wisps stay
    CHECK(in_front_of_ear(tucked, -1) > in_front_of_ear(plain, -1) * 3 / 4);
}

TEST_CASE("MIMIC strand bundles: hair.strands splits outer cards into a hair_strands part and round-trips (ADR-0780)") {
    const Body base = mimic::generate();
    const auto grow = [&](float strands) {
        Body b = base;
        mimic::HairOptions h;
        h.style = mimic::HairStyle::Bob;
        h.shape.strands = strands;
        REQUIRE(mimic::add_hair(b, h));
        return b;
    };
    const Body cards = grow(0.0f), strands = grow(1.0f);
    CHECK(part(cards, "hair_strands") == nullptr);
    const BodyPart* sp = part(strands, "hair_strands");
    REQUIRE(sp != nullptr);
    CHECK(sp->index_count > 0);
    CHECK(part(strands, "hair_scalp") != nullptr); // inner layer stays cards
    MESSAGE("vertices: cards " << cards.positions.size() << ", strands " << strands.positions.size());
    CHECK(strands.positions.size() < cards.positions.size() * 12);
    mimic::Look l;
    l.hair_style = mimic::HairStyle::Bob;
    l.hair.strands = 0.7f;
    const mimic::LookResult r = mimic::parse_look(mimic::write_look(l));
    CHECK(r.warnings.empty());
    CHECK(r.look.hair.strands == doctest::Approx(0.7f));
    CHECK(mimic::parse_look(mimic::write_look(mimic::Look{})).look.hair.strands == 0.0f);
}

// ADR-1901: the baked eye occlusion fades continuously. Its three bands (ADR-0618) share one fade
// texture whose alpha falls smoothly from the lid margin (v 0) to nothing at the strip's outer edge
// (v 1), so the shade no longer steps at the band edges (0.66 -> 0.40 -> 0.17 before) and leaves no
// faint band across the iris.
TEST_CASE("MIMIC skin: the baked eye occlusion fades continuously to nothing (ADR-1901)") {
    Body b = mimic::generate(mimic::Params{});
    mimic::BakeOptions o;
    o.skin_size = 256;
    REQUIRE(mimic::bake_materials(b, {}, o));
    int tex = -1;
    int bands = 0;
    for (const BodyPart& p : b.parts) {
        if (!p.name.starts_with("eye_occlusion")) continue;
        ++bands;
        REQUIRE(p.base_color_texture >= 0);
        if (tex < 0) tex = p.base_color_texture;
        CHECK(p.base_color_texture == tex); // one fade across the whole strip
        CHECK(p.base_color[3] < 1.0f);      // still blended (glTF BLEND)
        CHECK(p.base_color[3] > 0.95f);     // the texture, not the factor, carries the fade
        CHECK(p.base_color[0] < 0.2f);      // a dark shade
    }
    CHECK(bands == 3);
    REQUIRE(tex >= 0);
    const Texture& t = b.textures[std::size_t(tex)];
    REQUIRE(t.height >= 16);
    const float factor = part(b, "eye_occlusion")->base_color[3];
    const auto alpha = [&](std::uint32_t row) { return factor * float(t.rgba[(std::size_t(row) * t.width) * 4 + 3]) / 255.0f; };
    float biggest_step = 0;
    for (std::uint32_t y = 0; y < t.height; ++y) {
        for (std::uint32_t x = 0; x < t.width; ++x) { // the fade runs across the strip only
            const std::uint8_t* px = &t.rgba[(std::size_t(y) * t.width + x) * 4];
            CHECK(px[0] == 255);
            CHECK(px[3] == t.rgba[(std::size_t(y) * t.width) * 4 + 3]);
        }
        if (y) {
            CHECK(alpha(y) <= alpha(y - 1));
            biggest_step = std::max(biggest_step, alpha(y - 1) - alpha(y));
        }
    }
    MESSAGE("eye occlusion: margin " << alpha(0) << ", edge " << alpha(t.height - 1) << ", largest step " << biggest_step);
    CHECK(alpha(0) > 0.65f);
    CHECK(alpha(0) < 0.8f);
    CHECK(alpha(t.height - 1) < 0.1f);
    // The old bands stepped by 0.26 and 0.23; the fade's largest change per texel row is a fraction.
    CHECK(biggest_step < 0.12f);
    // Near the old bands' middles the fade keeps about their strength.
    CHECK(alpha(t.height / 2) == doctest::Approx(0.40f).epsilon(0.25));
}

// ADR-1920: the beard shadow keeps its weight once the follicle dots are finer than a texel. The
// same chin and moustache texels are baked bare and at half stubble on a 1024 map (about 0.5 mm
// per texel on the face, so the 0.45 mm follicle cells are not resolved): before ADR-1920 the
// shadow there was a 4-5 % tint, invisible in a portrait.
TEST_CASE("MIMIC skin: half stubble darkens and cools the chin at portrait texel density (ADR-1920)") {
    Body bare = mimic::generate();
    Body stub = bare;
    mimic::BakeOptions o;
    o.skin_size = 1024;
    REQUIRE(mimic::bake_materials(bare, {}, o));
    mimic::SkinLook l;
    l.stubble = 0.5f;
    REQUIRE(mimic::bake_materials(stub, l, o));
    const BodyPart* bag = part(bare, "mouth_bag");
    REQUIRE(bag);
    std::vector<std::uint8_t> skin(bare.positions.size(), 0);
    for (std::uint32_t v : part_vertices(bare, bare.parts[0])) skin[v] = 1;
    float lip_y = -1e9f;
    for (std::uint32_t v : part_vertices(bare, *bag))
        if (skin[v] && std::abs(bare.positions[v].x) < 0.004f) lip_y = std::max(lip_y, bare.positions[v].y);
    // Chin: midline skin vertices 22-32 mm below the lip line; cheek: 30-40 mm to the side, 35-45 mm
    // above it (the cheekbone, above the beard line). Mean texel luma and blue/red over each set.
    const auto measure = [&](const Body& b, float x0, float x1, float y0, float y1, float& luma, float& br) {
        luma = br = 0;
        int n = 0;
        for (std::uint32_t v = 0; v < b.positions.size(); ++v) {
            const math::Vec3 p = b.positions[v];
            if (!skin[v] || std::abs(p.x) < x0 || std::abs(p.x) > x1 || p.y < y0 || p.y > y1 || p.z < 0.06f) continue;
            const auto c = skin_at(b, v);
            luma += (c[0] + c[1] + c[2]) / 3.0f, br += c[2] / std::max(c[0], 1e-3f), ++n;
        }
        if (n) luma /= float(n), br /= float(n);
        return n;
    };
    float bl = 0, bb = 0, sl = 0, sb = 0, cl = 0, cb = 0, ccl = 0, ccb = 0;
    REQUIRE(measure(bare, 0.0f, 0.006f, lip_y - 0.032f, lip_y - 0.022f, bl, bb) > 0);
    REQUIRE(measure(stub, 0.0f, 0.006f, lip_y - 0.032f, lip_y - 0.022f, sl, sb) > 0);
    REQUIRE(measure(bare, 0.030f, 0.040f, lip_y + 0.035f, lip_y + 0.045f, cl, cb) > 0);
    REQUIRE(measure(stub, 0.030f, 0.040f, lip_y + 0.035f, lip_y + 0.045f, ccl, ccb) > 0);
    MESSAGE("chin luma bare " << bl << ", half stubble " << sl << "; blue/red " << bb << " -> " << sb << "; cheek " << cl << " -> " << ccl);
    CHECK(sl < bl * 0.90f);           // at least 10 % darker in sRGB (about 20 % in linear light)
    CHECK(sb > bb + 0.01f);           // and cooler: the cast is grey-blue, not the hair's brown
    CHECK(std::abs(ccl - cl) < 0.01f); // the cheek above the beard line is untouched
}

// ADR-1927: fantasy skin re-pigments the bake toward fantasy_color and keeps the human detail. A
// green re-pigment turns the face green (green above red and blue) while the lips stay darker
// than the cheek, as on the human bake; fantasy 0 leaves the bake byte for byte unchanged.
TEST_CASE("MIMIC skin: fantasy skin turns the face green and keeps the lip contrast (ADR-1927)") {
    Body human = mimic::generate();
    Body zero = human, orc = human;
    mimic::BakeOptions o;
    o.skin_size = 512;
    REQUIRE(mimic::bake_materials(human, {}, o));
    mimic::SkinLook z;
    z.fantasy = 0.0f;
    z.fantasy_color = {0.9f, 0.1f, 0.1f};
    REQUIRE(mimic::bake_materials(zero, z, o));
    mimic::SkinLook g;
    g.fantasy = 1.0f;
    g.fantasy_color = {0.20f, 0.32f, 0.13f};
    REQUIRE(mimic::bake_materials(orc, g, o));
    REQUIRE(human.textures.size() == zero.textures.size());
    for (std::size_t t = 0; t < human.textures.size(); ++t) CHECK(human.textures[t].rgba == zero.textures[t].rgba);
    const BodyPart* bag = part(human, "mouth_bag");
    REQUIRE(bag);
    std::vector<std::uint8_t> skin(human.positions.size(), 0);
    for (std::uint32_t v : part_vertices(human, human.parts[0])) skin[v] = 1;
    float lip_y = -1e9f;
    for (std::uint32_t v : part_vertices(human, *bag))
        if (skin[v] && std::abs(human.positions[v].x) < 0.004f) lip_y = std::max(lip_y, human.positions[v].y);
    const auto mean = [&](const Body& b, float x0, float x1, float y0, float y1) {
        std::array<float, 3> m{0, 0, 0};
        int n = 0;
        for (std::uint32_t v = 0; v < b.positions.size(); ++v) {
            const math::Vec3 p = b.positions[v];
            if (!skin[v] || std::abs(p.x) < x0 || std::abs(p.x) > x1 || p.y < y0 || p.y > y1 || p.z < 0.06f) continue;
            const auto c = skin_at(b, v);
            for (int k = 0; k < 3; ++k) m[std::size_t(k)] += c[std::size_t(k)];
            ++n;
        }
        for (float& c : m) c /= float(std::max(n, 1));
        return m;
    };
    const auto cheek_h = mean(human, 0.030f, 0.040f, lip_y + 0.035f, lip_y + 0.045f);
    const auto cheek_o = mean(orc, 0.030f, 0.040f, lip_y + 0.035f, lip_y + 0.045f);
    const auto lip_h = mean(human, 0.0f, 0.010f, lip_y - 0.012f, lip_y - 0.004f);
    const auto lip_o = mean(orc, 0.0f, 0.010f, lip_y - 0.012f, lip_y - 0.004f);
    const auto sum = [](const std::array<float, 3>& c) { return c[0] + c[1] + c[2]; };
    MESSAGE("cheek human " << cheek_h[0] << "," << cheek_h[1] << "," << cheek_h[2] << " orc " << cheek_o[0] << "," << cheek_o[1] << ","
                           << cheek_o[2] << "; lip/cheek human " << sum(lip_h) / sum(cheek_h) << " orc " << sum(lip_o) / sum(cheek_o));
    CHECK(cheek_h[0] > cheek_h[1]);
    CHECK(cheek_o[1] > cheek_o[0] + 0.05f);
    CHECK(cheek_o[1] > cheek_o[2] + 0.05f);
    CHECK(sum(lip_o) / sum(cheek_o) < 0.97f);
    CHECK(sum(lip_o) / sum(cheek_o) == doctest::Approx(sum(lip_h) / sum(cheek_h)).epsilon(0.08));
}
