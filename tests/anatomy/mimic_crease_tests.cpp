// MIMIC skin creases, veins and moles (ADR-0697): body detail in the skin bake, gated by skin weights.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
struct Baked {
    Body body;
    const Texture& color() const { return body.textures[body.parts[0].base_color_texture]; }
    const Texture& normal() const { return body.textures[body.parts[0].normal_texture]; }
};

Baked bake(float creases, float moles) {
    Baked out{mimic::generate({})};
    mimic::SkinLook look;
    look.creases = creases;
    look.moles = moles;
    mimic::BakeOptions o;
    o.skin_size = 1024;
    REQUIRE(mimic::bake_materials(out.body, look, o));
    return out;
}

const Baked& plain() {
    static const Baked b = bake(0.0f, 0.0f);
    return b;
}
const Baked& detailed() {
    static const Baked b = bake(1.0f, 1.0f);
    return b;
}

// Skin vertices mostly weighted to joints whose names start with one of `prefixes` and end in `suffix`.
std::vector<std::size_t> verts(const Body& b, std::vector<std::string_view> prefixes, std::string_view suffix) {
    std::vector<bool> pick(b.joints.size(), false);
    for (std::size_t j = 0; j < b.joints.size(); ++j) {
        const std::string& n = b.joints[j].name;
        for (std::string_view p : prefixes)
            if (n.starts_with(p) && n.ends_with(suffix)) pick[j] = true;
    }
    std::vector<std::size_t> out;
    const auto& skin = b.parts[0];
    for (std::uint32_t i = 0; i < skin.index_count; ++i) {
        const std::size_t v = b.indices[skin.first_index + i];
        float w = 0;
        for (std::size_t q = 0; q < 4; ++q)
            if (pick[b.skin_joints[v][q]]) w += b.skin_weights[v][q];
        if (w > 0.9f) out.push_back(v);
    }
    return out;
}

// Mean absolute per-channel difference of two textures over a 5x5 texel patch at each vertex UV.
float diff(const Texture& a, const Texture& c, const Body& b, const std::vector<std::size_t>& vs) {
    double sum = 0;
    std::size_t n = 0;
    const int S = int(a.width);
    for (std::size_t v : vs) {
        const int x = int(b.uvs[v][0] * float(S)), y = int(b.uvs[v][1] * float(S));
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                const int xx = std::clamp(x + dx, 0, S - 1), yy = std::clamp(y + dy, 0, S - 1);
                const std::size_t i = (std::size_t(yy) * std::size_t(S) + std::size_t(xx)) * 4;
                for (int ch = 0; ch < 3; ++ch) sum += std::abs(int(a.rgba[i + ch]) - int(c.rgba[i + ch]));
                n += 3;
            }
    }
    return n ? float(sum / double(n)) : 0.0f;
}
} // namespace

TEST_CASE("MIMIC creases: the hands get relief; the torso does not") {
    const Baked& a = plain();
    Baked c = bake(1.0f, 0.0f); // creases only, no moles
    const Body& b = c.body;
    const auto hand = verts(b, {"Hand", "Index", "Middle", "Ring", "Pinky", "Thumb"}, ".L");
    const auto torso = verts(b, {"Chest", "Spine"}, "");
    REQUIRE(hand.size() > 100);
    REQUIRE(torso.size() > 100);
    const float dh = diff(a.normal(), c.normal(), b, hand), dt = diff(a.normal(), c.normal(), b, torso);
    MESSAGE("normal diff hand ", dh, " torso ", dt);
    CHECK(dh > 0.1f);
    CHECK(dt < 0.05f); // no creases on the chest or back
}

TEST_CASE("MIMIC creases: left and right hands match; strength scales the relief") {
    const Baked& a = plain();
    const Baked& c = detailed();
    const Body& b = c.body;
    const auto L = verts(b, {"Hand", "Index", "Middle", "Ring", "Pinky", "Thumb"}, ".L");
    const auto R = verts(b, {"Hand", "Index", "Middle", "Ring", "Pinky", "Thumb"}, ".R");
    const float dl = diff(a.normal(), c.normal(), b, L), dr = diff(a.normal(), c.normal(), b, R);
    CHECK(dr == doctest::Approx(dl).epsilon(0.35));
    Baked deep = bake(2.0f, 0.0f);
    CHECK(diff(a.normal(), deep.normal(), b, L) > 1.3f * dl);
}

TEST_CASE("MIMIC creases: moles appear on the torso and the bake is deterministic") {
    const Baked& a = plain();
    Baked m = bake(0.0f, 3.0f);
    const Body& b = m.body;
    const auto torso = verts(b, {"Chest", "Spine", "Hips"}, "");
    // Count clearly darker texels (moles) across the whole skin map.
    std::size_t dark = 0;
    const Texture &c0 = a.color(), &c1 = m.color();
    for (std::size_t i = 0; i < c0.rgba.size(); i += 4)
        if (int(c0.rgba[i]) - int(c1.rgba[i]) > 8) ++dark;
    MESSAGE("mole texels ", dark);
    CHECK(dark > 20);
    CHECK(dark < c0.rgba.size() / 4 / 200); // sparse: well under half a percent of the map
    CHECK(diff(a.color(), m.color(), b, torso) > 0.0f);
    Baked again = bake(0.0f, 3.0f);
    const bool same = again.color().rgba == m.color().rgba && again.normal().rgba == m.normal().rgba;
    CHECK(same);
}
