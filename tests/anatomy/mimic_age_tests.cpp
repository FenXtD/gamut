// MIMIC skin age (ADR-0720): permanent lines, deeper creases, age spots and a sallower colour.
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
Baked bake(float age, bool set) {
    Baked out{mimic::generate({})};
    mimic::SkinLook look;
    if (set) look.age = age;
    mimic::BakeOptions o;
    o.skin_size = 1024;
    REQUIRE(mimic::bake_materials(out.body, look, o));
    return out;
}
std::vector<std::size_t> verts(const Body& b, std::vector<std::string_view> names) {
    std::vector<bool> pick(b.joints.size(), false);
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        for (std::string_view n : names)
            if (b.joints[j].name == n) pick[j] = true;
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
float diff(const Texture& a, const Texture& c, const Body& b, const std::vector<std::size_t>& vs) {
    double sum = 0;
    std::size_t n = 0;
    const int S = int(a.width);
    for (std::size_t v : vs) {
        const int x = std::clamp(int(b.uvs[v][0] * float(S)), 0, S - 1), y = std::clamp(int(b.uvs[v][1] * float(S)), 0, S - 1);
        const std::size_t i = (std::size_t(y) * std::size_t(S) + std::size_t(x)) * 4;
        for (int ch = 0; ch < 3; ++ch) sum += std::abs(int(a.rgba[i + ch]) - int(c.rgba[i + ch]));
        n += 3;
    }
    return n ? float(sum / double(n)) : 0.0f;
}
} // namespace

TEST_CASE("MIMIC age: age 0 is the default bake; age 1 lines the face more than the torso (ADR-0720)") {
    const Baked young = bake(0.0f, false);
    const Baked zero = bake(0.0f, true);
    CHECK(young.normal().rgba == zero.normal().rgba);
    CHECK(young.color().rgba == zero.color().rgba);
    const Baked old = bake(1.0f, true);
    const Body& b = old.body;
    const auto head = verts(b, {"Head"});
    const auto torso = verts(b, {"Chest", "Spine"});
    REQUIRE(head.size() > 100);
    REQUIRE(torso.size() > 100);
    const float dh = diff(young.normal(), old.normal(), b, head), dt = diff(young.normal(), old.normal(), b, torso);
    MESSAGE("normal diff head ", dh, " torso ", dt);
    CHECK(dh > 0.5f);
    CHECK(dh > 2.0f * dt); // the permanent lines are on the face
    CHECK(diff(young.color(), old.color(), b, head) > 1.0f); // sallower, spots
    // No wrinkle maps are left behind unless asked for.
    CHECK(b.wrinkles.normal[0] < 0);
}

TEST_CASE("MIMIC age: look.age round-trips through the look text") {
    mimic::Look l;
    l.skin.age = 0.6f;
    const std::string text = mimic::write_look(l);
    CHECK(text.find("look.age") != std::string::npos);
    const mimic::LookResult r = mimic::parse_look(text);
    CHECK(r.warnings.empty());
    CHECK(r.look.skin.age == doctest::Approx(0.6f));
    CHECK(mimic::write_look(mimic::Look{}).find("look.age") == std::string::npos);
}

TEST_CASE("MIMIC skin sheen: look.sheen lowers face roughness, not the torso's, and round-trips (ADR-0778)") {
    const auto rough_mean = [](const Body& b, const std::vector<std::size_t>& vs) {
        const Texture& t = b.textures[b.parts[0].orm_texture];
        const int S = int(t.width);
        double sum = 0;
        for (std::size_t v : vs) {
            const int x = std::clamp(int(b.uvs[v][0] * float(S)), 0, S - 1), y = std::clamp(int(b.uvs[v][1] * float(S)), 0, S - 1);
            sum += t.rgba[(std::size_t(y) * std::size_t(S) + std::size_t(x)) * 4 + 1];
        }
        return vs.empty() ? 0.0 : sum / double(vs.size());
    };
    Baked dry{mimic::generate({})}, oily{mimic::generate({})};
    mimic::BakeOptions o;
    o.skin_size = 1024;
    mimic::SkinLook look;
    REQUIRE(mimic::bake_materials(dry.body, look, o));
    look.sheen = 1.0f;
    REQUIRE(mimic::bake_materials(oily.body, look, o));
    const auto head = verts(dry.body, {"Head"});
    const auto torso = verts(dry.body, {"Chest", "Spine"});
    const double dh = rough_mean(dry.body, head) - rough_mean(oily.body, head);
    const double dt = rough_mean(dry.body, torso) - rough_mean(oily.body, torso);
    MESSAGE("roughness drop head ", dh, " torso ", dt);
    CHECK(dh > 2.0);
    CHECK(std::abs(dt) < 0.5);
    CHECK(dry.color().rgba == oily.color().rgba); // roughness only
    mimic::Look l;
    l.skin.sheen = 0.6f;
    const mimic::LookResult r = mimic::parse_look(mimic::write_look(l));
    CHECK(r.warnings.empty());
    CHECK(r.look.skin.sheen == doctest::Approx(0.6f));
}

TEST_CASE("MIMIC iris size: look.iris_size paints a wider iris over the sclera and round-trips (ADR-0781)") {
    const auto dark_texels = [](float s) {
        Body b = mimic::generate({});
        mimic::SkinLook look;
        look.iris_size = s;
        mimic::BakeOptions o;
        o.skin_size = 256;
        REQUIRE(mimic::bake_materials(b, look, o));
        for (const Texture& t : b.textures)
            if (t.name == "EyeColor") {
                std::size_t n = 0;
                for (std::size_t i = 0; i < t.rgba.size(); i += 4)
                    if (t.rgba[i] + t.rgba[i + 1] + t.rgba[i + 2] < 300) ++n;
                return n;
            }
        return std::size_t(0);
    };
    const std::size_t base = dark_texels(0), wide = dark_texels(1);
    MESSAGE("iris texels " << base << " -> " << wide);
    REQUIRE(base > 0);
    CHECK(double(wide) > double(base) * 1.3); // about 1.2^2 = 1.44x the area
    mimic::Look l;
    l.skin.iris_size = 0.5f;
    const mimic::LookResult r = mimic::parse_look(mimic::write_look(l));
    CHECK(r.warnings.empty());
    CHECK(r.look.skin.iris_size == doctest::Approx(0.5f));
}
