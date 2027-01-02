// SPDX-License-Identifier: Apache-2.0
// Project validation library (gamut/player/validate.hpp), the code behind `gamut check` and the
// editor's Problems panel: structured diagnostics with severity, category, path, entity and fix.
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "doctest.h"
#include "gamut/core/cvar.hpp"
#include "gamut/core/json.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/script/api.hpp"
#include "gamut/script/script.hpp"
#include "gamut/player/validate.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/project/project.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/scene/prefab.hpp"

#include <algorithm>
#include <filesystem>
#include <ostream>

using namespace gamut;

namespace {

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

const player::Diagnostic* find(const player::ValidationReport& r, std::string_view needle) {
    const auto it = std::find_if(r.diagnostics.begin(), r.diagnostics.end(),
                                 [&](const player::Diagnostic& d) { return d.message.find(needle) != std::string::npos; });
    return it == r.diagnostics.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("validate: clean templates have no diagnostics") {
    TempDir tmp("gamut_validate_clean");
    for (const char* t : {"2d", "3d", "nocode", "nocode3d", "simulation"}) {
        CAPTURE(t);
        const fs::Path dir = tmp.path / t;
        REQUIRE(project::Project::create(dir, "Clean", t).ok());
        auto r = player::validate_project(dir);
        REQUIRE(r.ok());
        for (const auto& d : r->diagnostics) MESSAGE(d.line());
        CHECK(r->diagnostics.empty());
        CHECK(r->ok());
        CHECK(r->scenes >= 1);
        if (!std::string_view(t).starts_with("nocode")) CHECK(r->scripts >= 1);
        CHECK(r->summary().starts_with("checked " + std::to_string(r->scenes) + " scenes, "));
        CHECK(r->summary().ends_with(": 0 problems"));
    }
}

TEST_CASE("validate: broken content becomes structured diagnostics") {
    TempDir tmp("gamut_validate_broken");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Broken", "2d");
    REQUIRE(created.ok());

    // A script syntax error and a scene.load to a scene that does not exist.
    REQUIRE(fs::write_text_atomic(dir / "assets" / "scripts" / "broken.luau", "local M = {}\nfunction M:update(dt\nreturn M\n").ok());
    REQUIRE(fs::write_text_atomic(dir / "assets" / "scripts" / "goto.luau",
                                  "local M = {}\nfunction M:start() scene.load(\"scenes/nowhere.vscene\") end\nreturn M\n")
                .ok());
    // A behaviour tree that does not parse.
    std::filesystem::create_directories(dir / "assets" / "ai");
    REQUIRE(fs::write_text_atomic(dir / "assets" / "ai" / "broken.vbt", "{\"root\": {\"type\": \"sequence\"}}").ok());
    // A scene file that does not load.
    REQUIRE(fs::write_text_atomic(dir / "scenes" / "corrupt.vscene", "{ not json").ok());
    // Entities with a missing material and an unknown component in the startup scene.
    const Uuid missing_material = Uuid::generate();
    Uuid crate_id, ghost_id;
    {
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        const scene::Entity crate = s.create("Crate");
        s.world().add<scene::MeshRendererComponent>(crate).material_asset = missing_material;
        crate_id = s.uuid(crate);
        const scene::Entity ghost = s.create("Ghost");
        s.world().add<scene::UnknownComponents>(ghost).components.emplace_back("FutureThing", json::Value::object());
        ghost_id = s.uuid(ghost);
        REQUIRE(s.save_file(*path).ok());
    }

    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    CHECK_FALSE(r->ok());
    CHECK(r->warnings() == 1);
    CHECK(r->errors() == 5);
    CHECK(r->summary().ends_with(": 5 problems"));

    const auto* syntax = find(*r, "broken.luau");
    REQUIRE(syntax);
    CHECK(syntax->category == player::Category::Script);
    CHECK(syntax->line().starts_with("error: scripts/broken.luau:3: "));
    CHECK_FALSE(syntax->suggested_fix.empty());
    CHECK(syntax->path == "scripts/broken.luau");

    const auto* load = find(*r, "names a scene that does not exist");
    REQUIRE(load);
    CHECK(load->category == player::Category::Script);
    CHECK(load->message == "scripts/goto.luau: scene.load(\"scenes/nowhere.vscene\") names a scene that does not exist");

    const auto* tree = find(*r, "needs children");
    REQUIRE(tree);
    CHECK(tree->category == player::Category::BehaviorTree);
    CHECK(tree->path == "ai/broken.vbt");
    CHECK_FALSE(tree->asset.is_nil());

    const auto* corrupt = find(*r, "corrupt.vscene");
    REQUIRE(corrupt);
    CHECK(corrupt->category == player::Category::Scene);
    CHECK(corrupt->path == "scenes/corrupt.vscene");

    const auto* material = find(*r, "uses missing material");
    REQUIRE(material);
    CHECK(material->severity == player::Severity::Error);
    CHECK(material->category == player::Category::Entity);
    CHECK(material->path == created->settings().startup_scene);
    CHECK(material->entity_name == "Crate");
    CHECK(material->entity_uuid == crate_id);
    CHECK(material->asset == missing_material);
    CHECK(material->message == created->settings().startup_scene + ": entity 'Crate' uses missing material " + missing_material.to_string());

    const auto* unknown = find(*r, "unknown component 'FutureThing'");
    REQUIRE(unknown);
    CHECK(unknown->severity == player::Severity::Warning);
    CHECK(unknown->entity_name == "Ghost");
    CHECK(unknown->entity_uuid == ghost_id);
    CHECK(unknown->line().starts_with("warning: "));

    CHECK(player::to_string(player::Category::AnimController) == "animation controller");
    CHECK(player::to_string(player::Severity::Warning) == "warning");
}

TEST_CASE("validate: projects that cannot be opened are an error, not a report") {
    TempDir tmp("gamut_validate_none");
    CHECK_FALSE(player::validate_project(tmp.path).ok());
    // Input actions are validated when the project opens, so a bad key name fails the open.
    const fs::Path dir = tmp.path / "game";
    REQUIRE(project::Project::create(dir, "Keys", "2d").ok());
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    const auto at = text->find("\"Pad.South\"");
    REQUIRE(at != std::string::npos);
    text->replace(at, 11, "\"Pad.Soth\"");
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", *text).ok());
    auto r = player::validate_project(dir);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("Pad.Soth") != std::string::npos);
}

TEST_CASE("validate: convex and mesh colliders need geometry") {
    TempDir tmp("gamut_validate_mesh_colliders");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Colliders", "3d");
    REQUIRE(created.ok());
    const Uuid missing_model = Uuid::generate();
    {
        using physics::ColliderComponent;
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        const auto collider = [&](const char* name, ColliderComponent::Shape shape) {
            const scene::Entity e = s.create(name);
            s.world().add<ColliderComponent>(e).shape = shape;
            return e;
        };
        collider("Rock", ColliderComponent::Shape::Convex); // nothing to build from
        s.world().get<ColliderComponent>(collider("Statue", ColliderComponent::Shape::Mesh))->mesh_asset = missing_model;
        const scene::Entity ball = collider("Ball", ColliderComponent::Shape::Convex);
        s.world().add<scene::MeshRendererComponent>(ball).primitive = "sphere"; // fine
        const scene::Entity barrel = collider("Barrel", ColliderComponent::Shape::Mesh);
        s.world().add<scene::MeshRendererComponent>(barrel).primitive = "cylinder";
        s.world().add<physics::RigidBodyComponent>(barrel); // dynamic: simulates the hull
        // 2D outlines: a crossing polygon and a one-point chain are errors; a dynamic chain warns.
        const auto outline = [&](const char* name, physics::Collider2DComponent::Shape shape, std::vector<math::Vec2> pts) {
            const scene::Entity e = s.create(name);
            auto& c = s.world().add<physics::Collider2DComponent>(e);
            c.shape = shape;
            c.points = std::move(pts);
            return e;
        };
        outline("Bowtie", physics::Collider2DComponent::Shape::Polygon, {{0, 0}, {1, 1}, {1, 0}, {0, 1}});
        outline("Dot", physics::Collider2DComponent::Shape::Chain, {{0, 0}});
        s.world().add<physics::RigidBody2DComponent>(
            outline("Crate2D", physics::Collider2DComponent::Shape::Chain, {{0, 0}, {1, 0}, {1, 1}, {0, 1}}));
        outline("Hill", physics::Collider2DComponent::Shape::Chain, {{0, 0}, {1, 0.5f}, {2, 0}}); // fine
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    CHECK(r->errors() == 4);
    CHECK(r->warnings() == 2);
    CHECK(find(*r, "'Bowtie': Collider2D polygon: edges cross each other"));
    CHECK(find(*r, "'Dot': Collider2D chain needs at least 3 points"));
    CHECK(find(*r, "'Crate2D': chain Collider2D on a dynamic body is filled as a polygon"));
    CHECK_FALSE(find(*r, "'Hill'"));
    const auto* rock = find(*r, "'Rock' has a convex collider without geometry");
    REQUIRE(rock);
    CHECK(rock->severity == player::Severity::Error);
    const auto* statue = find(*r, "collider uses missing model");
    REQUIRE(statue);
    CHECK(statue->entity_name == "Statue");
    CHECK(statue->asset == missing_model);
    const auto* barrel = find(*r, "dynamic body with a mesh collider");
    REQUIRE(barrel);
    CHECK(barrel->severity == player::Severity::Warning);
    CHECK(barrel->entity_name == "Barrel");
    CHECK_FALSE(find(*r, "'Ball'"));
}

TEST_CASE("validate: joints need bodies on both ends, one of them dynamic") {
    TempDir tmp("gamut_validate_joints");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Joints", "3d");
    REQUIRE(created.ok());
    {
        using physics::ColliderComponent;
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        const auto body = [&](const char* name, bool dynamic) {
            const scene::Entity e = s.create(name);
            s.world().add<ColliderComponent>(e);
            if (dynamic) s.world().add<physics::RigidBodyComponent>(e);
            return e;
        };
        const auto joint = [&](scene::Entity e, scene::Entity to) {
            auto& j = s.world().add<physics::JointComponent>(e);
            j.type = physics::JointComponent::Type::Hinge;
            if (!to.is_null()) j.connected = s.uuid(to);
        };
        const scene::Entity post = s.create("Hinge Post"); // a marker: no collider, no body
        joint(body("Door", true), post);                    // error: never created
        joint(body("Gate", true), {});                      // fine: hinged to the world
        joint(body("Lid", true), body("Chest", false));     // fine: dynamic to static
        joint(body("Sign", false), body("Wall", false));    // warning: nothing dynamic
        joint(s.create("Ghost"), {});                       // error: no collider on itself
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* door = find(*r, "'Door': Joint is connected to 'Hinge Post', which has no Collider");
    REQUIRE(door);
    CHECK(door->severity == player::Severity::Error);
    const auto* ghost = find(*r, "'Ghost' has a Joint but no Collider");
    REQUIRE(ghost);
    CHECK(ghost->severity == player::Severity::Error);
    const auto* sign = find(*r, "'Sign': neither body of its Joint is dynamic");
    REQUIRE(sign);
    CHECK(sign->severity == player::Severity::Warning);
    CHECK_FALSE(find(*r, "'Gate'"));
    CHECK_FALSE(find(*r, "'Lid'"));
}

TEST_CASE("validate: light cookies must be textures on spot, point or directional lights (ADR-0195, ADR-0201)") {
    TempDir tmp("gamut_validate_cookies");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Cookies", "3d");
    REQUIRE(created.ok());
    const Uuid missing = Uuid::generate();
    {
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        const auto light = [&](const char* name, scene::LightComponent::Type type) {
            auto& l = s.world().add<scene::LightComponent>(s.create(name));
            l.type = type;
            l.cookie = missing;
            return &l;
        };
        light("Torch", scene::LightComponent::Type::Spot);
        light("Bulb", scene::LightComponent::Type::Point);
        light("Panel", scene::LightComponent::Type::Area);
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* torch = find(*r, "'Torch' uses missing light cookie texture");
    REQUIRE(torch);
    CHECK(torch->severity == player::Severity::Error);
    CHECK(torch->asset == missing);
    CHECK(find(*r, "'Bulb' uses missing light cookie texture"));
    CHECK_FALSE(find(*r, "'Bulb' has a cookie but is an area light"));
    const auto* panel = find(*r, "'Panel' has a cookie but is an area light");
    REQUIRE(panel);
    CHECK(panel->severity == player::Severity::Warning);
}

TEST_CASE("validate: nested prefabs and variants report missing and cyclic references (ADR-0270)") {
    TempDir tmp("gamut_validate_nested");
    const fs::Path dir = tmp.path / "game";
    REQUIRE(project::Project::create(dir, "Nested", "2d").ok());
    const fs::Path pdir = dir / "assets" / "prefabs";
    std::filesystem::create_directories(pdir);
    auto db = assets::AssetDatabase::open(dir);
    REQUIRE(db.ok());
    const auto uuid_of = [&](const char* rel) {
        (void)(*db)->refresh();
        const auto* rec = (*db)->find_path(rel);
        REQUIRE(rec);
        return rec->uuid;
    };
    // Wheel, a Car holding a Wheel instance, and a variant of the Car.
    scene::Prefab wheel;
    {
        scene::Scene s;
        const scene::Entity w = s.create("Wheel");
        s.create("Hub", w);
        wheel = scene::make_prefab(s, w);
    }
    REQUIRE(scene::save_prefab_file(wheel, pdir / "Wheel.vprefab").ok());
    const Uuid wheel_id = uuid_of("prefabs/Wheel.vprefab");
    {
        scene::Scene s;
        const scene::Entity car = s.create("Car");
        REQUIRE(scene::instantiate(s, wheel, wheel_id, {.parent = car}));
        REQUIRE(scene::save_prefab_file(scene::make_prefab(s, car), pdir / "Car.vprefab").ok());
    }
    const Uuid car_id = uuid_of("prefabs/Car.vprefab");
    {
        auto car = scene::load_prefab_file(pdir / "Car.vprefab");
        REQUIRE(car);
        REQUIRE(car->has_links());
        auto variant = scene::make_variant(*car, car_id);
        REQUIRE(variant);
        REQUIRE(scene::save_prefab_file(*variant, pdir / "Car_Variant.vprefab").ok());
        (void)uuid_of("prefabs/Car_Variant.vprefab");
    }
    {
        auto r = player::validate_project(dir);
        REQUIRE(r.ok());
        for (const auto& d : r->diagnostics) MESSAGE(d.line());
        CHECK(r->ok());
    }

    // A cycle: the Wheel now holds a Car instance.
    {
        auto car = scene::load_prefab_file(pdir / "Car.vprefab");
        REQUIRE(car);
        scene::Scene s;
        auto w = scene::instantiate(s, wheel, wheel_id);
        REQUIRE(w);
        REQUIRE(scene::instantiate(s, *car, car_id, {.parent = *w}));
        scene::unpack_instance(s, *w, wheel); // the Wheel's own content, now with a nested Car
        REQUIRE(scene::save_prefab_file(scene::make_prefab(s, *w), pdir / "Wheel.vprefab").ok());
    }
    {
        auto r = player::validate_project(dir);
        REQUIRE(r.ok());
        for (const auto& d : r->diagnostics) MESSAGE(d.line());
        CHECK_FALSE(r->ok());
        const auto* cycle = find(*r, "prefab reference cycle");
        REQUIRE(cycle);
        CHECK(cycle->category == player::Category::Prefab);
        CHECK(cycle->suggested_fix.find("refers back") != std::string::npos);
    }

    // A missing base and inner prefab: the Wheel is restored, then the Car is deleted.
    REQUIRE(scene::save_prefab_file(wheel, pdir / "Wheel.vprefab").ok());
    std::filesystem::remove(pdir / "Car.vprefab");
    std::filesystem::remove(pdir / "Car.vprefab.meta");
    {
        auto r = player::validate_project(dir);
        REQUIRE(r.ok());
        for (const auto& d : r->diagnostics) MESSAGE(d.line());
        const auto* missing = find(*r, "uses prefab " + car_id.to_string() + " that no longer exists");
        REQUIRE(missing);
        CHECK(missing->path == "prefabs/Car_Variant.vprefab");
        CHECK(missing->severity == player::Severity::Error);
    }
}

TEST_CASE("validate: localization keys must be in the default locale, other locales should translate them (ADR-0301)") {
    TempDir tmp("gamut_validate_loc");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Loc", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(fs::write_text_atomic(assets / "localization" / "en.vstrings", R"({"strings": {
        "menu": {"start": "Start", "quit": "Quit"},
        "coins": {"one": "{count} coin", "other": "{count} coins"},
        "hud": {"paused": "Paused"}
    }})").ok());
    // French has the plural (as "other" only: still translated), misses menu.quit and hud.paused.
    REQUIRE(fs::write_text_atomic(assets / "localization" / "fr.vstrings",
                                  R"({"strings": {"menu": {"start": "Jouer"}, "coins": {"other": "{count} pièces"}}})")
                .ok());
    REQUIRE(fs::write_text_atomic(assets / "localization" / "de.vstrings", "{ not json").ok());
    // ADR-0415: screenplay #id keys are checked too
    REQUIRE(fs::write_text_atomic(assets / "dialogue" / "gate.vdlg", "Guard: Start? #id=menu.start\nGuard: Bye. #id=gate.bye\n").ok());
    REQUIRE(fs::write_text_atomic(assets / "scripts" / "menu.luau", R"lua(
        local Menu = {}
        function Menu:start()
            self.entity:set_text_key("menu.start")
            print(loc.text("menu.missing"), loc.plural("coins", 3), loc.ordinal('place', 1))
            print(loc.has("maybe.there"), loc.text(computed))
        end
        return Menu
    )lua").ok());
    {
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        s.world().add<gameui::UiTextComponent>(s.create("Title")).key = "menu.title";
        s.world().add<gameui::UiTextComponent>(s.create("Start Label")).key = "menu.start";
        s.world().add<gameplay::TextRenderComponent>(s.create("Exit Sign")).key = "sign.exit"; // ADR-0426
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* title = find(*r, "entity 'Title' uses localization key 'menu.title', which is not in localization/en.vstrings");
    REQUIRE(title);
    CHECK(title->severity == player::Severity::Warning);
    CHECK(title->category == player::Category::Entity);
    CHECK(title->entity_name == "Title");
    CHECK_FALSE(title->entity_uuid.is_nil());
    const auto* sign = find(*r, "entity 'Exit Sign' uses localization key 'sign.exit', which is not in localization/en.vstrings");
    REQUIRE(sign);
    CHECK(sign->entity_name == "Exit Sign");
    const auto* missing = find(*r, "scripts/menu.luau: localization key 'menu.missing' is not in localization/en.vstrings");
    REQUIRE(missing);
    CHECK(missing->category == player::Category::Localization);
    CHECK(find(*r, "localization key 'place' is not in"));
    CHECK_FALSE(find(*r, "'menu.start'"));
    CHECK_FALSE(find(*r, "'coins'"));
    CHECK_FALSE(find(*r, "maybe.there"));
    const auto* bye = find(*r, "dialogue/gate.vdlg: dialogue #id 'gate.bye' is not in localization/en.vstrings, so the line is shown as written");
    REQUIRE(bye);
    CHECK(bye->severity == player::Severity::Warning);
    CHECK(bye->category == player::Category::Localization);
    const auto* fr = find(*r, "localization/fr.vstrings: 2 of 4 keys in localization/en.vstrings are not translated (hud.paused, menu.quit)");
    REQUIRE(fr);
    CHECK(fr->severity == player::Severity::Warning);
    const auto* de = find(*r, "localization/de.vstrings");
    REQUIRE(de);
    CHECK(de->severity == player::Severity::Error);
    CHECK(de->category == player::Category::Localization);
    // ADR-1169: keys nothing mentions (menu.start is used by the script and a UiText, coins by loc.plural).
    const auto* unused = find(*r, "localization/en.vstrings: 2 of 4 keys are not used by any scene, script or dialogue (hud.paused, menu.quit)");
    REQUIRE(unused);
    CHECK(unused->severity == player::Severity::Warning);
    CHECK(unused->category == player::Category::Localization);
}

TEST_CASE("validate: keyed text that leaves a placeholder of its message unfilled is reported (ADR-1574)") {
    TempDir tmp("gamut_validate_loc_fill");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Loc", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(fs::write_text_atomic(assets / "localization" / "en.vstrings", R"({"strings": {
        "hello": "Hi {name}",
        "gold": {"one": "{who} has {count} coin", "other": "{who} has {count} coins"},
        "days": {"other": "{start}-{end} days"},
        "plain": "No placeholders {{here}}"
    }})").ok());
    {
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        auto add = [&](const char* name, const char* key, gameui::TextCount mode, const char* params) {
            auto& t = s.world().add<gameui::UiTextComponent>(s.create(name));
            t.key = key;
            t.plural = mode;
            t.params = params;
        };
        add("Greeting", "hello", gameui::TextCount::None, "");             // {name} unfilled
        add("Greeting Ok", "hello", gameui::TextCount::None, "name=Ana");   // filled
        add("Gold", "gold", gameui::TextCount::None, "who=Bo");             // {count} needs a plural mode
        add("Gold Ok", "gold", gameui::TextCount::Cardinal, "who=Bo");
        add("Days", "days", gameui::TextCount::Cardinal, "");               // {start} and {end} need the range mode
        add("Days Ok", "days", gameui::TextCount::Range, "");
        add("Plain", "plain", gameui::TextCount::None, "");
        auto& tr = s.world().add<gameplay::TextRenderComponent>(s.create("Sign"));
        tr.key = "hello";
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* greet = find(*r, "entity 'Greeting' shows localization key 'hello', whose text uses {name} that the entity does not fill");
    REQUIRE(greet);
    CHECK(greet->severity == player::Severity::Warning);
    CHECK(greet->category == player::Category::Entity);
    CHECK_FALSE(greet->entity_uuid.is_nil());
    CHECK(find(*r, "entity 'Gold' shows localization key 'gold', whose text uses {count}"));
    CHECK(find(*r, "entity 'Days' shows localization key 'days', whose text uses {end}, {start}"));
    CHECK(find(*r, "entity 'Sign' shows localization key 'hello', whose text uses {name}"));
    CHECK_FALSE(find(*r, "entity 'Greeting Ok'"));
    CHECK_FALSE(find(*r, "entity 'Gold Ok'"));
    CHECK_FALSE(find(*r, "entity 'Days Ok'"));
    CHECK_FALSE(find(*r, "entity 'Plain'"));
}

TEST_CASE("validate: translations with different placeholders are reported (ADR-1174)") {
    TempDir tmp("gamut_validate_loc_ph");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Loc", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(fs::write_text_atomic(assets / "localization" / "en.vstrings",
                                  R"({"strings": {"hi": "Hi {name}", "coins": {"one": "a coin", "other": "{count} coins"}}})")
                .ok());
    REQUIRE(fs::write_text_atomic(assets / "localization" / "fr.vstrings",
                                  R"({"strings": {"hi": "Salut {nom}", "coins": {"one": "{count} pièce", "other": "{count} pièces"}}})")
                .ok());
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* ph = find(*r, "localization/fr.vstrings: 1 translation has different placeholders from localization/en.vstrings "
                              "(hi lacks {name} and adds {nom})");
    REQUIRE(ph);
    CHECK(ph->severity == player::Severity::Warning);
    CHECK(ph->category == player::Category::Localization);
    CHECK_FALSE(find(*r, "coins lacks"));
}

TEST_CASE("validate: localization_references lists literal keys; message_keys groups plural forms") {
    const auto refs = script::localization_references(R"lua(
        loc.text("a.b") loc.text( 'c', { n = 1 }) loc.plural("coins", n) loc.ordinal("place", 2)
        e:set_text_key("d") self.entity :set_text_key ("e")
        loc.text("a.b") -- duplicate
        myloc.text("no") loc.plural_category(3) loc.has("no.has") loc.text(key) loc.texts("no2")
    )lua");
    REQUIRE(refs.size() == 6);
    CHECK(refs[0] == "a.b");
    CHECK(refs[1] == "c");
    CHECK(refs[2] == "coins");
    CHECK(refs[3] == "place");
    CHECK(refs[4] == "d");
    CHECK(refs[5] == "e");
    auto t = gameui::StringTable::parse(R"({"strings": {"coins": {"one": "1", "other": "n", "=0": "none"},
        "menu": {"one": "solo"}, "a": "x"}})");
    REQUIRE(t.ok());
    const auto keys = t->message_keys();
    REQUIRE(keys.size() == 3);
    CHECK(keys[0] == "a");
    CHECK(keys[1] == "coins");
    CHECK(keys[2] == "menu.one"); // no "menu.other": not a plural
    CHECK(t->has_message("coins"));
    CHECK_FALSE(t->has_message("menu"));
}

TEST_CASE("validate: data tables must parse and asset cells must exist (ADR-1153)") {
    TempDir tmp("gamut_validate_data");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Data", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(fs::write_text_atomic(assets / "scripts" / "pickup.luau", "return {}\n").ok());
    REQUIRE(fs::write_text_atomic(assets / "data" / "items.vtable", "id,hp:int,logic:asset\nsword,3,scripts/pickup.luau\naxe,4,scripts/gone.luau\nbow,1,\n").ok());
    REQUIRE(fs::write_text_atomic(assets / "data" / "broken.vtable", "id,hp:int\na,ten\n").ok());
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* gone = find(*r, "data/items.vtable: row 'axe' logic: asset 'scripts/gone.luau' does not exist");
    REQUIRE(gone);
    CHECK(gone->severity == player::Severity::Error);
    CHECK(gone->category == player::Category::DataTable);
    CHECK(gone->path == "data/items.vtable");
    CHECK_FALSE(find(*r, "scripts/pickup.luau' does not exist"));
    const auto* broken = find(*r, "data/broken.vtable:2: hp expects a whole number, got 'ten'");
    REQUIRE(broken);
    CHECK(broken->category == player::Category::DataTable);
    CHECK(std::string(player::to_string(player::Category::DataTable)) == "data table");
}

TEST_CASE("validate: curve assets must parse (ADR-1158)") {
    TempDir tmp("gamut_validate_curve");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Curves", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(fs::write_text_atomic(assets / "curves" / "ok.vcurve", "{\"channels\": [{\"keys\": [{\"t\": 0, \"v\": 1}]}]}\n").ok());
    REQUIRE(fs::write_text_atomic(assets / "curves" / "bad.vcurve", "{\"channels\": [{\"keys\": [{\"t\": 0, \"v\": 1, \"interp\": \"bounce\"}]}]}\n").ok());
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* bad = find(*r, "curves/bad.vcurve: channel 1 key 1: unknown interp 'bounce'");
    REQUIRE(bad);
    CHECK(bad->category == player::Category::Curve);
    CHECK(bad->severity == player::Severity::Error);
    CHECK_FALSE(find(*r, "curves/ok.vcurve"));
    CHECK(std::string(player::to_string(player::Category::Curve)) == "curve");
}

TEST_CASE("validate: procedural graphs must parse and have no errors (ADR-2686)") {
    TempDir tmp("gamut_validate_pcg");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Scatter", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(
        fs::write_text_atomic(assets / "world" / "ok.vpcg", graph::serialize_graph(graph::starter_procedural_graph()))
            .ok());
    REQUIRE(fs::write_text_atomic(assets / "world" / "torn.vpcg", "{\"nodes\": [").ok());
    graph::ScriptGraph g;
    g.domain = graph::GraphDomain::Procedural;
    const std::uint32_t fill = g.add_node("pcg.volume_sample"); // no volume named
    const std::uint32_t out = g.add_node(std::string(graph::kProceduralOutputNode));
    REQUIRE(g.connect(fill, "points", out, "points"));
    REQUIRE(fs::write_text_atomic(assets / "world" / "unnamed.vpcg", graph::serialize_graph(g)).ok());
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics)
        MESSAGE(d.line());
    CHECK_FALSE(find(*r, "world/ok.vpcg"));
    const auto* torn = find(*r, "world/torn.vpcg: ");
    REQUIRE(torn);
    CHECK(torn->category == player::Category::ProceduralGraph);
    CHECK(torn->severity == player::Severity::Error);
    const auto* unnamed = find(*r, "world/unnamed.vpcg: name the volume entity to use");
    REQUIRE(unnamed);
    CHECK(unnamed->category == player::Category::ProceduralGraph);
    CHECK(std::string(player::to_string(player::Category::ProceduralGraph)) == "procedural graph");
}

TEST_CASE("validate: scripts that name deprecated API symbols are warnings with the line (ADR-1192)") {
    script::detail::ScopedApiDeprecations scoped({{"json.encode", "1.3", "json.write", ""}});
    TempDir tmp("gamut_validate_deprecated");
    const fs::Path dir = tmp.path / "game";
    REQUIRE(project::Project::create(dir, "Deprecated", "2d").ok());
    REQUIRE(fs::write_text_atomic(dir / "assets" / "scripts" / "old.luau", "local s = 1\nprint(json.encode(s))\n").ok());
    auto r = player::validate_project(dir);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    CHECK(r->ok()); // warnings only
    REQUIRE(r->warnings() == 1);
    const auto* d = find(*r, "json.encode is deprecated");
    REQUIRE(d);
    CHECK(d->severity == player::Severity::Warning);
    CHECK(d->path == "scripts/old.luau");
    CHECK(d->line().starts_with("warning: scripts/old.luau:2:"));
}

TEST_CASE("validate: variables a script declares stay out of the process-wide registry (ADR-1707)") {
    TempDir tmp("gamut_validate_cvars");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Cvars", "3d");
    REQUIRE(created.ok());
    REQUIRE(fs::write_text_atomic(dir / "assets" / "scripts" / "tune.luau",
                                  "cvar.add(\"g.validate_leak\", 3, \"tunable\")\nreturn {}\n")
                .ok());
    {
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        const scene::Entity e = s.create("Tuner");
        s.world().add<script::ScriptComponent>(e).script = "scripts/tune.luau";
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    CHECK_FALSE(find(*r, "tune.luau"));
    CHECK(cvar::global().find("g.validate_leak") == nullptr);
}

TEST_CASE("validate: canvases name style sheets that load, and rules a sheet skips are warnings (ADR-2513)") {
    TempDir tmp("gamut_validate_style");
    const fs::Path dir = tmp.path / "game";
    auto created = project::Project::create(dir, "Styled", "3d");
    REQUIRE(created.ok());
    const fs::Path assets = dir / "assets";
    REQUIRE(fs::write_text_atomic(assets / "ui" / "menu.vstyle", "Button { background: #223; }\nText { colour: red; }\n").ok());
    {
        scene::Scene s;
        auto path = created->startup_scene_path();
        REQUIRE(path.ok());
        REQUIRE(s.load_file(*path).ok());
        s.world().add<gameui::UiCanvasComponent>(s.create("Menu")).style_sheet = "ui/menu.vstyle";
        s.world().add<gameui::UiCanvasComponent>(s.create("Hud")).style_sheet = "ui/hud.vstyle";
        REQUIRE(s.save_file(*path).ok());
    }
    auto r = player::validate_project(*created);
    REQUIRE(r.ok());
    for (const auto& d : r->diagnostics) MESSAGE(d.line());
    const auto* skipped = find(*r, "entity 'Menu': ui/menu.vstyle:2: unknown property 'colour'");
    REQUIRE(skipped);
    CHECK(skipped->severity == player::Severity::Warning);
    CHECK(skipped->entity_name == "Menu");
    const auto* missing = find(*r, "entity 'Hud': style sheet ui/hud.vstyle");
    REQUIRE(missing);
    CHECK(missing->severity == player::Severity::Error);
}
