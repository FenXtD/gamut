// MIMIC animated wrinkle maps (ADR-0696): WM1..WM3 normal maps, CM1..CM3 colour maps, region masks.
#include "gamut/anatomy/mimic.hpp"
#include "../timing_budget.hpp"
#include <doctest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
const Body& wrinkled() {
    static const Body body = [] {
        Body b = mimic::generate({});
        mimic::BakeOptions o;
        o.skin_size = 512;
        o.wrinkles = true;
        REQUIRE(mimic::bake_materials(b, {}, o));
        return b;
    }();
    return body;
}

std::size_t region(std::string_view name) {
    const auto regs = mimic::wrinkle_regions();
    for (std::size_t r = 0; r < regs.size(); ++r)
        if (regs[r].name == name) return r;
    FAIL("no region ", std::string(name));
    return 0;
}

// Mask-weighted centroid (and weight) of the skin vertices, sampling the mask at their UVs.
struct Spread {
    math::Vec3 centroid{};
    float weight{0};
};
Spread spread(const Body& b, std::size_t r) {
    const mimic::WrinkleRegionInfo& R = mimic::wrinkle_regions()[r];
    const Texture& t = b.textures[std::size_t(b.wrinkles.mask[std::size_t(R.mask_texture)])];
    const BodyPart& skin = b.parts[0];
    std::vector<std::uint8_t> seen(b.positions.size(), 0);
    Spread s;
    for (std::uint32_t i = 0; i < skin.index_count; ++i) {
        const std::uint32_t v = b.indices[skin.first_index + i];
        if (seen[v]) continue;
        seen[v] = 1;
        const auto x = std::min(t.width - 1, std::uint32_t(std::max(0.0f, b.uvs[v][0]) * float(t.width)));
        const auto y = std::min(t.height - 1, std::uint32_t(std::max(0.0f, b.uvs[v][1]) * float(t.height)));
        const float m = float(t.rgba[(std::size_t(y) * t.width + x) * 4 + std::size_t(R.mask_channel)]) / 255.0f;
        s.centroid = s.centroid + b.positions[v] * m;
        s.weight += m;
    }
    if (s.weight > 0) s.centroid = s.centroid / s.weight;
    return s;
}
} // namespace

TEST_CASE("MIMIC wrinkles: sixteen regions over three maps, four masks, unique packing") {
    const auto regs = mimic::wrinkle_regions();
    REQUIRE(regs.size() == mimic::kWrinkleRegions);
    std::array<int, 16> used{};
    for (const mimic::WrinkleRegionInfo& r : regs) {
        CHECK(r.map >= 0);
        CHECK(r.map < 3);
        REQUIRE(r.mask_texture >= 0);
        REQUIRE(std::size_t(r.mask_texture) < kWrinkleMaskTextures);
        REQUIRE(r.mask_channel >= 0);
        REQUIRE(r.mask_channel < 4);
        ++used[std::size_t(r.mask_texture * 4 + r.mask_channel)];
        // Every driver names a real expression.
        for (const mimic::WrinkleDriver& d : r.drivers) {
            if (d.expression.empty()) continue;
            const auto names = expression_names();
            CHECK(std::find(names.begin(), names.end(), d.expression) != names.end());
        }
    }
    for (const int u : used) CHECK(u == 1);
}

TEST_CASE("MIMIC wrinkles: expression weights drive the matching regions only") {
    const auto names = expression_names();
    std::vector<float> w(names.size(), 0.0f);
    for (const float x : mimic::wrinkle_weights(w)) CHECK(x == 0.0f);
    const auto set = [&](std::string_view n, float x) {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == n) w[i] = x;
    };
    set("browInnerUp", 1.0f);
    auto rw = mimic::wrinkle_weights(w);
    CHECK(rw[region("brow_raise_inner")] == doctest::Approx(1.0f));
    CHECK(rw[region("brow_lower_L")] == 0.0f);
    CHECK(rw[region("smile_L")] == 0.0f);
    set("browInnerUp", 0.0f);
    set("mouthSmileLeft", 1.0f);
    rw = mimic::wrinkle_weights(w);
    CHECK(rw[region("smile_L")] == doctest::Approx(1.0f));
    CHECK(rw[region("smile_R")] == 0.0f);
    CHECK(rw[region("crows_feet_L")] > 0.0f);
    // Clamped to 1 however many drivers add up.
    set("cheekSquintLeft", 1.0f);
    set("mouthDimpleLeft", 1.0f);
    CHECK(mimic::wrinkle_weights(w)[region("smile_L")] == doctest::Approx(1.0f));
    // A short span (fewer weights than expressions) reads the missing ones as 0.
    CHECK(mimic::wrinkle_weights(std::span<const float>(w.data(), 1))[region("smile_L")] == 0.0f);
}

TEST_CASE("MIMIC wrinkles: baked maps sit beside the skin maps and rebaking replaces them") {
    Body b = mimic::generate({});
    CHECK_FALSE(mimic::bake_wrinkles(b)); // no skin maps yet
    mimic::BakeOptions o;
    o.skin_size = 256;
    REQUIRE(mimic::bake_materials(b, {}, o));
    CHECK_FALSE(b.wrinkles.ok());
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(mimic::bake_wrinkles(b));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("bake_wrinkles at 256 px: ", ms, " ms");
    GAMUT_CHECK_BUDGET(ms, 20000.0);
    REQUIRE(b.wrinkles.ok());
    const std::size_t count = b.textures.size();
    const Texture& n = b.textures[std::size_t(b.parts[0].normal_texture)];
    for (std::size_t k = 0; k < 3; ++k) {
        const Texture& wn = b.textures[std::size_t(b.wrinkles.normal[k])];
        const Texture& wc = b.textures[std::size_t(b.wrinkles.color[k])];
        CHECK(wn.name == "SkinNormalWM" + std::to_string(k + 1));
        CHECK(wc.name == "SkinColorCM" + std::to_string(k + 1));
        CHECK(wn.width == n.width);
        CHECK(wn.rgba.size() == n.rgba.size());
        CHECK(wn.rgba != n.rgba); // the grooves change the map
    }
    for (const int m : b.wrinkles.mask) CHECK(b.textures[std::size_t(m)].name.starts_with("WrinkleMask"));
    // Baking again reuses the slots, deterministically.
    const std::vector<std::uint8_t> wm1 = b.textures[std::size_t(b.wrinkles.normal[0])].rgba;
    REQUIRE(mimic::bake_wrinkles(b));
    CHECK(b.textures.size() == count);
    CHECK(b.textures[std::size_t(b.wrinkles.normal[0])].rgba == wm1);
    // A different seed moves the lines but not the masks.
    const std::vector<std::uint8_t> mask0 = b.textures[std::size_t(b.wrinkles.mask[0])].rgba;
    REQUIRE(mimic::bake_wrinkles(b, {.depth = 1.0f, .seed = 9}));
    CHECK(b.textures[std::size_t(b.wrinkles.normal[0])].rgba != wm1);
    CHECK(b.textures[std::size_t(b.wrinkles.mask[0])].rgba == mask0);
    // bake_materials starts over without them.
    REQUIRE(mimic::bake_materials(b, {}, o));
    CHECK_FALSE(b.wrinkles.ok());
}

TEST_CASE("MIMIC wrinkles: each region's mask lies in its part of the face, mirrored left and right") {
    const Body& b = wrinkled();
    REQUIRE(b.wrinkles.ok());
    std::array<Spread, mimic::kWrinkleRegions> s;
    for (std::size_t r = 0; r < s.size(); ++r) {
        s[r] = spread(b, r);
        INFO(std::string(mimic::wrinkle_regions()[r].name));
        CHECK(s[r].weight > 3.0f); // every region covers some skin
    }
    const auto at = [&](std::string_view n) { return s[region(n)]; };
    const float mm = std::abs(at("lids_closed_L").centroid.x - at("lids_closed_R").centroid.x) / 63.0f;
    // Top to bottom: forehead, lids, nose, smile, chin, under the jaw.
    CHECK(at("brow_raise_inner").centroid.y > at("brow_lower_L").centroid.y);
    CHECK(at("brow_lower_L").centroid.y > at("nose_wrinkle_L").centroid.y);
    CHECK(at("lids_closed_L").centroid.y > at("smile_L").centroid.y);
    CHECK(at("lips_purse").centroid.y > at("chin").centroid.y);
    CHECK(at("chin").centroid.y > at("jaw_open").centroid.y);
    CHECK(std::abs(at("brow_raise_inner").centroid.x) < 6 * mm); // central
    CHECK(std::abs(at("lips_purse").centroid.x) < 4 * mm);
    // Left (+x) and right regions mirror each other.
    for (const auto& [l, r] : {std::pair{"brow_raise_outer_L", "brow_raise_outer_R"}, std::pair{"lids_closed_L", "lids_closed_R"},
                               std::pair{"brow_lower_L", "brow_lower_R"}, std::pair{"nose_wrinkle_L", "nose_wrinkle_R"},
                               std::pair{"crows_feet_L", "crows_feet_R"}, std::pair{"smile_L", "smile_R"}}) {
        INFO(l);
        const Spread a = at(l), c = at(r);
        CHECK(a.centroid.x > 2 * mm);
        CHECK(c.centroid.x < -2 * mm);
        CHECK(std::abs(a.centroid.x + c.centroid.x) < 3 * mm);
        CHECK(std::abs(a.centroid.y - c.centroid.y) < 3 * mm);
        CHECK(std::abs(a.weight - c.weight) < 0.2f * std::max(a.weight, c.weight));
    }
    // Crow's feet sit outside the lids.
    CHECK(std::abs(at("crows_feet_L").centroid.x) > std::abs(at("lids_closed_L").centroid.x));
}

TEST_CASE("MIMIC wrinkles: composing blends the maps in by region weight") {
    const Body& b = wrinkled();
    const Texture& base_n = b.textures[std::size_t(b.parts[0].normal_texture)];
    const Texture& base_c = b.textures[std::size_t(b.parts[0].base_color_texture)];
    std::array<float, mimic::kWrinkleRegions> w{};
    Texture n, c;
    REQUIRE(mimic::compose_wrinkles(b, w, n, &c));
    CHECK(n.rgba == base_n.rgba); // no expression, no wrinkles
    CHECK(c.rgba == base_c.rgba);
    w[region("brow_raise_inner")] = 1.0f;
    REQUIRE(mimic::compose_wrinkles(b, w, n, &c));
    CHECK(n.rgba != base_n.rgba);
    CHECK(c.rgba != base_c.rgba);
    // Only texels under the region's mask change.
    const mimic::WrinkleRegionInfo& R = mimic::wrinkle_regions()[region("brow_raise_inner")];
    const Texture& mask = b.textures[std::size_t(b.wrinkles.mask[std::size_t(R.mask_texture)])];
    std::size_t changed = 0, stray = 0;
    for (std::size_t i = 0; i < std::size_t(n.width) * n.height; ++i) {
        const bool diff = n.rgba[i * 4] != base_n.rgba[i * 4] || n.rgba[i * 4 + 1] != base_n.rgba[i * 4 + 1];
        changed += diff;
        stray += diff && mask.rgba[i * 4 + std::size_t(R.mask_channel)] == 0;
    }
    CHECK(changed > 100);
    CHECK(stray == 0);
    // At full weight inside the mask the result is the wrinkle map itself.
    const Texture& wm1 = b.textures[std::size_t(b.wrinkles.normal[0])];
    std::size_t full = 0, equal = 0;
    for (std::size_t i = 0; i < std::size_t(n.width) * n.height; ++i)
        if (mask.rgba[i * 4 + std::size_t(R.mask_channel)] == 255) {
            ++full;
            equal += std::abs(int(n.rgba[i * 4]) - int(wm1.rgba[i * 4])) <= 2;
        }
    CHECK(full > 0);
    CHECK(equal * 100 >= full * 95);
    // Deterministic, and a body without wrinkles refuses.
    Texture n2;
    REQUIRE(mimic::compose_wrinkles(b, w, n2));
    CHECK(n2.rgba == n.rgba);
    Body plain = mimic::generate({});
    CHECK_FALSE(mimic::compose_wrinkles(plain, w, n2));
}

TEST_CASE("MIMIC wrinkles: glTF export lists the maps and regions on the skin material") {
    const Body& b = wrinkled();
    const std::vector<std::uint8_t> glb = write_glb(b, "w");
    const std::string s(glb.begin(), glb.end());
    CHECK(s.find("\"gamut_wrinkles\"") != std::string::npos);
    CHECK(s.find("\"crows_feet_L\"") != std::string::npos);
    CHECK(s.find("SkinNormalWM3") != std::string::npos);
    CHECK(s.find("WrinkleMask3") != std::string::npos);
}
