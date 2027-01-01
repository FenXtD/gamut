// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/scene/scene.hpp"

#include <filesystem>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::scene;
using math::Quat;
using math::Vec3;

namespace {
bool near(Vec3 a, Vec3 b, float eps = 1e-4f) { return math::length(a - b) < eps; }
std::vector<std::string> names(const Scene& s, const std::vector<Entity>& es) {
    std::vector<std::string> out;
    for (const Entity e : es) out.push_back(s.world().get<Name>(e)->value);
    return out;
}
} // namespace

TEST_CASE("scene: hierarchy ordering, reparenting and cycle rejection") {
    Scene s;
    const Entity a = s.create("A");
    const Entity b = s.create("B");
    const Entity a1 = s.create("A1", a);
    const Entity a2 = s.create("A2", a);
    const Entity a3 = s.create("A3", a);
    CHECK(names(s, s.roots()) == std::vector<std::string>{"A", "B"});
    CHECK(names(s, s.children(a)) == std::vector<std::string>{"A1", "A2", "A3"});
    CHECK(s.world().get<Hierarchy>(a2)->depth == 1);

    CHECK(s.set_parent(a2, b));
    CHECK(names(s, s.children(a)) == std::vector<std::string>{"A1", "A3"});
    CHECK(names(s, s.children(b)) == std::vector<std::string>{"A2"});
    CHECK_FALSE(s.set_parent(a, a1)); // cycle
    CHECK_FALSE(s.set_parent(a, a));
    CHECK(s.set_parent(b, a1));
    CHECK(s.world().get<Hierarchy>(a2)->depth == 3);
    CHECK(s.is_descendant(a2, a));
    CHECK(names(s, s.roots()) == std::vector<std::string>{"A"});

    s.destroy(a1); // removes a1, b, a2
    CHECK(s.size() == 2);
    CHECK_FALSE(s.world().alive(b));
    CHECK_FALSE(s.world().alive(a2));
    CHECK(names(s, s.children(a)) == std::vector<std::string>{"A3"});
    CHECK(s.find_by_name("A3") == a3);
}

TEST_CASE("scene: Light contact shadow length round-trips and is validated (ADR-1501)") {
    Scene d;
    auto& p = d.world().add<LightComponent>(d.create("Bulb"));
    p.type = LightComponent::Type::Point;
    p.contact_shadow_length = 0.4f;
    auto& sp = d.world().add<LightComponent>(d.create("Spot"));
    sp.type = LightComponent::Type::Spot;
    sp.contact_shadow_length = 1.5f;
    auto& plain = d.world().add<LightComponent>(d.create("Plain"));
    plain.type = LightComponent::Type::Point;
    Scene back;
    REQUIRE(back.load(d.save()).ok());
    CHECK(back.world().get<LightComponent>(back.find_by_name("Bulb"))->contact_shadow_length == doctest::Approx(0.4f));
    CHECK(back.world().get<LightComponent>(back.find_by_name("Spot"))->contact_shadow_length == doctest::Approx(1.5f));
    CHECK(back.world().get<LightComponent>(back.find_by_name("Plain"))->contact_shadow_length == 0.0f);
    // The default (off) writes nothing, so older scenes and engines see the same files.
    Scene only_plain;
    only_plain.world().add<LightComponent>(only_plain.create("Plain")).type = LightComponent::Type::Point;
    CHECK(json::stringify(only_plain.save()).find("contact_shadow_length") == std::string::npos);
    // Negative or absurd lengths are rejected with an error, not clamped silently.
    json::Value doc = d.save();
    std::string text = json::stringify(doc);
    const auto at = text.find("0.4");
    REQUIRE(at != std::string::npos);
    text.replace(at, 3, "-1.0");
    auto parsed = json::parse(text);
    REQUIRE(parsed.ok());
    Scene bad;
    CHECK_FALSE(bad.load(parsed.value()).ok());
}

TEST_CASE("scene: find_descendant and attach_to_socket") {
    Scene s;
    const Entity character = s.create("Character");
    const Entity hips = s.create("Hips", character);
    const Entity hand = s.create("Hand.R", hips);
    const Entity socket = s.create("Socket.Hand.R", hand);
    s.world().get<Transform>(hand)->position = {0.5f, 1.0f, 0};
    CHECK(s.find_descendant(character, "Socket.Hand.R") == socket);
    CHECK(s.find_descendant(character, "Character").is_null()); // root excluded
    CHECK(s.find_descendant(hand, "Hips").is_null());
    const Entity sword = s.create("Sword");
    s.world().get<Transform>(sword)->position = {3, 0, 0};
    s.world().get<Transform>(sword)->scale = {2, 2, 2};
    CHECK(s.attach_to_socket(sword, character, "Socket.Hand.R") == socket);
    CHECK(s.parent(sword) == socket);
    CHECK(s.world().get<Transform>(sword)->position.x == 0.0f);
    CHECK(s.world().get<Transform>(sword)->scale.x == 2.0f);
    CHECK(s.attach_to_socket(sword, character, "Socket.Back").is_null());
    CHECK(s.parent(sword) == socket);
    // keep_world keeps the item where it is.
    const Entity shield = s.create("Shield");
    s.world().get<Transform>(shield)->position = {1.5f, 1.0f, 0};
    REQUIRE(s.attach_to_socket(shield, character, "Socket.Hand.R", true) == socket);
    CHECK(s.world().get<Transform>(shield)->position.x == doctest::Approx(1.0f));
    // Attaching a character's ancestor into its own socket is a cycle and is rejected.
    CHECK(s.attach_to_socket(character, character, "Socket.Hand.R").is_null());
}

TEST_CASE("scene: entities are created with an identity WorldTransform that updates in place") {
    Scene s;
    const Entity e = s.create("e");
    REQUIRE(s.world().get<WorldTransform>(e) != nullptr);
    CHECK(near(s.world().get<WorldTransform>(e)->matrix.transform_point({1, 2, 3}), {1, 2, 3}));
    const std::uint64_t before = s.world().structural_version();
    s.world().get<Transform>(e)->position = {4, 0, 0};
    s.update_transforms(); // no archetype move: the component already exists
    CHECK(s.world().structural_version() == before);
    CHECK(near(s.world().get<WorldTransform>(e)->matrix.transform_point({}), {4, 0, 0}));
}

TEST_CASE("scene: world transforms propagate parent before child") {
    Scene s;
    const Entity root = s.create("root");
    const Entity child = s.create("child", root);
    const Entity grandchild = s.create("grandchild", child);
    s.world().get<Transform>(root)->position = {10, 0, 0};
    s.world().get<Transform>(root)->rotation = Quat::axis_angle({0, 1, 0}, math::radians(90));
    s.world().get<Transform>(child)->position = {0, 0, -2};
    s.world().get<Transform>(child)->scale = {2, 2, 2};
    s.world().get<Transform>(grandchild)->position = {1, 0, 0};
    s.update_transforms();
    // root rotates -Z into -X: child at (10-2, 0, 0); grandchild local +X scaled by 2 → -Z*2.
    const Vec3 cp = s.world().get<WorldTransform>(child)->matrix.transform_point({});
    const Vec3 gp = s.world().get<WorldTransform>(grandchild)->matrix.transform_point({});
    CHECK(near(cp, {8, 0, 0}));
    CHECK(near(gp, {8, 0, -2}));
    CHECK(near(s.world_matrix(grandchild).transform_point({}), gp));

    // keep_world reparent leaves the grandchild where it is.
    CHECK(s.set_parent(grandchild, kNullEntity, true));
    s.update_transforms();
    CHECK(near(s.world().get<WorldTransform>(grandchild)->matrix.transform_point({}), {8, 0, -2}));
    CHECK(near(s.world().get<Transform>(grandchild)->scale, {2, 2, 2}));
}

TEST_CASE("scene: update_transforms skips unchanged subtrees but tracks every change") {
    Scene s;
    const Entity root = s.create("root");
    const Entity child = s.create("child", root);
    const Entity leaf = s.create("leaf", child);
    const Entity other = s.create("other");
    s.world().get<Transform>(child)->position = {0, 1, 0};
    s.world().get<Transform>(leaf)->position = {1, 0, 0};
    s.world().get<Transform>(other)->position = {0, 0, 5};
    const auto pos = [&](Entity e) { return s.world().get<WorldTransform>(e)->matrix.transform_point({}); };
    s.update_transforms();
    CHECK(near(pos(leaf), {1, 1, 0}));
    s.update_transforms(); // nothing changed: results identical
    CHECK(near(pos(leaf), {1, 1, 0}));

    // An ancestor edit propagates to unchanged descendants.
    s.world().get<Transform>(root)->position = {10, 0, 0};
    s.update_transforms();
    CHECK(near(pos(child), {10, 1, 0}));
    CHECK(near(pos(leaf), {11, 1, 0}));
    CHECK(near(pos(other), {0, 0, 5}));

    // Unrelated structural changes relocate component storage; cached pointers must follow.
    s.world().add<CameraComponent>(child);
    const Entity spare = s.create("spare");
    s.world().get<Transform>(leaf)->position = {1, 0, 1};
    s.update_transforms();
    CHECK(near(pos(leaf), {11, 1, 1}));
    s.world().remove<CameraComponent>(child);
    s.destroy(spare);
    s.world().get<Transform>(leaf)->position = {1, 0, 0};
    s.update_transforms();
    CHECK(near(pos(leaf), {11, 1, 0}));

    // A leaf-only edit.
    s.world().get<Transform>(leaf)->scale = {3, 3, 3};
    s.world().get<Transform>(leaf)->position = {2, 0, 0};
    s.update_transforms();
    CHECK(near(pos(leaf), {12, 1, 0}));
    CHECK(near(s.world().get<WorldTransform>(leaf)->matrix.transform_vector({1, 0, 0}), {3, 0, 0}));

    // Reparenting without keep_world: the unchanged local is now relative to the new parent.
    CHECK(s.set_parent(child, other));
    s.update_transforms();
    CHECK(near(pos(child), {0, 1, 5}));
    CHECK(near(pos(leaf), {2, 1, 5}));

    // Removing the local Transform makes the entity follow its parent.
    s.world().remove<Transform>(child);
    s.update_transforms();
    CHECK(near(pos(child), {0, 0, 5}));
    CHECK(near(pos(leaf), {2, 0, 5}));

    // A recycled entity slot never inherits a stale cached matrix.
    s.destroy(root);
    const Entity fresh = s.create("fresh");
    s.world().get<Transform>(fresh)->position = {0, 7, 0};
    s.update_transforms();
    CHECK(near(pos(fresh), {0, 7, 0}));

    // clear() drops the cache with the world.
    s.clear();
    const Entity again = s.create("again");
    s.world().get<Transform>(again)->position = {4, 0, 0};
    s.update_transforms();
    CHECK(near(pos(again), {4, 0, 0}));
    CHECK(near(s.world_matrix(again).transform_point({}), {4, 0, 0}));
}

TEST_CASE("scene: orthographic 3D cameras round trip (ADR-1553)") {
    Scene s;
    auto& c = s.world().add<CameraComponent>(s.create("Iso"));
    c.projection = CameraComponent::Projection::Orthographic;
    c.ortho_height = 24.0f;
    c.ortho_3d = true;
    s.world().add<CameraComponent>(s.create("Plain"));
    Scene loaded;
    REQUIRE(loaded.load(s.save()).ok());
    int flagged = 0;
    loaded.world().each<CameraComponent>([&](const CameraComponent& lc) { flagged += lc.ortho_3d ? 1 : 0; });
    CHECK(flagged == 1);
    CHECK(json::stringify(s.save()).find("ortho_3d") != std::string::npos);
}

TEST_CASE("scene: save/load round trip is lossless and stable") {
    Scene s;
    s.name = "Round Trip";
    const Entity cam = s.create("Camera");
    s.world().add<CameraComponent>(cam).fov_y_degrees = 50.0f;
    s.world().get<Transform>(cam)->position = {0, 2, 5};
    const Entity sun = s.create("Sun");
    auto& light = s.world().add<LightComponent>(sun);
    light.intensity = 4.5f;
    light.color = {1.0f, 0.5f, 0.25f, 1.0f};
    const Entity group = s.create("Group");
    const Entity cube = s.create("Cube", group);
    auto& mr = s.world().add<MeshRendererComponent>(cube);
    mr.primitive = "cube";
    mr.roughness = 0.25f;
    mr.layer = RenderLayer::ReflectionOnly;
    mr.peripheral_inner = 8.0f;
    mr.peripheral_outer = 25.0f;
    s.world().get<Transform>(cube)->rotation = Quat::euler(0.1f, 0.2f, 0.3f);
    const Entity sprite = s.create("Sprite", group);
    auto& sp = s.world().add<SpriteComponent>(sprite);
    sp.texture_asset = Uuid::generate();
    sp.layer = -3;
    sp.flip_x = true;
    sp.billboard = SpriteComponent::Billboard::Upright;
    sp.cast_shadows = false;
    sp.alpha_cutoff = 0.25f;
    sp.uv_rotated = true; // ADR-1523

    const json::Value doc = s.save();
    const std::string text = json::stringify(doc);
    Scene loaded;
    REQUIRE(loaded.load(doc).ok());
    CHECK(loaded.name == "Round Trip");
    CHECK(loaded.size() == 5);
    CHECK(json::stringify(loaded.save()) == text); // byte-identical re-save

    const Entity lcube = loaded.find(s.uuid(cube));
    REQUIRE(!lcube.is_null());
    CHECK(loaded.uuid(loaded.parent(lcube)) == s.uuid(group));
    CHECK(loaded.world().get<MeshRendererComponent>(lcube)->roughness == doctest::Approx(0.25f));
    CHECK(loaded.world().get<MeshRendererComponent>(lcube)->layer == RenderLayer::ReflectionOnly);
    CHECK(loaded.world().get<MeshRendererComponent>(lcube)->peripheral_inner == doctest::Approx(8.0f));
    CHECK(loaded.world().get<MeshRendererComponent>(lcube)->peripheral_outer == doctest::Approx(25.0f));
    {
        // Peripheral angles out of order are rejected (ADR-0284).
        json::Value bad = s.save();
        Scene other;
        std::string t = json::stringify(bad);
        const auto at = t.find("\"peripheral_inner\"");
        REQUIRE(at != std::string::npos);
        const auto colon = t.find(':', at);
        const auto end = t.find_first_of(",}", colon);
        t.replace(colon + 1, end - colon - 1, "40");
        auto parsed = json::parse(t);
        REQUIRE(parsed.ok());
        CHECK_FALSE(other.load(parsed.value()).ok());
    }
    {
        RenderLayer l{};
        CHECK(parse_render_layer("main_only", l));
        CHECK(l == RenderLayer::MainOnly);
        CHECK(parse_render_layer("shadow_only", l)); // ADR-0392
        CHECK(l == RenderLayer::ShadowOnly);
        CHECK(std::string(render_layer_name(RenderLayer::ShadowOnly)) == "shadow_only");
        CHECK_FALSE(parse_render_layer("mirror", l));
        CHECK(std::string(render_layer_name(RenderLayer::All)) == "all");
        Scene d;
        d.world().add<MeshRendererComponent>(d.create("Plain")).primitive = "cube";
        CHECK(json::stringify(d.save()).find("\"layer\"") == std::string::npos); // default not written
    }
    const Quat q = loaded.world().get<Transform>(lcube)->rotation;
    const Quat o = s.world().get<Transform>(cube)->rotation;
    CHECK(std::abs(q.x * o.x + q.y * o.y + q.z * o.z + q.w * o.w) == doctest::Approx(1.0f).epsilon(1e-5));
    const Entity lsprite = loaded.find(s.uuid(sprite));
    CHECK(loaded.world().get<SpriteComponent>(lsprite)->texture_asset == sp.texture_asset);
    CHECK(loaded.world().get<SpriteComponent>(lsprite)->layer == -3);
    CHECK(loaded.world().get<SpriteComponent>(lsprite)->billboard == SpriteComponent::Billboard::Upright);
    CHECK_FALSE(loaded.world().get<SpriteComponent>(lsprite)->cast_shadows);
    CHECK(loaded.world().get<SpriteComponent>(lsprite)->alpha_cutoff == doctest::Approx(0.25f));
    CHECK(loaded.world().get<SpriteComponent>(lsprite)->uv_rotated);
    {
        // Defaults are not written, and bad values are rejected.
        Scene d;
        d.world().add<SpriteComponent>(d.create("Plain"));
        const std::string plain = json::stringify(d.save());
        CHECK(plain.find("billboard") == std::string::npos);
        CHECK(plain.find("alpha_cutoff") == std::string::npos);
        CHECK(plain.find("uv_rotated") == std::string::npos);
        CHECK(sprite_billboard_name(SpriteComponent::Billboard::Full) == "full");
        CHECK(parse_sprite_billboard("upright") == SpriteComponent::Billboard::Upright);
        CHECK_FALSE(parse_sprite_billboard("sideways").has_value());
        std::string bad = plain;
        const auto at = bad.find('{', bad.find("\"Sprite\""));
        REQUIRE(at != std::string::npos);
        bad.insert(at + 1, "\"billboard\":\"sideways\",");
        auto parsed = json::parse(bad);
        REQUIRE(parsed.ok());
        Scene e;
        CHECK_FALSE(e.load(*parsed).ok());
    }
    CHECK(loaded.world().get<LightComponent>(loaded.find(s.uuid(sun)))->color.g == doctest::Approx(0.5f));
    CHECK(loaded.world().get<LightComponent>(loaded.find(s.uuid(sun)))->enabled);
    // Switched off lights and hidden sprites (ADR-0394) keep the state; the defaults write nothing.
    {
        Scene d;
        auto& l = d.world().add<LightComponent>(d.create("Off"));
        l.enabled = false;
        l.intensity = 7.0f;
        auto& h = d.world().add<SpriteComponent>(d.create("Hidden"));
        h.visible = false;
        h.tint.a = 0.4f;
        Scene back;
        REQUIRE(back.load(d.save()).ok());
        CHECK_FALSE(back.world().get<LightComponent>(back.find_by_name("Off"))->enabled);
        CHECK(back.world().get<LightComponent>(back.find_by_name("Off"))->intensity == doctest::Approx(7.0f));
        CHECK_FALSE(back.world().get<SpriteComponent>(back.find_by_name("Hidden"))->visible);
        CHECK(back.world().get<SpriteComponent>(back.find_by_name("Hidden"))->tint.a == doctest::Approx(0.4f));
        Scene plain;
        plain.world().add<LightComponent>(plain.create("On"));
        plain.world().add<SpriteComponent>(plain.create("Shown"));
        const std::string text_plain = json::stringify(plain.save());
        CHECK(text_plain.find("\"enabled\"") == std::string::npos);
        CHECK(text_plain.find("\"visible\"") == std::string::npos);
    }
    CHECK(loaded.world().get<WorldTransform>(lcube) != nullptr);

    const auto path = std::filesystem::temp_directory_path() / "gamut_scene_test.vscene";
    REQUIRE(s.save_file(path).ok());
    Scene from_file;
    REQUIRE(from_file.load_file(path).ok());
    CHECK(json::stringify(from_file.save()) == text);
    std::filesystem::remove(path);
    for (const auto g : fs::generations(path)) std::filesystem::remove(fs::history_path(path, g));
}

TEST_CASE("scene: saves keep a previous generation and a torn file loads from it") {
    const auto dir = std::filesystem::temp_directory_path() / "gamut_scene_history_test";
    std::filesystem::remove_all(dir);
    const auto path = dir / "level.vscene";
    Scene a;
    a.create("First");
    REQUIRE(a.save_file(path).ok());
    a.create("Second");
    REQUIRE(a.save_file(path).ok());
    CHECK(fs::generations(path) == std::vector<std::uint32_t>{1});
    // Simulate a torn write of the current file (power loss without the safe path).
    std::filesystem::resize_file(path, std::filesystem::file_size(path) / 2);
    Scene b;
    REQUIRE(b.load_file(path).ok()); // generation 1 holds the one-entity save
    CHECK(b.size() == 1);
    CHECK_FALSE(b.find_by_name("First").is_null());
    // Saving again keeps the torn file for inspection rather than rotating it into the history.
    REQUIRE(b.save_file(path).ok());
    CHECK(std::filesystem::exists(fs::damaged_path(path)));
    // Nothing valid: a clear error.
    std::filesystem::resize_file(path, 3);
    std::filesystem::resize_file(fs::history_path(path, 1), 3);
    Scene c;
    const auto st = c.load_file(path);
    REQUIRE_FALSE(st.ok());
    CHECK(st.error().message.find("no valid copy") != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("scene: unknown components survive load/save; invalid files are rejected") {
    const char* text = R"({
      "format": "gamut.scene", "version": 1, "name": "x",
      "entities": [
        {"uuid": "5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11", "name": "child",
         "parent": "0f1e2d3c-4b5a-4968-8776-655443322110",
         "components": {"FuturePlugin.Thing": {"power": 9001}, "Transform": {"position": [1, 2, 3]}}},
        {"uuid": "0f1e2d3c-4b5a-4968-8776-655443322110", "name": "parent"}
      ]})";
    auto doc = json::parse(text);
    REQUIRE(doc.ok());
    Scene s;
    REQUIRE(s.load(*doc).ok());
    Uuid child_id;
    REQUIRE(Uuid::parse("5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11", child_id));
    const Entity child = s.find(child_id);
    REQUIRE(!child.is_null());
    CHECK(s.world().get<Name>(s.parent(child))->value == "parent");
    CHECK(s.world().get<Transform>(child)->position.z == 3.0f);
    const std::string resaved = json::stringify(s.save());
    CHECK(resaved.find("FuturePlugin.Thing") != std::string::npos);
    CHECK(resaved.find("9001") != std::string::npos);

    auto expect_fail = [](const char* bad_text) {
        auto d = json::parse(bad_text);
        REQUIRE(d.ok());
        Scene t;
        CHECK_FALSE(t.load(*d).ok());
        CHECK(t.size() == 0);
    };
    expect_fail(R"({"format":"other","version":1,"entities":[]})");
    expect_fail(R"({"format":"gamut.scene","version":99,"entities":[]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[{"name":"no uuid"}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11"},{"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11"}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","parent":"0f1e2d3c-4b5a-4968-8776-655443322110"}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","components":{"Transform":{"position":[1,"x",3]}}}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","parent":"0f1e2d3c-4b5a-4968-8776-655443322110"},
        {"uuid":"0f1e2d3c-4b5a-4968-8776-655443322110","parent":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11"}]})");
    // Numbers beyond the float range are finite JSON but infinite floats, which spread NaN through
    // transforms, physics and rendering (ADR-1318).
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","components":{"Transform":{"position":[1e39,0,0]}}}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","components":{"Transform":{"scale":[1,-1e300,1]}}}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","components":{"Transform":{"rotation":[0,0,1e39,1]}}}]})");
    expect_fail(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","components":{"Light":{"color":[1e39,1,1]}}}]})");
    // The largest float still loads.
    auto edge = json::parse(R"({"format":"gamut.scene","version":1,"entities":[
        {"uuid":"5b0c2a52-8d1e-4f7a-9a51-3c2b1d0e9f11","components":{"Transform":{"position":[3.4e38,0,0]}}}]})");
    REQUIRE(edge.ok());
    Scene e;
    CHECK(e.load(*edge).ok());
}

TEST_CASE("scene: duplicate copies a subtree with fresh identities") {
    Scene s;
    const Entity a = s.create("A");
    const Entity b = s.create("B", a);
    s.create("C", b);
    s.world().add<MeshRendererComponent>(b).primitive = "sphere";
    const Entity copy = s.duplicate(a);
    REQUIRE(!copy.is_null());
    CHECK(s.size() == 6);
    CHECK(s.uuid(copy) != s.uuid(a));
    CHECK(names(s, s.roots()) == std::vector<std::string>{"A", "A"});
    const auto kids = s.children(copy);
    REQUIRE(kids.size() == 1);
    CHECK(s.world().get<MeshRendererComponent>(kids[0])->primitive == "sphere");
    CHECK(names(s, s.children(kids[0])) == std::vector<std::string>{"C"});
    CHECK(s.children(b).size() == 1); // original untouched
}

TEST_CASE("scene: entity snapshots restore state, subtrees and sibling order") {
    Scene s;
    const Entity a = s.create("A");
    const Entity b = s.create("B");
    const Entity c = s.create("C");
    const Entity b1 = s.create("B1", b);
    const Entity b2 = s.create("B2", b1);
    s.world().get<Transform>(b1)->position = {1, 2, 3};
    s.world().add<MeshRendererComponent>(b1).primitive = "cube";

    // Property snapshot round trip.
    const json::Value before = s.save_entity(b1);
    s.world().get<Transform>(b1)->position = {9, 9, 9};
    s.world().remove<MeshRendererComponent>(b1);
    s.world().add<LightComponent>(b1);
    s.world().get<Name>(b1)->value = "renamed";
    REQUIRE(s.restore_entity(before).ok());
    CHECK(s.world().get<Transform>(b1)->position.x == doctest::Approx(1));
    CHECK(s.world().has<MeshRendererComponent>(b1));
    CHECK_FALSE(s.world().has<LightComponent>(b1));
    CHECK(s.world().get<Name>(b1)->value == "B1");

    // Delete a middle root subtree and restore it in its original position.
    const Uuid bu = s.uuid(b), b2u = s.uuid(b2);
    const json::Value subtree = s.save_subtree(b);
    CHECK(subtree.size() == 3);
    s.destroy(b);
    CHECK(s.find(bu).is_null());
    CHECK(s.roots().size() == 2);
    REQUIRE(s.restore_subtree(subtree).ok());
    const auto roots = s.roots();
    REQUIRE(roots.size() == 3);
    CHECK(s.uuid(roots[0]) == s.uuid(a));
    CHECK(s.uuid(roots[1]) == bu);
    CHECK(s.uuid(roots[2]) == s.uuid(c));
    const Entity rb2 = s.find(b2u);
    REQUIRE_FALSE(rb2.is_null());
    CHECK(s.world().get<Name>(s.parent(rb2))->value == "B1");
    CHECK(s.world().get<MeshRendererComponent>(s.parent(rb2))->primitive == "cube");

    // move_before reorders, reparents and rejects cycles.
    CHECK(s.move_before(c, a));
    CHECK(s.world().get<Name>(s.roots()[0])->value == "C");
    const Entity nb = s.find(bu);
    CHECK_FALSE(s.move_before(nb, kNullEntity, s.find(b2u))); // under own descendant
    CHECK(s.move_before(a, kNullEntity, nb));                  // append as child
    CHECK(s.parent(a) == nb);
    CHECK(s.world().get<Hierarchy>(a)->depth == 1);
    CHECK(s.children(nb).back() == a);
}

TEST_CASE("scene: transient entities and their descendants are not saved") {
    Scene s;
    const Entity root = s.create("City");
    const Entity keep = s.create("Keep", root);
    const Entity gen = s.create("Generated", root);
    s.world().add<TransientComponent>(gen);
    (void)s.create("Generated Child", gen);
    const Entity last = s.create("Last", root);
    const json::Value doc = s.save();
    const std::string text = json::stringify(doc);
    CHECK(text.find("Generated") == std::string::npos);
    CHECK(text.find("Keep") != std::string::npos);
    CHECK(text.find("Last") != std::string::npos);
    Scene t;
    REQUIRE(t.load(doc));
    CHECK(t.world().count<Hierarchy>() == 3);

    // A subtree snapshot skips them too and links "Keep" to the next persistent sibling.
    const json::Value sub = s.save_subtree(root);
    REQUIRE(sub.is_array());
    CHECK(sub.size() == 3);
    const std::string subtext = json::stringify(sub);
    CHECK(subtext.find("Generated") == std::string::npos);
    CHECK(sub[1]["next"].as_string() == s.uuid(last).to_string()); // Keep -> Last, skipping Generated
    CHECK(sub[1]["uuid"].as_string() == s.uuid(keep).to_string());
}

TEST_CASE("scene: a very deep hierarchy is walked without recursion (ADR-1328)") {
    // A chain this deep overflowed the stack in set_parent's depth fix-up, destroy and save.
    constexpr int kDepth = 300000;
    Scene scene;
    const Entity top = scene.create("Top");
    Entity root = scene.create("Root");
    Entity e = root;
    for (int i = 0; i < kDepth; ++i) e = scene.create("Link", e);
    const Entity leaf = e;
    REQUIRE(scene.set_parent(root, top)); // re-depths the whole chain
    CHECK(scene.world().get<Hierarchy>(leaf)->depth == static_cast<std::uint32_t>(kDepth + 1));
    const auto saved = scene.save();
    CHECK(saved["entities"].as_array().size() == static_cast<std::size_t>(kDepth + 2));
    Scene loaded;
    REQUIRE(loaded.load(saved));
    CHECK(loaded.world().get<Hierarchy>(loaded.find(scene.uuid(leaf)))->depth == static_cast<std::uint32_t>(kDepth + 1));
    scene.destroy(top);
    CHECK_FALSE(scene.world().alive(leaf));
}
