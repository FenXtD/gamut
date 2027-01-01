// SPDX-License-Identifier: Apache-2.0
// Line renderer ribbons (ADR-0421): points, space, loop, width and colour along the length.
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <cfloat>
#include <cmath>
#include <limits>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::gameplay;

namespace {
math::Aabb empty_box() { return {{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}}; }
} // namespace

TEST_CASE("line renderer: points follow the entity, width and colour run along the length") {
    LineRendererComponent l;
    l.points = {{0, 0, 0}, {1, 0, 0}, {4, 0, 0}}; // uneven spacing: t is by length (0, 0.25, 1)
    l.width_start = 0.2f;
    l.width_end = 1.0f;
    l.color_start = {1, 0, 0, 1};
    l.color_end = {0, 0, 1, 0.5f};
    l.intensity = 2.0f;
    const math::Mat4 m = math::Mat4::translation({10, 5, 0});
    std::vector<LinePoint> out;
    math::Aabb box = empty_box();
    REQUIRE(line_points(l, m, out, box) == 3);
    CHECK(out[0].position.x == doctest::Approx(10));
    CHECK(out[2].position.x == doctest::Approx(14));
    CHECK(out[2].position.y == doctest::Approx(5));
    CHECK(out[1].v == doctest::Approx(0.25f));
    CHECK(out[1].width == doctest::Approx(0.4f));
    CHECK(out[0].color.r == doctest::Approx(2.0f)); // intensity scales rgb, not alpha
    CHECK(out[2].color.b == doctest::Approx(2.0f));
    CHECK(out[2].color.a == doctest::Approx(0.5f));
    // Bounds include the half width at each point.
    CHECK(box.min.x == doctest::Approx(9.9f));
    CHECK(box.max.x == doctest::Approx(14.5f));
    CHECK(box.max.y == doctest::Approx(5.5f));
    CHECK(line_length(l, m) == doctest::Approx(4));

    // World space ignores the transform.
    l.world_space = true;
    out.clear();
    box = empty_box();
    REQUIRE(line_points(l, m, out, box) == 3);
    CHECK(out[2].position.x == doctest::Approx(4));
}

TEST_CASE("line renderer: loop closes the line; degenerate and invisible lines draw nothing") {
    LineRendererComponent l;
    l.points = {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}};
    l.loop = true;
    std::vector<LinePoint> out;
    math::Aabb box = empty_box();
    REQUIRE(line_points(l, math::Mat4{}, out, box) == 5);
    CHECK(out.back().position.x == doctest::Approx(0));
    CHECK(out.back().position.z == doctest::Approx(0));
    CHECK(out.back().v == doctest::Approx(1));
    CHECK(line_length(l, math::Mat4{}) == doctest::Approx(4));

    // Loop needs three points; two stay an open segment.
    l.points = {{0, 0, 0}, {1, 0, 0}};
    out.clear();
    CHECK(line_points(l, math::Mat4{}, out, box) == 2);

    // Non-finite points are skipped; fewer than two left draws nothing.
    l.points = {{0, 0, 0}, {NAN, 0, 0}};
    out.clear();
    CHECK(line_points(l, math::Mat4{}, out, box) == 0);
    CHECK(out.empty());

    l.points = {{0, 0, 0}, {1, 0, 0}};
    l.enabled = false;
    CHECK(line_points(l, math::Mat4{}, out, box) == 0);
    l.enabled = true;
    l.width_start = l.width_end = 0;
    CHECK(line_points(l, math::Mat4{}, out, box) == 0);
    l.width_start = 0.1f;
    l.color_start.a = l.color_end.a = 0;
    CHECK(line_points(l, math::Mat4{}, out, box) == 0);

    // Coincident points: t falls back to the index so the ends still differ.
    l.color_start.a = l.color_end.a = 1;
    l.width_end = 0.3f;
    l.points = {{2, 2, 2}, {2, 2, 2}};
    out.clear();
    REQUIRE(line_points(l, math::Mat4{}, out, box) == 2);
    CHECK(out[1].width == doctest::Approx(0.3f));
}

TEST_CASE("line renderer: points round-trip through the scene file reflection") {
    register_components();
    const scene::ComponentSerializer* lr = scene::SerializerRegistry::instance().by_name("LineRenderer");
    REQUIRE(lr);
    LineRendererComponent a;
    a.points = {{1, 2, 3}, {4, 5, 6}, {-1, 0, 0.5f}};
    a.loop = true;
    const json::Value v = lr->save(&a);
    REQUIRE(v["points"].is_array());
    CHECK(v["points"].size() == 3);
    LineRendererComponent b;
    REQUIRE(lr->load(&b, v).ok());
    REQUIRE(b.points.size() == 3);
    CHECK(b.points[2].z == doctest::Approx(0.5f));
    CHECK(b.loop);
    // A malformed list is rejected with a message.
    json::Value bad = v;
    json::Value pts = json::Value::array();
    pts.push(json::Value("nope"));
    bad.set("points", pts);
    CHECK_FALSE(lr->load(&b, bad).ok());
}

TEST_CASE("text render: fields round-trip through the scene file reflection (ADR-0424)") {
    register_components();
    const scene::ComponentSerializer* tr = scene::SerializerRegistry::instance().by_name("TextRender");
    REQUIRE(tr);
    TextRenderComponent a;
    a.text = "Exit \xE2\x86\x92";
    a.size = 0.25f;
    a.align = TextRenderComponent::Align::Right;
    a.billboard = TextRenderComponent::Billboard::Upright;
    a.max_width = 3.0f;
    a.bold = true;
    const json::Value v = tr->save(&a);
    CHECK(v["align"].as_string() == "right");
    CHECK(v["billboard"].as_string() == "upright");
    TextRenderComponent b;
    REQUIRE(tr->load(&b, v).ok());
    CHECK(b.text == a.text);
    CHECK(b.size == doctest::Approx(0.25f));
    CHECK(b.align == TextRenderComponent::Align::Right);
    CHECK(b.billboard == TextRenderComponent::Billboard::Upright);
    CHECK(b.max_width == doctest::Approx(3.0f));
    CHECK(b.bold);
    // Defaults: centred, facing its own +Z, unlit.
    const TextRenderComponent d;
    CHECK(d.align == TextRenderComponent::Align::Center);
    CHECK(d.billboard == TextRenderComponent::Billboard::None);
    CHECK(d.unlit);
}

TEST_CASE("trail renderer: grows behind a moving entity, ages out and breaks on teleports (ADR-0970)") {
    register_components();
    scene::Scene s;
    const scene::Entity e = s.create("Comet");
    auto& t = s.world().add<TrailRendererComponent>(e);
    t.time = 1.0f;
    t.min_vertex_distance = 0.5f;
    t.width_start = 0.4f;
    t.width_end = 0.0f;
    t.color_start = {1, 1, 1, 1};
    t.color_end = {1, 1, 1, 0};
    // update_transforms can move the entity's storage, so look the Transform up each time.
    const auto move_to = [&](math::Vec3 p) {
        s.world().get<scene::Transform>(e)->position = p;
        s.update_transforms();
    };
    // Move 0.2 m per 0.1 s tick along +x for 0.5 s.
    for (int i = 0; i <= 5; ++i) {
        move_to({0.2f * static_cast<float>(i), 0, 0});
        update_trails(s, 0.1f);
    }
    const auto* c = s.world().get<TrailRendererComponent>(e);
    REQUIRE(c->samples.size() == 2); // x = 0 and 0.6: each kept point is at least 0.5 m from the last
    CHECK(c->samples.front().position.x == doctest::Approx(0.0f));
    std::vector<LinePoint> out;
    math::Aabb box = empty_box();
    const math::Vec3 head{1.0f, 0, 0};
    REQUIRE(trail_points(*c, head, out, box) == 3); // two kept points and the head
    // Oldest first; the head is widest and opaque, the tail thinner and fading.
    CHECK(out.back().position.x == doctest::Approx(1.0f));
    CHECK(out.back().width == doctest::Approx(0.4f));
    CHECK(out.back().color.a == doctest::Approx(1.0f));
    CHECK(out.front().width < out.back().width);
    CHECK(out.front().color.a < out.back().color.a);
    CHECK(box.min.x <= 0.0f);
    CHECK(box.max.x >= 1.0f);
    // Between kept points the head still follows the entity.
    out.clear();
    box = empty_box();
    CHECK(trail_points(*c, {0.6f, 0, 0}, out, box) == 2); // the head on the newest point adds nothing

    // Standing still for longer than `time`: every point but the newest expires.
    for (int i = 0; i < 15; ++i) update_trails(s, 0.1f);
    CHECK(s.world().get<TrailRendererComponent>(e)->samples.size() <= 1);
    out.clear();
    CHECK(trail_points(*s.world().get<TrailRendererComponent>(e), {1.0f, 0, 0}, out, box) == 0);

    // A jump past teleport_distance starts again instead of streaking across.
    auto* tc = s.world().get<TrailRendererComponent>(e);
    tc->teleport_distance = 5.0f;
    move_to({1.6f, 0, 0});
    update_trails(s, 0.1f);
    const std::size_t before = tc->samples.size();
    CHECK(before >= 1);
    move_to({100, 0, 0});
    update_trails(s, 0.1f);
    REQUIRE(tc->samples.size() == 1);
    CHECK(tc->samples[0].position.x == doctest::Approx(100.0f));

    // Not emitting: no new points, the old ones still fade.
    tc->emitting = false;
    move_to({102, 0, 0});
    update_trails(s, 0.1f);
    CHECK(tc->samples.size() == 1);
    // Disabled drops the trail.
    tc->enabled = false;
    update_trails(s, 0.1f);
    CHECK(tc->samples.empty());
}

TEST_CASE("trail renderer: the tail shrinks smoothly and the point budget holds (ADR-0970)") {
    TrailRendererComponent t;
    t.time = 1.0f;
    t.samples = {{{0, 0, 0}, 0.0}, {{1, 0, 0}, 0.5}, {{2, 0, 0}, 1.0}};
    t.clock = 1.25; // the oldest point is 0.25 s past its life, halfway to the next
    std::vector<LinePoint> out;
    math::Aabb box = empty_box();
    REQUIRE(trail_points(t, {2, 0, 0}, out, box) == 3);
    CHECK(out.front().position.x == doctest::Approx(0.5f));
    CHECK(out.front().color.a == doctest::Approx(0.0f));

    register_components();
    scene::Scene s;
    const scene::Entity e = s.create("Spark");
    auto& c = s.world().add<TrailRendererComponent>(e);
    c.time = 100.0f;
    c.min_vertex_distance = 0.0f;
    c.max_points = 8;
    for (int i = 0; i < 40; ++i) {
        s.world().get<scene::Transform>(e)->position = {static_cast<float>(i), 0, 0};
        s.update_transforms();
        update_trails(s, 0.016f);
    }
    const auto* tc = s.world().get<TrailRendererComponent>(e);
    CHECK(tc->samples.size() == 8);
    CHECK(tc->samples.back().position.x == doctest::Approx(39.0f));
    // Non-finite settings draw nothing rather than garbage.
    TrailRendererComponent bad = *tc;
    bad.time = std::numeric_limits<float>::quiet_NaN();
    out.clear();
    CHECK(trail_points(bad, {39, 0, 0}, out, box) == 0);
}

TEST_CASE("trail renderer: settings are saved, the trail itself is not (ADR-0970)") {
    register_components();
    scene::Scene s;
    const scene::Entity e = s.create("Sword");
    auto& t = s.world().add<TrailRendererComponent>(e);
    t.time = 0.3f;
    t.width_start = 0.05f;
    t.additive = true;
    t.samples.push_back({{1, 2, 3}, 0.0});
    const json::Value saved = s.save();
    const std::string text = json::stringify(saved);
    CHECK(text.find("TrailRenderer") != std::string::npos);
    CHECK(text.find("samples") == std::string::npos);
    scene::Scene back;
    REQUIRE(back.load(saved).ok());
    const scene::Entity b = back.find_by_name("Sword");
    REQUIRE(back.world().alive(b));
    const auto* bt = back.world().get<TrailRendererComponent>(b);
    REQUIRE(bt);
    CHECK(bt->time == doctest::Approx(0.3f));
    CHECK(bt->width_start == doctest::Approx(0.05f));
    CHECK(bt->additive);
    CHECK(bt->samples.empty());
}
