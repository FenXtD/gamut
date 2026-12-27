// MIMIC appearance in the Creator (M8): look / hair lines in .gbody, dressed bodies, preview colours.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <string>

using namespace gamut::anatomy;

namespace {
const BodyPart* part(const Body& b, std::string_view n) {
    for (const BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}
} // namespace

TEST_CASE("MIMIC look: .gbody look and hair lines round-trip next to the design") {
    CHECK(mimic::write_look({}).empty());
    mimic::Look l;
    l.skin.tone = 0.72f;
    l.skin.warmth = 0.31f;
    l.skin.freckles = 0.4f;
    l.skin.stubble = 0.6f;
    l.skin.seed = 77;
    l.skin.iris_color = {0.1f, 0.2f, 0.3f};
    l.skin.hair_color = {0.3f, 0.2f, 0.1f};
    l.flat_color = {0.5f, 0.4f, 0.3f};
    l.texture_size = 1024;
    l.wrinkles = true; // ADR-1383
    l.hair_style = mimic::HairStyle::Bob;
    l.hair_length = 1.3f;
    l.hair_density = 0.8f;
    l.hair_seed = 9;
    mimic::Design d = mimic::random(5, 1.0f);
    const std::string text = mimic::write_text(d) + mimic::write_look(l);
    const auto back = mimic::parse_look(text);
    CHECK(back.any);
    CHECK(back.warnings.empty());
    CHECK(back.look == l);
    // The design parser skips the look lines without complaint.
    const auto design = mimic::parse_text(text);
    CHECK(design.warnings.empty());
    CHECK(design.design == d);
    CHECK_FALSE(mimic::parse_look(mimic::write_text(d)).any);

    const auto bad = mimic::parse_look("look.tone 3\nlook.textures 300\nhair.style mohawk\nlook.iris 1 2\nlook.glow 1\n");
    CHECK(bad.warnings.size() == 5);
    CHECK(bad.look.skin.tone == 1.0f); // clamped
    CHECK(bad.look.texture_size == 0); // rejected
    CHECK(bad.look.hair_style == mimic::HairStyle::None);
    CHECK(bad.warnings[0].find("line 1") != std::string::npos);
}

TEST_CASE("MIMIC look: dressed bodies and preview colours") {
    mimic::Look l;
    l.flat_color = {0.5f, 0.3f, 0.2f};
    l.skin.hair_color = {0.4f, 0.1f, 0.05f};
    l.hair_style = mimic::HairStyle::Crop;
    const Body b = mimic::generate(mimic::Design{}, l);
    REQUIRE(part(b, "skin"));
    REQUIRE(part(b, "hair_scalp"));
    CHECK(part(b, "skin")->base_color[0] == 0.5f);
    CHECK(part(b, "eye_brows")->base_color[0] == doctest::Approx(0.4f));
    CHECK(b.textures.size() == 1); // the strand atlas only
    CHECK(validate(b).empty());

    const auto colors = mimic::preview_colors(b);
    REQUIRE(colors.size() == b.positions.size());
    const BodyPart& skin = *part(b, "skin");
    const std::uint32_t sv = b.indices[skin.first_index];
    CHECK(colors[sv][0] == doctest::Approx(0.5f));
    CHECK(colors[sv][2] == doctest::Approx(0.2f));
    const auto all = mimic::preview_indices(b);
    const auto no_hair = mimic::preview_indices(b, false);
    const BodyPart& cornea = *part(b, "eye_cornea");
    CHECK(all.size() % 3 == 0);
    CHECK(all.size() < b.indices.size());                                     // blended parts left out
    CHECK(all.size() - no_hair.size() == part(b, "hair_scalp")->index_count); // masked hair optional
    CHECK(std::find(all.begin(), all.end(), b.indices[cornea.first_index]) == all.end());

    // Textured: maps bound, preview colours follow the skin map (darker for a deeper tone).
    l.texture_size = 256;
    l.hair_style = mimic::HairStyle::None;
    l.skin.tone = 0.1f;
    const Body light = mimic::generate(mimic::Design{}, l);
    l.skin.tone = 0.9f;
    const Body deep = mimic::generate(mimic::Design{}, l);
    REQUIRE(part(light, "skin")->base_color_texture >= 0);
    const auto lc = mimic::preview_colors(light), dc = mimic::preview_colors(deep);
    double lsum = 0, dsum = 0;
    const BodyPart& ls = *part(light, "skin");
    for (std::uint32_t i = ls.first_index; i < ls.first_index + ls.index_count; i += 30) {
        const std::uint32_t v = light.indices[i];
        lsum += lc[v][0] + lc[v][1] + lc[v][2];
        dsum += dc[v][0] + dc[v][1] + dc[v][2];
    }
    MESSAGE("mean skin preview: light " << lsum << ", deep " << dsum);
    CHECK(dsum < 0.5 * lsum);
    // Without textures the bake is skipped whatever the look says.
    const Body quick = mimic::generate(mimic::Design{}, l, false);
    CHECK(part(quick, "skin")->base_color_texture < 0);
}

TEST_CASE("random_look is reproducible, varied, in range and round-trips (ADR-0632)") {
    mimic::Look keep;
    keep.texture_size = 512;
    CHECK(mimic::random_look(11, keep) == mimic::random_look(11, keep));
    CHECK_FALSE(mimic::random_look(11) == mimic::random_look(12));
    int styles[mimic::kHairStyleCount] = {}, freckled = 0, stubbled = 0, bearded = 0;
    float tone_lo = 1, tone_hi = 0;
    for (std::uint64_t s = 1; s <= 200; ++s) {
        const mimic::Look l = mimic::random_look(s, keep);
        CHECK(l.texture_size == 512);
        CHECK(l.skin.tone >= 0.15f);
        CHECK(l.skin.tone <= 1.0f);
        for (int k = 0; k < 3; ++k) {
            CHECK(l.skin.iris_color[std::size_t(k)] >= 0.0f);
            CHECK(l.skin.iris_color[std::size_t(k)] <= 1.0f);
            CHECK(l.skin.hair_color[std::size_t(k)] >= 0.0f);
            CHECK(l.skin.hair_color[std::size_t(k)] <= 1.0f);
        }
        CHECK(l.flat_color == mimic::skin_base_color(l.skin));
        tone_lo = std::min(tone_lo, l.skin.tone);
        tone_hi = std::max(tone_hi, l.skin.tone);
        ++styles[int(l.hair_style)];
        freckled += l.skin.freckles > 0;
        stubbled += l.skin.stubble > 0;
        bearded += l.beard_style != mimic::BeardStyle::None;
        if (s % 20 == 0) {
            const auto back = mimic::parse_look(mimic::write_look(l));
            CHECK(back.warnings.empty());
            CHECK(back.look == l);
        }
    }
    CHECK(tone_lo < 0.3f);
    CHECK(tone_hi > 0.8f);
    for (int n : styles)
        CHECK(n > 0);
    CHECK(freckled > 0);
    CHECK(stubbled > 30);
    CHECK(stubbled < 110);
    CHECK(bearded > 15);
    CHECK(bearded < 70);
}

TEST_CASE("MIMIC look: double-sided parts are wound to face their normals (hair cards lit from outside)") {
    // Double-sided shaders flip the normal on back faces, so a part wound against its vertex
    // normals is lit from the wrong side (scalp hair cards rendered black, ADR-0633).
    mimic::Look l;
    l.hair_style = mimic::HairStyle::Long;
    const Body b = mimic::generate(mimic::Design{}, l, false);
    REQUIRE(part(b, "hair_scalp"));
    for (const BodyPart& p : b.parts) {
        if (!p.double_sided) continue;
        int agree = 0, total = 0;
        for (std::uint32_t t = 0; t + 2 < p.index_count; t += 3) {
            const std::uint32_t i0 = b.indices[p.first_index + t], i1 = b.indices[p.first_index + t + 1],
                                i2 = b.indices[p.first_index + t + 2];
            const auto g = gamut::math::cross(b.positions[i1] - b.positions[i0], b.positions[i2] - b.positions[i0]);
            agree += gamut::math::dot(g, b.normals[i0] + b.normals[i1] + b.normals[i2]) > 0;
            ++total;
        }
        INFO(p.name);
        CHECK(agree >= total * 97 / 100);
    }
}

TEST_CASE("MIMIC look: the skin occlusion map darkens the lip line and leaves the forehead open (ADR-0635)") {
    Body b = mimic::generate();
    mimic::BakeOptions o;
    o.skin_size = 512;
    REQUIRE(mimic::bake_materials(b, {}, o));
    const BodyPart& sk = b.parts[0];
    REQUIRE(sk.orm_texture >= 0);
    const Texture& t = b.textures[std::size_t(sk.orm_texture)];
    const auto occ = [&](std::uint32_t v) {
        const int x = std::min(int(t.width) - 1, int(b.uvs[v][0] * float(t.width)));
        const int y = std::min(int(t.height) - 1, int(b.uvs[v][1] * float(t.height)));
        return float(t.rgba[(std::size_t(y) * t.width + std::size_t(x)) * 4]) / 255.0f;
    };
    float head_y = 0;
    for (const Joint& j : b.joints)
        if (j.name == "Head") head_y = j.world_position.y;
    std::vector<std::uint8_t> is_skin(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < sk.index_count; ++i)
        is_skin[b.indices[sk.first_index + i]] = 1;
    const BodyPart* bag = part(b, "mouth_bag");
    REQUIRE(bag);
    double rim = 0, forehead = 0;
    int nr = 0, nf = 0;
    std::vector<std::uint8_t> seen(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < bag->index_count; ++i)
        if (const std::uint32_t v = b.indices[bag->first_index + i]; is_skin[v] && !seen[v])
            seen[v] = 1, rim += occ(v), ++nr;
    for (std::uint32_t v = 0; v < b.positions.size(); ++v) {
        const auto p = b.positions[v];
        if (is_skin[v] && std::abs(p.x) < 0.02f && p.y > head_y + 0.07f && p.y < head_y + 0.09f && p.z > 0.07f)
            forehead += occ(v), ++nf;
    }
    REQUIRE(nr > 8);
    REQUIRE(nf > 8);
    rim /= nr;
    forehead /= nf;
    MESSAGE("occlusion: lip line " << rim << ", forehead " << forehead);
    CHECK(forehead > 0.8);
    CHECK(rim < forehead - 0.25);
}

// ADR-1383: "look.wrinkles 1" bakes the expression wrinkle maps with the textures.
TEST_CASE("MIMIC look: look.wrinkles bakes the wrinkle maps with the textures (ADR-1383)") {
    mimic::Look l;
    l.texture_size = 256;
    CHECK_FALSE(mimic::generate(mimic::Design{}, l, true).wrinkles.ok());
    l.wrinkles = true;
    CHECK(mimic::write_look(l).find("look.wrinkles 1") != std::string::npos);
    const Body b = mimic::generate(mimic::Design{}, l, true);
    CHECK(b.wrinkles.ok());
    l.texture_size = 0; // no textures, no wrinkle maps
    CHECK_FALSE(mimic::generate(mimic::Design{}, l, true).wrinkles.ok());
}
