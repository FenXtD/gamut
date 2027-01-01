// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/project/project.hpp"
#include "gamut/project/starter_materials.hpp"
#include "gamut/procgen/tree.hpp"
#include "gamut/assets/material.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/texture_compression.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"
#include "gamut/net/net.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <ostream>
#include <set>

using namespace gamut;
namespace sfs = std::filesystem;

namespace {
sfs::path temp_dir(const char* tag) {
    return sfs::temp_directory_path() / (std::string("gamut_") + tag + "_" + Uuid::generate().to_string().substr(0, 8));
}
} // namespace

TEST_CASE("gameplay: fixed and variable phases, built-in behaviours") {
    project::register_components();
    scene::Scene s;
    const auto e = s.create("spinner");
    s.world().add<gameplay::RotatorComponent>(e) = {{0, 1, 0}, 90.0f};
    const auto o = s.create("bob");
    s.world().get<scene::Transform>(o)->position = {1, 2, 3};
    s.world().add<gameplay::OscillatorComponent>(o) = {{0, 1, 0}, 0.25f, 0.0f, {}, false};

    gameplay::Simulation sim(1.0f / 50.0f);
    gameplay::add_builtin_systems(sim);
    int fixed = 0, update = 0;
    sim.add_system("count.fixed", gameplay::Phase::FixedUpdate, [&](scene::Scene&, const gameplay::FrameTime&) { ++fixed; });
    sim.add_system("count.update", gameplay::Phase::Update, [&](scene::Scene&, const gameplay::FrameTime&) { ++update; });
    for (int i = 0; i < 10; ++i) sim.tick(s, 0.1f); // 1 s total
    CHECK(update == 10);
    CHECK(fixed == 50);
    // 90 deg/s for 1 s around Y: forward (0,0,-1) → (-1,0,0).
    const math::Vec3 f = s.world().get<scene::Transform>(e)->rotation.rotate({0, 0, -1});
    CHECK(f.x == doctest::Approx(-1.0f).epsilon(0.01));
    CHECK(f.z == doctest::Approx(0.0f).scale(1).epsilon(0.01));
    // sin(2*pi*0.25*1.0) = 1 → y = 2 + 1.
    CHECK(s.world().get<scene::Transform>(o)->position.y == doctest::Approx(3.0f).epsilon(0.01));
    CHECK(s.world().get<scene::Transform>(o)->position.x == doctest::Approx(1.0f));
    // Disabled systems do not run.
    sim.find("count.update")->enabled = false;
    sim.tick(s, 0.1f);
    CHECK(update == 10);

    // Behaviour components serialize by name and round-trip.
    const auto doc = s.save();
    scene::Scene t;
    REQUIRE(t.load(doc).ok());
    const auto* r = t.world().get<gameplay::RotatorComponent>(t.find_by_name("spinner"));
    REQUIRE(r);
    CHECK(r->degrees_per_second == doctest::Approx(90.0f));
}

TEST_CASE("project: create from every template, reopen, sandboxing") {
    project::register_components();
    for (const auto& tpl : project::all_templates()) {
        CAPTURE(tpl.id);
        const auto dir = temp_dir("proj");
        auto p = project::Project::create(dir, "My Game", tpl.id);
        REQUIRE(p.ok());
        CHECK(project::Project::is_project_dir(dir));
        CHECK(sfs::is_directory(dir / "assets"));
        CHECK(sfs::is_regular_file(dir / ".gitignore"));
        auto reopened = project::Project::open(dir / "gamut.project");
        REQUIRE(reopened.ok());
        CHECK(reopened->settings().name == "My Game");
        CHECK(reopened->settings().template_id == tpl.id);
        CHECK(reopened->scenes() == std::vector<std::string>{"scenes/main.vscene"});
        auto scene_path = reopened->startup_scene_path();
        REQUIRE(scene_path.ok());
        scene::Scene s;
        REQUIRE(s.load_file(*scene_path).ok());
        CHECK(s.size() > (tpl.id.starts_with("empty") ? 1u : 4u)); // the empty templates: camera + sun
        bool camera = false;
        s.world().each<scene::CameraComponent>([&](const scene::CameraComponent&) { camera = true; });
        CHECK(camera);
        // No unknown components: every template component is registered.
        bool unknown = false;
        s.world().each<scene::UnknownComponents>([&](const scene::UnknownComponents&) { unknown = true; });
        CHECK_FALSE(unknown);
        CHECK_FALSE(reopened->resolve("../outside").ok());
        CHECK(reopened->relative(dir / "assets" / "a.png") == "assets/a.png");
        CHECK(reopened->relative(dir.parent_path()).empty());
        // A non-empty folder is refused.
        CHECK_FALSE(project::Project::create(dir, "Again", tpl.id).ok());
        sfs::remove_all(dir);
    }
    CHECK_FALSE(project::Project::create(temp_dir("bad"), "X", "nope").ok());
}

TEST_CASE("project: unknown settings keys survive a save") {
    const auto dir = temp_dir("keys");
    auto p = project::Project::create(dir, "Keys", "2d");
    REQUIRE(p.ok());
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    json::Value plugin = json::Value::object();
    plugin.set("x", 5);
    doc->set("plugin_settings", std::move(plugin));
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    q->settings().name = "Renamed";
    REQUIRE(q->save().ok());
    auto r = project::Project::open(dir);
    REQUIRE(r.ok());
    CHECK(r->settings().name == "Renamed");
    CHECK(r->settings().extra["plugin_settings"]["x"].as_int(0) == 5);
    sfs::remove_all(dir);
}

TEST_CASE("project: collision layer names and matrix round-trip and validate (ADR-0505)") {
    const auto dir = temp_dir("layers");
    auto p = project::Project::create(dir, "Layers", "3d");
    REQUIRE(p.ok());
    auto& s = p->settings();
    CHECK(s.physics_layer_names[0] == "Default");
    CHECK(project::physics_layers_collide(s, 3, 7));
    {
        auto text = fs::read_text(dir / "gamut.project");
        REQUIRE(text.ok());
        CHECK(text->find("\"physics\"") == std::string::npos); // defaults are not written
    }
    CHECK(project::validate_physics_layer_name(s, 3, "Enemies").ok());
    CHECK_FALSE(project::validate_physics_layer_name(s, 3, "Default").ok()); // taken by layer 0
    CHECK_FALSE(project::validate_physics_layer_name(s, 3, "42").ok());
    CHECK_FALSE(project::validate_physics_layer_name(s, 3, "a/b").ok());
    CHECK_FALSE(project::validate_physics_layer_name(s, 3, " pad").ok());
    CHECK_FALSE(project::validate_physics_layer_name(s, 16, "x").ok());
    s.physics_layer_names[3] = "Enemies";
    s.physics_layer_names[5] = "Player Bullets";
    project::set_physics_layers_collide(s, 3, 5, false);
    CHECK_FALSE(project::physics_layers_collide(s, 5, 3)); // symmetric
    CHECK(project::physics_layer_index(s, "Player Bullets") == 5);
    CHECK(project::physics_layer_index(s, "9") == 9);
    CHECK(project::physics_layer_index(s, "16") == -1);
    CHECK(project::physics_layer_index(s, "Nope") == -1);
    CHECK(project::physics_layer_label(s, 3) == "3 Enemies");
    CHECK(project::physics_layer_label(s, 4) == "4");
    REQUIRE(p->save().ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    CHECK(q->settings().physics_layer_names[5] == "Player Bullets");
    CHECK_FALSE(project::physics_layers_collide(q->settings(), 3, 5));
    CHECK(project::physics_layers_collide(q->settings(), 3, 4));
    CHECK_FALSE(q->settings().extra.find("physics"));

    // Version 1 files (collision_matrix) migrate on load: a one-sided matrix entry means "do not
    // collide"; bad values are refused.
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    doc->set("version", 1);
    json::Value physics = json::Value::object();
    json::Value rows = json::Value::array();
    for (int i = 0; i < 16; ++i) rows.push(json::Value(std::string(i == 1 ? "1101111111111111" : "1111111111111111")));
    physics.set("collision_matrix", std::move(rows));
    doc->set("physics", physics);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    auto r = project::Project::open(dir);
    REQUIRE(r.ok());
    CHECK_FALSE(project::physics_layers_collide(r->settings(), 1, 2));
    CHECK_FALSE(project::physics_layers_collide(r->settings(), 2, 1));
    CHECK(project::physics_layers_collide(r->settings(), 1, 3));
    json::Value bad_rows = json::Value::array();
    bad_rows.push(json::Value("11"));
    physics.set("collision_matrix", std::move(bad_rows));
    doc->set("physics", physics);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    doc->set("version", 2);
    json::Value dup = json::Value::array();
    dup.push(json::Value("Default"));
    dup.push(json::Value("Default"));
    json::Value ph2 = json::Value::object();
    ph2.set("layers", std::move(dup));
    doc->set("physics", std::move(ph2));
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    sfs::remove_all(dir);
}

TEST_CASE("project: version 2 stores ignored layer pairs and migrates version 1 matrices (ADR-2498)") {
    const auto dir = temp_dir("ignore_pairs");
    auto p = project::Project::create(dir, "Pairs", "3d");
    REQUIRE(p.ok());
    auto& s = p->settings();
    s.physics_layer_names[1] = "Player";
    s.physics_layer_names[2] = "Debris";
    project::set_physics_layers_collide(s, 1, 2, false);
    project::set_physics_layers_collide(s, 2, 2, false);
    project::set_physics_layers_collide(s, 0, 7, false); // an unnamed layer is written by number
    REQUIRE(p->save().ok());
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    CHECK((*doc)["version"].as_int() == 2);
    const json::Value& ignore = (*doc)["physics"]["ignore"];
    REQUIRE(ignore.is_array());
    REQUIRE(ignore.size() == 3);
    CHECK(ignore[0][0].as_string() == "Default");
    CHECK(ignore[0][1].as_string() == "7");
    CHECK(ignore[1][0].as_string() == "Player");
    CHECK(ignore[1][1].as_string() == "Debris");
    CHECK(ignore[2][0].as_string() == "Debris");
    CHECK(ignore[2][1].as_string() == "Debris");
    CHECK_FALSE((*doc)["physics"].find("collision_matrix"));
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j) {
            const bool off = (i == 1 && j == 2) || (i == 2 && j == 1) || (i == 2 && j == 2) || (i == 0 && j == 7) || (i == 7 && j == 0);
            CHECK(project::physics_layers_collide(q->settings(), i, j) == !off);
        }

    // A version 1 file with the same matrix becomes the same pairs, through `upgrade` on raw JSON.
    json::Value v1 = *doc;
    v1.set("version", 1);
    json::Value physics = json::Value::object();
    physics.set("layers", (*doc)["physics"]["layers"]);
    json::Value rows = json::Value::array();
    for (int i = 0; i < 16; ++i) {
        std::string row(16, '1');
        for (int j = 0; j < 16; ++j)
            if (!project::physics_layers_collide(q->settings(), i, j)) row[static_cast<std::size_t>(j)] = '0';
        if (i == 1) row[2] = '1'; // one-sided: still ignored
        rows.push(json::Value(row));
    }
    physics.set("collision_matrix", std::move(rows));
    physics.set("future_field", 42); // unknown fields survive the step
    v1.set("physics", std::move(physics));
    json::Value upgraded = v1;
    auto report = project::project_format().upgrade(upgraded);
    REQUIRE(report.ok());
    CHECK(report->applied.size() == 1);
    CHECK(upgraded["version"].as_int() == 2);
    CHECK(json::stringify(upgraded["physics"]["ignore"]) == json::stringify(ignore));
    CHECK(upgraded["physics"]["future_field"].as_int() == 42);
    CHECK_FALSE(upgraded["physics"].find("collision_matrix"));

    // Hand edits: numbers work, unknown names and a leftover matrix in version 2 are refused.
    json::Value edited = *doc;
    json::Value ph = edited["physics"];
    json::Value pairs = json::Value::array();
    json::Value numeric = json::Value::array();
    numeric.push(json::Value(3));
    numeric.push(json::Value("Player"));
    pairs.push(std::move(numeric));
    ph.set("ignore", pairs);
    edited.set("physics", ph);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(edited)).ok());
    auto r = project::Project::open(dir);
    REQUIRE(r.ok());
    CHECK_FALSE(project::physics_layers_collide(r->settings(), 1, 3));
    CHECK(project::physics_layers_collide(r->settings(), 1, 2));
    json::Value unknown = json::Value::array();
    unknown.push(json::Value("Player"));
    unknown.push(json::Value("Ghosts"));
    json::Value bad_pairs = json::Value::array();
    bad_pairs.push(std::move(unknown));
    ph.set("ignore", std::move(bad_pairs));
    edited.set("physics", ph);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(edited)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    ph.set("ignore", json::Value::array());
    ph.set("collision_matrix", json::Value::array());
    edited.set("physics", ph);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(edited)).ok());
    auto leftover = project::Project::open(dir);
    REQUIRE_FALSE(leftover.ok());
    CHECK(leftover.error().message.find("gamut migrate") != std::string::npos);
    sfs::remove_all(dir);
}

TEST_CASE("project: rendering quality settings round-trip and validate") {
    const auto dir = temp_dir("quality");
    auto p = project::Project::create(dir, "Quality", "3d");
    REQUIRE(p.ok());
    CHECK(p->settings().render_quality == "auto");
    CHECK(p->settings().render_scale == 0.0f);
    p->settings().render_quality = "low";
    p->settings().render_scale = 0.5f;
    CHECK(p->settings().target_fps == 0);
    p->settings().target_fps = 30;
    p->settings().dynamic_resolution_min = 0.6f;
    CHECK(p->settings().temporal_upscale);
    p->settings().temporal_upscale = false;
    REQUIRE(p->save().ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    CHECK(q->settings().render_quality == "low");
    CHECK(q->settings().render_scale == 0.5f);
    CHECK(q->settings().target_fps == 30);
    CHECK(q->settings().dynamic_resolution_min == doctest::Approx(0.6f));
    CHECK_FALSE(q->settings().temporal_upscale);
    CHECK_FALSE(q->settings().extra.find("rendering")); // a known key, not preserved as "extra"
    CHECK(q->settings().mobile_quality == "auto"); // device-class selection by default (ADR-0127)
    CHECK(q->settings().mobile_target_fps == 30);
    CHECK(q->settings().background_fps == 30); // ADR-1525 default
    q->settings().mobile_quality = "low";
    q->settings().mobile_target_fps = 0;
    q->settings().background_fps = 0;
    CHECK(q->settings().asset_budget_mb == -1); // auto by default (ADR-0302)
    q->settings().asset_budget_mb = 0;           // an explicit "unlimited" is saved and kept
    REQUIRE(q->save().ok());
    {
        auto z = project::Project::open(dir);
        REQUIRE(z.ok());
        CHECK(z->settings().asset_budget_mb == 0);
    }
    q->settings().asset_budget_mb = 512;
    CHECK_FALSE(q->settings().texture_streaming);
    q->settings().texture_streaming = true;
    REQUIRE(q->save().ok());
    auto m = project::Project::open(dir);
    REQUIRE(m.ok());
    CHECK(m->settings().mobile_quality == "low");
    CHECK(m->settings().mobile_target_fps == 0);
    CHECK(m->settings().background_fps == 0);
    CHECK(m->settings().asset_budget_mb == 512);
    CHECK(m->settings().texture_streaming);
    // rendering.texture_budget_mb (ADR-1648): off by default, saved when set, validated.
    CHECK(m->settings().texture_budget_mb == 0.0);
    CHECK(fs::read_text(m->file()).value().find("texture_budget_mb") == std::string::npos);
    m->settings().texture_budget_mb = 40.5;
    REQUIRE(m->save().ok());
    {
        auto t = project::Project::open(dir);
        REQUIRE(t.ok());
        CHECK(t->settings().texture_budget_mb == 40.5);
        const std::string text = fs::read_text(t->file()).value();
        for (const char* bad : {"-1", "\"big\"", "2000000"}) {
            CAPTURE(bad);
            std::string broken = text;
            const auto at = broken.find("40.5");
            REQUIRE(at != std::string::npos);
            broken.replace(at, 4, bad);
            REQUIRE(fs::write_text_atomic(t->file(), broken).ok());
            auto e = project::Project::open(dir);
            REQUIRE_FALSE(e.ok());
            CHECK(e.error().message.find("texture_budget_mb") != std::string::npos);
        }
        REQUIRE(fs::write_text_atomic(t->file(), text).ok());
    }

    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    json::Value bad = json::Value::object();
    bad.set("quality", "cinematic");
    doc->set("rendering", bad);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    bad.set("quality", "medium");
    bad.set("render_scale", 9.0);
    doc->set("rendering", bad);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    bad.set("render_scale", 1.0);
    bad.set("target_fps", -5);
    doc->set("rendering", bad);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    bad.set("target_fps", 0);
    bad.set("asset_budget_mb", -2);
    doc->set("rendering", bad);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    sfs::remove_all(dir);
}

TEST_CASE("project: 3D template ships an Environment that round-trips") {
    project::register_components();
    scene::Scene s;
    REQUIRE(project::build_template_scene("3d", s).ok());
    const gameplay::EnvironmentComponent* found = nullptr;
    s.world().each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) { found = &e; });
    REQUIRE(found);
    CHECK(found->shadow_distance == 30.0f);
    const std::string text = json::stringify(s.save());
    scene::Scene t;
    REQUIRE(t.load(json::parse(text).value()).ok());
    int count = 0;
    t.world().each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) {
        ++count;
        CHECK(e.bloom_intensity == doctest::Approx(0.04f));
        CHECK(e.tonemapper == gameplay::EnvironmentComponent::Tonemapper::Aces);
    });
    CHECK(count == 1);
    // Enum values are validated on load.
    std::string broken = text;
    const auto pos = broken.find("\"aces\"");
    REQUIRE(pos != std::string::npos);
    broken.replace(pos, 6, "\"warm\"");
    scene::Scene u;
    CHECK_FALSE(u.load(json::parse(broken).value()).ok());
}

TEST_CASE("project: recent projects list") {
    const auto file = temp_dir("recent") / "recent.json";
    {
        project::RecentProjects r(file);
        CHECK(r.entries().empty());
        r.add("/a");
        r.add("/b");
        r.add("/a");
        REQUIRE(r.save().ok());
    }
    project::RecentProjects r(file);
    REQUIRE(r.entries().size() == 2);
    CHECK(r.entries()[0] == fs::Path("/a"));
    sfs::remove_all(file.parent_path());
}

namespace {
struct TemplateRun {
    scene::Scene scene;
    std::unique_ptr<script::ScriptHost> host;
    std::unique_ptr<physics::PhysicsWorld> physics;
    std::unique_ptr<assets::AssetDatabase> db;
    std::unique_ptr<animation::AnimationSystem> animation;
    std::unique_ptr<particles::ParticleSystem> particles;
    std::unique_ptr<navigation::NavigationSystem> navigation;
    std::unique_ptr<ai::AiSystem> ai;
    std::unique_ptr<sequencer::SequencerSystem> sequencer;
    std::unique_ptr<audio::AudioEngine> audio;
    gameplay::Simulation sim;
    gameplay::ManualInput input;
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            sim.tick(scene, 1.0f / 60.0f);
            input.end_frame();
        }
    }
    math::Vec3 pos(const char* name) {
        const auto e = scene.find_by_name(name);
        REQUIRE_FALSE(e.is_null());
        return scene.world().get<scene::Transform>(e)->position;
    }
    std::string text(const char* name) {
        const auto e = scene.find_by_name(name);
        REQUIRE_FALSE(e.is_null());
        const auto* t = scene.world().get<gameui::UiTextComponent>(e);
        REQUIRE(t);
        return t->text;
    }
    bool ui_visible(const char* name) {
        const auto e = scene.find_by_name(name);
        REQUIRE_FALSE(e.is_null());
        return scene.world().get<gameui::UiRectComponent>(e)->visible;
    }
    // Presses and releases the left mouse button at a point (pixels, 1280x720 headless).
    void click_at(math::Vec2 p) {
        input.set_mouse_position(p);
        input.set_mouse(0, true);
        frames(1);
        input.set_mouse(0, false);
        frames(1);
    }
};

std::unique_ptr<TemplateRun> start_template(const char* id, const sfs::path& dir, bool create = true, std::uint64_t seed = 0) {
    project::register_components();
    auto p = create ? project::Project::create(dir, "Scripted", id) : project::Project::open(dir);
    REQUIRE(p.ok());
    auto r = std::make_unique<TemplateRun>();
    auto path = p->startup_scene_path();
    REQUIRE(path.ok());
    REQUIRE(r->scene.load_file(*path).ok());
    script::HostOptions o;
    o.assets_root = dir / "assets";
    o.input_map = p->settings().input;
    o.save_directory = p->dev_save_directory();
    o.save_version = p->settings().save_version;
    o.random_seed = seed;
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    r->host = std::move(h).value();
    gameplay::add_builtin_systems(r->sim);
    gameui::add_ui_systems(r->sim);
    script::add_script_systems(r->sim, *r->host);
    auto w = physics::PhysicsWorld::create();
    REQUIRE(w.ok());
    r->physics = std::move(w).value();
    physics::add_physics_systems(r->sim, *r->physics);
    // Clips come from the project's asset database (imported on demand, no GPU needed).
    auto db = assets::AssetDatabase::open(dir);
    REQUIRE(db.ok());
    r->db = std::move(db).value();
    animation::AnimationSettings anim;
    anim.provider = assets::animation_provider(*r->db);
    anim.controllers = animation::directory_loader(r->db->assets_dir());
    r->animation = std::make_unique<animation::AnimationSystem>(anim);
    animation::add_animation_systems(r->sim, *r->animation);
    r->particles = std::make_unique<particles::ParticleSystem>();
    particles::add_particle_systems(r->sim, *r->particles);
    r->navigation = std::make_unique<navigation::NavigationSystem>();
    navigation::add_navigation_systems(r->sim, *r->navigation);
    r->ai = std::make_unique<ai::AiSystem>(ai::directory_loader(dir / "assets"));
    ai::add_ai_systems(r->sim, *r->ai);
    r->sequencer = std::make_unique<sequencer::SequencerSystem>(sequencer::directory_loader(dir / "assets"));
    sequencer::add_sequencer_systems(r->sim, *r->sequencer);
    audio::EngineOptions ao;
    ao.assets_root = dir / "assets";
    ao.null_device = true;
    auto a = audio::AudioEngine::create(ao);
    REQUIRE(a.ok());
    r->audio = std::move(a).value();
    audio::add_audio_systems(r->sim, *r->audio);
    r->sim.input = &r->input;
    return r;
}
} // namespace

TEST_CASE("templates: 2D platformer is playable through its scripts") {
    const auto dir = temp_dir("tpl2d");
    auto r = start_template("2d", dir);
    r->frames(30); // settle: the player starts on the ground
    CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
    CHECK(r->host->stats().instances == 5); // player + 3 coins + HUD
    CHECK(r->text("Coin Counter") == "Coins 0 / 3");
    CHECK(r->audio->is_playing(r->scene.find_by_name("Music"))); // looping streamed music
    CHECK(r->audio->stats().one_shots == 0);
    // Run right: the player stops at the right wall and collects the coin on the ground.
    r->input.set_key("D", true);
    r->frames(300);
    CHECK(r->pos("Player").x == doctest::Approx(8.8f - 0.43f).epsilon(2e-3)); // capsule radius 0.43
    CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
    CHECK(r->scene.find_by_name("Coin 3").is_null());
    CHECK_FALSE(r->scene.find_by_name("Coin 1").is_null());
    CHECK(r->text("Coin Counter") == "Coins 1 / 3");
    CHECK(r->audio->stats().one_shots == 1); // coin pickup sound
    // The pickup burst came from the shared Sparkles emitter; remaining coins still glitter.
    CHECK(particles::status(r->scene, r->scene.find_by_name("Sparkles")).emitted == 28);
    CHECK(particles::status(r->scene, r->scene.find_by_name("Glitter")).alive > 0);
    r->input.set_key("D", false);
    // Jump: rises, then lands back on the ground.
    r->input.set_key("Space", true);
    r->frames(10);
    r->input.set_key("Space", false);
    CHECK(r->pos("Player").y > -1.5f);
    CHECK(r->audio->stats().one_shots == 2); // + jump sound (the mixer is not pulled, so none finished)
    r->frames(120);
    CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
    // Walk left under the low platform, jump onto it and collect Coin 1.
    r->input.set_key("A", true);
    r->frames(60); // x ~ 2.55
    r->input.set_key("A", false);
    r->frames(2);
    const float x = r->pos("Player").x;
    CAPTURE(x);
    r->input.set_key("Left", true);
    r->frames(40);   // to x ~ -1.4, past the platform's left edge
    r->input.set_key("Left", false);
    r->input.set_key("Space", true);
    r->input.set_key("Right", true);
    r->frames(25);   // jump up and right onto the platform
    r->input.set_key("Space", false);
    r->frames(60);
    r->input.set_key("Right", false);
    r->frames(30);
    CHECK(r->scene.find_by_name("Coin 1").is_null());
    CHECK(r->text("Coin Counter") == "Coins 2 / 3");
    CHECK_FALSE(r->ui_visible("Win Banner"));
    // The lantern hangs from its bracket on a live revolute joint.
    const scene::Entity lantern = r->scene.find_by_name("Lantern");
    CHECK(r->physics->joint_state(lantern).active);
    CHECK(r->pos("Lantern").y == doctest::Approx(1.5f).epsilon(2e-2));
    // One-way ledge: from the ground directly below, jump up through it and land on top...
    const scene::Entity player = r->scene.find_by_name("Player");
    r->scene.world().get<scene::Transform>(player)->position = {2.5f, -2.55f, 0};
    r->frames(30);
    REQUIRE(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
    r->input.set_key("Space", true);
    r->frames(5);
    r->input.set_key("Space", false);
    r->frames(90);
    CHECK(r->pos("Player").y == doctest::Approx(-0.8f + 0.45f).epsilon(2e-2));
    CHECK(r->physics->character_state(player).grounded);
    // ...then hold S to drop back through to the ground.
    r->input.set_key("S", true);
    r->frames(5);
    r->input.set_key("S", false);
    r->frames(60);
    CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: the No-Code Platformer plays with behaviours alone") {
    const auto dir = temp_dir("tplnocode");
    auto r = start_template("nocode", dir);
    r->frames(30);
    CHECK(r->host->stats().instances == 0); // not a single script
    const math::Vec3 start = r->pos("Player");
    CHECK(start.y == doctest::Approx(-2.55f).epsilon(2e-2));
    CHECK(r->audio->is_playing(r->scene.find_by_name("Music")));
    const auto rules = [&] {
        const auto* g = r->scene.world().get<script::GameRulesComponent>(r->scene.find_by_name("Game Rules"));
        REQUIRE(g);
        return *g;
    };
    CHECK(rules().lives_left == 3);
    CHECK_FALSE(r->scene.find_by_name("HUD (GameRules)").is_null());
    CHECK(r->scene.world().count<script::JumpPadComponent>() == 1);
    {
        // The game opens on its title and waits for Space.
        CHECK(gameplay::game_paused(r->scene));
        const scene::Entity banner = r->scene.find_by_name("Banner");
        REQUIRE_FALSE(banner.is_null());
        CHECK(r->scene.world().get<gameui::UiTextComponent>(banner)->text == "Slime Hills");
        r->input.set_key("Space", true);
        r->frames(3);
        r->input.set_key("Space", false);
        r->frames(5);
        CHECK_FALSE(gameplay::game_paused(r->scene));
        CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(2e-2)); // starting did not jump
    }
    {
        // The welcome sign next to the start says hello straight away.
        const scene::Entity m = r->scene.find_by_name("Message (Trigger)");
        REQUIRE_FALSE(m.is_null());
        CHECK(r->scene.world().get<gameui::UiRectComponent>(r->scene.children(m).front())->visible);
    }
    // Run right: the first coin sits on the ground in the way.
    r->input.set_key("D", true);
    r->frames(90);
    CHECK(r->pos("Player").x > start.x + 4);
    CHECK(r->scene.find_by_name("Coin 1").is_null());
    CHECK(rules().score >= 1);
    CHECK(r->audio->stats().one_shots >= 1);
    // A jump plays its sound and leaves the ground.
    const auto shots = r->audio->stats().one_shots;
    r->input.set_key("Space", true);
    r->frames(8);
    r->input.set_key("Space", false);
    CHECK(r->pos("Player").y > -2.0f);
    CHECK(r->audio->stats().one_shots == shots + 1);
    r->input.set_key("D", false);
    r->frames(120);
    CHECK(rules().state == script::GameState::Playing);
    CHECK_FALSE(r->scene.find_by_name("Player").is_null());
    // Falling into a pit costs a life and respawns at the start.
    r->scene.world().get<scene::Transform>(r->scene.find_by_name("Player"))->position = {15.5f, -5, 0};
    r->frames(90);
    CHECK(rules().lives_left == 2);
    CHECK(r->pos("Player").x < 0);
    // The lift carries the player standing on it.
    {
        const scene::Entity lift = r->scene.find_by_name("Moving Platform");
        REQUIRE_FALSE(lift.is_null());
        const float x0 = r->pos("Moving Platform").x;
        r->scene.world().get<scene::Transform>(r->scene.find_by_name("Player"))->position = {x0, 0.1f, 0};
        r->frames(20); // lands on it
        float lo = 1e9f, hi = -1e9f;
        for (int i = 0; i < 12; ++i) {
            r->frames(10);
            const float lx = r->pos("Moving Platform").x;
            lo = std::min(lo, lx);
            hi = std::max(hi, lx);
            CHECK(std::abs(r->pos("Player").x - lx) < 0.8f);
            CHECK(r->pos("Player").y > -0.6f);
        }
        CHECK(hi - lo > 1.0f); // it moved
    }
    // Touching the flag wins the level.
    r->scene.world().get<scene::Transform>(r->scene.find_by_name("Player"))->position = {54, -2.5f, 0};
    r->input.set_key("D", true);
    r->frames(60);
    CHECK(rules().state == script::GameState::Won);
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: 3D templates ship the CC0 starter materials and HDR sky (ADR-0197)") {
    project::register_components();
    for (const char* id : {"3d", "nocode3d", "multiplayer"}) {
        CAPTURE(id);
        const auto files = project::template_files(id);
        const auto find = [&](std::string_view path) -> const project::TemplateFile* {
            for (const auto& f : files)
                if (f.path == path) return &f;
            return nullptr;
        };
        for (std::size_t i = 0; i < static_cast<std::size_t>(project::StarterMaterial::Count); ++i) {
            const auto& info = project::starter_material(static_cast<project::StarterMaterial>(i));
            CAPTURE(info.id);
            const auto* vmat = find(info.material_path);
            REQUIRE(vmat);
            REQUIRE(find(std::string(info.material_path) + ".meta"));
            auto parsed = json::parse(vmat->content);
            REQUIRE(parsed.ok());
            auto mat = assets::MaterialAsset::from_json(*parsed);
            REQUIRE(mat.ok());
            const bool crate = static_cast<project::StarterMaterial>(i) == project::StarterMaterial::Crate;
            CHECK(mat->triplanar == !crate); // the crate keeps mesh UVs so moving bodies keep their texture
            CHECK_FALSE(mat->base_color_texture.is_nil());
            CHECK_FALSE(mat->normal_texture.is_nil());
            CHECK(mat->occlusion_strength == doctest::Approx(1.0f));
            const std::string set = crate ? "planks" : std::string(info.id);
            if (crate) CHECK(mat->base_color_texture == assets::MaterialAsset::from_json(*json::parse(find(project::starter_material(project::StarterMaterial::Planks).material_path)->content))->base_color_texture);
            for (const char* suffix : {"_color.jpg", "_normal.jpg", "_orm.jpg"}) {
                const auto* tex = find("assets/textures/starter/" + set + suffix);
                REQUIRE(tex);
                CHECK(tex->content.size() > 4000); // real 1K JPEGs, not placeholders (a flat metal ORM is ~6 KB)
                CHECK(static_cast<unsigned char>(tex->content[0]) == 0xFF);
                // ADR-0470: BC7 at import; ASTC is added by an Android export.
                const auto* meta = find("assets/textures/starter/" + set + suffix + ".meta");
                REQUIRE(meta);
                auto m = json::parse(meta->content);
                REQUIRE(m.ok());
                CHECK((*m)["settings"]["compression"].as_string_or("") == "bc7");
            }
        }
        const auto* sky = find(project::kStarterSkyPath);
        REQUIRE(sky);
        CHECK(sky->content.starts_with("#?RADIANCE"));
        scene::Scene s;
        REQUIRE(project::build_template_scene(id, s).ok());
        Uuid env_map;
        s.world().each<gameplay::EnvironmentComponent>([&](gameplay::EnvironmentComponent& env) { env_map = env.environment_map; });
        CHECK(env_map == project::starter_sky_uuid());
    }
    // The no-code level's scenery is surfaced with them.
    scene::Scene s;
    REQUIRE(project::build_template_scene("nocode3d", s).ok());
    const auto material_of = [&](std::string_view name) {
        const auto* m = s.world().get<scene::MeshRendererComponent>(s.find_by_name(name));
        REQUIRE(m);
        return m->material_asset;
    };
    CHECK(material_of("Start Island") == project::starter_material_uuid(project::StarterMaterial::Rock));
    CHECK(material_of("Start Island Turf") == project::starter_material_uuid(project::StarterMaterial::Grass));
    CHECK(material_of("Bridge") == project::starter_material_uuid(project::StarterMaterial::Planks));
    CHECK(material_of("Turret") == project::starter_material_uuid(project::StarterMaterial::Metal));
    CHECK(s.world().get<physics::ColliderComponent>(s.find_by_name("Start Island Turf")) == nullptr); // visual only
    // The 3D template: static steps are rock, the moving gate and crates use the mesh-UV crate material.
    scene::Scene s3;
    REQUIRE(project::build_template_scene("3d", s3).ok());
    const auto material_3d = [&](std::string_view name) {
        const auto* m = s3.world().get<scene::MeshRendererComponent>(s3.find_by_name(name));
        REQUIRE(m);
        return m->material_asset;
    };
    CHECK(material_3d("Step 1") == project::starter_material_uuid(project::StarterMaterial::Rock));
    CHECK(material_3d("Gate") == project::starter_material_uuid(project::StarterMaterial::Crate));
    CHECK(material_3d("Crate 1") == project::starter_material_uuid(project::StarterMaterial::Crate));
}

TEST_CASE("templates: there is no separate Hybrid template; 2.5D is built from the 3D ones (ADR-1281)") {
    for (const auto& t : project::templates()) CHECK(t.id != "hybrid");
    scene::Scene s;
    CHECK_FALSE(project::build_template_scene("hybrid", s).ok());
}

TEST_CASE("templates: the No-Code 3D Adventure plays with behaviours alone") {
    const auto dir = temp_dir("tplnocode3d");
    auto r = start_template("nocode3d", dir);
    r->frames(30);
    CHECK(r->host->stats().instances == 0); // not a single script
    const scene::Entity player = r->scene.find_by_name("Player");
    const math::Vec3 start = r->pos("Player");
    CHECK(start.y == doctest::Approx(0).epsilon(0.05));
    CHECK(r->audio->is_playing(r->scene.find_by_name("Music")));
    const auto rules = [&] {
        const auto* g = r->scene.world().get<script::GameRulesComponent>(r->scene.find_by_name("Game Rules"));
        REQUIRE(g);
        return *g;
    };
    CHECK(rules().lives_left == 3);
    CHECK(gameplay::game_paused(r->scene)); // on the title screen
    r->input.set_key("Space", true);
    r->frames(3);
    r->input.set_key("Space", false);
    r->frames(5);
    CHECK_FALSE(gameplay::game_paused(r->scene));
    // W walks away from the camera; the robot's animation controller gets the ground speed.
    r->input.set_key("W", true);
    r->frames(40);
    r->input.set_key("W", false);
    CHECK(r->pos("Player").z < start.z - 2);
    scene::Entity robot;
    for (const scene::Entity c : r->scene.children(player))
        if (r->scene.world().get<scene::Name>(c)->value == "Robot") robot = c;
    REQUIRE_FALSE(robot.is_null());
    auto* anim = animation::system_of(r->scene);
    REQUIRE(anim);
    CHECK(anim->parameter(r->scene, robot, "speed").value_or(0) > 3.0f);
    r->frames(40);
    CHECK(anim->parameter(r->scene, robot, "speed").value_or(1) < 0.5f);
    // Space jumps.
    const float ground_y = r->pos("Player").y;
    float peak = ground_y;
    r->input.set_key("Space", true);
    r->frames(1);
    r->input.set_key("Space", false);
    for (int i = 0; i < 30; ++i) {
        r->frames(1);
        peak = std::max(peak, r->pos("Player").y);
    }
    CHECK(peak > ground_y + 1.0f);
    // Walking into a coin scores.
    r->frames(30); // land first
    r->scene.world().get<scene::Transform>(player)->position = {-2.5f, 0, 0.2f};
    r->input.set_key("W", true);
    r->frames(40);
    r->input.set_key("W", false);
    CHECK(r->scene.find_by_name("Coin 1").is_null());
    CHECK(rules().score >= 1);
    // The guard patrols its island and turns at the edge instead of walking into the lava.
    float guard_min = 1e9f, guard_max = -1e9f;
    for (int i = 0; i < 240; ++i) {
        r->frames(1);
        guard_min = std::min(guard_min, r->pos("Guard Robot").x);
        guard_max = std::max(guard_max, r->pos("Guard Robot").x);
    }
    CHECK(guard_max - guard_min > 3.0f);
    CHECK(guard_min > -6.0f); // turned at the island's edge
    CHECK(r->pos("Guard Robot").y > -0.5f);
    // Falling into the lava costs a life and respawns at the start.
    r->scene.world().get<scene::Transform>(player)->position = {6, 0, -8};
    r->frames(120);
    CHECK(rules().lives_left == 2);
    CHECK(r->pos("Player").z > -3);
    // Reaching the gold gate wins.
    r->scene.world().get<scene::Transform>(player)->position = {0, 0, -35};
    r->input.set_key("W", true);
    r->frames(60);
    CHECK(rules().state == script::GameState::Won);
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: HUD controls panel toggles with its button and H; the 2D banner shows on completion") {
    for (const char* id : {"2d", "3d"}) {
        CAPTURE(id);
        const auto dir = temp_dir(id[0] == '2' ? "tplhud2d" : "tplhud3d");
        auto r = start_template(id, dir);
        r->frames(2);
        CHECK(r->ui_visible("Controls Panel"));
        // Audio effects: the 3D yard sends its Sfx to the reverb; the 2D level starts dry.
        CHECK(r->audio->bus_reverb_send(audio::Bus::Sfx) == doctest::Approx(id[0] == '3' ? 0.18f : 0.0f));
        CHECK(r->audio->bus_lowpass(audio::Bus::Music) == 0.0f);
        // The button: anchored top-right, 164x52 at 24 px from the edges of the 1280x720 screen.
        const scene::Entity help = r->scene.find_by_name("Help Button");
        const auto* st = r->scene.world().get<gameui::UiStateComponent>(help);
        REQUIRE(st);
        CHECK(st->rect.x == doctest::Approx(1280 - 24 - 164));
        CHECK(st->rect.y == doctest::Approx(24));
        r->click_at({1170, 50});
        CHECK_FALSE(r->ui_visible("Controls Panel"));
        r->click_at({1170, 50});
        CHECK(r->ui_visible("Controls Panel"));
        // A press outside the button does nothing.
        r->click_at({640, 400});
        CHECK(r->ui_visible("Controls Panel"));
        r->input.set_key("H", true);
        r->frames(1);
        r->input.set_key("H", false);
        r->frames(1);
        CHECK_FALSE(r->ui_visible("Controls Panel"));
        if (id[0] == '2') {
            // Collect every coin by moving the player onto each one: the banner appears.
            const scene::Entity player = r->scene.find_by_name("Player");
            for (const char* coin : {"Coin 1", "Coin 2", "Coin 3"}) {
                const math::Vec3 at = r->pos(coin);
                r->scene.world().get<scene::Transform>(player)->position = at;
                r->frames(3);
            }
            CHECK(r->text("Coin Counter") == "Coins 3 / 3");
            CHECK(r->ui_visible("Win Banner"));
            CHECK(r->audio->bus_lowpass(audio::Bus::Music) == doctest::Approx(900.0f)); // muffled under the banner
        }
        CHECK(r->host->stats().errors == 0);
        for (const auto& e : r->host->recent_errors()) MESSAGE(e);
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
}

TEST_CASE("templates: 3D character climbs the steps, jumps and swings the gate") {
    const auto dir = temp_dir("tpl3d_char");
    auto r = start_template("3d", dir);
    r->frames(5);
    const scene::Entity player = r->scene.find_by_name("Player");
    const scene::Entity gate = r->scene.find_by_name("Gate");
    REQUIRE(r->physics->character_state(player).grounded);
    REQUIRE(r->physics->joint_state(gate).active);
    const scene::Entity dust = r->scene.find_by_name("Dust");
    CHECK(particles::status(r->scene, dust).emitted == 0);
    // Jump in place.
    r->input.set_key("Space", true);
    r->frames(1);
    r->input.set_key("Space", false);
    CHECK(particles::status(r->scene, dust).emitted == 14); // take-off puff
    const scene::Entity robot = r->scene.find_by_name("Robot");
    r->frames(1);
    CHECK(r->animation->controller_status(r->scene, robot).state == "Jump"); // the "jump" trigger fired
    // The shared character controller: the one-shot Jump hands over to the Fall loop while airborne, Land
    // plays on touch-down and Locomotion resumes.
    float apex = 0;
    std::set<std::string> states;
    for (int i = 0; i < 90; ++i) {
        r->frames(1);
        apex = std::max(apex, r->pos("Player").y);
        states.insert(r->animation->controller_status(r->scene, robot).state);
    }
    CHECK(apex > 1.5f); // 6 m/s -> 1.83 m
    CHECK(states.count("Fall") == 1);
    CHECK(states.count("Land") == 1);
    CHECK(r->physics->character_state(player).grounded);
    CHECK(particles::status(r->scene, dust).emitted == 24); // + landing puff
    CHECK(r->animation->controller_status(r->scene, robot).state == "Locomotion"); // landed
    // The brazier burns: fire, sparks and smoke are all alive.
    for (const char* fx : {"Fire", "Sparks", "Smoke"}) {
        CAPTURE(fx);
        CHECK(particles::status(r->scene, r->scene.find_by_name(fx)).alive > 0);
    }
    // Walk to the stairs and up all three steps.
    r->input.set_key("W", true);
    r->frames(54); // z 0.5 -> -4
    r->input.set_key("W", false);
    r->input.set_key("A", true);
    r->frames(84); // x 0 -> -7
    r->input.set_key("A", false);
    r->frames(10);
    CHECK(r->pos("Player").y == doctest::Approx(0.9f).epsilon(0.06)); // on top of step 3
    CHECK(r->physics->character_state(player).grounded);
    // Walk back down, then push through the gate.
    r->input.set_key("D", true);
    for (int i = 0; i < 120 && r->pos("Player").x < -4.6f; ++i) r->frames(1);
    r->input.set_key("D", false);
    CHECK(r->pos("Player").x >= -4.6f);
    r->input.set_key("S", true);
    r->frames(150); // z -4 -> past the gate at z = 4
    r->input.set_key("S", false);
    r->frames(10);
    CHECK(r->pos("Player").z > 4.5f);
    CHECK(r->pos("Player").y == doctest::Approx(0.0f).epsilon(0.05)); // back on the ground
    CHECK(std::abs(r->physics->joint_state(gate).angle) > 30.0f);
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: 3D player moves with WASD and the camera follows") {
    const auto dir = temp_dir("tpl3d");
    auto r = start_template("3d", dir);
    r->frames(2);
    const math::Vec3 p0 = r->pos("Player"), c0 = r->pos("Main Camera");
    r->input.set_key("W", true);
    r->frames(60);
    const math::Vec3 p1 = r->pos("Player"), c1 = r->pos("Main Camera");
    CHECK(p1.z < p0.z - 4.0f); // ~5 units/s forward (-Z)
    CHECK(p1.x == doctest::Approx(p0.x));
    CHECK(c1.z < c0.z - 2.0f); // smoothed follow
    // The robot walks while moving and faces the direction of travel (-Z: yaw 180 degrees).
    const scene::Entity robot = r->scene.find_by_name("Robot");
    // Its controller (assets/anim/characters/gamut_locomotion.vanim) blends Locomotion by
    // ground speed: 5 m/s is a run.
    const auto walking = r->animation->status(r->scene, robot);
    CHECK(walking.valid);
    CHECK(walking.controlled);
    CHECK(walking.state == "Locomotion");
    CHECK(walking.animated_nodes > 0);
    const auto moving = r->animation->controller_status(r->scene, robot);
    REQUIRE(moving.weights.size() == 3);
    CHECK(moving.weights[2].clip == "Run");
    CHECK(moving.weights[2].weight > 0.9f);
    CHECK(r->animation->parameter(r->scene, robot, "speed").value_or(0) == doctest::Approx(5.0f).epsilon(0.05));
    const math::Vec3 facing = r->scene.world().get<scene::Transform>(robot)->rotation.rotate({0, 0, 1});
    CHECK(facing.z == doctest::Approx(-1.0f).epsilon(0.01));
    r->frames(240);
    CHECK(r->pos("Player").z == doctest::Approx(-9.0f).epsilon(0.02)); // stops at the bounds
    // Blocked at the bounds: idles.
    CHECK(r->animation->controller_status(r->scene, robot).weights[0].weight == doctest::Approx(1.0f));
    CHECK(r->pos("Player").y == doctest::Approx(0.0f).epsilon(0.05)); // standing on the ground
    // The crate stack fell onto the ground collider and came to rest stacked.
    CHECK(r->pos("Crate 1").y == doctest::Approx(0.3f).epsilon(0.03));
    CHECK(r->pos("Crate 3").y > 1.3f);
    CHECK(r->physics->stats().bodies_3d >= 7);
    // Drive the ball through the stack: the crates get knocked over.
    r->input.set_key("W", false);
    const math::Vec3 crate_before = r->pos("Crate 3");
    r->input.set_key("D", true);
    r->frames(43); // x ~ 3.6, in line with the stack at z=2
    r->input.set_key("D", false);
    r->input.set_key("S", true);
    r->frames(200); // roll +Z from z=-9 through the stack
    r->input.set_key("S", false);
    r->frames(60);
    CAPTURE(r->pos("Player"));
    CHECK(math::length(r->pos("Crate 3") - crate_before) > 0.5f);
    CHECK(r->audio->stats().one_shots >= 1); // falling crates played impact sounds
    CHECK(r->audio->stats().load_errors == 0);
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: gamepads drive the 3D, 2D and multiplayer players through input actions") {
    using gameplay::gamepad_axis_index;
    using gameplay::gamepad_button_index;
    {
        const auto dir = temp_dir("pad3d");
        auto r = start_template("3d", dir);
        r->frames(2);
        const math::Vec3 p0 = r->pos("Player");
        // Full tilt up-right walks at full speed diagonally; half tilt walks slower.
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftX"), 0.7071f);
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftY"), -0.7071f);
        r->frames(30);
        const math::Vec3 p1 = r->pos("Player");
        CHECK(p1.x > p0.x + 0.8f);
        CHECK(p1.z < p0.z - 0.8f);
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftX"), 0.0f);
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftY"), -1.0f);
        r->frames(30);
        const float full = p1.z - r->pos("Player").z;
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftY"), -0.6f);
        const math::Vec3 p2 = r->pos("Player");
        r->frames(30);
        const float half = p2.z - r->pos("Player").z;
        CAPTURE(full);
        CAPTURE(half);
        CHECK(full > 2.0f);
        CHECK(half == doctest::Approx(full * 0.5f).epsilon(0.15));
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftY"), 0.0f);
        r->frames(20);
        // South (A) jumps.
        const float y0 = r->pos("Player").y;
        r->input.set_gamepad_button(0, gamepad_button_index("South"), true);
        r->frames(12);
        CHECK(r->pos("Player").y > y0 + 0.5f);
        r->input.set_gamepad_button(0, gamepad_button_index("South"), false);
        r->frames(60);
        // View/Back toggles the help panel like H.
        const bool shown = r->ui_visible("Controls Panel");
        r->input.set_gamepad_button(0, gamepad_button_index("Back"), true);
        r->frames(1);
        r->input.set_gamepad_button(0, gamepad_button_index("Back"), false);
        r->frames(1);
        CHECK(r->ui_visible("Controls Panel") != shown);
        CHECK(r->host->stats().errors == 0);
        for (const auto& e : r->host->recent_errors()) MESSAGE(e);
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
    {
        const auto dir = temp_dir("pad2d");
        auto r = start_template("2d", dir);
        r->frames(30);
        const float x0 = r->pos("Player").x;
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftX"), 1.0f);
        r->frames(30);
        CHECK(r->pos("Player").x > x0 + 1.0f);
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftX"), 0.0f);
        r->input.set_gamepad_button(0, gamepad_button_index("South"), true);
        r->frames(10);
        r->input.set_gamepad_button(0, gamepad_button_index("South"), false);
        CHECK(r->pos("Player").y > -1.5f);
        r->frames(120);
        CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
        CHECK(r->host->stats().errors == 0);
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
    {
        const auto dir = temp_dir("padmp");
        auto r = start_template("multiplayer", dir);
        r->frames(30);
        const math::Vec3 p0 = r->pos("Player");
        r->input.set_gamepad_axis(0, gamepad_axis_index("LeftX"), -1.0f);
        r->frames(30);
        CHECK(r->pos("Player").x < p0.x - 1.0f);
        CHECK(r->host->stats().errors == 0);
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
}

TEST_CASE("templates: quick save and quick load restore the 2D and 3D games") {
    const auto press = [](TemplateRun& r, const char* key) {
        r.input.set_key(key, true);
        r.frames(1);
        r.input.set_key(key, false);
        r.frames(1);
    };
    const auto toast = [](TemplateRun& r) {
        const auto* rect = r.scene.world().get<gameui::UiRectComponent>(r.scene.find_by_name("Save Status"));
        return rect && rect->visible ? r.text("Save Status") : std::string();
    };
    {
        const auto dir = temp_dir("quicksave2d");
        auto r = start_template("2d", dir);
        r->frames(30);
        CHECK(toast(*r).empty());
        press(*r, "F9");
        CHECK(toast(*r) == "No quick save yet (F5 saves)");
        r->input.set_key("D", true);
        r->frames(300); // collects Coin 3 at the right wall
        r->input.set_key("D", false);
        CHECK(r->text("Coin Counter") == "Coins 1 / 3");
        press(*r, "F5");
        CHECK(toast(*r) == "Game saved");
        CHECK(sfs::exists(dir / ".gamut" / "saves" / "quick.vsave"));
        const float saved_x = r->pos("Player").x;
        r->input.set_key("A", true);
        r->frames(90);
        r->input.set_key("A", false);
        CHECK(r->pos("Player").x < saved_x - 3.0f);
        press(*r, "F9");
        CHECK(r->pos("Player").x == doctest::Approx(saved_x).epsilon(1e-3));
        CHECK(r->text("Coin Counter") == "Coins 1 / 3"); // score and total from load_state
        CHECK(r->scene.find_by_name("Coin 3").is_null());
        CHECK_FALSE(r->scene.find_by_name("Coin 1").is_null());
        CHECK(toast(*r) == "Game loaded");
        r->frames(150); // the toast hides after two seconds
        CHECK(toast(*r).empty());
        CHECK(r->host->stats().errors == 0);
        r.reset();
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
    {
        const auto dir = temp_dir("quicksave3d");
        auto r = start_template("3d", dir);
        r->frames(30);
        const auto dropped = [&] {
            int n = 0;
            r->scene.world().each<scene::Name>([&](scene::Entity, scene::Name& nm) { n += nm.value == "Dropped Crate"; });
            return n;
        };
        press(*r, "E");
        r->frames(30);
        CHECK(dropped() == 1);
        press(*r, "F5");
        press(*r, "E");
        press(*r, "E");
        CHECK(dropped() == 3);
        press(*r, "F9");
        CHECK(dropped() == 1);
        CHECK(toast(*r) == "Game loaded");
        // The player's list of dropped crates came back as entities: dropping 8 more removes the
        // restored one first (the cap is 8).
        for (int i = 0; i < 8; ++i) press(*r, "E");
        CHECK(dropped() == 8);
        CHECK(r->host->stats().errors == 0);
        r.reset();
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
}

TEST_CASE("project: save_version is saved and validated") {
    const auto dir = temp_dir("savever");
    auto p = project::Project::create(dir, "Saves", "simulation");
    REQUIRE(p.ok());
    CHECK(p->settings().save_version == 1);
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    CHECK(text->find("save_version") == std::string::npos); // the default is not written
    p->settings().save_version = 4;
    REQUIRE(p->save().ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    CHECK(q->settings().save_version == 4);
    CHECK_FALSE(q->settings().extra.find("save_version"));
    CHECK(q->dev_save_directory() == q->root() / ".gamut" / "saves");
    auto doc = json::parse(*fs::read_text(dir / "gamut.project"));
    REQUIRE(doc.ok());
    doc->set("save_version", 0);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("project: default_locale is saved and validated") {
    const auto dir = temp_dir("locale");
    auto p = project::Project::create(dir, "Locale", "simulation");
    REQUIRE(p.ok());
    CHECK(p->settings().default_locale == "en");
    CHECK(fs::read_text(dir / "gamut.project")->find("default_locale") == std::string::npos);
    p->settings().default_locale = "pt-BR";
    REQUIRE(p->save().ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    CHECK(q->settings().default_locale == "pt-BR");
    CHECK_FALSE(q->settings().extra.find("default_locale"));
    auto doc = json::parse(*fs::read_text(dir / "gamut.project"));
    REQUIRE(doc.ok());
    doc->set("default_locale", "../en");
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("project: input actions are saved, rebindable in the file and validated") {
    const auto dir = temp_dir("input");
    auto p = project::Project::create(dir, "Input", "2d");
    REQUIRE(p.ok());
    CHECK(p->settings().input == gameplay::default_input_map());
    auto& jump = p->settings().input.actions[static_cast<std::size_t>(
        p->settings().input.find("jump") - p->settings().input.actions.data())];
    jump.positive = {gameplay::parse_binding("K").value(), gameplay::parse_binding("Pad.North").value()};
    REQUIRE(p->save().ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    REQUIRE(q->settings().input.find("jump"));
    CHECK(q->settings().input.find("jump")->positive.size() == 2);
    CHECK(gameplay::binding_to_string(q->settings().input.find("jump")->positive[0]) == "K");
    CHECK_FALSE(q->settings().extra.find("input"));

    // The rebinding reaches the template's scripts: K jumps, Space no longer does.
    auto r = start_template("2d", dir, false);
    r->frames(30);
    r->input.set_key("Space", true);
    r->frames(10);
    r->input.set_key("Space", false);
    CHECK(r->pos("Player").y == doctest::Approx(-2.55f).epsilon(4e-3));
    r->input.set_key("K", true);
    r->frames(10);
    r->input.set_key("K", false);
    CHECK(r->pos("Player").y > -1.5f);
    r.reset();

    // A project without an "input" section gets the defaults; a broken one fails to open.
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    json::Object without;
    for (const auto& [k, v] : doc->as_object())
        if (k != "input") without.emplace_back(k, v);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(json::Value(without))).ok());
    auto d = project::Project::open(dir);
    REQUIRE(d.ok());
    CHECK(d->settings().input == gameplay::default_input_map());
    auto broken = json::parse(R"({"actions": [{"name": "jump", "bindings": ["Pad.Nope"]}]})");
    REQUIRE(broken.ok());
    doc->set("input", *broken);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    auto e = project::Project::open(dir);
    REQUIRE_FALSE(e.ok());
    CHECK(e.error().message.find("Pad.Nope") != std::string::npos);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: 3D companion follows the player over the navmesh") {
    const auto dir = temp_dir("tpl3dnav");
    auto r = start_template("3d", dir);
    r->frames(2);
    REQUIRE(r->navigation->valid()); // built on first use from the static colliders
    CHECK(r->navigation->stats().polygons > 0);
    const scene::Entity buddy = r->scene.find_by_name("Buddy");
    REQUIRE_FALSE(buddy.is_null());
    CHECK(r->navigation->agent_state(buddy).active);
    const math::Vec3 b0 = r->pos("Buddy");
    // Walk the player to the far right edge; the buddy re-plans and follows.
    r->input.set_key("D", true);
    r->frames(100);
    r->input.set_key("D", false);
    const math::Vec3 p = r->pos("Player");
    CHECK(p.x > 7.0f);
    CHECK(r->navigation->stats().moving == 1);
    r->frames(300);
    const math::Vec3 b1 = r->pos("Buddy");
    CAPTURE(b0);
    CAPTURE(b1);
    CAPTURE(p);
    CHECK(b1.x > b0.x + 6.0f);
    const float gap = std::hypot(b1.x - p.x, b1.z - p.z);
    CHECK(gap < 2.6f);
    CHECK(gap > 0.8f); // keeps its distance
    CHECK(std::fabs(b1.y) < 0.1f); // walked on the ground (character mover)
    CHECK(r->navigation->stats().moving == 0); // arrived and idles
    for (const scene::Entity c : r->scene.children(buddy)) {
        const auto anim = r->animation->controller_status(r->scene, c);
        if (anim.valid) {
            REQUIRE(anim.weights.size() == 3);
            CHECK(anim.weights[0].weight == doctest::Approx(1.0f)); // Idle
        }
    }
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: 3D sentry scans, then tracks the player with its behaviour tree") {
    const auto dir = temp_dir("tpl3dsentry");
    auto r = start_template("3d", dir);
    const scene::Entity sentry = r->scene.find_by_name("Sentry");
    const scene::Entity player = r->scene.find_by_name("Player");
    REQUIRE_FALSE(sentry.is_null());
    r->frames(30);
    // Out of range at the start: the Patrol branch sweeps the turret.
    const ai::Blackboard* bb = r->ai->blackboard(r->scene, sentry);
    REQUIRE(bb);
    CHECK_FALSE(bb->has("target"));
    const math::Quat q0 = r->scene.world().get<scene::Transform>(sentry)->rotation;
    r->frames(10);
    CHECK_FALSE(r->scene.world().get<scene::Transform>(sentry)->rotation == q0);
    auto d = r->ai->debug(r->scene, sentry);
    REQUIRE(d.has_value());
    CHECK(d->error.empty());
    // Walk right into its sight range; it notices the player and turns to face it.
    r->input.set_key("D", true);
    r->frames(100);
    r->input.set_key("D", false);
    r->frames(90);
    CHECK(bb->entity("target") == player);
    const math::Vec3 to = r->pos("Player") - r->pos("Sentry");
    const math::Vec3 f = r->scene.world().get<scene::Transform>(sentry)->rotation.rotate({0, 0, 1});
    const float cosang = (f.x * to.x + f.z * to.z) / std::hypot(to.x, to.z);
    CAPTURE(to);
    CHECK(cosang > 0.97f);
    d = r->ai->debug(r->scene, sentry);
    REQUIRE(d.has_value());
    bool tracking = false;
    // The template's tree is a utility selector (ADR-0494): Engage outscores the 0.2 Patrol.
    for (const auto& n : d->nodes) tracking |= n.active && n.label == "Engage";
    CHECK(tracking);
    REQUIRE(d->nodes.size() == 3);
    CHECK(d->nodes[0].type == ai::NodeType::Utility);
    CHECK(d->nodes[1].score > 0.2f);
    CHECK(d->nodes[2].score == doctest::Approx(0.2f));
    CHECK(r->host->stats().errors == 0);
    for (const auto& e : r->host->recent_errors()) MESSAGE(e);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: simulation camera orbits the field") {
    const auto dir = temp_dir("tplsim");
    auto r = start_template("simulation", dir);
    r->frames(1);
    const math::Vec3 c0 = r->pos("Main Camera");
    r->frames(120);
    const math::Vec3 c1 = r->pos("Main Camera");
    CHECK(math::length(c1 - c0) > 0.5f);
    CHECK(c1.y == doctest::Approx(c0.y));
    CHECK(r->host->stats().errors == 0);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: multiplayer arena plays offline and over a network session") {
    const auto dir = temp_dir("tplmp");
    {
        // Offline: the template player is the player; walking right collects coins.
        auto r = start_template("multiplayer", dir);
        r->frames(30);
        const auto player = r->scene.find_by_name("Player");
        REQUIRE_FALSE(player.is_null());
        CHECK(net::get_var(r->scene, player, "score").as_number() == 0.0);
        CHECK(r->text("Net Status").find("Offline") != std::string::npos);
        r->input.set_key("D", true);
        r->frames(150);
        CHECK(r->pos("Player").x > 8.0f);
        CHECK(r->pos("Player").x < 11.7f); // stopped by the arena wall
        r->input.set_key("D", false);
        r->frames(20);
        CHECK(net::get_var(r->scene, player, "score").as_number() >= 1.0); // Coin 1 is on the way
        CHECK(r->text("Scoreboard Text").find("You") != std::string::npos);
        // The scoreboard is a scroll view; its text is sized to the rows (title + "You").
        const auto board = r->scene.find_by_name("Scoreboard");
        REQUIRE(r->scene.world().has<gameui::UiScrollComponent>(board));
        const auto* text_rect = r->scene.world().get<gameui::UiRectComponent>(r->scene.find_by_name("Scoreboard Text"));
        CHECK(text_rect->size.y == doctest::Approx(2 * 28 + 12));
        // Forty rows overflow the 220-high board: the range follows the content.
        REQUIRE(r->host->eval("scene.find('Scoreboard Text'):set('UiRect', { size = { -32, 41 * 28 + 12 } })", &r->scene).ok());
        gameui::layout(r->scene);
        const auto* bs = r->scene.world().get<gameui::UiStateComponent>(board);
        CHECK(bs->scroll_max.y == doctest::Approx(12 + 41 * 28 + 12 - 220));
        REQUIRE(gameui::scroll_to(r->scene, board, {0, 100000}));
        CHECK(r->scene.world().get<gameui::UiScrollComponent>(board)->offset.y == doctest::Approx(bs->scroll_max.y));
        CHECK(r->host->stats().errors == 0);
    }
    {
        // Server + two clients on an in-memory network, all running the template's scripts.
        net::MemoryNetwork network;
        auto server_run = start_template("multiplayer", dir, false);
        net::ServerOptions so;
        so.game_id = "mp";
        net::NetServer server(std::move(network.listen(1)).value(), so);
        server.install(server_run->sim);
        std::vector<std::unique_ptr<TemplateRun>> runs;
        std::vector<std::unique_ptr<net::NetClient>> clients;
        for (const char* name : {"ann", "ben"}) {
            runs.push_back(start_template("multiplayer", dir, false));
            net::ClientOptions co;
            co.host = "memory";
            co.port = 1;
            co.name = name;
            co.game_id = "mp";
            clients.push_back(std::make_unique<net::NetClient>(network.endpoint(), co));
            clients.back()->install(runs.back()->sim);
        }
        auto step = [&](int n) {
            for (int i = 0; i < n; ++i) {
                server_run->frames(1);
                for (auto& r : runs) r->frames(1);
            }
        };
        step(60);
        REQUIRE(clients[0]->connected());
        REQUIRE(clients[1]->connected());
        CHECK(server.clients().size() == 2);
        // Ann (client 1, spawned at about (1.7, 0, 0.2) on the ring around the template) walks
        // diagonally through Coin 1 at (3.3, 0.7, 1.4); ben stands still.
        runs[0]->input.set_key("D", true);
        runs[0]->input.set_key("S", true);
        step(30);
        runs[0]->input.set_key("D", false);
        runs[0]->input.set_key("S", false);
        step(30);
        double ann = 0, ben = -1;
        for (const auto& c : clients[1]->clients()) { // as ben sees the scores
            REQUIRE_FALSE(c.player.is_null());
            const double v = net::get_var(runs[1]->scene, c.player, "score").as_number();
            (c.name == "ann" ? ann : ben) = v;
        }
        CHECK(ann >= 1.0);
        CHECK(ben == 0.0);
        // Ben's camera follows his own predicted player and his HUD shows the session.
        const auto ben_player = clients[1]->local_player();
        REQUIRE_FALSE(ben_player.is_null());
        const auto cam = runs[1]->pos("Main Camera");
        const auto bp = runs[1]->scene.world().get<scene::Transform>(ben_player)->position;
        CHECK(std::abs(cam.x - bp.x) < 1.0f);
        CHECK(runs[1]->text("Net Status").find("Online   player ") != std::string::npos);
        CHECK(runs[1]->text("Scoreboard Text").find("ann") != std::string::npos);
        CHECK(runs[1]->text("Scoreboard Text").find("(you)") != std::string::npos);
        CHECK(server_run->host->stats().errors == 0);
        for (auto& r : runs) CHECK(r->host->stats().errors == 0);
    }
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

namespace {
// Runs `frames` ticks of `r`, feeding its ManualInput through a recorder (as the player does).
void record_session(TemplateRun& r, gameplay::Capture& cap, int frames, const std::function<void(int)>& script) {
    gameplay::ReplayInput fed;
    r.sim.input = &fed;
    for (int i = 0; i < frames; ++i) {
        script(i);
        const auto state = gameplay::sample_input(r.input);
        cap.add_frame(state, 1.0f / 60.0f);
        fed.set(state);
        r.sim.tick(r.scene, 1.0f / 60.0f);
        fed.end_frame();
        r.input.end_frame();
        cap.after_tick(r.scene);
    }
    cap.finish(r.scene);
    r.sim.input = &r.input;
}

int count_named(scene::Scene& s, std::string_view prefix) {
    int n = 0;
    s.world().each<scene::Name>([&](scene::Entity, scene::Name& nm) { n += nm.value.rfind(prefix, 0) == 0; });
    return n;
}
} // namespace

TEST_CASE("captures: a recorded 3D session replays exactly; a nudged replay reports the frame") {
    const auto dir = temp_dir("tplcap");
    gameplay::Capture cap;
    cap.seed = 0x5eed;
    cap.digest_interval = 30;
    int crates_recorded = 0;
    {
        auto r = start_template("3d", dir, true, cap.seed);
        record_session(*r, cap, 360, [&](int i) {
            r->input.set_key("W", i >= 10 && i < 120);
            r->input.set_key("E", i == 60 || i == 61 || i == 200); // drop crates (prefab instances)
            r->input.set_key("D", i >= 130 && i < 220);
            r->input.set_key("Space", i == 150);
            r->input.set_gamepad_axis(0, 0, i >= 240 && i < 300 ? -0.6f : 0.0f); // left stick
        });
        crates_recorded = count_named(r->scene, "Crate");
        CHECK(r->host->stats().errors == 0);
    }
    REQUIRE(cap.digests.size() == 12);
    // Through the file format.
    auto parsed = gameplay::Capture::parse(cap.to_text());
    REQUIRE(parsed.ok());
    CHECK(parsed->frames == cap.frames);
    CHECK(parsed->seed == cap.seed);

    auto replay_into = [&](TemplateRun& r, gameplay::CaptureReplay& rp, int nudge_at) {
        r.sim.input = &rp.input();
        while (!rp.done()) {
            const float dt = rp.begin_tick();
            r.sim.tick(r.scene, dt);
            if (static_cast<int>(rp.frame()) == nudge_at)
                r.scene.world().get<scene::Transform>(r.scene.find_by_name("Player"))->position.x += 0.01f;
            if (!rp.end_tick(r.scene)) break;
        }
    };
    {
        auto r = start_template("3d", dir, false, parsed->seed);
        gameplay::CaptureReplay rp(*parsed);
        replay_into(*r, rp, -1);
        CHECK_FALSE(rp.diverged());
        CHECK(rp.digests_checked() == 12);
        CHECK(count_named(r->scene, "Crate") == crates_recorded);
    }
    {
        auto r = start_template("3d", dir, false, parsed->seed);
        gameplay::CaptureReplay rp(*parsed);
        replay_into(*r, rp, 100);
        CHECK(rp.diverged());
        CHECK(rp.mismatch().rfind("frame 120:", 0) == 0);
        CHECK(rp.frame() == 120);
    }
}

TEST_CASE("captures: script random seeds make coin hops repeatable") {
    const auto dir = temp_dir("tplseed");
    auto coin_after_walk = [&](std::uint64_t seed, bool create) {
        auto r = start_template("multiplayer", dir, create, seed);
        r->input.set_key("D", true);
        r->frames(170); // collects Coin 1, which hops to a random free spot
        CHECK(net::get_var(r->scene, r->scene.find_by_name("Player"), "score").as_number() >= 1.0);
        return r->pos("Coin 1");
    };
    const math::Vec3 a = coin_after_walk(7, true);
    const math::Vec3 b = coin_after_walk(7, false);
    const math::Vec3 c = coin_after_walk(8, false);
    CHECK(math::length(a - b) < 1e-5f);
    CHECK(math::length(a - c) > 0.1f);
}

TEST_CASE("project: bridges section resolves helper process launches") {
    const auto dir = temp_dir("bridges");
    auto p = project::Project::create(dir, "Bridges", "3d");
    REQUIRE(p.ok());
    auto doc = json::parse(R"({"sim": {"command": ["${env:GAMUT_TEST_BRIDGE_PROGRAM:-tools/sim}", "serve", "--saves", "${saves}/sim",
                                                  "${project}", "${env:GAMUT_TEST_UNSET_VAR:-fallback}"],
                                      "working_directory": "data", "discard_stderr": true},
                              "bare": {"command": ["dotnet", "x.dll"]},
                              "broken": {"command": ["${nope}"]},
                              "unset": {"command": ["${env:GAMUT_TEST_UNSET_VAR}"]},
                              "empty": {"command": []}})");
    REQUIRE(doc.ok());
    p->settings().extra.set("bridges", std::move(*doc));
    const sfs::path saves = dir / ".gamut" / "saves";
    auto sim = project::bridge_launch(*p, "sim", saves);
    REQUIRE(sim.ok());
    REQUIRE(sim->args.size() == 6);
    CHECK(sfs::path(sim->args[0]) == (p->root() / "tools" / "sim").lexically_normal());
    CHECK(sim->args[3] == saves.generic_string() + "/sim");
    CHECK(sim->args[4] == p->root().generic_string());
    CHECK(sim->args[5] == "fallback");
    CHECK(sfs::path(sim->working_directory) == (p->root() / "data").lexically_normal());
    CHECK(sim->discard_stderr);
    CHECK(sfs::is_directory(saves)); // created for the helper
    auto bare = project::bridge_launch(*p, "bare", saves);
    REQUIRE(bare.ok());
    CHECK(bare->args[0] == "dotnet"); // looked up on PATH
    CHECK(sfs::path(bare->working_directory) == p->root());
    CHECK_FALSE(project::bridge_launch(*p, "broken", saves));
    CHECK_FALSE(project::bridge_launch(*p, "unset", saves));
    CHECK_FALSE(project::bridge_launch(*p, "empty", saves));
    auto missing = project::bridge_launch(*p, "other", saves);
    REQUIRE_FALSE(missing);
    CHECK(missing.error().message.find("no bridge named 'other'") != std::string::npos);
    sfs::remove_all(dir);
}

TEST_CASE("project: script_api is stamped on new projects, defaults to 1.0 and is validated") {
    const auto dir = temp_dir("script_api");
    auto p = project::Project::create(dir, "Api", "simulation");
    REQUIRE(p.ok());
    CHECK(p->settings().script_api == script::kScriptApiVersion);
    auto doc = json::parse(*fs::read_text(dir / "gamut.project"));
    REQUIRE(doc.ok());
    CHECK((*doc)["script_api"].as_string_or("") == script::to_string(script::kScriptApiVersion));

    // Projects saved before the key existed were written against what is now 1.0.
    json::Value legacy = *doc;
    legacy.as_object().erase(std::remove_if(legacy.as_object().begin(), legacy.as_object().end(),
                                            [](const auto& kv) { return kv.first == "script_api"; }),
                             legacy.as_object().end());
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(legacy)).ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    CHECK(q->settings().script_api == script::ApiVersion{1, 0});
    CHECK_FALSE(q->settings().extra.find("script_api"));

    for (const char* bad : {"", "x", "1.", "0.3", "1.2.3", "-1"}) {
        doc->set("script_api", bad);
        REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
        CHECK_FALSE(project::Project::open(dir).ok());
    }
    doc->set("script_api", 7);
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    CHECK_FALSE(project::Project::open(dir).ok());

    // A newer API than this build opens (so the developer can read it) but `check` reports it.
    doc->set("script_api", std::format("{}.{}", script::kScriptApiVersion.major, script::kScriptApiVersion.minor + 1));
    REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(*doc)).ok());
    auto newer = project::Project::open(dir);
    REQUIRE(newer.ok());
    CHECK_FALSE(script::check_api_requirement(newer->settings().script_api).ok());
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: open-sky 3D templates surround the play area with swaying trees (ADR-0243)") {
    project::register_components();
    for (const char* id : {"3d", "multiplayer"}) {
        CAPTURE(id);
        const auto files = project::template_files(id);
        const auto find = [&](std::string_view path) -> const project::TemplateFile* {
            for (const auto& f : files)
                if (f.path == path) return &f;
            return nullptr;
        };
        const auto* shader = find(project::kFoliageWindShaderPath);
        REQUIRE(shader);
        CHECK(shader->content.find("void vertex(VertexInput i, inout Vertex v)") != std::string::npos);
        std::string meta(project::kFoliageWindShaderPath); // appended: GCC 13 false -Warray-bounds
        meta += ".meta";
        REQUIRE(find(meta));
        for (const char* name : {"leaves", "bark"}) {
            const auto* vmat = find(std::string("assets/materials/starter/") + name + ".vmat");
            REQUIRE(vmat);
            auto mat = assets::MaterialAsset::from_json(*json::parse(vmat->content));
            REQUIRE(mat.ok());
            CHECK_FALSE(mat->shader.is_nil());
            CHECK(mat->shader_params[0].w > 0.0f); // bend strength
        }
        scene::Scene s;
        REQUIRE(project::build_template_scene(id, s).ok());
        int trees = 0, conifers = 0;
        s.world().each<procgen::TreeComponent>([&](scene::Entity e, procgen::TreeComponent& t) {
            ++trees;
            if (t.kind == procgen::TreeKind::Conifer) ++conifers;
            CHECK(t.leaf_material == project::starter_leaves_uuid());
            CHECK(t.bark_material == project::starter_bark_uuid());
            const math::Vec3 p = s.world().get<scene::Transform>(e)->position;
            CHECK(std::max(std::abs(p.x), std::abs(p.z)) > 12.0f); // off the play area
        });
        CHECK(trees >= 16);
        CHECK(conifers > 0);
        CHECK(conifers < trees);
        // Generated on demand, never saved: the saved scene has no tree meshes.
        CHECK(procgen::build_trees(s) == static_cast<std::uint32_t>(trees));
        scene::Scene copy;
        REQUIRE(copy.load(s.save()).ok());
        std::size_t meshes = 0;
        copy.world().each<scene::ProceduralMeshComponent>([&](scene::ProceduralMeshComponent&) { ++meshes; });
        CHECK(meshes == 0);
    }
}

namespace {
// Moves the first-person player to a spot (feet on the floor) and lets physics settle.
void fp_teleport(TemplateRun& r, math::Vec3 at, int frames = 10) {
    const scene::Entity player = r.scene.find_by_name("Player");
    REQUIRE_FALSE(player.is_null());
    r.scene.world().get<scene::Transform>(player)->position = at;
    r.frames(frames);
}
script::GameRulesComponent fp_rules(TemplateRun& r) {
    const auto* g = r.scene.world().get<script::GameRulesComponent>(r.scene.find_by_name("Game Rules"));
    REQUIRE(g);
    return *g;
}
void fp_begin(TemplateRun& r) {
    r.frames(10);
    if (gameplay::game_paused(r.scene)) { // a title screen waits for Space
        r.input.set_key("Space", true);
        r.frames(3);
        r.input.set_key("Space", false);
        r.frames(5);
    }
    CHECK_FALSE(gameplay::game_paused(r.scene));
}
} // namespace

TEST_CASE("templates: first-person templates give the player eyes and play without code (ADR-0345)") {
    for (const char* id : {"horror", "firstperson", "bodycam"}) {
        CAPTURE(id);
        scene::Scene s;
        project::register_components();
        REQUIRE(project::build_template_scene(id, s).ok());
        const scene::Entity player = s.find_by_name("Player");
        REQUIRE_FALSE(player.is_null());
        CHECK(s.world().get<script::FirstPersonMovementComponent>(player));
        CHECK(s.world().get<physics::CharacterControllerComponent>(player));
        bool eyes = false;
        for (const scene::Entity c : s.children(player))
            if (s.world().get<scene::CameraComponent>(c)) eyes = true;
        CHECK(eyes);
        bool primary_camera_elsewhere = false;
        s.world().each<scene::CameraComponent>([&](scene::Entity e, const scene::CameraComponent&) {
            if (s.parent(e) != player) primary_camera_elsewhere = true;
        });
        CHECK_FALSE(primary_camera_elsewhere); // the eyes are the only camera
    }
}

TEST_CASE("templates: the Horror Hallway plays from start to the way out") {
    const auto dir = temp_dir("tplhorror");
    auto r = start_template("horror", dir);
    CHECK(r->host->stats().instances == 0);
    fp_begin(*r);
    // W walks down corridor A (towards -Z).
    const math::Vec3 start = r->pos("Player");
    r->input.set_key("W", true);
    r->frames(60);
    r->input.set_key("W", false);
    CHECK(r->pos("Player").z < start.z - 1.0f);
    // The flashlight drains its battery while on and toggles with F.
    const scene::Entity torch = r->scene.find_by_name("Flashlight");
    REQUIRE_FALSE(torch.is_null());
    const auto* fl = r->scene.world().get<script::FlashlightComponent>(torch);
    REQUIRE(fl);
    CHECK(fl->charge < 1.0f);
    r->input.set_key("F", true);
    r->frames(2);
    r->input.set_key("F", false);
    r->frames(2);
    CHECK_FALSE(fl->on);
    // The locked door refuses without the key.
    fp_teleport(*r, {12.4f, 0, -20});
    r->input.set_key("E", true);
    r->frames(2);
    r->input.set_key("E", false);
    r->frames(5);
    CHECK_FALSE(r->scene.find_by_name("Door").is_null());
    // The key in the side room.
    fp_teleport(*r, {-4.0f, 0, -10}, 30);
    CHECK(r->scene.find_by_name("Key").is_null());
    // Turning the corner shows the figure; walking on hides it.
    const scene::Entity body = r->scene.find_by_name("Figure Body");
    CHECK_FALSE(r->scene.world().get<scene::MeshRendererComponent>(body)->visible);
    fp_teleport(*r, {0, 0, -19.8f}, 20);
    CHECK(r->scene.world().get<scene::MeshRendererComponent>(body)->visible);
    fp_teleport(*r, {8.5f, 0, -20}, 20);
    CHECK_FALSE(r->scene.world().get<scene::MeshRendererComponent>(body)->visible);
    // Now the door unlocks and the way out wins.
    fp_teleport(*r, {12.4f, 0, -20});
    r->input.set_key("E", true);
    r->frames(2);
    r->input.set_key("E", false);
    r->frames(5);
    CHECK(r->scene.find_by_name("Door").is_null());
    fp_teleport(*r, {15.3f, 0, -20}, 30);
    CHECK(fp_rules(*r).state == script::GameState::Won);
    CHECK(r->host->stats().errors == 0);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: the First-Person Explorer walks, jumps, collects and wins") {
    const auto dir = temp_dir("tplfp");
    auto r = start_template("firstperson", dir);
    CHECK(r->host->stats().instances == 0);
    fp_begin(*r);
    const math::Vec3 start = r->pos("Player");
    r->input.set_key("W", true);
    r->frames(40);
    r->input.set_key("W", false);
    CHECK(r->pos("Player").z < start.z - 1.5f);
    r->frames(20);
    const float ground = r->pos("Player").y;
    float peak = ground;
    r->input.set_key("Space", true);
    r->frames(1);
    r->input.set_key("Space", false);
    for (int i = 0; i < 30; ++i) {
        r->frames(1);
        peak = std::max(peak, r->pos("Player").y);
    }
    CHECK(peak > ground + 0.5f);
    r->frames(40);
    fp_teleport(*r, {0, 0, 4}, 20);
    CHECK(r->scene.find_by_name("Coin 1").is_null());
    CHECK(fp_rules(*r).score >= 1);
    fp_teleport(*r, {6.5f, 3.8f, 1.2f}, 30);
    CHECK(fp_rules(*r).state == script::GameState::Won);
    CHECK(r->host->stats().errors == 0);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("templates: Body Cam Night Shift wins after logging three pieces of evidence") {
    const auto dir = temp_dir("tplbodycam");
    auto r = start_template("bodycam", dir);
    CHECK(r->host->stats().instances == 0);
    fp_begin(*r);
    const math::Vec3 start = r->pos("Player");
    r->input.set_key("W", true);
    r->frames(40);
    r->input.set_key("W", false);
    CHECK(r->pos("Player").z < start.z - 1.0f);
    const math::Vec3 spots[] = {{-11, 0, 6}, {-7, 0, -19.5f}, {8.5f, 0, -12}};
    for (const math::Vec3& at : spots) fp_teleport(*r, at, 25);
    CHECK(fp_rules(*r).score == 3);
    CHECK(fp_rules(*r).state == script::GameState::Won);
    CHECK(r->host->stats().errors == 0);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

// ADR-0470: a starter texture written by the 3D template imports with a BC7 variant covering every
// mip level, and no ASTC (an Android export adds that).
TEST_CASE("templates: starter material maps import as BC7") {
    const auto files = project::template_files("3d");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gamut_starter_bc7_test";
    std::filesystem::remove_all(dir);
    for (const auto& f : files) {
        if (!f.path.starts_with("assets/textures/starter/rock_normal.jpg") && !f.path.starts_with("assets/textures/starter/rock_color.jpg")) continue;
        const auto out = dir / f.path;
        std::filesystem::create_directories(out.parent_path());
        REQUIRE(fs::write_text_atomic(out, f.content).ok());
    }
    auto db = assets::AssetDatabase::open(dir);
    REQUIRE(db.ok());
    (void)(*db)->refresh();
    for (const char* path : {"textures/starter/rock_color.jpg", "textures/starter/rock_normal.jpg"}) {
        CAPTURE(path);
        const auto* rec = (*db)->find_path(path);
        REQUIRE(rec);
        auto tex = (*db)->load_texture(rec->uuid);
        REQUIRE_MESSAGE(tex.ok(), (tex.ok() ? "" : tex.error().message));
        REQUIRE(tex->compressed.size() == 1);
        CHECK(tex->compressed[0].codec == assets::TextureCodec::BC7);
        CHECK(tex->compressed[0].levels.size() == tex->mips.size());
        CHECK(tex->mips.front().width == 1024);
        // Quality gate for the Fast BC7 search on real material maps.
        auto decoded = assets::decode_texture(tex->compressed[0].levels.front(), 1024, 1024, assets::TextureCodec::BC7, tex->srgb);
        REQUIRE(decoded.ok());
        const double psnr = assets::image_psnr(tex->mips.front(), *decoded);
        MESSAGE(path << " BC7 PSNR " << psnr << " dB");
        CHECK(psnr >= (tex->srgb ? 42.0 : 30.0)); // local: colour 46.9 dB, normal 32.3 dB (partitions 16)
    }
    db->reset();
    std::filesystem::remove_all(dir);
}

// ---- built-in parallel systems (ADR-0502) ----

namespace {
struct ParallelRunResult {
    std::vector<float> transforms; // every entity's position and rotation, in entity order
    std::uint32_t particles_alive{0};
    std::uint64_t parallel_batches{0};
    std::vector<std::string> diagnostics;
};

ParallelRunResult run_template_frames(const char* id, const sfs::path& dir, bool create, jobs::JobSystem* js, int frames) {
    auto r = start_template(id, dir, create, 7); // fixed script seed: runs are comparable
    r->sim.jobs = js;
    r->frames(frames);
    ParallelRunResult out;
    r->scene.world().each<scene::Transform>([&](scene::Entity, scene::Transform& t) {
        out.transforms.insert(out.transforms.end(), {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w});
    });
    out.particles_alive = r->particles->stats().alive;
    out.parallel_batches = r->sim.parallel_batches();
    out.diagnostics = r->sim.schedule_diagnostics();
    return out;
}
} // namespace

TEST_CASE("templates: built-in systems run in parallel batches with the same results as in order (ADR-0502)") {
    for (const char* id : {"2d", "3d"}) {
        CAPTURE(id);
        const auto dir = temp_dir((std::string("parallel_") + id).c_str());
        // The batches the player gets with every module registered.
        {
            auto r = start_template(id, dir);
            const auto post = r->sim.schedule_batches(gameplay::Phase::PostUpdate);
            const auto together = [](const std::vector<std::vector<std::string>>& batches, std::string_view a, std::string_view b) {
                return std::any_of(batches.begin(), batches.end(), [&](const auto& batch) {
                    return std::find(batch.begin(), batch.end(), a) != batch.end() && std::find(batch.begin(), batch.end(), b) != batch.end();
                });
            };
            CHECK(together(post, "particles.update", "audio.update"));
            const auto update = r->sim.schedule_batches(gameplay::Phase::Update);
            CHECK(together(update, "builtin.rotator", "builtin.uv_scroll"));
            CHECK_FALSE(together(update, "builtin.rotator", "builtin.oscillator")); // both write Transform
        }
        // Same frames, once in order and once on two workers: bit-identical.
        const auto serial = run_template_frames(id, dir, false, nullptr, 90);
        jobs::JobSystem js(2);
        const auto parallel = run_template_frames(id, dir, false, &js, 90);
        CHECK(serial.parallel_batches == 0);
        CHECK(parallel.parallel_batches >= 90); // at least one batch per frame
        CHECK(serial.particles_alive > 0);
        CHECK(parallel.particles_alive == serial.particles_alive);
        REQUIRE(parallel.transforms.size() == serial.transforms.size());
        CHECK(std::memcmp(parallel.transforms.data(), serial.transforms.data(), serial.transforms.size() * sizeof(float)) == 0);
        for (const auto& d : parallel.diagnostics) CHECK_MESSAGE(d.find("structural changes") == std::string::npos, d);
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
}

TEST_CASE("project: multiplayer settings round-trip, validate and reach ServerOptions (ADR-0506)") {
    const auto dir = temp_dir("netsettings");
    auto p = project::Project::create(dir, "Net", "3d");
    REQUIRE(p.ok());
    {
        auto text = fs::read_text(dir / "gamut.project");
        REQUIRE(text.ok());
        CHECK(text->find("\"network\"") == std::string::npos); // defaults are not written
    }
    auto& s = p->settings();
    s.network.snapshot_rate = 20.0f;
    s.network.snapshot_budget = 900;
    s.network.client_bandwidth_kbps = 96.0f;
    s.network.priority_distance = 25.0f;
    REQUIRE(p->save().ok());
    auto q = project::Project::open(dir);
    REQUIRE(q.ok());
    CHECK(q->settings().network == s.network);
    CHECK_FALSE(q->settings().extra.find("network"));

    struct FakeOptions {
        float snapshot_rate{0};
        std::uint32_t snapshot_budget{0};
        float client_bandwidth_kbps{0};
        float priority_distance{0};
    } o;
    project::apply_network_settings(q->settings(), o);
    CHECK(o.snapshot_rate == doctest::Approx(20.0f));
    CHECK(o.snapshot_budget == 900u);
    CHECK(o.client_bandwidth_kbps == doctest::Approx(96.0f));
    CHECK(o.priority_distance == doctest::Approx(25.0f));

    // Hand-edited out-of-range values are refused rather than silently clamped.
    auto text = fs::read_text(dir / "gamut.project");
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    const auto refuse = [&](const char* key, double value) {
        auto d = *doc;
        json::Value net = json::Value::object();
        net.set(key, json::Value(value));
        d.set("network", net);
        REQUIRE(fs::write_text_atomic(dir / "gamut.project", json::stringify(d)).ok());
        CHECK_FALSE(project::Project::open(dir).ok());
    };
    refuse("snapshot_rate", 0.0);
    refuse("snapshot_rate", 500.0);
    refuse("snapshot_budget", 50.0);
    refuse("client_bandwidth_kbps", 4.0);
    refuse("client_bandwidth_kbps", -1.0);
    refuse("priority_distance", -3.0);
}
