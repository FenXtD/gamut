// SPDX-License-Identifier: Apache-2.0
// Post-process volumes (ADR-0418): fade by distance, weight, priority and per-group overrides.
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/post_volume_outline.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;
using namespace gamut::gameplay;
using scene::Scene;
using scene::Transform;

namespace {
scene::Entity volume(Scene& s, math::Vec3 at, PostProcessVolumeComponent v) {
    const scene::Entity e = s.create("Volume");
    s.world().get<Transform>(e)->position = at;
    s.world().add<PostProcessVolumeComponent>(e, v);
    s.update_transforms();
    return e;
}
} // namespace

TEST_CASE("post-process volume: factor is full inside, fades over blend_distance, scales with weight") {
    PostProcessVolumeComponent v;
    v.size = {4, 4, 4};
    v.blend_distance = 2;
    const math::Mat4 m = math::Mat4::translation({10, 0, 0});
    CHECK(post_volume_factor(v, m, {10, 0, 0}) == doctest::Approx(1));
    CHECK(post_volume_factor(v, m, {11.9f, 1.9f, 0}) == doctest::Approx(1));
    CHECK(post_volume_factor(v, m, {13, 0, 0}) == doctest::Approx(0.5f)); // 1 m outside the face at x = 12
    CHECK(post_volume_factor(v, m, {14.5f, 0, 0}) == 0.0f);
    v.weight = 0.5f;
    CHECK(post_volume_factor(v, m, {10, 0, 0}) == doctest::Approx(0.5f));
    v.global = true;
    CHECK(post_volume_factor(v, m, {1000, 0, 0}) == doctest::Approx(0.5f));
    v.enabled = false;
    CHECK(post_volume_factor(v, m, {10, 0, 0}) == 0.0f);
    // the entity's scale and rotation shape the box; distances stay in metres
    PostProcessVolumeComponent u;
    u.size = {1, 1, 1};
    u.blend_distance = 4;
    const math::Mat4 scaled = math::Mat4::trs({0, 0, 0}, math::Quat::euler(0, math::radians(90.0f), 0), {10, 1, 1});
    CHECK(post_volume_factor(u, scaled, {0, 0, 4.9f}) == doctest::Approx(1)); // local x is world z
    CHECK(post_volume_factor(u, scaled, {0, 0, 7}) == doctest::Approx(0.5f));
}

TEST_CASE("post-process volume: a sphere is full inside its radius and fades outside it (ADR-1053)") {
    PostProcessVolumeComponent v;
    v.shape = PostVolumeShape::Sphere;
    v.radius = 3;
    v.blend_distance = 2;
    const math::Mat4 m = math::Mat4::translation({0, 5, 0});
    CHECK(post_volume_factor(v, m, {0, 5, 0}) == doctest::Approx(1));
    CHECK(post_volume_factor(v, m, {2, 7, 0}) == doctest::Approx(1)); // |(2,2,0)| < 3: inside
    CHECK(post_volume_factor(v, m, {4, 5, 0}) == doctest::Approx(0.5f)); // 1 m outside
    CHECK(post_volume_factor(v, m, {2.9f, 7.9f, 0}) < 1.0f);           // inside the bounding box, outside the sphere
    CHECK(post_volume_factor(v, m, {0, 5, 6}) == 0.0f);
    // A uniformly scaled entity scales the radius; distances stay in metres.
    const math::Mat4 big = math::Mat4::trs({0, 0, 0}, {}, {2, 2, 2});
    CHECK(post_volume_factor(v, big, {5.9f, 0, 0}) == doctest::Approx(1));
    CHECK(post_volume_factor(v, big, {7, 0, 0}) == doctest::Approx(0.5f));
    v.radius = 0; // a point: only the fade remains
    CHECK(post_volume_factor(v, m, {1, 5, 0}) == doctest::Approx(0.5f));

    // shape and radius save and load.
    register_components();
    const scene::ComponentSerializer* ser = scene::SerializerRegistry::instance().by_name("PostProcessVolume");
    REQUIRE(ser);
    PostProcessVolumeComponent saved;
    saved.shape = PostVolumeShape::Sphere;
    saved.radius = 7.5f;
    const json::Value doc = ser->save(&saved);
    CHECK(doc["shape"].as_string_or("") == "sphere");
    PostProcessVolumeComponent back;
    REQUIRE(ser->load(&back, doc).ok());
    CHECK(back.shape == PostVolumeShape::Sphere);
    CHECK(back.radius == doctest::Approx(7.5f));
}

TEST_CASE("post-process volume: overrides blend into the environment by group and priority") {
    Scene s;
    EnvironmentComponent base;
    base.saturation = 1.0f;
    base.vignette = 0.2f;
    base.exposure_compensation = 0.0f;
    base.fog_density = 0.01f;

    CHECK(blend_post_volumes(s, base, {0, 0, 0}).saturation == base.saturation);

    PostProcessVolumeComponent cave;
    cave.size = {10, 10, 10};
    cave.blend_distance = 4;
    cave.override_exposure = true;
    cave.exposure_compensation = 2.0f;
    cave.override_color = true;
    cave.saturation = 0.5f;
    cave.contrast = 1.0f; // the group's other values apply too
    cave.override_fog = true;
    cave.fog_density = 0.05f;
    cave.vignette = 0.9f; // not overridden: ignored
    (void)volume(s, {0, 0, 0}, cave);

    const EnvironmentComponent inside = blend_post_volumes(s, base, {0, 0, 0});
    CHECK(inside.exposure_compensation == doctest::Approx(2.0f));
    CHECK(inside.saturation == doctest::Approx(0.5f));
    CHECK(inside.fog_density == doctest::Approx(0.05f));
    CHECK(inside.vignette == doctest::Approx(0.2f));
    CHECK(inside.bloom_intensity == base.bloom_intensity);

    const EnvironmentComponent edge = blend_post_volumes(s, base, {7, 0, 0}); // 2 of 4 m into the fade
    CHECK(edge.exposure_compensation == doctest::Approx(1.0f));
    CHECK(edge.saturation == doctest::Approx(0.75f));
    const EnvironmentComponent outside = blend_post_volumes(s, base, {20, 0, 0});
    CHECK(outside.exposure_compensation == doctest::Approx(0.0f));

    // a higher-priority global volume applies on top, whatever the order in the scene
    PostProcessVolumeComponent mood;
    mood.global = true;
    mood.priority = 5;
    mood.override_color = true;
    mood.saturation = 0.0f;
    mood.weight = 0.5f;
    const scene::Entity g = volume(s, {0, 0, 0}, mood);
    PostProcessVolumeComponent low;
    low.global = true;
    low.priority = -1;
    low.override_color = true;
    low.saturation = 2.0f;
    (void)volume(s, {0, 0, 0}, low);
    // low (2.0) -> cave (0.5) -> mood at half weight towards 0
    CHECK(blend_post_volumes(s, base, {0, 0, 0}).saturation == doctest::Approx(0.25f));
    CHECK(blend_post_volumes(s, base, {50, 0, 0}).saturation == doctest::Approx(1.0f)); // low (2.0) -> mood (half to 0)
    s.world().get<PostProcessVolumeComponent>(g)->enabled = false;
    CHECK(blend_post_volumes(s, base, {50, 0, 0}).saturation == doctest::Approx(2.0f));
}

TEST_CASE("post-process volume: reflected for the inspector and scene files") {
    register_components();
    const scene::ComponentSerializer* pv = scene::SerializerRegistry::instance().by_name("PostProcessVolume");
    REQUIRE(pv);
}

TEST_CASE("post-process volumes: Studio outlines a sphere as three circles on its surface (ADR-1063)") {
    PostProcessVolumeComponent v;
    v.shape = PostVolumeShape::Sphere;
    v.radius = 2.0f;
    const math::Mat4 world = math::Mat4::translation({5, 1, -3}) * math::Mat4::scale({1, 1.5f, 1});
    std::vector<std::pair<math::Vec3, math::Vec3>> lines;
    REQUIRE(post_volume_outline(v, world, lines, 32) == 96);
    // every point is on the scaled sphere's surface: the volume's factor is full there and zero just outside
    v.blend_distance = 0.0f;
    for (const auto& [a, b] : lines) {
        CHECK(post_volume_factor(v, world, a) == doctest::Approx(1.0f));
        const math::Vec3 out = math::Vec3{5, 1, -3} + (a - math::Vec3{5, 1, -3}) * 1.05f;
        CHECK(post_volume_factor(v, world, out) == doctest::Approx(0.0f));
    }
    // the circles close and reach the scaled extent on y
    float top = -1e9f;
    for (const auto& [a, b] : lines) top = std::max(top, a.y);
    CHECK(top == doctest::Approx(1.0f + 3.0f).epsilon(0.01));
    CHECK(lines.front().first.x == doctest::Approx(lines[31].second.x));

    // boxes keep their 12 edges, global volumes have no outline, and segments are clamped
    PostProcessVolumeComponent box;
    box.size = {2, 4, 6};
    lines.clear();
    CHECK(post_volume_outline(box, math::Mat4::identity(), lines) == 12);
    float zmax = 0.0f;
    for (const auto& [a, b] : lines) zmax = std::max({zmax, a.z, b.z});
    CHECK(zmax == doctest::Approx(3.0f));
    box.global = true;
    CHECK(post_volume_outline(box, math::Mat4::identity(), lines) == 0);
    lines.clear();
    CHECK(post_volume_outline(v, world, lines, 2) == 24);
}

TEST_CASE("post-process volume: sky, shadows, volumetric fog, clouds and weather overrides (ADR-1364)") {
    Scene s;
    EnvironmentComponent base;
    base.precipitation = EnvironmentComponent::Precipitation::Rain;
    base.precipitation_intensity = 1.0f;
    base.wetness = 1.0f;
    PostProcessVolumeComponent v;
    v.size = {4, 4, 4};
    v.blend_distance = 2;
    v.override_sky = true;
    v.sky_zenith = {0, 0, 0, 1};
    v.ambient_intensity = 0.1f;
    v.override_shadows = true;
    v.shadow_distance = 10;
    v.contact_shadow_length = 0.5f;
    v.override_volumetric_fog = true;
    v.volumetric_density = 0.2f;
    v.override_clouds = true;
    v.cloud_coverage = 1.0f;
    v.override_weather = true; // a roofed area: precipitation None stops the rain
    v.wetness = 0.0f;
    (void)volume(s, {0, 0, 0}, v);

    const EnvironmentComponent in = blend_post_volumes(s, base, {0, 0, 0});
    CHECK(in.sky_zenith.b == doctest::Approx(0));
    CHECK(in.ambient_intensity == doctest::Approx(0.1f));
    CHECK(in.shadow_distance == doctest::Approx(10));
    CHECK(in.contact_shadow_length == doctest::Approx(0.5f));
    CHECK(in.volumetric_fog);
    CHECK(in.volumetric_density == doctest::Approx(0.2f));
    CHECK(in.clouds);
    CHECK(in.cloud_coverage == doctest::Approx(1));
    CHECK(in.precipitation_intensity == doctest::Approx(0));
    CHECK(in.wetness == doctest::Approx(0));

    // Halfway through the fade, fog and clouds the Environment lacks are half there (from nothing).
    const EnvironmentComponent half = blend_post_volumes(s, base, {3, 0, 0});
    CHECK(half.volumetric_fog);
    CHECK(half.volumetric_density == doctest::Approx(0.1f));
    CHECK(half.cloud_coverage == doctest::Approx(0.5f));
    CHECK(half.precipitation_intensity == doctest::Approx(0.5f));
    CHECK(half.shadow_distance == doctest::Approx(25));

    // Outside, nothing changes.
    const EnvironmentComponent out = blend_post_volumes(s, base, {10, 0, 0});
    CHECK_FALSE(out.volumetric_fog);
    CHECK_FALSE(out.clouds);
    CHECK(out.precipitation_intensity == doctest::Approx(1));
}

TEST_CASE("post-process volume: turning fog off, starting snow, and saving the new groups (ADR-1364)") {
    Scene s;
    EnvironmentComponent base;
    base.volumetric_fog = true;
    base.volumetric_density = 0.05f;
    PostProcessVolumeComponent v;
    v.global = true;
    v.override_volumetric_fog = true;
    v.volumetric_fog = false;
    v.override_weather = true;
    v.precipitation = EnvironmentComponent::Precipitation::Snow;
    v.precipitation_intensity = 0.8f;
    v.weight = 0.5f;
    (void)volume(s, {}, v);
    const EnvironmentComponent env = blend_post_volumes(s, base, {});
    CHECK(env.volumetric_density == doctest::Approx(0.025f));
    CHECK(env.precipitation == EnvironmentComponent::Precipitation::Snow);
    CHECK(env.precipitation_intensity == doctest::Approx(0.4f)); // from nothing to 0.8, half way

    register_components();
    const scene::ComponentSerializer* ser = scene::SerializerRegistry::instance().by_name("PostProcessVolume");
    REQUIRE(ser);
    const json::Value doc = ser->save(&v);
    CHECK(doc["precipitation"].as_string_or("") == "snow");
    PostProcessVolumeComponent back;
    REQUIRE(ser->load(&back, doc).ok());
    CHECK(back.override_weather);
    CHECK(back.override_volumetric_fog);
    CHECK_FALSE(back.volumetric_fog);
    CHECK(back.precipitation_intensity == doctest::Approx(0.8f));
    // A volume saved before ADR-1364 has none of the new keys and loads with every new group off.
    PostProcessVolumeComponent old;
    REQUIRE(ser->load(&old, json::Value::object()).ok());
    CHECK_FALSE(old.override_sky);
    CHECK_FALSE(old.override_clouds);
}

TEST_CASE("post-process volume: the blend outline grows the shape by blend_distance in metres (ADR-1364)") {
    PostProcessVolumeComponent v;
    v.size = {2, 2, 2};
    v.blend_distance = 1;
    std::vector<std::pair<math::Vec3, math::Vec3>> lines;
    const math::Mat4 m = math::Mat4::trs({}, {}, {2, 1, 1}); // x scaled: still 1 m of growth
    CHECK(post_volume_blend_outline(v, m, lines) == 12);
    float max_x = 0, max_y = 0;
    for (const auto& [a, b] : lines) max_x = std::max({max_x, a.x, b.x}), max_y = std::max({max_y, a.y, b.y});
    CHECK(max_x == doctest::Approx(3)); // 2 m half size + 1 m
    CHECK(max_y == doctest::Approx(2)); // 1 m half size + 1 m
    lines.clear();
    v.blend_distance = 0;
    CHECK(post_volume_blend_outline(v, m, lines) == 0);
    v.blend_distance = 1;
    v.global = true;
    CHECK(post_volume_blend_outline(v, m, lines) == 0);
    v.global = false;
    v.shape = PostVolumeShape::Sphere;
    v.radius = 1;
    CHECK(post_volume_blend_outline(v, math::Mat4::identity(), lines, 16) == 48);
    float r = 0;
    for (const auto& [a, b] : lines) r = std::max(r, math::length(a));
    CHECK(r == doctest::Approx(2));
}
