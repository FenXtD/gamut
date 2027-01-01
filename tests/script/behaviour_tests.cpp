// SPDX-License-Identifier: Apache-2.0
// Behaviours (ADR-0120): no-code gameplay components played headlessly with real physics.
#include "gamut/animation/body_shape.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/graph/graph.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <cmath>
#include <filesystem>
#include <memory>
#include <ostream>
#include <string>

using namespace gamut;
using math::Vec2;
using math::Vec3;
using scene::Entity;
using scene::Scene;
using scene::Transform;
using namespace gamut::script;

namespace {

struct Project {
    std::filesystem::path root;
    Project() {
        root = std::filesystem::temp_directory_path() / ("gamut_behaviours_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(root / "assets" / "prefabs");
        std::filesystem::create_directories(root / "scenes");
    }
    ~Project() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

// A headless game: script host (behaviours), optional physics, scripted keyboard.
struct Game {
    Project project;
    std::unique_ptr<ScriptHost> host;
    std::unique_ptr<physics::PhysicsWorld> world;
    gameplay::Simulation sim;
    gameplay::ManualInput input;
    Scene scene;
    std::vector<std::string> loaded;

    explicit Game(bool with_physics = true, std::filesystem::path saves = {}) {
        script::register_components();
        physics::register_components();
        gameui::register_components();
        HostOptions o;
        o.assets_root = project.root / "assets";
        o.save_directory = std::move(saves);
        o.on_scene_loaded = [this](Scene&, std::string_view path) {
            loaded.emplace_back(path);
            if (world) world->clear();
        };
        auto h = ScriptHost::create(o);
        REQUIRE(h.ok());
        host = std::move(h).value();
        script::add_script_systems(sim, *host);
        if (with_physics) {
            auto pw = physics::PhysicsWorld::create();
            REQUIRE(pw.ok());
            world = std::move(pw).value();
            physics::add_physics_systems(sim, *world);
        }
        sim.input = &input;
    }
    void run(int frames) {
        for (int i = 0; i < frames; ++i) {
            sim.tick(scene, 1.0f / 60);
            input.end_frame();
        }
    }
    void hold(const char* key, int frames) {
        input.set_key(key, true);
        run(frames);
        input.set_key(key, false);
    }
    void tap(const char* key) {
        input.set_key(key, true);
        run(1);
        input.set_key(key, false);
    }
    Vec3 pos(Entity e) { return scene.world().get<Transform>(e)->position; }
    Vec3 pos(const char* name) { return pos(scene.find_by_name(name)); }

    Entity ground_2d(Vec2 at, Vec2 size) {
        const Entity e = scene.create("Ground");
        scene.world().get<Transform>(e)->position = {at.x, at.y, 0};
        physics::Collider2DComponent c;
        c.size = size;
        scene.world().add<physics::Collider2DComponent>(e, c);
        return e;
    }
    Entity sprite(const char* name, Vec2 at, Vec2 size = {1, 1}) {
        const Entity e = scene.create(name);
        scene.world().get<Transform>(e)->position = {at.x, at.y, 0};
        scene::SpriteComponent sp;
        sp.size = size;
        scene.world().add<scene::SpriteComponent>(e, sp);
        return e;
    }
    Entity player_2d(Vec2 at) {
        const Entity p = sprite("Player", at, {0.8f, 1.0f});
        scene.world().add<PlatformerMovementComponent>(p);
        return p;
    }
};

} // namespace

TEST_CASE("behaviours: every behaviour is registered, described and round-trips through a scene file") {
    script::register_components();
    for (const std::string& name : behaviour_names()) {
        const auto* schema = scene::find_schema(name);
        REQUIRE_MESSAGE(schema, name);
        CHECK(schema->category == "Behaviours");
        CHECK(!schema->fields.empty());
    }
    Scene s;
    const Entity e = s.create("Hero");
    auto& pm = s.world().add<PlatformerMovementComponent>(e);
    pm.max_jumps = 2;
    pm.speed = 7.5f;
    pm.velocity_x = 3; // runtime: not saved
    auto& hp = s.world().add<HealthComponent>(e);
    hp.on_death = DeathAction::Respawn;
    hp.max = 5;
    auto& g = s.world().add<GameRulesComponent>(e);
    g.score_to_win = 10;
    g.win_message = "Well done";
    s.world().add<GoalComponent>(e).action = GoalAction::LoadScene;
    s.world().add<CollectibleComponent>(e).kind = CollectibleKind::Item;
    const auto doc = s.save();
    Scene t;
    REQUIRE(t.load(doc).ok());
    const Entity f = t.find_by_name("Hero");
    REQUIRE(!f.is_null());
    const auto* pm2 = t.world().get<PlatformerMovementComponent>(f);
    REQUIRE(pm2);
    CHECK(pm2->max_jumps == 2);
    CHECK(pm2->speed == doctest::Approx(7.5f));
    CHECK(pm2->velocity_x == 0);
    CHECK(t.world().get<HealthComponent>(f)->on_death == DeathAction::Respawn);
    CHECK(t.world().get<HealthComponent>(f)->max == doctest::Approx(5));
    CHECK(t.world().get<GameRulesComponent>(f)->win_message == "Well done");
    CHECK(t.world().get<GoalComponent>(f)->action == GoalAction::LoadScene);
    CHECK(t.world().get<CollectibleComponent>(f)->kind == CollectibleKind::Item);
}

TEST_CASE("behaviours: platformer movement runs, jumps, double jumps and drops a short hop when released") {
    Game g;
    g.ground_2d({0, -0.5f}, {80, 1});
    const Entity p = g.player_2d({0, 1});
    g.run(60);
    // A CharacterController2D was added automatically and the player stands on the ground.
    REQUIRE(g.scene.world().has<physics::CharacterController2DComponent>(p));
    CHECK(g.world->character_state(p).grounded);
    const float rest_y = g.pos(p).y;

    g.hold("D", 60);
    CHECK(g.pos(p).x > 4.0f);
    CHECK(!g.scene.world().get<scene::SpriteComponent>(p)->flip_x);
    g.hold("A", 20);
    CHECK(g.scene.world().get<scene::SpriteComponent>(p)->flip_x); // faces left
    g.run(60);

    // Held jump: a full-height jump.
    float peak_single = rest_y;
    g.input.set_key("Space", true);
    for (int i = 0; i < 60; ++i) {
        g.run(1);
        peak_single = std::max(peak_single, g.pos(p).y);
    }
    g.input.set_key("Space", false);
    g.run(90);
    CHECK(peak_single - rest_y > 2.5f);
    CHECK(g.world->character_state(p).grounded);

    // Tapped jump: cut short.
    float peak_tap = rest_y;
    g.tap("Space");
    for (int i = 0; i < 60; ++i) {
        g.run(1);
        peak_tap = std::max(peak_tap, g.pos(p).y);
    }
    g.run(60);
    CHECK(peak_tap - rest_y > 0.3f);
    CHECK(peak_tap - rest_y < (peak_single - rest_y) * 0.8f);

    // With max_jumps 1 a second press in the air does nothing; with 2 it jumps again.
    auto air_peak = [&](std::uint32_t jumps) {
        g.scene.world().get<PlatformerMovementComponent>(p)->max_jumps = jumps;
        float peak = rest_y;
        g.input.set_key("Space", true);
        for (int i = 0; i < 18; ++i) g.run(1);
        g.input.set_key("Space", false);
        g.run(1);
        g.input.set_key("Space", true);
        for (int i = 0; i < 70; ++i) {
            g.run(1);
            peak = std::max(peak, g.pos(p).y);
        }
        g.input.set_key("Space", false);
        g.run(120);
        return peak - rest_y;
    };
    const float one = air_peak(1);
    const float two = air_peak(2);
    CHECK(two > one + 1.0f);
}

TEST_CASE("behaviours: coins add score, the HUD shows it and reaching the target wins") {
    Game g;
    g.ground_2d({0, -0.5f}, {80, 1});
    g.player_2d({0, 1});
    for (int i = 0; i < 3; ++i) {
        const Entity c = g.sprite("Coin", {2.0f + 1.5f * static_cast<float>(i), 0.8f}, {0.5f, 0.5f});
        g.scene.world().add<CollectibleComponent>(c);
    }
    const Entity rules = g.scene.create("Rules");
    g.scene.world().add<GameRulesComponent>(rules).score_to_win = 3;
    std::vector<std::string> events;
    gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) { events.push_back(ev.name); });
    g.run(30);
    const Entity hud = g.scene.find_by_name("HUD (GameRules)");
    REQUIRE(!hud.is_null());
    CHECK(g.scene.world().has<gameui::UiCanvasComponent>(hud));
    const Entity score = g.scene.find_by_name("Score");
    REQUIRE(!score.is_null());
    CHECK(g.scene.world().get<gameui::UiTextComponent>(score)->text == "Score 0 / 3");

    g.hold("D", 90);
    CHECK(g.scene.find_by_name("Coin").is_null());
    const auto* r = g.scene.world().get<GameRulesComponent>(rules);
    CHECK(r->score == doctest::Approx(3));
    CHECK(r->state == GameState::Won);
    CHECK(std::count(events.begin(), events.end(), "collected") == 3);
    CHECK(std::count(events.begin(), events.end(), "game_won") == 1);
    const Entity banner = g.scene.find_by_name("Banner");
    CHECK(g.scene.world().get<gameui::UiTextComponent>(banner)->text == "You win!");
    CHECK(g.scene.world().get<gameui::UiRectComponent>(banner)->visible);
    // Movement stops once the game is over.
    const float x = g.pos("Player").x;
    g.hold("D", 30);
    CHECK(g.pos("Player").x == doctest::Approx(x).epsilon(0.05));
}

TEST_CASE("behaviours: hazards hurt, respawn costs a life and game over restarts the scene") {
    Game g;
    g.ground_2d({0, -0.5f}, {80, 1});
    const Entity p = g.player_2d({0, 1});
    auto& hp = g.scene.world().add<HealthComponent>(p);
    hp.max = hp.current = 1;
    hp.on_death = DeathAction::Respawn;
    const Entity spikes = g.sprite("Spikes", {3, 0.25f}, {1, 0.5f});
    g.scene.world().add<HazardComponent>(spikes);
    const Entity coin = g.sprite("Coin", {-3, 0.8f}, {0.5f, 0.5f});
    g.scene.world().add<CollectibleComponent>(coin);
    const Entity rules = g.scene.create("Rules");
    auto& gr = g.scene.world().add<GameRulesComponent>(rules);
    gr.lives = 2;
    gr.restart_delay = 0.5f;
    g.run(20);
    const float start_x = g.pos(p).x;

    // Pick up the coin, then run into the spikes: one life lost, back at the start.
    g.hold("A", 40);
    CHECK(g.scene.find_by_name("Coin").is_null());
    auto walk_until = [&](auto done) {
        g.input.set_key("D", true);
        for (int i = 0; i < 240 && !done(); ++i) g.run(1);
        g.input.set_key("D", false);
    };
    walk_until([&] { return g.scene.world().get<GameRulesComponent>(rules)->lives_left == 1; });
    CHECK(g.scene.world().get<GameRulesComponent>(rules)->lives_left == 1);
    CHECK(g.scene.world().get<HealthComponent>(p)->current == doctest::Approx(1));
    g.run(1);
    CHECK(std::abs(g.pos(p).x - start_x) < 0.5f); // respawned where play started

    // Again: no lives left -> game over -> the scene restarts as it was when play began.
    g.run(70); // invulnerability wears off
    walk_until([&] { return g.scene.world().get<GameRulesComponent>(rules)->state != GameState::Playing; });
    g.run(1);
    CHECK(g.scene.world().get<GameRulesComponent>(rules)->state == GameState::Lost);
    CHECK(g.scene.world().get<gameui::UiTextComponent>(g.scene.find_by_name("Banner"))->text == "Game over");
    g.run(60);
    REQUIRE(g.loaded.size() == 1);
    CHECK(!g.scene.find_by_name("Coin").is_null()); // the coin is back
    const Entity r2 = g.scene.find_by_name("Rules");
    g.run(5);
    CHECK(g.scene.world().get<GameRulesComponent>(r2)->state == GameState::Playing);
    CHECK(g.scene.world().get<GameRulesComponent>(r2)->lives_left == 2);
    CHECK(g.pos("Player").x == doctest::Approx(start_x).epsilon(0.1));
}

TEST_CASE("behaviours: stomping a patrolling enemy defeats it and bounces the player") {
    Game g;
    g.ground_2d({0, -0.5f}, {80, 1});
    const Entity p = g.player_2d({0, 4});
    g.scene.world().add<HealthComponent>(p).on_death = DeathAction::Respawn;
    const Entity enemy = g.sprite("Slime", {0.2f, 0.5f}, {1, 1});
    auto& hz = g.scene.world().add<HazardComponent>(enemy);
    hz.stompable = true;
    auto& pa = g.scene.world().add<PatrolComponent>(enemy);
    pa.offset = {1, 0, 0};
    pa.speed = 0.5f;
    bool stomped = false;
    gameplay::listen(g.scene, "stomped", [&](Scene&, const gameplay::GameplayEvent&) { stomped = true; });
    float peak_after = 0;
    for (int i = 0; i < 120; ++i) {
        g.run(1);
        if (stomped) peak_after = std::max(peak_after, g.pos(p).y);
    }
    CHECK(stomped);
    CHECK(g.scene.find_by_name("Slime").is_null());
    CHECK(g.scene.world().get<HealthComponent>(p)->current == doctest::Approx(3)); // unhurt
    CHECK(peak_after > 1.5f);                                                      // bounced up
}

TEST_CASE("behaviours: patrol walks between its ends and waits; chase follows a player in range") {
    Game g(false); // plain transforms, no physics
    const Entity guard = g.scene.create("Guard");
    auto& pa = g.scene.world().add<PatrolComponent>(guard);
    pa.offset = {2, 0, 0};
    pa.speed = 2;
    pa.wait = 0.25f;
    const Entity hunter = g.scene.create("Hunter");
    g.scene.world().get<Transform>(hunter)->position = {0, 0, 5};
    auto& ch = g.scene.world().add<ChaseComponent>(hunter);
    ch.detect_radius = 4;
    ch.lose_radius = 6;
    const Entity hero = g.scene.create("Hero");
    g.scene.world().get<Transform>(hero)->position = {6, 0, 8};
    g.scene.world().add<TopDownMovementComponent>(hero).camera_relative = false;

    float max_x = 0;
    for (int i = 0; i < 70; ++i) {
        g.run(1);
        max_x = std::max(max_x, g.pos(guard).x);
    }
    CHECK(max_x == doctest::Approx(2).epsilon(0.02));
    g.run(50);
    CHECK(g.pos(guard).x < 1.0f); // walking back
    CHECK(g.pos(hunter).z == doctest::Approx(5)); // the hero is out of range

    // Walk the hero (no physics: moves its Transform) towards the hunter.
    g.hold("A", 50); // -x
    g.hold("W", 40); // -z
    const Vec3 hero_at = g.pos(hero);
    g.run(120);
    CHECK(math::length(g.pos(hunter) - hero_at) < 1.0f);
    CHECK(g.scene.world().get<ChaseComponent>(hunter)->chasing);
}

TEST_CASE("behaviours: a shooter fires bullets that damage enemies; lifetime cleans them up") {
    Game g(false);
    const Entity hero = g.sprite("Hero", {0, 0});
    g.scene.world().add<TopDownMovementComponent>(hero);
    g.scene.world().add<ShooterComponent>(hero).cooldown = 0.2f;
    const Entity target = g.sprite("Target", {5, 0});
    g.scene.world().add<HealthComponent>(target).max = 2;
    g.scene.world().get<HealthComponent>(target)->current = 2;
    g.scene.world().get<HealthComponent>(target)->invulnerable_time = 0;
    g.scene.world().add<gameplay::TagsComponent>(target).tags = "Enemy";
    g.run(2);
    g.input.set_mouse(0, true);
    g.run(1);
    g.input.set_mouse(0, false);
    g.run(1);
    REQUIRE(!g.scene.find_by_name("Bullet").is_null());
    g.run(40);
    CHECK(g.scene.world().get<HealthComponent>(target)->current == doctest::Approx(1));
    CHECK(g.scene.find_by_name("Bullet").is_null()); // destroyed on hit
    g.input.set_mouse(0, true);
    g.run(1);
    g.input.set_mouse(0, false);
    g.run(40);
    CHECK(g.scene.find_by_name("Target").is_null()); // Health on_death = destroy

    // A missed shot expires after its lifetime.
    g.input.set_mouse(0, true);
    g.run(1);
    g.input.set_mouse(0, false);
    g.run(1);
    CHECK(!g.scene.find_by_name("Bullet").is_null());
    g.run(200);
    CHECK(g.scene.find_by_name("Bullet").is_null());
}

TEST_CASE("behaviours: spawners create prefab copies up to max_alive") {
    Game g(false);
    {
        Scene src;
        const Entity root = src.create("Bat");
        src.world().add<LifetimeComponent>(root).seconds = 100;
        REQUIRE(scene::save_prefab_file(scene::make_prefab(src, root), g.project.root / "assets" / "prefabs" / "bat.vprefab").ok());
    }
    const Entity sp = g.scene.create("Cave");
    auto& c = g.scene.world().add<SpawnerComponent>(sp);
    c.prefab = "prefabs/bat.vprefab";
    c.interval = 0.5f;
    c.max_alive = 3;
    c.radius = 2;
    g.run(2);
    CHECK(g.scene.world().get<SpawnerComponent>(sp)->spawned == 1); // spawn_on_start
    g.run(240);
    CHECK(g.scene.world().get<SpawnerComponent>(sp)->spawned == 3);
    std::size_t bats = 0;
    g.scene.world().each<LifetimeComponent, Transform>([&](LifetimeComponent&, Transform& t) {
        ++bats;
        CHECK(math::length(t.position) <= 2.01f);
    });
    CHECK(bats == 3);
    // Destroying one lets the spawner make another.
    g.scene.destroy(g.scene.find_by_name("Bat"));
    g.run(40);
    CHECK(g.scene.world().get<SpawnerComponent>(sp)->spawned == 4);
}

TEST_CASE("behaviours: goals load the next scene once every coin is collected; checkpoints move respawn") {
    Game g(false);
    {
        Scene next;
        next.create("Level 2 marker");
        REQUIRE(next.save_file(g.project.root / "scenes" / "level2.vscene").ok());
    }
    const Entity hero = g.scene.create("Hero");
    g.scene.world().add<TopDownMovementComponent>(hero).camera_relative = false;
    g.scene.world().add<HealthComponent>(hero);
    const Entity flag = g.scene.create("Flag");
    g.scene.world().get<Transform>(flag)->position = {4, 0, 0};
    auto& goal = g.scene.world().add<GoalComponent>(flag);
    goal.action = GoalAction::NextScene;
    goal.scene = "scenes/level2.vscene";
    goal.require_all_collectibles = true;
    const Entity coin = g.scene.create("Coin");
    g.scene.world().get<Transform>(coin)->position = {0, 0, -4};
    g.scene.world().add<CollectibleComponent>(coin);
    const Entity cp = g.scene.create("Checkpoint");
    g.scene.world().get<Transform>(cp)->position = {2, 0, 0};
    g.scene.world().add<CheckpointComponent>(cp);
    g.run(2);
    g.hold("D", 70); // over the checkpoint and the goal: the coin is still there
    CHECK(g.loaded.empty());
    CHECK(g.scene.world().get<CheckpointComponent>(cp)->reached);
    CHECK(g.scene.world().get<HealthComponent>(hero)->respawn_point.x == doctest::Approx(2));
    g.hold("A", 70);
    g.hold("W", 55);
    CHECK(g.scene.find_by_name("Coin").is_null());
    g.hold("S", 55);
    g.hold("D", 70);
    REQUIRE(g.loaded.size() == 1);
    CHECK(g.loaded[0] == "scenes/level2.vscene");
    CHECK(!g.scene.find_by_name("Level 2 marker").is_null());
}

TEST_CASE("behaviours: score and lives carry to the next level; game over restarts it with the entry score") {
    Game g(false);
    {
        // Level 2: its own Game Rules, a player standing in lava.
        Scene next;
        const Entity rules = next.create("Game Rules");
        auto& gr = next.world().add<GameRulesComponent>(rules);
        gr.lives = 3;
        gr.restart_delay = 0.2f;
        const Entity hero = next.create("Hero");
        next.world().add<HealthComponent>(hero).on_death = DeathAction::Respawn;
        next.world().add<TopDownMovementComponent>(hero).camera_relative = false;
        const Entity lava = next.create("Lava");
        auto& hz = next.world().add<HazardComponent>(lava);
        hz.instant_kill = true;
        REQUIRE(next.save_file(g.project.root / "scenes" / "level2.vscene").ok());
    }
    const Entity rules = g.scene.create("Game Rules");
    g.scene.world().add<GameRulesComponent>(rules).lives = 3;
    const Entity hero = g.scene.create("Hero");
    g.scene.world().add<TopDownMovementComponent>(hero).camera_relative = false;
    const Entity flag = g.scene.create("Flag");
    g.scene.world().get<Transform>(flag)->position = {3, 0, 0};
    auto& goal = g.scene.world().add<GoalComponent>(flag);
    goal.action = GoalAction::NextScene;
    goal.scene = "scenes/level2.vscene";
    g.run(2);
    auto* r1 = g.scene.world().get<GameRulesComponent>(rules);
    r1->score = 7;
    r1->lives_left = 2;
    g.input.set_key("D", true);
    for (int i = 0; i < 120 && g.loaded.empty(); ++i) g.run(1);
    g.input.set_key("D", false);
    REQUIRE(g.loaded.size() == 1);
    const auto rules2 = [&] { return g.scene.world().get<GameRulesComponent>(g.scene.find_by_name("Game Rules")); };
    g.run(1);
    REQUIRE(rules2());
    CHECK(rules2()->initialised);
    CHECK(rules2()->score == doctest::Approx(7)); // carried over
    CHECK(rules2()->lives_left <= 2);             // the lava may already have taken one
    // Two lives go in the lava: game over, then the level restarts with the score it began with
    // and a fresh set of lives.
    for (int i = 0; i < 400 && g.loaded.size() < 2; ++i) {
        if (auto* gr = rules2(); gr && gr->state == GameState::Playing) gr->score = 50;
        g.run(1);
    }
    REQUIRE(g.loaded.size() == 2);
    g.run(1);
    REQUIRE(rules2());
    CHECK(rules2()->score == doctest::Approx(7));
    CHECK(rules2()->lives_left >= 2);
    // Turning carry_over off starts the next level fresh.
    Game f(false);
    {
        Scene next;
        next.world().add<GameRulesComponent>(next.create("Game Rules"));
        REQUIRE(next.save_file(f.project.root / "scenes" / "level2.vscene").ok());
    }
    const Entity fr = f.scene.create("Game Rules");
    f.scene.world().add<GameRulesComponent>(fr).carry_over = false;
    const Entity fh = f.scene.create("Hero");
    f.scene.world().add<TopDownMovementComponent>(fh).camera_relative = false;
    const Entity ff = f.scene.create("Flag");
    f.scene.world().get<Transform>(ff)->position = {3, 0, 0};
    auto& fg = f.scene.world().add<GoalComponent>(ff);
    fg.action = GoalAction::NextScene;
    fg.scene = "scenes/level2.vscene";
    f.run(2);
    f.scene.world().get<GameRulesComponent>(fr)->score = 9;
    f.hold("D", 60);
    REQUIRE(f.loaded.size() == 1);
    f.run(1);
    CHECK(f.scene.world().get<GameRulesComponent>(f.scene.find_by_name("Game Rules"))->score == 0);
}

TEST_CASE("behaviours: script scene.load carries score, lives and time like a Goal; reload restarts; carry_over = false starts fresh") {
    Game g(false);
    {
        Scene next;
        auto& gr = next.world().add<GameRulesComponent>(next.create("Game Rules"));
        gr.lives = 5;
        REQUIRE(next.save_file(g.project.root / "scenes" / "level2.vscene").ok());
    }
    const Entity rules = g.scene.create("Game Rules");
    g.scene.world().add<GameRulesComponent>(rules).lives = 3;
    g.run(2);
    auto* r1 = g.scene.world().get<GameRulesComponent>(rules);
    REQUIRE(r1->initialised);
    r1->score = 12;
    r1->lives_left = 2;
    r1->elapsed = 30;
    const auto rules2 = [&] { return g.scene.world().get<GameRulesComponent>(g.scene.find_by_name("Game Rules")); };
    REQUIRE(g.host->eval(R"lua(assert(scene.load("scenes/level2.vscene")))lua", &g.scene).ok());
    g.run(2);
    REQUIRE(g.loaded.size() == 1);
    REQUIRE(rules2());
    CHECK(rules2()->initialised);
    CHECK(rules2()->score == doctest::Approx(12));
    CHECK(rules2()->lives_left == 2); // carried, capped at the new level's 5
    CHECK(rules2()->elapsed >= 30.0f);

    // scene.reload() restarts like game over: the score the level began with, fresh lives.
    rules2()->score = 99;
    rules2()->lives_left = 1;
    REQUIRE(g.host->eval(R"lua(assert(scene.reload()))lua", &g.scene).ok());
    g.run(2);
    REQUIRE(g.loaded.size() == 2);
    REQUIRE(rules2());
    CHECK(rules2()->score == doctest::Approx(12));
    CHECK(rules2()->lives_left == 5);

    // params.carry_over = false: a fresh start (the params still reach the scene).
    rules2()->score = 40;
    REQUIRE(g.host->eval(R"lua(assert(scene.load("scenes/level2.vscene", { carry_over = false, from = "menu" })))lua", &g.scene).ok());
    g.run(2);
    REQUIRE(g.loaded.size() == 3);
    REQUIRE(rules2());
    CHECK(rules2()->score == doctest::Approx(0));
    CHECK(rules2()->lives_left == 5);
    auto from = g.host->eval(R"lua(return scene.params().from)lua", &g.scene);
    REQUIRE(from.ok());
    CHECK(from->as_string_or("") == "menu");

    // Rules without carry_over ignore script loads too.
    rules2()->score = 8;
    rules2()->carry_over = false;
    REQUIRE(g.host->eval(R"lua(assert(scene.load("scenes/level2.vscene")))lua", &g.scene).ok());
    g.run(2);
    REQUIRE(g.loaded.size() == 4);
    CHECK(rules2()->score == doctest::Approx(0));
}

TEST_CASE("behaviours: top-down 3D movement walks a character relative to the camera; camera follows") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity hero = g.scene.create("Player");
    g.scene.world().add<TopDownMovementComponent>(hero).jump_speed = 6;
    const Entity cam = g.scene.create("Camera");
    g.scene.world().add<scene::CameraComponent>(cam);
    g.scene.world().get<Transform>(cam)->position = {0, 3, 8};
    g.scene.world().add<CameraFollowComponent>(cam).smoothing = 0;
    g.run(30);
    REQUIRE(g.scene.world().has<physics::CharacterControllerComponent>(hero));
    g.hold("W", 60); // away from the camera: -Z
    CHECK(g.pos(hero).z < -3.0f);
    CHECK(std::abs(g.pos(hero).x) < 0.3f);
    // Faces where it walks (forward is -Z).
    const Vec3 fwd = g.scene.world().get<Transform>(hero)->rotation.rotate({0, 0, -1});
    CHECK(fwd.z < -0.9f);
    g.run(1);
    CHECK(g.pos(cam).z == doctest::Approx(g.pos(hero).z + 8).epsilon(0.05));
    // Jumping.
    const float y0 = g.pos(hero).y;
    float peak = y0;
    g.input.set_key("Space", true);
    for (int i = 0; i < 40; ++i) {
        g.run(1);
        peak = std::max(peak, g.pos(hero).y);
    }
    g.input.set_key("Space", false);
    CHECK(peak - y0 > 1.0f);
}

TEST_CASE("behaviours: patrols turn at walls and ledges; projectiles stop at walls") {
    Game g(false); // plain transforms: the checks use collider bounds, not physics contacts
    g.ground_2d({0, -0.5f}, {6, 1}); // a platform from x -3 to 3
    const Entity wall = g.ground_2d({2.5f, 1.5f}, {1, 3});
    g.scene.world().get<scene::Name>(wall)->value = "Wall";

    const Entity walker = g.sprite("Walker", {0, 0.5f});
    auto& pa = g.scene.world().add<PatrolComponent>(walker);
    pa.offset = {10, 0, 0};
    pa.speed = 3;
    pa.wait = 0;
    const Entity edger = g.sprite("Edger", {0, 0.5f});
    auto& pe = g.scene.world().add<PatrolComponent>(edger);
    pe.offset = {-10, 0, 0};
    pe.speed = 3;
    pe.wait = 0;
    pe.turn_at_ledges = true;

    float walker_max = -1e9f, edger_min = 1e9f;
    for (int i = 0; i < 240; ++i) {
        g.run(1);
        walker_max = std::max(walker_max, g.pos(walker).x);
        edger_min = std::min(edger_min, g.pos(edger).x);
    }
    CHECK(walker_max < 1.6f);  // the wall starts at x 2; the walker is 1 wide
    CHECK(walker_max > 1.3f);  // and it got there
    CHECK(edger_min > -3.2f);  // never walked past the platform's left edge at -3
    CHECK(edger_min < -2.3f);

    // Turning off wall checks lets the walker go through (no physics here).
    g.scene.world().get<PatrolComponent>(walker)->turn_at_walls = false;
    g.scene.world().get<PatrolComponent>(walker)->returning = false;
    float later_max = -1e9f;
    for (int i = 0; i < 240; ++i) {
        g.run(1);
        later_max = std::max(later_max, g.pos(walker).x);
    }
    CHECK(later_max > 3.0f);

    // A bullet fired at a target behind the wall hits the wall instead.
    const Entity target = g.sprite("Target", {5, 1});
    g.scene.world().add<HealthComponent>(target).invulnerable_time = 0;
    g.scene.world().add<gameplay::TagsComponent>(target).tags = "Enemy";
    const Entity bullet = g.sprite("Shot", {0, 1}, {0.2f, 0.2f});
    g.scene.world().add<ProjectileComponent>(bullet).velocity = {10, 0, 0};
    g.run(60);
    CHECK(g.scene.find_by_name("Shot").is_null());
    CHECK(g.scene.world().get<HealthComponent>(target)->current == doctest::Approx(3));

    const Entity ghost = g.sprite("Ghost", {0, 1}, {0.2f, 0.2f});
    auto& gp = g.scene.world().add<ProjectileComponent>(ghost);
    gp.velocity = {10, 0, 0};
    gp.stop_at_walls = false;
    g.run(60);
    CHECK(g.scene.world().get<HealthComponent>(target)->current == doctest::Approx(2));
}

TEST_CASE("behaviours: moving platforms carry the player in 2D and 3D, wait for them and spin") {
    SUBCASE("2D") {
        Game g;
        const Entity lift = g.sprite("Lift", {0, 0}, {3, 0.5f});
        auto& mp = g.scene.world().add<MovingPlatformComponent>(lift);
        mp.offset = {6, 0, 0};
        mp.smooth = false;
        mp.wait = 0;
        mp.wait_for_player = true;
        const Entity p = g.player_2d({0, 3});
        g.run(5);
        // Became a kinematic solid sized from its sprite; does not move until stood on.
        REQUIRE(g.scene.world().has<physics::RigidBody2DComponent>(lift));
        CHECK(g.scene.world().get<physics::RigidBody2DComponent>(lift)->type == physics::BodyType::Kinematic);
        CHECK(g.scene.world().get<physics::Collider2DComponent>(lift)->size.x == doctest::Approx(3));
        CHECK(g.pos(lift).x == doctest::Approx(0));
        g.run(60); // lands, the lift starts
        CHECK(g.pos(lift).x > 0.5f);
        g.run(60);
        const float lx = g.pos(lift).x;
        CHECK(lx > 2.5f);
        CHECK(g.pos(p).x == doctest::Approx(lx).epsilon(0.15));
        CHECK(g.pos(p).y > 0.2f); // still on top
        g.run(240); // back and forth, never past its ends
        CHECK(g.pos(lift).x >= -1e-3f);
        CHECK(g.pos(lift).x <= 6.001f);
    }
    SUBCASE("3D") {
        Game g;
        const Entity lift = g.scene.create("Lift");
        physics::ColliderComponent gc;
        gc.size = {3, 0.5f, 3};
        g.scene.world().add<physics::ColliderComponent>(lift, gc);
        auto& mp = g.scene.world().add<MovingPlatformComponent>(lift);
        mp.offset = {0, 0, -6};
        mp.smooth = false;
        mp.once = true;
        mp.wait = 0;
        const Entity hero = g.scene.create("Player");
        g.scene.world().get<Transform>(hero)->position = {0, 1.5f, 0};
        g.scene.world().add<TopDownMovementComponent>(hero);
        g.run(240);
        CHECK(g.scene.world().get<physics::RigidBodyComponent>(lift)->type == physics::BodyType::Kinematic);
        CHECK(g.pos(lift).z == doctest::Approx(-6)); // once: stays at the far end
        CHECK(g.pos(hero).z < -4.5f);
        CHECK(g.pos(hero).y > 0.2f);
    }
    SUBCASE("spin") {
        Game g(false);
        const Entity saw = g.sprite("Saw", {0, 0});
        g.scene.world().add<MovingPlatformComponent>(saw) = MovingPlatformComponent{.offset = {}, .spin = 90};
        g.run(60);
        const Vec3 x = g.scene.world().get<Transform>(saw)->rotation.rotate({1, 0, 0});
        CHECK(x.y == doctest::Approx(1).epsilon(0.05)); // a quarter turn about Z in one second
    }
}

TEST_CASE("behaviours: triggers show signs, open locked doors with a key, start lifts and win") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    const Entity p = g.player_2d({0, 0.6f});
    // A sign: a message while the player passes.
    const Entity sign = g.sprite("Sign", {3, 0.5f});
    auto& st = g.scene.world().add<TriggerComponent>(sign);
    st.message = "Welcome";
    st.message_time = 0;
    // A key and a locked door (a solid wall).
    const Entity key = g.sprite("Key", {12, 0.5f}, {0.5f, 0.5f});
    auto& kc = g.scene.world().add<CollectibleComponent>(key);
    kc.kind = CollectibleKind::Item;
    kc.item = "Key";
    const Entity door = g.ground_2d({8, 1.5f}, {1, 3});
    g.scene.world().get<scene::Name>(door)->value = "Door";
    auto& dt = g.scene.world().add<TriggerComponent>(door);
    dt.required_item = "Key";
    dt.action = TriggerAction::Remove;
    dt.message = "The door opens";
    // A switch that starts a lift.
    const Entity lift = g.sprite("Lift", {20, 3}, {2, 0.4f});
    auto& mp = g.scene.world().add<MovingPlatformComponent>(lift);
    mp.offset = {0, 2, 0};
    mp.wait_for_trigger = true;
    const Entity sw = g.sprite("Switch", {16, 0.5f});
    auto& sc = g.scene.world().add<TriggerComponent>(sw);
    sc.action = TriggerAction::Start;
    sc.target = "Lift";
    const auto message = [&]() -> std::string {
        const Entity m = g.scene.find_by_name("Message (Trigger)");
        if (m.is_null() || g.scene.children(m).empty()) return {};
        const Entity box = g.scene.children(m).front();
        if (!g.scene.world().get<gameui::UiRectComponent>(box)->visible) return {};
        for (const Entity c : g.scene.children(box)) return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };

    g.run(20);
    g.hold("D", 30); // reaches the sign
    CHECK(g.pos(p).x > 2.3f);
    CHECK(message() == "Welcome");
    g.hold("D", 60); // stopped by the locked door
    CHECK(g.pos(p).x < 7.6f);
    CHECK(message() == "You need a Key");
    CHECK_FALSE(g.scene.find_by_name("Door").is_null());
    // Fetch the key (teleport past the door), come back to it.
    g.scene.world().get<Transform>(p)->position = {12, 0.6f, 0};
    g.run(5);
    CHECK(g.scene.find_by_name("Key").is_null());
    CHECK(gameplay::item_count(g.scene, p, "Key") == 1);
    CHECK(message() == "You found a Key");
    g.hold("A", 50);
    CHECK(g.scene.find_by_name("Door").is_null()); // opened and the key is used up
    CHECK(gameplay::item_count(g.scene, p, "Key") == 0);
    CHECK(message() == "The door opens");
    // The lift waits for its switch.
    CHECK(g.pos("Lift").y == doctest::Approx(3));
    g.scene.world().get<Transform>(p)->position = {16, 0.6f, 0};
    g.run(60);
    CHECK(g.pos("Lift").y > 3.5f);
    // A finish line wins.
    const Entity rules = g.scene.create("Rules");
    g.scene.world().add<GameRulesComponent>(rules).show_hud = false;
    const Entity finish = g.sprite("Finish", {25, 0.5f});
    g.scene.world().add<TriggerComponent>(finish).action = TriggerAction::Win;
    g.run(2);
    g.scene.world().get<Transform>(p)->position = {25, 0.6f, 0};
    g.run(5);
    CHECK(g.scene.world().get<GameRulesComponent>(rules)->state == GameState::Won);
}

TEST_CASE("behaviours: jump pads launch the player in 2D and 3D") {
    SUBCASE("2D") {
        Game g;
        g.ground_2d({0, -0.5f}, {40, 1});
        const Entity pad = g.sprite("Pad", {3, 0.15f}, {1.2f, 0.3f});
        g.scene.world().add<JumpPadComponent>(pad).strength = 14;
        const Entity p = g.player_2d({0, 0.6f});
        g.run(20);
        float peak = g.pos(p).y;
        g.input.set_key("D", true);
        for (int i = 0; i < 70; ++i) {
            g.run(1);
            peak = std::max(peak, g.pos(p).y);
        }
        g.input.set_key("D", false);
        CHECK(peak > 3.5f); // far above a normal jump's reach from walking
        CHECK(g.scene.world().get<PlatformerMovementComponent>(p)->jumps_used == 1);
    }
    SUBCASE("3D") {
        Game g;
        const Entity ground = g.scene.create("Ground");
        g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
        physics::ColliderComponent gc;
        gc.size = {40, 1, 40};
        g.scene.world().add<physics::ColliderComponent>(ground, gc);
        const Entity pad = g.scene.create("Pad");
        g.scene.world().get<Transform>(pad)->scale = {1.5f, 0.2f, 1.5f};
        g.scene.world().add<JumpPadComponent>(pad).strength = 12;
        const Entity hero = g.scene.create("Player");
        g.scene.world().get<Transform>(hero)->position = {0, 1, 0};
        g.scene.world().add<TopDownMovementComponent>(hero);
        float peak = -1;
        for (int i = 0; i < 90; ++i) {
            g.run(1);
            if (i > 30) peak = std::max(peak, g.pos(hero).y);
        }
        CHECK(peak > 3.0f);
    }
}

TEST_CASE("behaviours: the HUD lists the items the player carries") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    for (int i = 0; i < 2; ++i) {
        const Entity gem = g.sprite("Gem", {2.0f + static_cast<float>(i), 0.5f}, {0.4f, 0.4f});
        auto& c = g.scene.world().add<CollectibleComponent>(gem);
        c.kind = CollectibleKind::Item;
        c.item = "Gem";
        c.message = "Shiny";
    }
    g.scene.world().add<GameRulesComponent>(g.scene.create("Rules"));
    g.run(10);
    const Entity items = g.scene.find_by_name("Items");
    REQUIRE(!items.is_null());
    CHECK_FALSE(g.scene.world().get<gameui::UiRectComponent>(items)->visible); // nothing carried yet
    g.hold("D", 60);
    CHECK(gameplay::item_count(g.scene, p, "Gem") == 2);
    CHECK(g.scene.world().get<gameui::UiTextComponent>(items)->text == "Gem x2");
    CHECK(g.scene.world().get<gameui::UiRectComponent>(items)->visible);
}

TEST_CASE("behaviours: press-to-use triggers wait for the interact key") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity lever = g.sprite("Lever", {6, 0.5f});
    auto& tc = g.scene.world().add<TriggerComponent>(lever);
    tc.press_to_use = true;
    tc.message = "Click";
    tc.message_time = 0;
    int fired = 0;
    std::string by, by_name;
    gameplay::listen(g.scene, "triggered", [&](Scene&, const gameplay::GameplayEvent& ev) {
        ++fired;
        by = ev.payload["by"].as_string_or("");
        by_name = ev.payload["by_name"].as_string_or("");
    });
    const auto message = [&]() -> std::string {
        const Entity m = g.scene.find_by_name("Message (Trigger)");
        if (m.is_null() || g.scene.children(m).empty()) return {};
        const Entity box = g.scene.children(m).front();
        if (!g.scene.world().get<gameui::UiRectComponent>(box)->visible) return {};
        for (const Entity c : g.scene.children(box)) return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };
    g.run(10);
    g.scene.world().get<Transform>(p)->position = {6, 0.6f, 0};
    g.run(10);
    CHECK(fired == 0);
    CHECK(message() == "Press E");
    g.hold("E", 5);
    CHECK(fired == 1);
    CHECK(by == g.scene.uuid(p).to_string()); // ADR-0298: who set it off
    CHECK(by_name == g.scene.world().get<scene::Name>(p)->value);
    CHECK(message() == "Click");
    g.hold("E", 5); // once per visit
    CHECK(fired == 1);
    g.scene.world().get<Transform>(p)->position = {0, 0.6f, 0};
    g.run(10);
    CHECK(message().empty());
    g.scene.world().get<Transform>(p)->position = {6, 0.6f, 0};
    g.run(5);
    g.hold("E", 5);
    CHECK(fired == 2);
}

TEST_CASE("behaviours: the pause control freezes the game and resumes it") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    const Entity p = g.player_2d({0, 3});
    const Entity rules = g.scene.create("Rules");
    g.scene.world().add<GameRulesComponent>(rules);
    std::vector<std::string> events;
    gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) { events.push_back(ev.name); });
    g.run(3);
    const float y0 = g.pos(p).y;
    g.hold("Escape", 2);
    CHECK(gameplay::game_paused(g.scene));
    const float elapsed = g.scene.world().get<GameRulesComponent>(rules)->elapsed;
    const Entity banner = g.scene.find_by_name("Banner");
    REQUIRE_FALSE(banner.is_null());
    CHECK(g.scene.world().get<gameui::UiTextComponent>(banner)->text == "Paused");
    CHECK(g.scene.world().get<gameui::UiRectComponent>(banner)->visible);
    const float y1 = g.pos(p).y;
    CHECK(y1 == doctest::Approx(y0)); // paused on the press itself
    g.hold("D", 30);
    CHECK(g.pos(p).y == doctest::Approx(y1)); // frozen in the air, not moving right either
    CHECK(g.pos(p).x == doctest::Approx(0).epsilon(0.01));
    CHECK(g.scene.world().get<GameRulesComponent>(rules)->elapsed == doctest::Approx(elapsed));
    g.hold("Escape", 2);
    CHECK_FALSE(gameplay::game_paused(g.scene));
    g.run(30);
    CHECK(g.pos(p).y < y1);
    CHECK_FALSE(g.scene.world().get<gameui::UiRectComponent>(banner)->visible);
    CHECK(std::count(events.begin(), events.end(), "paused") == 1);
    CHECK(std::count(events.begin(), events.end(), "resumed") == 1);
    // Switched off, Escape does nothing.
    g.scene.world().get<GameRulesComponent>(rules)->allow_pause = false;
    g.hold("Escape", 2);
    CHECK_FALSE(gameplay::game_paused(g.scene));
}

TEST_CASE("behaviours: a title screen holds the game until the player presses Space") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity rules = g.scene.create("Rules");
    g.scene.world().add<GameRulesComponent>(rules).title = "Slime Quest";
    std::vector<std::string> events;
    gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) { events.push_back(ev.name); });
    g.run(5);
    CHECK(gameplay::game_paused(g.scene));
    const Entity banner = g.scene.find_by_name("Banner");
    REQUIRE_FALSE(banner.is_null());
    CHECK(g.scene.world().get<gameui::UiTextComponent>(banner)->text == "Slime Quest");
    const Entity m = g.scene.find_by_name("Message (Trigger)");
    REQUIRE_FALSE(m.is_null());
    const Entity box = g.scene.children(m).front();
    CHECK(g.scene.world().get<gameui::UiRectComponent>(box)->visible);
    CHECK(g.scene.world().get<gameui::UiTextComponent>(g.scene.children(box).front())->text == "Press Space to start");
    g.hold("D", 20);
    CHECK(g.pos(p).x == doctest::Approx(0).epsilon(0.01)); // nothing moves on the title
    g.hold("Escape", 2); // pause does nothing on the title either
    CHECK(gameplay::game_paused(g.scene));
    g.hold("Space", 2);
    CHECK_FALSE(gameplay::game_paused(g.scene));
    CHECK(std::count(events.begin(), events.end(), "game_started") == 1);
    g.hold("D", 30);
    CHECK(g.pos(p).x > 1);
    CHECK_FALSE(g.scene.world().get<gameui::UiRectComponent>(banner)->visible);
    CHECK_FALSE(g.scene.world().get<gameui::UiRectComponent>(box)->visible);
}

TEST_CASE("behaviours: a press-to-use trigger with | lines is a conversation") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity npc = g.sprite("Elder", {6, 0.5f});
    auto& tc = g.scene.world().add<TriggerComponent>(npc);
    tc.press_to_use = true;
    tc.message = "Hello, traveller. | The bridge is out.|Take the cave instead.";
    tc.action = TriggerAction::Remove;
    int talked = 0, fired = 0;
    gameplay::listen(g.scene, "talked", [&](Scene&, const gameplay::GameplayEvent&) { ++talked; });
    gameplay::listen(g.scene, "triggered", [&](Scene&, const gameplay::GameplayEvent&) { ++fired; });
    const auto message = [&]() -> std::string {
        const Entity m = g.scene.find_by_name("Message (Trigger)");
        if (m.is_null() || g.scene.children(m).empty()) return {};
        const Entity box = g.scene.children(m).front();
        if (!g.scene.world().get<gameui::UiRectComponent>(box)->visible) return {};
        for (const Entity c : g.scene.children(box)) return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };
    g.run(10);
    g.scene.world().get<Transform>(p)->position = {6, 0.6f, 0};
    g.run(5);
    CHECK(message() == "Press E");
    g.hold("E", 3);
    g.run(2);
    CHECK(message() == "Hello, traveller.");
    CHECK(talked == 1);
    g.run(60); // a conversation line waits for the next press
    CHECK(message() == "Hello, traveller.");
    g.hold("E", 3);
    g.run(2);
    CHECK(message() == "The bridge is out.");
    CHECK(fired == 0);
    CHECK(g.scene.world().alive(npc));
    g.hold("E", 3);
    g.run(2);
    CHECK(message() == "Take the cave instead.");
    CHECK(fired == 1); // the action runs on the last line
    CHECK_FALSE(g.scene.world().alive(npc));
}

TEST_CASE("behaviours: Game Rules keeps the best score between sessions") {
    const auto saves = std::filesystem::temp_directory_path() / "gamut_best_score_test";
    std::filesystem::remove_all(saves);
    const auto play = [&](float score, std::vector<std::string>& events) {
        Game g(false, saves);
        const Entity rules = g.scene.create("Rules");
        auto& gr = g.scene.world().add<GameRulesComponent>(rules);
        gr.score_to_win = 100;
        gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) { events.push_back(ev.name); });
        g.run(2);
        const Entity st = g.scene.find_by_name("Score");
        REQUIRE_FALSE(st.is_null());
        const std::string before = g.scene.world().get<gameui::UiTextComponent>(st)->text;
        g.scene.world().get<GameRulesComponent>(rules)->score = score;
        g.scene.world().get<GameRulesComponent>(rules)->time_limit = 0.01f; // ends the round
        g.run(3);
        CHECK(g.scene.world().get<GameRulesComponent>(rules)->state == GameState::Lost);
        return before;
    };
    std::vector<std::string> first, second, third;
    CHECK(play(7, first) == "Score 0 / 100");
    CHECK(std::count(first.begin(), first.end(), "new_best_score") == 1);
    CHECK(play(3, second) == "Score 0 / 100   Best 7");
    CHECK(std::count(second.begin(), second.end(), "new_best_score") == 0);
    CHECK(play(9, third) == "Score 0 / 100   Best 7");
    CHECK(std::count(third.begin(), third.end(), "new_best_score") == 1);
    std::vector<std::string> fourth;
    CHECK(play(0, fourth) == "Score 0 / 100   Best 9");
    std::filesystem::remove_all(saves);
}

TEST_CASE("behaviours: the HUD shows the player's health as a bar") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    auto& hp = g.scene.world().add<HealthComponent>(p);
    hp.max = hp.current = 4;
    const Entity rules = g.scene.create("Rules");
    g.scene.world().add<GameRulesComponent>(rules);
    g.run(3);
    const Entity back = g.scene.find_by_name("Health Bar");
    REQUIRE_FALSE(back.is_null());
    const Entity fill = g.scene.children(back).front();
    CHECK(g.scene.world().get<gameui::UiRectComponent>(back)->visible);
    CHECK(g.scene.world().get<gameui::UiRectComponent>(fill)->size.x == doctest::Approx(234));
    g.scene.world().get<HealthComponent>(p)->current = 1;
    g.run(1);
    CHECK(g.scene.world().get<gameui::UiRectComponent>(fill)->size.x == doctest::Approx(58.5f));
    CHECK(g.scene.world().get<gameui::UiPanelComponent>(fill)->color.r > 0.9f); // low health turns red
    // One-hit players (the default Health of 1 is not worth a bar) and Health Bar off hide it.
    g.scene.world().get<HealthComponent>(p)->max = 1;
    g.run(1);
    CHECK_FALSE(g.scene.world().get<gameui::UiRectComponent>(back)->visible);
    g.scene.world().get<HealthComponent>(p)->max = 4;
    g.scene.world().get<GameRulesComponent>(rules)->health_bar = false;
    g.run(1);
    CHECK_FALSE(g.scene.world().get<gameui::UiRectComponent>(back)->visible);
}

TEST_CASE("behaviours: 3D touches use the real collider shapes, not their bounds") {
    Game g;
    const Entity p = g.scene.create("Player");
    g.scene.world().add<physics::CharacterControllerComponent>(p).gravity_scale = 0;
    gameplay::add_tag(g.scene, p, "Player");
    const auto pickup = [&](const char* name, Vec3 at) {
        const Entity c = g.scene.create(name);
        g.scene.world().get<Transform>(c)->position = at;
        physics::ColliderComponent ball;
        ball.shape = physics::ColliderComponent::Shape::Sphere;
        ball.radius = 0.5f;
        ball.is_trigger = true;
        g.scene.world().add<physics::ColliderComponent>(c, ball);
        g.scene.world().add<CollectibleComponent>(c);
        return c;
    };
    const Entity coin = pickup("Coin", {0, 0.5f, 0});
    // The capsule overlaps the ball's bounding box corner but stays 0.12 m clear of the ball.
    g.scene.world().get<Transform>(p)->position = {0.65f, 0, 0.65f};
    g.run(5);
    CHECK(g.scene.world().alive(coin));
    g.scene.world().get<Transform>(p)->position = {0.4f, 0, 0.4f};
    g.run(3);
    CHECK_FALSE(g.scene.world().alive(coin));
    // Without a physics body on the pickup, its bounds decide as before.
    g.scene.world().get<Transform>(p)->position = {10, 0, 10};
    const Entity box_coin = g.scene.create("Box Coin");
    g.scene.world().get<Transform>(box_coin)->position = {10.65f, 0.5f, 10.65f};
    g.scene.world().add<CollectibleComponent>(box_coin);
    g.run(3);
    CHECK_FALSE(g.scene.world().alive(box_coin));
}

TEST_CASE("behaviours: 2D touches use the real collider shapes, not their bounds (ADR-1380)") {
    Game g;
    const Entity p = g.sprite("Player", {0.6f, 0.6f}, {0.3f, 0.3f});
    gameplay::add_tag(g.scene, p, "Player");
    physics::CharacterController2DComponent cc;
    cc.size = {0.3f, 0.3f};
    cc.top_down = true; // no gravity
    g.scene.world().add<physics::CharacterController2DComponent>(p, cc);
    const Entity coin = g.scene.create("Coin");
    physics::Collider2DComponent ball;
    ball.shape = physics::Collider2DComponent::Shape::Circle;
    ball.radius = 0.5f;
    ball.is_trigger = true;
    g.scene.world().add<physics::Collider2DComponent>(coin, ball);
    g.scene.world().add<CollectibleComponent>(coin);
    g.run(5);
    CHECK(g.scene.world().alive(coin)); // in the ball's bounding-box corner, clear of the ball
    g.scene.world().get<Transform>(p)->position = {0.3f, 0.3f, 0};
    g.run(3);
    CHECK_FALSE(g.scene.world().alive(coin));
}

TEST_CASE("behaviours: walls are met by their real collider shapes, not their bounds (ADR-1379)") {
    Game g;
    const auto rock = [&](const char* name, Vec3 at, bool round) {
        const Entity e = g.scene.create(name);
        g.scene.world().get<Transform>(e)->position = at;
        physics::ColliderComponent c;
        if (round) {
            c.shape = physics::ColliderComponent::Shape::Sphere;
            c.radius = 1;
        } else {
            c.size = {2, 2, 2};
        }
        g.scene.world().add<physics::ColliderComponent>(e, c);
        return e;
    };
    const auto shoot = [&](const char* name, float z) {
        const Entity b = g.scene.create(name);
        g.scene.world().get<Transform>(b)->position = {0, 0, z};
        physics::ColliderComponent c;
        c.shape = physics::ColliderComponent::Shape::Sphere;
        c.radius = 0.1f;
        c.is_trigger = true;
        g.scene.world().add<physics::ColliderComponent>(b, c);
        auto& pc = g.scene.world().add<ProjectileComponent>(b);
        pc.velocity = {10, 0, 0};
        pc.lifetime = 1;
        return b;
    };
    // The shot passes the ball's bounding-box corner, 0.06 m clear of the ball itself.
    (void)rock("Ball", {5, 0.85f, 0.85f}, true);
    (void)rock("Block", {5, 0.85f, 10.85f}, false); // the same bounds, but a box
    (void)shoot("Past Ball", 0);
    (void)shoot("Into Block", 10);
    float x_ball = 0, x_block = 0;
    for (int i = 0; i < 50; ++i) {
        g.run(1);
        if (const Entity e = g.scene.find_by_name("Past Ball"); !e.is_null()) x_ball = g.pos(e).x;
        if (const Entity e = g.scene.find_by_name("Into Block"); !e.is_null()) x_block = g.pos(e).x;
    }
    CHECK(x_ball > 6.5f); // flew on past the ball
    CHECK(x_block < 4.5f); // stopped at the block
}

TEST_CASE("behaviours: an Animate trigger hands a 3D door's collider to the swinging leaf so it follows the swing") {
    Game g;
    const Entity door = g.scene.create("Door");
    g.scene.world().get<Transform>(door)->position = {0, 1, -3};
    physics::ColliderComponent slab;
    slab.size = {2, 2, 0.2f};
    g.scene.world().add<physics::ColliderComponent>(door, slab);
    const Entity hinge = g.scene.create("Hinge", door); // the node the Open clip turns
    g.scene.world().get<Transform>(hinge)->position = {-1, 0, 0};
    g.scene.world().add<animation::AnimatorComponent>(hinge);
    auto& tc = g.scene.world().add<TriggerComponent>(door);
    tc.action = TriggerAction::Animate;
    const Entity p = g.scene.create("Player");
    g.scene.world().add<physics::CharacterControllerComponent>(p).gravity_scale = 0;
    gameplay::add_tag(g.scene, p, "Player");
    g.scene.world().get<Transform>(p)->position = {0, 0, 5};
    const auto hit = [&](float x) {
        const auto h = g.world->raycast({x, 1, 0}, {0, 0, -1}, 10, physics::kAllLayers, p);
        return h ? h->entity : Entity{};
    };
    const auto swing_proxy = [&] {
        for (const Entity ch : g.scene.children(hinge))
            if (g.scene.world().has<physics::ColliderComponent>(ch)) return ch;
        return Entity{};
    };
    g.run(3);
    CHECK(hit(0) == door);
    // Touching the door opens it; until the clip moves something the slab stays solid.
    g.scene.world().get<Transform>(p)->position = {0, 0, -2.5f};
    g.run(3);
    CHECK(g.scene.world().get<animation::AnimatorComponent>(hinge)->clip == "Open");
    CHECK_FALSE(g.scene.world().get<physics::ColliderComponent>(door)->is_trigger);
    g.scene.world().get<Transform>(p)->position = {0, 0, 5};
    // The clip starts turning the hinge: the slab moves to it as a kinematic copy.
    g.scene.world().get<Transform>(hinge)->rotation = math::Quat::axis_angle({0, 1, 0}, 0.05f);
    g.run(2);
    const Entity proxy = swing_proxy();
    REQUIRE_FALSE(proxy.is_null());
    CHECK(g.scene.world().get<physics::ColliderComponent>(door)->is_trigger);
    CHECK(g.scene.world().get<physics::RigidBodyComponent>(proxy)->type == physics::BodyType::Kinematic);
    const Vec3 at_rest = math::Mat4{g.scene.world_matrix(door)}.transform_point({});
    g.scene.world().get<Transform>(hinge)->rotation = {};
    g.run(2);
    CHECK(math::length(g.scene.world_matrix(proxy).transform_point({}) - at_rest) < 1e-3f); // placed where the slab was
    CHECK(hit(0) == proxy);
    // Swung 90 degrees, the doorway is clear and the leaf stands along the hinge side.
    g.scene.world().get<Transform>(hinge)->rotation = math::Quat::axis_angle({0, 1, 0}, 1.5707963f);
    g.run(3);
    CHECK(hit(0).is_null());
    CHECK(hit(-1) == proxy);
    const Vec3 open_at = g.scene.world_matrix(proxy).transform_point({});
    CHECK(open_at.x == doctest::Approx(-1.0f).epsilon(0.01));
    CHECK(open_at.z == doctest::Approx(-4.0f).epsilon(0.01));
    // Closing swings it back: it blocks again without the original becoming solid.
    g.scene.world().get<Transform>(p)->position = {0, 0, -2.5f};
    g.run(3);
    g.scene.world().get<Transform>(p)->position = {0, 0, 5};
    CHECK(g.scene.world().get<animation::AnimatorComponent>(hinge)->clip == "Close");
    g.scene.world().get<Transform>(hinge)->rotation = {};
    g.run(3);
    CHECK(hit(0) == proxy);
    CHECK(g.scene.world().get<physics::ColliderComponent>(door)->is_trigger);
    std::size_t proxies = 0;
    for (const Entity ch : g.scene.children(hinge)) proxies += g.scene.world().has<physics::ColliderComponent>(ch);
    CHECK(proxies == 1); // reopening reuses it
}

TEST_CASE("behaviours: an Animate trigger whose clip moves nothing makes a 3D door passable after the wait") {
    Game g;
    const Entity door = g.scene.create("Door");
    g.scene.world().get<Transform>(door)->position = {0, 1, -3};
    physics::ColliderComponent slab;
    slab.size = {2, 2, 0.2f};
    g.scene.world().add<physics::ColliderComponent>(door, slab);
    g.scene.world().add<animation::AnimatorComponent>(g.scene.create("Leaf", door));
    g.scene.world().add<TriggerComponent>(door).action = TriggerAction::Animate;
    const Entity p = g.scene.create("Player");
    g.scene.world().add<physics::CharacterControllerComponent>(p).gravity_scale = 0;
    gameplay::add_tag(g.scene, p, "Player");
    g.scene.world().get<Transform>(p)->position = {0, 0, -2.5f};
    g.run(3);
    g.scene.world().get<Transform>(p)->position = {0, 0, 5};
    CHECK_FALSE(g.scene.world().get<physics::ColliderComponent>(door)->is_trigger);
    g.run(125);
    CHECK(g.scene.world().get<physics::ColliderComponent>(door)->is_trigger);
}

TEST_CASE("behaviours: an Animate trigger opens and closes an animated door and lets the player through") {
    Game g(false);
    const Entity p = g.player_2d({0, 0.6f});
    const Entity door = g.sprite("Door", {6, 1}, {1, 2});
    physics::Collider2DComponent solid;
    solid.size = {1, 2};
    g.scene.world().add<physics::Collider2DComponent>(door, solid);
    const Entity leaf = g.scene.create("Leaf", door);
    g.scene.world().add<animation::AnimatorComponent>(leaf);
    const Entity sensor = g.scene.create("Sensor", door); // already a trigger: never made solid
    physics::ColliderComponent sense;
    sense.is_trigger = true;
    g.scene.world().add<physics::ColliderComponent>(sensor, sense);
    auto& tc = g.scene.world().add<TriggerComponent>(door);
    tc.action = TriggerAction::Animate;
    tc.press_to_use = true;
    int fired = 0;
    gameplay::listen(g.scene, "triggered", [&](Scene&, const gameplay::GameplayEvent&) { ++fired; });
    const auto clip = [&] { return g.scene.world().get<animation::AnimatorComponent>(leaf)->clip; };
    const auto passable = [&] { return g.scene.world().get<physics::Collider2DComponent>(door)->is_trigger; };
    const auto visit = [&] {
        g.scene.world().get<Transform>(p)->position = {0, 0.6f, 0};
        g.run(3);
        g.scene.world().get<Transform>(p)->position = {6, 0.6f, 0};
        g.run(3);
        g.hold("E", 3);
    };
    g.run(3);
    CHECK(clip().empty());
    visit();
    CHECK(fired == 1);
    CHECK(clip() == "Open");
    CHECK(passable());
    CHECK(g.scene.world().get<physics::ColliderComponent>(sensor)->is_trigger);
    visit();
    CHECK(fired == 2);
    CHECK(clip() == "Close");
    CHECK_FALSE(passable());
    CHECK(g.scene.world().get<physics::ColliderComponent>(sensor)->is_trigger); // was a trigger before
    visit();
    CHECK(clip() == "Open");

    // Without animation_back every use plays the same clip and the door stays open.
    auto* t = g.scene.world().get<TriggerComponent>(door);
    t->animation = "Wheel_Unlock";
    t->animation_back.clear();
    visit();
    CHECK(clip() == "Wheel_Unlock");
    CHECK(passable());
    visit();
    CHECK(clip() == "Wheel_Unlock");
    CHECK(passable());

    // passable_when_open off: the collider stays solid.
    t = g.scene.world().get<TriggerComponent>(door);
    t->animation_back = "Close";
    t->passable_when_open = false;
    visit(); // closes (restores the collider it opened)
    CHECK_FALSE(passable());
    visit(); // opens without touching colliders
    CHECK(clip() == "Wheel_Unlock");
    CHECK_FALSE(passable());

    // A target without an Animator only warns; the trigger still fires.
    const Entity crate = g.sprite("Crate", {12, 0.5f});
    auto& tc2 = g.scene.world().add<TriggerComponent>(crate);
    tc2.action = TriggerAction::Animate;
    g.scene.world().get<Transform>(p)->position = {12, 0.6f, 0};
    const int before = fired;
    g.run(3);
    CHECK(fired == before + 1);
}

TEST_CASE("behaviours: a BodyShape sizes the character capsule it drives (ADR-1382)") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity npc = g.scene.create("Giant");
    g.scene.world().add<physics::CharacterControllerComponent>(npc); // 1.8 m, radius 0.3
    const Entity model = g.scene.create("Model", npc);
    auto& body = g.scene.world().add<animation::BodyShapeComponent>(model);
    body.height = 1.25f;
    body.weight = 1; // heavy: wider
    g.run(3);
    const physics::CharacterState st = g.world->character_state(npc);
    CHECK(st.height == doctest::Approx(1.8f * 1.25f).epsilon(0.01));
    CHECK(st.radius == doctest::Approx(0.3f * 1.25f * 1.15f).epsilon(0.01));
    // Longer legs make it taller still; back to neutral restores the authored capsule.
    body.legs = 1.2f;
    g.run(2);
    CHECK(g.world->character_state(npc).height == doctest::Approx(1.8f * 1.25f * 1.1f).epsilon(0.01));
    body = animation::BodyShapeComponent{};
    g.run(2);
    CHECK(g.world->character_state(npc).height == doctest::Approx(1.8f).epsilon(0.01));
    CHECK(g.world->character_state(npc).radius == doctest::Approx(0.3f).epsilon(0.01));
    // Growing waits for headroom: under a 2 m ceiling a 1.5x body stays at its old size.
    const Entity roof = g.scene.create("Roof");
    g.scene.world().get<Transform>(roof)->position = {0, 2.5f, 0};
    physics::ColliderComponent rc;
    rc.size = {10, 1, 10};
    g.scene.world().add<physics::ColliderComponent>(roof, rc);
    g.run(2);
    g.scene.world().get<animation::BodyShapeComponent>(model)->height = 1.5f;
    g.run(3);
    CHECK(g.world->character_state(npc).height < 2.05f);
    // A first-person player with a child's body stands, and crouches, at the smaller size.
    const Entity hero = g.scene.create("Player");
    g.scene.world().get<Transform>(hero)->position = {20, 0, 0};
    auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
    fp.head_bob = 0;
    fp.sway = 0;
    g.scene.world().add<animation::BodyShapeComponent>(hero).height = 0.6f;
    g.run(5);
    REQUIRE(g.scene.world().has<physics::CharacterControllerComponent>(hero));
    const float stand = g.scene.world().get<physics::CharacterControllerComponent>(hero)->height;
    CHECK(g.world->character_state(hero).height == doctest::Approx(stand * 0.6f).epsilon(0.01));
    // ADR-1591: the eyes stand at the child's height too.
    const auto* fpm = g.scene.world().get<FirstPersonMovementComponent>(hero);
    CHECK(fpm->eye == doctest::Approx(fpm->eye_height * 0.6f).epsilon(0.01));
    g.scene.world().get<animation::BodyShapeComponent>(hero)->height = 1.2f;
    g.run(60); // the eyes rise at 4 m/s
    fpm = g.scene.world().get<FirstPersonMovementComponent>(hero);
    CHECK(fpm->eye == doctest::Approx(fpm->eye_height * 1.2f).epsilon(0.01));
}

TEST_CASE("behaviours: ragdoll bones take the BodyShape girth while the ragdoll is off (ADR-1601)") {
    Game g;
    auto& w = g.scene.world();
    const Entity hero = g.scene.create("Hero");
    w.add<physics::RagdollComponent>(hero); // Off
    const Entity hips = g.scene.create("Hips", hero);
    const Entity thigh = g.scene.create("UpperLeg.L", hips);
    w.get<Transform>(thigh)->position = {0.1f, -0.1f, 0};
    const Entity shin = g.scene.create("LowerLeg.L", thigh);
    w.get<Transform>(shin)->position = {0, -0.45f, 0};
    for (const Entity e : {hips, thigh, shin}) w.add<physics::RagdollBoneComponent>(e);
    // What the Animator publishes for a BodyShape (here written directly).
    auto& skin = w.add<animation::BodySkinComponent>(hero);
    skin.joints = {hips, thigh, shin};
    skin.skin.assign(3, math::Mat4{});
    skin.girth = {1.0f, 1.4f, 1.2f};
    g.run(2);
    CHECK(w.get<physics::RagdollBoneComponent>(thigh)->radius_scale == doctest::Approx(1.4f));
    CHECK(w.get<physics::RagdollBoneComponent>(shin)->radius_scale == doctest::Approx(1.2f));
    CHECK(w.get<physics::RagdollBoneComponent>(hips)->radius_scale == doctest::Approx(1.0f));
    // A falling (passive) ragdoll keeps its shapes; the next settled moment takes the new girth.
    w.get<physics::RagdollComponent>(hero)->mode = physics::RagdollComponent::Mode::Passive;
    g.run(2);
    CHECK(g.world->ragdoll_state(hero).mode == physics::RagdollComponent::Mode::Passive);
    w.get<animation::BodySkinComponent>(hero)->girth[1] = 2.0f;
    g.run(2);
    CHECK(w.get<physics::RagdollBoneComponent>(thigh)->radius_scale == doctest::Approx(1.4f));
    w.get<physics::RagdollComponent>(hero)->mode = physics::RagdollComponent::Mode::Kinematic;
    g.run(2);
    CHECK(w.get<physics::RagdollBoneComponent>(thigh)->radius_scale == doctest::Approx(2.0f));
    // The shape gone: back to the authored radius.
    w.remove<animation::BodySkinComponent>(hero);
    g.run(2);
    CHECK(w.get<physics::RagdollBoneComponent>(thigh)->radius_scale == doctest::Approx(1.0f));
}

TEST_CASE("behaviours: first-person crouch shrinks the capsule to pass under low gaps and stays down beneath them") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity roof = g.scene.create("Roof"); // underside at 1.2 m over z in [-6, -2]
    g.scene.world().get<Transform>(roof)->position = {0, 1.7f, -4};
    physics::ColliderComponent rc;
    rc.size = {10, 1, 4};
    g.scene.world().add<physics::ColliderComponent>(roof, rc);
    const Entity hero = g.scene.create("Player");
    auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
    fp.head_bob = 0;
    fp.sway = 0;
    g.run(20);
    REQUIRE(g.scene.world().has<physics::CharacterControllerComponent>(hero));
    const float stand = g.scene.world().get<physics::CharacterControllerComponent>(hero)->height;
    CHECK(g.world->character_state(hero).height == doctest::Approx(stand));
    // Standing, the head stops at the roof's edge.
    g.hold("W", 120);
    CHECK(g.pos(hero).z > -2.0f);
    // Crouching (C) shrinks the capsule by the eye-height ratio and walks underneath.
    g.input.set_key("C", true);
    g.run(2);
    const auto* m = g.scene.world().get<FirstPersonMovementComponent>(hero);
    CHECK(m->crouched);
    CHECK(g.world->character_state(hero).height == doctest::Approx(stand * m->crouch_eye_height / m->eye_height).epsilon(0.01));
    g.input.set_key("W", true);
    g.run(150);
    g.input.set_key("W", false);
    CHECK(g.pos(hero).z < -3.0f);
    CHECK(g.pos(hero).z > -6.0f);
    g.run(30);
    // Letting go of C under the roof keeps the character crouched.
    g.input.set_key("C", false);
    g.run(10);
    CHECK(g.scene.world().get<FirstPersonMovementComponent>(hero)->crouched);
    CHECK(g.world->character_state(hero).height < stand - 0.1f);
    // Walking out into the open, it stands up by itself.
    g.hold("W", 150);
    CHECK(g.pos(hero).z < -6.5f);
    g.run(2);
    CHECK_FALSE(g.scene.world().get<FirstPersonMovementComponent>(hero)->crouched);
    CHECK(g.world->character_state(hero).height == doctest::Approx(stand));
}

TEST_CASE("behaviours: first-person movement looks with the mouse, walks where it faces and asks for the cursor") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity hero = g.scene.create("Player");
    auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
    fp.head_bob = 0;
    fp.sway = 0;
    const Entity cam = g.scene.create("Eyes", hero);
    g.scene.world().add<scene::CameraComponent>(cam);
    CHECK_FALSE(gameplay::mouse_capture_wanted(g.scene));
    g.run(20);
    REQUIRE(g.scene.world().has<physics::CharacterControllerComponent>(hero));
    CHECK(gameplay::mouse_capture_wanted(g.scene));
    CHECK(g.scene.world().get<Transform>(cam)->position.y == doctest::Approx(fp.eye_height));
    // W walks forward (-Z) without turning.
    g.hold("W", 60);
    CHECK(g.pos(hero).z < -2.0f);
    CHECK(std::abs(g.pos(hero).x) < 0.2f);
    g.run(40); // stops
    // Moving the mouse 750 px right turns 90 degrees right (0.12 degrees per pixel): forward is now +X.
    g.input.set_mouse_position({750, 0});
    g.run(1);
    const Vec3 fwd = g.scene.world().get<Transform>(hero)->rotation.rotate({0, 0, -1});
    CHECK(fwd.x == doctest::Approx(1.0f).epsilon(0.02));
    const Vec3 before = g.pos(hero);
    g.hold("W", 60);
    CHECK(g.pos(hero).x - before.x > 2.0f);
    CHECK(std::abs(g.pos(hero).z - before.z) < 0.2f);
    // Moving the mouse down looks down, within the pitch limit.
    g.input.set_mouse_position({750, 5000});
    g.run(1);
    const auto* m = g.scene.world().get<FirstPersonMovementComponent>(hero);
    CHECK(m->pitch == doctest::Approx(m->min_pitch));
    // A suspended look (cursor released with Escape) ignores the mouse.
    gameplay::set_mouse_look_suspended(g.scene, true);
    const float yaw = m->yaw;
    g.input.set_mouse_position({0, 5000});
    g.run(1);
    CHECK(g.scene.world().get<FirstPersonMovementComponent>(hero)->yaw == doctest::Approx(yaw));
    gameplay::set_mouse_look_suspended(g.scene, false);
    // Without first-person bodies nobody wants the cursor.
    g.scene.world().remove<FirstPersonMovementComponent>(hero);
    g.run(1);
    CHECK_FALSE(gameplay::mouse_capture_wanted(g.scene));
}

TEST_CASE("behaviours: flashlights switch with F, drain their battery and recharge from batteries; lights flicker") {
    Game g;
    const Entity torch = g.scene.create("Torch");
    auto& light = g.scene.world().add<scene::LightComponent>(torch);
    light.type = scene::LightComponent::Type::Spot;
    light.intensity = 8;
    auto& fl = g.scene.world().add<FlashlightComponent>(torch);
    fl.battery = 2; // seconds
    g.run(1);
    CHECK(g.scene.world().get<scene::LightComponent>(torch)->intensity == doctest::Approx(8.0f));
    g.tap("F");
    g.run(1);
    CHECK(g.scene.world().get<scene::LightComponent>(torch)->intensity == doctest::Approx(0.0f));
    CHECK_FALSE(g.scene.world().get<FlashlightComponent>(torch)->on);
    g.tap("F");
    g.run(1);
    CHECK(g.scene.world().get<FlashlightComponent>(torch)->on);
    g.run(150); // the battery runs out
    CHECK_FALSE(g.scene.world().get<FlashlightComponent>(torch)->on);
    CHECK(g.scene.world().get<scene::LightComponent>(torch)->intensity == doctest::Approx(0.0f));
    g.tap("F");
    g.run(1); // an empty torch stays off
    CHECK_FALSE(g.scene.world().get<FlashlightComponent>(torch)->on);
    // A battery pickup recharges it.
    g.ground_2d({0, -0.5f}, {60, 1});
    g.player_2d({0, 0.6f});
    const Entity battery = g.sprite("Battery", {0, 0.6f}, {0.5f, 0.5f});
    auto& cc = g.scene.world().add<CollectibleComponent>(battery);
    cc.kind = CollectibleKind::Battery;
    cc.amount = 1;
    g.run(5);
    CHECK_FALSE(g.scene.world().alive(battery));
    CHECK(g.scene.world().get<FlashlightComponent>(torch)->charge > 0.9f); // full, minus the frames since the pickup
    g.tap("F");
    g.run(1);
    CHECK(g.scene.world().get<FlashlightComponent>(torch)->on);
    // A broken tube changes brightness, never above full.
    const Entity tube = g.scene.create("Tube");
    g.scene.world().add<scene::LightComponent>(tube).intensity = 4;
    g.scene.world().add<LightFlickerComponent>(tube).mode = FlickerMode::Broken;
    float lo = 1e9f, hi = 0;
    for (int i = 0; i < 300; ++i) {
        g.run(1);
        const float v = g.scene.world().get<scene::LightComponent>(tube)->intensity;
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    CHECK(hi <= 4.0f + 1e-3f);
    CHECK(hi - lo > 1.0f);
}

TEST_CASE("behaviours: Show and Hide triggers reveal and hide a scare") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    g.player_2d({0, 0.6f});
    const Entity ghost = g.scene.create("Ghost");
    g.scene.world().add<scene::MeshRendererComponent>(ghost).visible = false;
    const Entity zone = g.sprite("Zone", {3, 0.5f});
    auto& tr = g.scene.world().add<TriggerComponent>(zone);
    tr.action = TriggerAction::Show;
    tr.target = "Ghost";
    tr.once = true;
    const Entity zone2 = g.sprite("Zone2", {7, 0.5f});
    auto& tr2 = g.scene.world().add<TriggerComponent>(zone2);
    tr2.action = TriggerAction::Hide;
    tr2.target = "Ghost";
    g.run(10);
    CHECK_FALSE(g.scene.world().get<scene::MeshRendererComponent>(ghost)->visible);
    bool shown = false;
    g.input.set_key("D", true);
    for (int i = 0; i < 130; ++i) {
        g.run(1);
        shown = shown || g.scene.world().get<scene::MeshRendererComponent>(ghost)->visible;
    }
    g.input.set_key("D", false);
    CHECK(shown);
    CHECK(g.pos("Player").x > 7.0f);
    CHECK_FALSE(g.scene.world().get<scene::MeshRendererComponent>(ghost)->visible);
}

TEST_CASE("behaviours: Show and Hide switch lights and keep a sprite's transparency (ADR-0394)") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    g.player_2d({0, 0.6f});
    // A half-transparent ghost with a lamp and a 2D glow under it, hidden at first.
    const Entity ghost = g.sprite("Ghost", {12, 0.5f});
    auto* gs = g.scene.world().get<scene::SpriteComponent>(ghost);
    gs->tint.a = 0.5f;
    gs->visible = false;
    const Entity lamp = g.scene.create("Lamp", ghost);
    auto& l = g.scene.world().add<scene::LightComponent>(lamp);
    l.type = scene::LightComponent::Type::Point;
    l.intensity = 6.0f;
    l.enabled = false;
    const Entity glow = g.scene.create("Glow", ghost);
    g.scene.world().add<gameplay::Light2DComponent>(glow).enabled = false;
    const Entity zone = g.sprite("Zone", {3, 0.5f});
    auto& tr = g.scene.world().add<TriggerComponent>(zone);
    tr.action = TriggerAction::Show;
    tr.target = "Ghost";
    tr.once = true;
    g.run(10);
    CHECK_FALSE(g.scene.world().get<scene::LightComponent>(lamp)->enabled);
    g.input.set_key("D", true);
    for (int i = 0; i < 80 && !g.scene.world().get<scene::SpriteComponent>(ghost)->visible; ++i) g.run(1);
    g.input.set_key("D", false);
    const auto* shown = g.scene.world().get<scene::SpriteComponent>(ghost);
    CHECK(shown->visible);
    CHECK(shown->tint.a == doctest::Approx(0.5f));   // not reset to fully opaque
    CHECK(g.scene.world().get<scene::LightComponent>(lamp)->enabled);
    CHECK(g.scene.world().get<scene::LightComponent>(lamp)->intensity == doctest::Approx(6.0f));
    CHECK(g.scene.world().get<gameplay::Light2DComponent>(glow)->enabled);
    // Scripts reach the same switches.
    auto r = g.host->eval(R"lua(
local lamp, ghost = scene.find("Lamp"), scene.find("Ghost")
lamp:set_visible(false)
ghost:set_visible(false)
return { lamp:visible(), ghost:visible() }
)lua", &g.scene);
    REQUIRE(r.ok());
    CHECK(json::stringify(*r, false) == "[false,false]");
    CHECK_FALSE(g.scene.world().get<scene::LightComponent>(lamp)->enabled);
    CHECK(g.scene.world().get<scene::SpriteComponent>(ghost)->tint.a == doctest::Approx(0.5f));
}

TEST_CASE("behaviours: Hide and Show switch particle emitters and 3D text under the target (ADR-1055)") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    g.player_2d({0, 0.6f});
    const Entity torch = g.sprite("Torch", {12, 0.5f});
    const Entity fire = g.scene.create("Fire", torch);
    g.scene.world().add<particles::ParticleEmitterComponent>(fire).emitting = true;
    const Entity label = g.scene.create("Label", torch);
    g.scene.world().add<gameplay::TextRenderComponent>(label).text = "Torch";
    const Entity zone = g.sprite("Zone", {3, 0.5f});
    auto& tr = g.scene.world().add<TriggerComponent>(zone);
    tr.action = TriggerAction::Hide;
    tr.target = "Torch";
    tr.once = true;
    g.run(10);
    CHECK(g.scene.world().get<particles::ParticleEmitterComponent>(fire)->emitting);
    g.input.set_key("D", true);
    for (int i = 0; i < 80 && g.scene.world().get<particles::ParticleEmitterComponent>(fire)->emitting; ++i) g.run(1);
    g.input.set_key("D", false);
    CHECK_FALSE(g.scene.world().get<particles::ParticleEmitterComponent>(fire)->emitting);
    CHECK_FALSE(g.scene.world().get<gameplay::TextRenderComponent>(label)->visible);
    CHECK_FALSE(g.scene.world().get<scene::SpriteComponent>(torch)->visible);
    // Scripts switch an emitter on its own entity too.
    auto r = g.host->eval(R"lua(
local fire = scene.find("Fire")
local before = fire:visible()
fire:set_visible(true)
return { before, fire:visible() }
)lua", &g.scene);
    REQUIRE(r.ok());
    CHECK(json::stringify(*r, false) == "[false,true]");
    CHECK(g.scene.world().get<particles::ParticleEmitterComponent>(fire)->emitting);
}

TEST_CASE("behaviours: Hide and Show switch decals, fog volumes, lines, trails and audio sources (ADR-1368)") {
    Game g;
    g.ground_2d({0, -0.5f}, {60, 1});
    g.player_2d({0, 0.6f});
    const Entity shrine = g.sprite("Shrine", {12, 0.5f});
    const Entity mark = g.scene.create("Mark", shrine);
    g.scene.world().add<gameplay::DecalComponent>(mark);
    const Entity mist = g.scene.create("Mist", shrine);
    g.scene.world().add<gameplay::FogVolumeComponent>(mist);
    const Entity beam = g.scene.create("Beam", shrine);
    g.scene.world().add<gameplay::LineRendererComponent>(beam);
    const Entity streak = g.scene.create("Streak", shrine);
    g.scene.world().add<gameplay::TrailRendererComponent>(streak);
    const Entity hum = g.scene.create("Hum", shrine);
    auto& src = g.scene.world().add<audio::AudioSourceComponent>(hum);
    src.clip = "audio/missing_hum.wav"; // no file: playing fails quietly, the switch still works
    const Entity zone = g.sprite("Zone", {3, 0.5f});
    auto& tr = g.scene.world().add<TriggerComponent>(zone);
    tr.action = TriggerAction::Hide;
    tr.target = "Shrine";
    tr.once = true;
    g.run(10);
    CHECK(g.scene.world().get<gameplay::DecalComponent>(mark)->visible);
    g.input.set_key("D", true);
    for (int i = 0; i < 80 && g.scene.world().get<gameplay::DecalComponent>(mark)->visible; ++i) g.run(1);
    g.input.set_key("D", false);
    CHECK_FALSE(g.scene.world().get<gameplay::DecalComponent>(mark)->visible);
    CHECK_FALSE(g.scene.world().get<gameplay::FogVolumeComponent>(mist)->visible);
    CHECK_FALSE(g.scene.world().get<gameplay::LineRendererComponent>(beam)->enabled);
    CHECK_FALSE(g.scene.world().get<gameplay::TrailRendererComponent>(streak)->enabled);
    if (auto* a = audio::engine_of(g.scene)) CHECK_FALSE(a->is_playing(hum));
    // Scripts switch them one entity at a time.
    auto r = g.host->eval(R"lua(
local out = {}
for _, name in ipairs({ "Mark", "Mist", "Beam", "Streak" }) do
    local e = scene.find(name)
    e:set_visible(true)
    table.insert(out, e:visible())
end
return out
)lua", &g.scene);
    REQUIRE(r.ok());
    CHECK(json::stringify(*r, false) == "[true,true,true,true]");
    CHECK(g.scene.world().get<gameplay::TrailRendererComponent>(streak)->enabled);
}

TEST_CASE("behaviours: Hide pauses a sound and Show resumes it where it was (ADR-1608)") {
    Game g;
    {
        std::vector<float> pcm(48000 * 4, 0.25f);
        std::filesystem::create_directories(g.project.root / "assets/audio");
        REQUIRE(audio::write_wav(g.project.root / "assets/audio/radio.wav", pcm.data(), pcm.size(), 1, 48000).ok());
    }
    audio::register_components();
    audio::EngineOptions o;
    o.assets_root = g.project.root / "assets";
    o.null_device = true;
    auto engine = audio::AudioEngine::create(o);
    REQUIRE(engine.ok());
    audio::add_audio_systems(g.sim, **engine);
    audio::AudioEngine& a = **engine;
    g.ground_2d({0, -0.5f}, {60, 1});
    g.player_2d({0, 0.6f});
    const Entity radio = g.scene.create("Radio");
    auto& src = g.scene.world().add<audio::AudioSourceComponent>(radio);
    src.clip = "audio/radio.wav";
    src.spatial = false;
    const Entity off = g.sprite("Off", {3, 0.5f}), on = g.sprite("On", {7, 0.5f});
    auto& hide = g.scene.world().add<TriggerComponent>(off);
    hide.action = TriggerAction::Hide;
    hide.target = "Radio";
    hide.once = true;
    auto& show = g.scene.world().add<TriggerComponent>(on);
    show.action = TriggerAction::Show;
    show.target = "Radio";
    show.once = true;
    g.run(10);
    REQUIRE(a.is_playing(radio));
    std::vector<float> buf(48000 * 2);
    REQUIRE(a.render(buf.data(), 48000) == 48000); // 1 s in
    const double at = a.playback_seconds(radio);
    CHECK(at > 0.9);
    // Walk through Off: the radio pauses (not stopped); a second of audio passes without it.
    g.input.set_key("D", true);
    for (int i = 0; i < 200 && !a.is_paused(radio); ++i) g.run(1);
    REQUIRE(a.is_paused(radio));
    CHECK_FALSE(a.is_playing(radio));
    REQUIRE(a.render(buf.data(), 48000) == 48000);
    // Walk on through On: it carries on from the same place rather than restarting.
    for (int i = 0; i < 300 && !a.is_playing(radio); ++i) g.run(1);
    g.input.set_key("D", false);
    REQUIRE(a.is_playing(radio));
    CHECK_FALSE(a.is_paused(radio));
    CHECK(a.playback_seconds(radio) == doctest::Approx(at).epsilon(0.05));
}

TEST_CASE("behaviours: visual scripts hurt, heal, score and win through ready-made Behaviour event nodes") {
    Game g(false);
    // On Start: hurt myself by 2. On Damaged: add the damage to the score. On Healed: win.
    graph::ScriptGraph vg;
    const auto start = vg.add_node("event.start");
    const auto hurt = vg.add_node("game.hurt");
    vg.node(hurt)->inputs.set("amount", 2);
    const auto heal = vg.add_node("game.heal");
    REQUIRE(vg.connect(start, "out", hurt, "in"));
    REQUIRE(vg.connect(hurt, "out", heal, "in"));
    const auto damaged = vg.add_node("event.damaged");
    const auto score = vg.add_node("game.add_score");
    REQUIRE(vg.connect(damaged, "out", score, "in"));
    REQUIRE(vg.connect(damaged, "amount", score, "amount"));
    const auto healed = vg.add_node("event.healed");
    const auto win = vg.add_node("game.win");
    REQUIRE(vg.connect(healed, "out", win, "in"));
    const auto compiled = graph::compile_graph(vg);
    INFO(compiled.error_text());
    REQUIRE(compiled.ok());
    std::filesystem::create_directories(g.project.root / "assets" / "scripts");
    REQUIRE(fs::write_text_atomic(g.project.root / "assets" / "scripts" / "hero.vgraph", graph::serialize_graph(vg)).ok());
    const Entity rules = g.scene.create("Rules");
    g.scene.world().add<GameRulesComponent>(rules).show_hud = false;
    const Entity hero = g.scene.create("Hero");
    auto& hp = g.scene.world().add<HealthComponent>(hero);
    hp.max = 5;
    hp.current = 5;
    g.scene.world().add<ScriptComponent>(hero).script = "scripts/hero.vgraph";
    g.run(4);
    INFO((g.host->recent_errors().empty() ? std::string() : g.host->recent_errors().back()));
    CHECK(g.host->stats().errors == 0);
    CHECK(g.scene.world().get<HealthComponent>(hero)->current == doctest::Approx(4.0f)); // -2, +1
    const auto* gr = g.scene.world().get<GameRulesComponent>(rules);
    CHECK(gr->score == doctest::Approx(2.0f));
    CHECK(gr->state == GameState::Won);
}

TEST_CASE("behaviours: a Conversation with auto_advance moves on by itself but waits at choices (ADR-1337)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity keeper = g.sprite("Keeper", {1, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(keeper);
    cv.script = "Keeper: One.\n"
                "Keeper: Two.\n"
                "* Ready -> go\n"
                "# go\n"
                "Keeper: Three.\n";
    cv.text_speed = 0;
    cv.press_to_talk = false;
    cv.auto_advance = 0.5f;
    const auto text = [&]() -> std::string {
        const Entity root = g.scene.find_by_name("Dialogue (Conversation)");
        if (root.is_null() || g.scene.children(root).empty()) return {};
        const Entity b = g.scene.children(root).front();
        if (!g.scene.world().get<gameui::UiRectComponent>(b)->visible) return {};
        for (const Entity c : g.scene.children(b))
            if (g.scene.world().get<scene::Name>(c)->value == "Text")
                return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };
    (void)p;
    g.run(5);
    REQUIRE(g.scene.world().get<ConversationComponent>(keeper)->talking);
    CHECK(text() == "One.");
    g.run(20); // 0.33 s: still showing
    CHECK(text() == "One.");
    g.run(20); // past 0.5 s: the next line follows without a press
    CHECK(text() == "Two.");
    g.run(120); // reaches the choice and waits there
    CHECK(g.scene.world().get<ConversationComponent>(keeper)->talking);
    g.hold("E", 3);
    g.run(2);
    CHECK(text() == "Three.");
    g.run(60); // the last line ends the conversation by itself
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(keeper)->talking);
    CHECK(g.scene.world().get<ConversationComponent>(keeper)->conversations == 1);
}

TEST_CASE("behaviours: a Conversation shows in the game's own authored dialogue box (ADR-1377)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    (void)g.player_2d({0, 0.6f});
    // The game's box: a canvas with a panel whose parts are nested and coloured by the author.
    const Entity canvas = g.scene.create("Story UI");
    g.scene.world().add<gameui::UiCanvasComponent>(canvas);
    const Entity box = g.scene.create("Scroll", canvas);
    g.scene.world().add<gameui::UiRectComponent>(box);
    const Entity inner = g.scene.create("Inner", box);
    g.scene.world().add<gameui::UiRectComponent>(inner);
    const auto part = [&](const char* name, Entity parent) {
        const Entity e = g.scene.create(name, parent);
        g.scene.world().add<gameui::UiRectComponent>(e);
        g.scene.world().add<gameui::UiTextComponent>(e).color = {0.2f, 0.1f, 0.05f, 1};
        return e;
    };
    const Entity speaker = part("Speaker", box);
    const Entity text = part("Text", inner);
    const Entity choice1 = part("Choice 1", inner);
    const Entity choice2 = part("Choice 2", inner);
    const Entity keeper = g.sprite("Keeper", {1, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(keeper);
    cv.script = "Keeper: Hello there.\n* Left -> l\n* Right -> r\n# l\nKeeper: Left it is.\n# r\nKeeper: Right it is.\n";
    cv.text_speed = 0;
    cv.press_to_talk = false;
    cv.box = "Scroll";
    const auto txt = [&](Entity e) { return g.scene.world().get<gameui::UiTextComponent>(e)->text; };
    const auto shown = [&](Entity e) { return g.scene.world().get<gameui::UiRectComponent>(e)->visible; };
    g.scene.world().get<Transform>(g.scene.find_by_name("Player"))->position = {20, 0.6f, 0}; // out of range
    g.run(3);
    CHECK_FALSE(shown(box)); // hidden until a conversation uses it
    g.scene.world().get<Transform>(g.scene.find_by_name("Player"))->position = {0, 0.6f, 0};
    g.run(5);
    REQUIRE(g.scene.world().get<ConversationComponent>(keeper)->talking);
    CHECK(shown(box));
    CHECK(txt(speaker) == "Keeper");
    CHECK(txt(text) == "Hello there.");
    CHECK(g.scene.world().get<gameui::UiTextComponent>(text)->color.r == doctest::Approx(0.2f)); // authored colour kept
    // The built-in box never appears.
    const Entity builtin = g.scene.find_by_name("Dialogue (Conversation)");
    CHECK((builtin.is_null() || g.scene.children(builtin).empty() ||
           !g.scene.world().get<gameui::UiRectComponent>(g.scene.children(builtin).front())->visible));
    g.hold("E", 3);
    g.run(2);
    CHECK(txt(choice1) == "> Left");
    CHECK(txt(choice2).find("Right") != std::string::npos);
    g.hold("S", 3);
    g.run(1);
    CHECK(txt(choice2) == "> Right");
    g.hold("E", 3);
    g.run(2);
    CHECK(txt(text) == "Right it is.");
    CHECK_FALSE(shown(choice1));
    g.hold("E", 3);
    g.run(3);
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(keeper)->talking);
    CHECK_FALSE(shown(box));
}

TEST_CASE("behaviours: a Conversation with more choices than the box has slots scrolls them (ADR-1609)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity clerk = g.sprite("Clerk", {6, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(clerk);
    cv.script = "Clerk: Which floor?\n";
    for (const char* f : {"A", "B", "C", "D", "E", "F", "G", "H", "I"}) cv.script += std::string("* ") + f + " -> END\n";
    cv.text_speed = 0;
    double chosen = 0;
    gameplay::listen(g.scene, "dialogue_choice", [&](Scene&, const gameplay::GameplayEvent& ev) { chosen = ev.payload["choice"].as_number(); });
    const auto text_of = [&](const std::string& name) -> std::string {
        const Entity root = g.scene.find_by_name("Dialogue (Conversation)");
        if (root.is_null() || g.scene.children(root).empty()) return {};
        for (const Entity c : g.scene.children(g.scene.children(root).front()))
            if (g.scene.world().get<scene::Name>(c)->value == name)
                return g.scene.world().get<gameui::UiRectComponent>(c)->visible ? g.scene.world().get<gameui::UiTextComponent>(c)->text : std::string{};
        return {};
    };
    g.run(10);
    g.scene.world().get<Transform>(p)->position = {5, 0.6f, 0};
    g.run(5);
    g.hold("E", 3);
    g.run(2);
    CHECK(text_of("Text") == "Which floor?");
    g.hold("E", 3);
    g.run(2);
    CHECK(text_of("Choice 1") == "> A");
    CHECK(text_of("Choice 6") == "   F");
    CHECK(text_of("Hint").find("(1/9)") != std::string::npos);
    for (int i = 0; i < 7; ++i) { // down to H, the eighth: the window scrolls by two
        g.hold("S", 3);
        g.run(2);
    }
    CHECK(text_of("Choice 6") == "> H");
    CHECK(text_of("Choice 1") == "   C");
    CHECK(text_of("Hint").find("(8/9)") != std::string::npos);
    for (int i = 0; i < 5; ++i) { // up to C: still in the window, so it stays put
        g.hold("W", 3);
        g.run(2);
    }
    CHECK(text_of("Choice 1") == "> C");
    g.hold("W", 3); // B: the window follows
    g.run(2);
    CHECK(text_of("Choice 1") == "> B");
    CHECK(text_of("Choice 6") == "   G");
    g.hold("W", 3);
    g.run(2);
    g.hold("W", 3); // wraps to the last, I: the window jumps to the end
    g.run(2);
    CHECK(text_of("Choice 6") == "> I");
    CHECK(text_of("Choice 1") == "   D");
    g.hold("E", 3);
    g.run(2);
    CHECK(chosen == 9.0);
}

TEST_CASE("behaviours: a Conversation plays a screenplay with choices, variables, events and speakers") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity guard = g.sprite("Guard", {6, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(guard);
    cv.script = "Guard (angry): Halt!\n"
                "Guard: You carry {item.Key} keys.\n"
                "* Let me pass. -> pass\n"
                "* Bye. -> END\n"
                "  <<set rude = true>>\n"
                "# pass\n"
                "<<event gate_open>>\n"
                "Guard (smile): Go on.\n";
    cv.text_speed = 0; // whole lines at once
    std::vector<std::string> events;
    gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) { events.push_back(ev.name); });
    const auto box = [&]() -> Entity {
        const Entity root = g.scene.find_by_name("Dialogue (Conversation)");
        return root.is_null() || g.scene.children(root).empty() ? Entity{} : g.scene.children(root).front();
    };
    const auto text_of = [&](const char* name) -> std::string {
        const Entity b = box();
        if (b.is_null() || !g.scene.world().get<gameui::UiRectComponent>(b)->visible) return {};
        for (const Entity c : g.scene.children(b))
            if (g.scene.world().get<scene::Name>(c)->value == name)
                return g.scene.world().get<gameui::UiRectComponent>(c)->visible ? g.scene.world().get<gameui::UiTextComponent>(c)->text : std::string{};
        return {};
    };
    const auto message = [&]() -> std::string {
        const Entity m = g.scene.find_by_name("Message (Trigger)");
        if (m.is_null() || g.scene.children(m).empty()) return {};
        const Entity b = g.scene.children(m).front();
        if (!g.scene.world().get<gameui::UiRectComponent>(b)->visible) return {};
        for (const Entity c : g.scene.children(b)) return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };
    g.run(10);
    CHECK(message().empty());
    g.scene.world().get<Transform>(p)->position = {5, 0.6f, 0};
    g.run(5);
    CHECK(message() == "Press E to talk");
    g.hold("E", 3);
    g.run(2);
    CHECK(g.scene.world().get<ConversationComponent>(guard)->talking);
    CHECK(text_of("Speaker") == "Guard");
    CHECK(text_of("Text") == "Halt!");
    CHECK(message().empty());
    // the guard speaks: a LipSync component was added and plays the line
    CHECK(g.scene.world().has<animation::LipSyncComponent>(guard));
    g.run(30);
    CHECK(text_of("Text") == "Halt!"); // waits for the press
    g.hold("E", 3);
    g.run(2);
    CHECK(text_of("Text") == "You carry 0 keys.");
    g.hold("E", 3);
    g.run(2);
    CHECK(text_of("Choice 1") == "> Let me pass.");
    CHECK(text_of("Choice 2") == "   Bye.");
    g.hold("S", 3); // move down one choice
    g.run(2);
    CHECK(text_of("Choice 2") == "> Bye.");
    g.hold("W", 3);
    g.run(2);
    CHECK(text_of("Choice 1") == "> Let me pass.");
    g.hold("E", 3);
    g.run(2);
    CHECK(text_of("Text") == "Go on.");
    CHECK(std::count(events.begin(), events.end(), "gate_open") == 1);
    CHECK(std::count(events.begin(), events.end(), "dialogue_choice") == 1);
    g.hold("E", 3);
    g.run(2);
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(guard)->talking);
    CHECK(g.scene.world().get<ConversationComponent>(guard)->conversations == 1);
    CHECK(text_of("Text").empty());
    CHECK(std::count(events.begin(), events.end(), "conversation_started") == 1);
    CHECK(std::count(events.begin(), events.end(), "conversation_ended") == 1);
    // talk again and leave: the second choice sets a shared variable
    g.run(5);
    g.hold("E", 3);
    g.run(2);
    g.hold("E", 3);
    g.run(2);
    g.hold("E", 3);
    g.run(2);
    g.hold("S", 3);
    g.run(2);
    g.hold("E", 3);
    g.run(2);
    CHECK(g.scene.world().get<ConversationComponent>(guard)->conversations == 2);
    // walking away ends a conversation
    g.run(5);
    g.hold("E", 3);
    g.run(2);
    CHECK(g.scene.world().get<ConversationComponent>(guard)->talking);
    g.scene.world().get<Transform>(p)->position = {-10, 0.6f, 0};
    g.run(5);
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(guard)->talking);
    CHECK(text_of("Text").empty());
}

TEST_CASE("behaviours: Conversation lines follow the locale through #id (ADR-0415, ADR-0416)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    (void)g.player_2d({0, 0.6f});
    const Entity guard = g.sprite("Guard", {1, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(guard);
    cv.script = "Guard: Halt, traveller! #id=gate.halt\n* Hello. #id=gate.hello -> END\n* Bye. -> END\n";
    cv.text_speed = 0;
    const fs::Path loc = g.project.root / "assets" / "localization";
    std::filesystem::create_directories(loc);
    // the English table holds an old copy of the line: the screenplay still wins in English
    REQUIRE(fs::write_text_atomic(loc / "en.vstrings", R"({"strings": {"gate": {"halt": "Halt!"}, "speaker": {"Guard": "Gate Guard"}}})").ok());
    REQUIRE(fs::write_text_atomic(loc / "fr.vstrings",
                                  R"({"strings": {"gate": {"halt": "Halte, voyageur !", "hello": "Bonjour."}, "speaker": {"Guard": "Garde"}}})")
                .ok());
    CHECK(g.host->reload_localization() == 2);
    const auto text_of = [&](const char* name) -> std::string {
        const Entity root = g.scene.find_by_name("Dialogue (Conversation)");
        if (root.is_null() || g.scene.children(root).empty()) return {};
        for (const Entity c : g.scene.children(g.scene.children(root).front()))
            if (g.scene.world().get<scene::Name>(c)->value == name) return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };
    g.run(3);
    REQUIRE(g.host->eval("scene.find('Guard'):talk()", &g.scene).ok());
    g.run(2);
    CHECK(text_of("Text") == "Halt, traveller!");
    CHECK(text_of("Speaker") == "Gate Guard"); // display names come from the default table
    REQUIRE(g.host->eval("dialogue.stop()", &g.scene).ok());
    g.run(2);
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(guard)->talking);
    REQUIRE(g.host->eval("return loc.set_locale('fr')", &g.scene).ok());
    REQUIRE(g.host->eval("scene.find('Guard'):talk()", &g.scene).ok());
    g.run(2);
    CHECK(text_of("Text") == "Halte, voyageur !");
    CHECK(text_of("Speaker") == "Garde");
    CHECK(g.scene.world().has<animation::LipSyncComponent>(guard)); // still the Guard entity speaking
    g.hold("E", 3);
    g.run(2);
    CHECK(text_of("Choice 1") == "> Bonjour.");
    CHECK(text_of("Choice 2") == "   Bye."); // untranslated: as written
}

TEST_CASE("behaviours: Auto Advance waits for a line's #voice clip to finish (ADR-1615)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    (void)g.player_2d({0, 0.6f});
    constexpr std::uint32_t rate = 16000;
    std::vector<float> pcm(rate * 3 / 2); // 1.5 s of voice
    for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = 0.5f * std::sin(2.0f * 3.14159265f * 200.0f * static_cast<float>(i) / rate);
    std::filesystem::create_directories(g.project.root / "assets" / "voices");
    REQUIRE(audio::write_wav(g.project.root / "assets" / "voices" / "long.wav", pcm.data(), pcm.size(), 1, rate).ok());
    const Entity keeper = g.sprite("Keeper", {1, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(keeper);
    cv.script = "Keeper: Listen carefully. #voice=voices/long.wav\n"
                "Keeper: Short.\n"
                "Keeper: Gone. #voice=voices/missing.wav\n"
                "Keeper: End.\n";
    cv.text_speed = 0;
    cv.press_to_talk = false;
    cv.auto_advance = 0.5f;
    const auto text = [&]() -> std::string {
        const Entity root = g.scene.find_by_name("Dialogue (Conversation)");
        if (root.is_null() || g.scene.children(root).empty()) return {};
        const Entity b = g.scene.children(root).front();
        if (!g.scene.world().get<gameui::UiRectComponent>(b)->visible) return {};
        for (const Entity c : g.scene.children(b))
            if (g.scene.world().get<scene::Name>(c)->value == "Text") return g.scene.world().get<gameui::UiTextComponent>(c)->text;
        return {};
    };
    g.run(5);
    REQUIRE(text() == "Listen carefully.");
    g.run(60); // 1 s: past auto_advance, but the recording still plays
    CHECK(text() == "Listen carefully.");
    g.run(36); // past 1.5 s: it moves on
    CHECK(text() == "Short.");
    g.run(36); // a line without a voice keeps the plain 0.5 s
    CHECK(text() == "Gone.");
    g.run(36); // a missing clip does not hold the line either
    CHECK(text() == "End.");
}

TEST_CASE("behaviours: a Conversation line with #voice= lip-syncs from the recording") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    (void)g.player_2d({0, 0.6f});
    // 0.9 s: a 180 Hz voice that pauses in the middle.
    constexpr std::uint32_t rate = 16000;
    std::vector<float> pcm(rate * 9 / 10);
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        const float t = static_cast<float>(i) / rate;
        const float gate = (t < 0.35f || t > 0.55f) ? 0.6f : 0.0f;
        pcm[i] = gate * std::sin(2.0f * 3.14159265f * 180.0f * t);
    }
    std::filesystem::create_directories(g.project.root / "assets" / "voices");
    REQUIRE(audio::write_wav(g.project.root / "assets" / "voices" / "halt.wav", pcm.data(), pcm.size(), 1, rate).ok());
    const Entity guard = g.sprite("Guard", {1, 0.5f});
    const Entity clerk = g.sprite("Clerk", {-1, 0.5f});
    g.scene.world().add<ConversationComponent>(guard).script = "Guard: Halt! Who goes there? #voice=voices/halt.wav\n";
    g.scene.world().add<ConversationComponent>(clerk).script = "Clerk: Next. #voice=voices/missing.wav\n";
    g.run(3);
    REQUIRE(g.host->eval("scene.find('Guard'):talk()", &g.scene).ok());
    g.run(2);
    CHECK(g.scene.world().get<ConversationComponent>(guard)->talking);
    const auto st = animation::lipsync_status(g.scene, guard);
    CHECK(st.playing);
    CHECK(st.has_voice); // aligned to the recording, not only the text
    REQUIRE(g.host->eval("dialogue.stop(); scene.find('Clerk'):talk()", &g.scene).ok());
    g.run(2);
    CHECK(g.scene.world().get<ConversationComponent>(clerk)->talking);
    const auto missing = animation::lipsync_status(g.scene, clerk);
    CHECK(missing.playing); // an unreadable clip still lip-syncs from the text
    CHECK_FALSE(missing.has_voice);
}

TEST_CASE("behaviours: a Conversation holds the player's controls until it ends") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity npc = g.sprite("Npc", {1.5f, 0.5f});
    auto& cv = g.scene.world().add<ConversationComponent>(npc);
    cv.script = "Npc: Wait.\n* Fine. -> END\n* No. -> END\n";
    cv.text_speed = 0;
    g.run(20);
    g.hold("E", 3);
    g.run(3);
    REQUIRE(g.scene.world().get<ConversationComponent>(npc)->talking);
    const float x0 = g.scene.world().get<Transform>(p)->position.x;
    g.hold("D", 30); // walking is held
    CHECK(std::abs(g.scene.world().get<Transform>(p)->position.x - x0) < 0.05f);
    g.hold("E", 3); // the dialogue keys still work: to the choice
    g.run(2);
    g.hold("S", 3);
    g.run(2);
    g.hold("E", 3);
    g.run(3);
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(npc)->talking);
    g.hold("D", 30); // free again
    CHECK(g.scene.world().get<Transform>(p)->position.x > x0 + 0.3f);
    // lock_player off: the player walks during the next conversation
    g.scene.world().get<ConversationComponent>(npc)->lock_player = false;
    g.scene.world().get<Transform>(p)->position = {0, 0.6f, 0};
    g.run(20);
    g.hold("E", 3);
    g.run(3);
    REQUIRE(g.scene.world().get<ConversationComponent>(npc)->talking);
    const float x1 = g.scene.world().get<Transform>(p)->position.x;
    g.hold("A", 20);
    CHECK(g.scene.world().get<Transform>(p)->position.x < x1 - 0.3f);
}

TEST_CASE("behaviours: Conversation participants with Eyes look at whoever speaks") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity npc = g.sprite("Npc", {1.5f, 0.5f});
    const Entity lamp = g.scene.create("Lamp");
    g.scene.world().add<animation::EyesComponent>(npc).target = g.scene.uuid(lamp);
    g.scene.world().add<animation::EyesComponent>(p);
    auto& cv = g.scene.world().add<ConversationComponent>(npc);
    cv.script = "Npc: Hello.\nPlayer: Hi.\n";
    cv.speakers = "Player=" + std::string(g.scene.world().get<scene::Name>(p)->value);
    cv.text_speed = 0;
    g.run(20);
    g.hold("E", 3);
    g.run(3);
    REQUIRE(g.scene.world().get<ConversationComponent>(npc)->talking);
    auto target = [&](Entity e) { return g.scene.world().get<animation::EyesComponent>(e)->target; };
    CHECK(target(npc) == g.scene.uuid(p)); // the speaker looks at the listener
    CHECK(target(p) == g.scene.uuid(npc)); // the listener at the speaker
    g.hold("E", 3);
    g.run(3);
    CHECK(target(p) == g.scene.uuid(npc));
    CHECK(target(npc) == g.scene.uuid(p));
    g.hold("E", 3);
    g.run(3);
    REQUIRE_FALSE(g.scene.world().get<ConversationComponent>(npc)->talking);
    CHECK(target(npc) == g.scene.uuid(lamp)); // back to what it was looking at
    CHECK(target(p).is_nil());
}

TEST_CASE("behaviours: Conversation lines set Expression emotions; listeners look attentive") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity npc = g.sprite("Npc", {1.5f, 0.5f});
    g.scene.world().add<animation::ExpressionComponent>(npc).emotion = "tired";
    g.scene.world().add<animation::ExpressionComponent>(p);
    auto& cv = g.scene.world().add<ConversationComponent>(npc);
    cv.script = "Npc (angry): Halt!\nPlayer (grin): Easy.\n";
    cv.speakers = "Player=" + std::string(g.scene.world().get<scene::Name>(p)->value);
    cv.text_speed = 0;
    g.run(20);
    g.hold("E", 3);
    g.run(3);
    REQUIRE(g.scene.world().get<ConversationComponent>(npc)->talking);
    auto emotion = [&](Entity e) { return g.scene.world().get<animation::ExpressionComponent>(e)->emotion; };
    CHECK(emotion(npc) == "angry");
    CHECK(emotion(p) == "listening"); // a neutral listener looks attentive
    g.hold("E", 3);
    g.run(3);
    CHECK(emotion(p) == "happy"); // "grin" maps to the smile family
    CHECK(emotion(npc) == "tired"); // a listener with its own emotion keeps it
    g.hold("E", 3);
    g.run(3);
    REQUIRE_FALSE(g.scene.world().get<ConversationComponent>(npc)->talking);
    CHECK(emotion(npc) == "tired");
    CHECK(emotion(p) == "neutral");
}

TEST_CASE("behaviours: a Conversation with a broken screenplay reports the line once") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    (void)g.player_2d({0, 0.6f});
    const Entity npc = g.sprite("Npc", {1, 0.5f});
    g.scene.world().add<ConversationComponent>(npc).script = "Npc: hi\n-> nowhere\n";
    g.run(5);
    CHECK_FALSE(g.scene.world().get<ConversationComponent>(npc)->talking);
}

// ---- Interactable (ADR-1339) ------------------------------------------------------------------------

namespace {
std::string shown_message(Scene& s) {
    const Entity m = s.find_by_name("Message (Trigger)");
    if (m.is_null() || s.children(m).empty()) return {};
    const Entity box = s.children(m).front();
    if (!s.world().get<gameui::UiRectComponent>(box)->visible) return {};
    for (const Entity c : s.children(box)) return s.world().get<gameui::UiTextComponent>(c)->text;
    return {};
}
} // namespace

TEST_CASE("behaviours: an Interactable is focused in reach, shows its prompt and is used with the interact key") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity box = g.sprite("Chest", {8, 0.5f});
    auto& ic = g.scene.world().add<InteractableComponent>(box);
    ic.prompt = "Press {key} to open";
    std::vector<std::string> events;
    std::string by;
    double uses = 0;
    gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) {
        if (ev.name.rfind("interact", 0) != 0) return;
        events.push_back(ev.name);
        if (ev.name == "interacted") {
            CHECK(ev.target == box);
            by = ev.payload["by"].as_string_or("");
            uses = ev.payload["uses"].as_number();
        }
        if (ev.name == "interacted_with") {
            CHECK(ev.target == p);
            CHECK(ev.payload["target_name"].as_string_or("") == "Chest");
        }
    });
    g.run(10);
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(box)->focused);
    g.hold("E", 3); // out of reach: nothing
    CHECK(events.empty());
    g.scene.world().get<Transform>(p)->position = {6.5f, 0.6f, 0}; // gap 0.6 m < range 2
    g.run(5);
    CHECK(g.scene.world().get<InteractableComponent>(box)->focused);
    CHECK(shown_message(g.scene) == "Press E to open");
    REQUIRE(events.size() == 1);
    CHECK(events[0] == "interact_focus");
    g.hold("E", 3);
    CHECK(std::count(events.begin(), events.end(), "interacted") == 1); // one press, one use
    CHECK(std::count(events.begin(), events.end(), "interacted_with") == 1);
    CHECK(by == g.scene.uuid(p).to_string());
    CHECK(uses == 1);
    g.run(1); // release
    g.hold("E", 3);
    CHECK(std::count(events.begin(), events.end(), "interacted") == 2); // usable again without leaving
    CHECK(g.scene.world().get<InteractableComponent>(box)->uses == 2);
    g.scene.world().get<Transform>(p)->position = {0, 0.6f, 0};
    g.run(5);
    CHECK(events.back() == "interact_blur");
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(box)->focused);
    CHECK(shown_message(g.scene).empty());
    // Disabled: no focus, no prompt, no use.
    g.scene.world().get<InteractableComponent>(box)->enabled = false;
    g.scene.world().get<Transform>(p)->position = {6.5f, 0.6f, 0};
    g.run(5);
    g.hold("E", 3);
    CHECK(std::count(events.begin(), events.end(), "interacted") == 2);
    CHECK(shown_message(g.scene).empty());
}

TEST_CASE("behaviours: Interactables pick by priority then distance, honour max_angle, once and cooldown") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    g.player_2d({0, 0.6f});
    const Entity near_e = g.sprite("Near", {1.5f, 0.5f});
    const Entity far_e = g.sprite("Far", {2.5f, 0.5f});
    const Entity behind = g.sprite("Behind", {-1.8f, 0.5f});
    g.scene.world().add<InteractableComponent>(near_e).prompt = "near";
    g.scene.world().add<InteractableComponent>(far_e).prompt = "far";
    auto& bc = g.scene.world().add<InteractableComponent>(behind);
    bc.prompt = "behind";
    bc.max_angle = 60; // the player faces +X
    bc.priority = 5;
    std::vector<Entity> used;
    gameplay::listen(g.scene, "interacted", [&](Scene&, const gameplay::GameplayEvent& ev) { used.push_back(ev.target); });
    g.run(5);
    CHECK(shown_message(g.scene) == "near"); // behind has priority but is out of view
    g.scene.world().get<InteractableComponent>(behind)->max_angle = 0;
    g.run(2);
    CHECK(shown_message(g.scene) == "behind"); // any direction: priority wins over distance
    g.scene.world().get<InteractableComponent>(behind)->priority = 0;
    g.run(2);
    CHECK(shown_message(g.scene) == "near"); // equal priority: the nearest (gaps 0.6 m, 0.9 m and 1.6 m)
    // once: used up, the next one takes over.
    auto* nc = g.scene.world().get<InteractableComponent>(near_e);
    nc->once = true;
    g.scene.world().get<InteractableComponent>(behind)->enabled = false;
    g.hold("E", 3);
    REQUIRE(used.size() == 1);
    CHECK(used[0] == near_e);
    g.run(2);
    CHECK(shown_message(g.scene) == "far");
    // cooldown: a second press within it does nothing and hides the prompt.
    g.scene.world().get<InteractableComponent>(far_e)->cooldown = 0.5f;
    g.hold("E", 2);
    CHECK(used.size() == 2);
    g.run(2);
    CHECK(shown_message(g.scene).empty());
    g.hold("E", 2);
    CHECK(used.size() == 2);
    g.run(40); // > 0.5 s
    CHECK(shown_message(g.scene) == "far");
    g.hold("E", 2);
    CHECK(used.size() == 3);
    // uses is saved with the scene, so `once` survives a save game.
    const auto* ser = scene::SerializerRegistry::instance().by_name("Interactable");
    REQUIRE(ser);
    const auto saved = ser->save(g.scene.world().get<InteractableComponent>(near_e));
    CHECK(saved["uses"].as_number() == 1);
    CHECK(saved["once"].as_bool());
    InteractableComponent back;
    REQUIRE(ser->load(&back, saved).ok());
    CHECK(back.uses == 1);
    CHECK(back.prompt == "near");
}

TEST_CASE("behaviours: a hold-to-use Interactable fills while held and fires once per hold") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    (void)g.player_2d({0, 0.6f});
    const Entity lever = g.sprite("Valve", {1.5f, 0.5f});
    auto& ic = g.scene.world().add<InteractableComponent>(lever);
    ic.hold_time = 0.5f;
    int fired = 0;
    gameplay::listen(g.scene, "interacted", [&](Scene&, const gameplay::GameplayEvent&) { ++fired; });
    g.run(3);
    CHECK(shown_message(g.scene) == "Hold E to interact");
    g.input.set_key("E", true);
    g.run(15); // 0.25 s
    CHECK(fired == 0);
    CHECK(shown_message(g.scene).rfind("Hold E to interact (", 0) == 0);
    g.input.set_key("E", false);
    g.run(2); // letting go resets the hold
    CHECK(g.scene.world().get<InteractableComponent>(lever)->hold == 0);
    g.input.set_key("E", true);
    g.run(40);
    CHECK(fired == 1);
    g.run(60); // still held: no repeat
    CHECK(fired == 1);
    g.input.set_key("E", false);
    g.run(2);
    g.hold("E", 40);
    CHECK(fired == 2);
}

TEST_CASE("behaviours: scripts get on_interact and drive Interactables from Luau") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity door = g.sprite("Door", {1.5f, 0.5f});
    g.scene.world().add<InteractableComponent>(door).prompt = "Open";
    std::filesystem::create_directories(g.project.root / "assets" / "scripts");
    REQUIRE(fs::write_text_atomic(g.project.root / "assets" / "scripts" / "door.luau", R"lua(
local D = {}
function D:start() self.count = 0 end
function D:on_interact(by)
    self.count = self.count + 1
    self.entity.name = "Door:" .. self.count .. ":" .. (by and by.name or "nil")
end
return D
)lua").ok());
    g.scene.world().add<ScriptComponent>(door).script = "scripts/door.luau";
    g.run(5);
    g.hold("E", 3);
    g.run(2);
    CHECK(g.scene.world().get<scene::Name>(door)->value == "Door:1:Player");
    auto q = g.host->eval(R"lua(
local d = scene.find("Door:1:Player")
local p = scene.find("Player")
local focus = p:interact_focus()
local st = d:interactable_state()
local ok = d:interact(p)
d:set("Interactable", { enabled = false })
local off = d:interact()
return { focus = focus ~= nil and focus.name or "", enabled = st.enabled, focused = st.focused, uses = st.uses,
         ok = ok, off = off, none = p:interactable_state() == nil, nofocus = d:interact_focus() == nil }
)lua", &g.scene);
    if (!q.ok()) FAIL(q.error().message);
    const auto& v = q.value();
    CHECK(v["focus"].as_string_or("") == "Door:1:Player");
    CHECK(v["enabled"].as_bool());
    CHECK(v["focused"].as_bool());
    CHECK(v["uses"].as_number() == 1);
    CHECK(v["ok"].as_bool());
    CHECK_FALSE(v["off"].as_bool());
    CHECK(v["none"].as_bool());
    CHECK(v["nofocus"].as_bool());
    g.run(3);
    CHECK(g.scene.world().get<scene::Name>(door)->value == "Door:2:Player"); // entity:interact(p) calls on_interact too
    CHECK(g.scene.world().get<InteractableComponent>(door)->uses == 2);
    (void)p;
}

TEST_CASE("behaviours: an Interactable behind a wall is not focused unless line_of_sight is off or the wall is a trigger") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    g.player_2d({0, 0.6f});
    const Entity chest = g.sprite("Chest", {1.8f, 0.6f}); // gap 0.9 m
    auto& ic = g.scene.world().add<InteractableComponent>(chest);
    ic.prompt = "open";
    ic.highlight = 0;
    const Entity wall = g.scene.create("Wall");
    g.scene.world().get<Transform>(wall)->position = {0.9f, 1.5f, 0};
    physics::Collider2DComponent wc;
    wc.size = {0.1f, 3};
    g.scene.world().add<physics::Collider2DComponent>(wall, wc);
    g.run(5);
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(chest)->focused);
    CHECK(shown_message(g.scene).empty());
    g.scene.world().get<InteractableComponent>(chest)->line_of_sight = false;
    g.run(2);
    CHECK(g.scene.world().get<InteractableComponent>(chest)->focused);
    CHECK(shown_message(g.scene) == "open");
    g.scene.world().get<InteractableComponent>(chest)->line_of_sight = true;
    g.run(2);
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(chest)->focused);
    g.scene.world().remove<physics::Collider2DComponent>(wall);
    wc.is_trigger = true;
    g.scene.world().add<physics::Collider2DComponent>(wall, wc);
    g.run(3);
    CHECK(g.scene.world().get<InteractableComponent>(chest)->focused); // triggers do not block
    // A collider on the object itself does not hide it.
    physics::Collider2DComponent cc;
    cc.size = {1, 1};
    g.scene.world().add<physics::Collider2DComponent>(chest, cc);
    g.run(3);
    CHECK(g.scene.world().get<InteractableComponent>(chest)->focused);
}

TEST_CASE("behaviours: a first-person player cannot focus an Interactable through a 3D wall") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity hero = g.scene.create("Player");
    auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
    fp.head_bob = 0;
    fp.sway = 0;
    const Entity panel = g.scene.create("Panel");
    g.scene.world().get<Transform>(panel)->position = {0, 1.5f, -2.5f};
    g.scene.world().add<scene::MeshRendererComponent>(panel).primitive = "cube";
    auto& ic = g.scene.world().add<InteractableComponent>(panel);
    ic.max_angle = 45;
    g.run(20);
    CHECK(g.scene.world().get<InteractableComponent>(panel)->focused);
    const Entity wall = g.scene.create("Wall");
    g.scene.world().get<Transform>(wall)->position = {0, 1.5f, -1.2f};
    physics::ColliderComponent wc;
    wc.size = {3, 3, 0.1f};
    g.scene.world().add<physics::ColliderComponent>(wall, wc);
    g.run(5);
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(panel)->focused);
    g.scene.destroy(wall);
    g.run(5);
    CHECK(g.scene.world().get<InteractableComponent>(panel)->focused);
}

TEST_CASE("behaviours: an Interactable half behind a wall is still focused (ADR-1451)") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity hero = g.scene.create("Player");
    auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
    fp.head_bob = 0;
    fp.sway = 0;
    const Entity panel = g.scene.create("Panel");
    g.scene.world().get<Transform>(panel)->position = {0, 1.5f, -2.5f};
    g.scene.world().add<scene::MeshRendererComponent>(panel).primitive = "cube";
    auto& ic = g.scene.world().add<InteractableComponent>(panel);
    ic.max_angle = 45;
    // The wall hides the centre and the left half of the panel; its right edge shows.
    const Entity wall = g.scene.create("Wall");
    g.scene.world().get<Transform>(wall)->position = {-0.75f, 1.5f, -1.2f};
    physics::ColliderComponent wc;
    wc.size = {1.7f, 3, 0.1f};
    g.scene.world().add<physics::ColliderComponent>(wall, wc);
    g.run(20);
    CHECK(g.scene.world().get<InteractableComponent>(panel)->focused);
    // Widened to cover the whole panel, it hides it.
    g.scene.world().remove<physics::ColliderComponent>(wall);
    g.scene.world().get<Transform>(wall)->position = {0, 1.5f, -1.2f};
    wc.size = {4, 3, 0.1f};
    g.scene.world().add<physics::ColliderComponent>(wall, wc);
    g.run(5);
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(panel)->focused);
}

TEST_CASE("behaviours: a 2D Interactable whose top shows over a low wall is focused (ADR-1451)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    g.player_2d({0, 0.6f});
    const Entity chest = g.sprite("Chest", {1.8f, 0.6f});
    auto& ic = g.scene.world().add<InteractableComponent>(chest);
    ic.prompt = "open";
    ic.highlight = 0;
    const Entity wall = g.scene.create("Wall");
    physics::Collider2DComponent wc;
    wc.size = {0.1f, 3};
    g.scene.world().get<Transform>(wall)->position = {0.9f, 1.5f, 0};
    g.scene.world().add<physics::Collider2DComponent>(wall, wc);
    g.run(5);
    CHECK_FALSE(g.scene.world().get<InteractableComponent>(chest)->focused); // a full-height wall hides it
    // A low wall up to the chest's middle hides its centre but not its upper corners.
    g.scene.world().remove<physics::Collider2DComponent>(wall);
    g.scene.world().get<Transform>(wall)->position = {0.9f, 0.3f, 0};
    wc.size = {0.1f, 0.6f};
    g.scene.world().add<physics::Collider2DComponent>(wall, wc);
    g.run(3);
    CHECK(g.scene.world().get<InteractableComponent>(chest)->focused);
}

TEST_CASE("behaviours: a focused Interactable is highlighted and gets its colour back after") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity chest = g.sprite("Chest", {1.5f, 0.6f});
    g.scene.world().get<scene::SpriteComponent>(chest)->tint = {0.5f, 0.5f, 0.5f, 0.8f};
    auto& ic = g.scene.world().add<InteractableComponent>(chest);
    ic.highlight = 0.5f;
    ic.highlight_color = {1, 1, 0, 1};
    ic.once = true;
    g.run(3);
    REQUIRE(g.scene.world().get<InteractableComponent>(chest)->focused);
    auto tint = [&] { return g.scene.world().get<scene::SpriteComponent>(chest)->tint; };
    CHECK(tint().r == doctest::Approx(0.75f));
    CHECK(tint().g == doctest::Approx(0.75f));
    CHECK(tint().b == doctest::Approx(0.25f));
    CHECK(tint().a == doctest::Approx(0.8f)); // alpha is left alone
    g.scene.world().get<Transform>(p)->position = {-6, 0.6f, 0};
    g.run(3);
    CHECK(tint().r == doctest::Approx(0.5f));
    CHECK(tint().b == doctest::Approx(0.5f));
    g.scene.world().get<Transform>(p)->position = {0, 0.6f, 0};
    g.run(3);
    CHECK(tint().b == doctest::Approx(0.25f));
    g.tap("E"); // once: used up, so no longer highlighted
    g.run(2);
    CHECK(g.scene.world().get<InteractableComponent>(chest)->uses == 1);
    CHECK(tint().b == doctest::Approx(0.5f));
    // A mesh gets the same on its base colour.
    const Entity lever = g.scene.create("Lever");
    g.scene.world().get<Transform>(lever)->position = {-1.5f, 0.6f, 0};
    g.scene.world().add<scene::MeshRendererComponent>(lever).primitive = "cube";
    g.scene.world().add<InteractableComponent>(lever).highlight_color = {0, 0, 0, 1};
    g.run(3);
    REQUIRE(g.scene.world().get<InteractableComponent>(lever)->focused);
    CHECK(g.scene.world().get<scene::MeshRendererComponent>(lever)->base_color.r == doctest::Approx(0.65f));
    g.scene.world().get<InteractableComponent>(lever)->enabled = false;
    g.run(2);
    CHECK(g.scene.world().get<scene::MeshRendererComponent>(lever)->base_color.r == doctest::Approx(1.0f));
}

TEST_CASE("behaviours: an Interactable's children are highlighted and a script's colour is kept (ADR-1454)") {
    Game g;
    g.ground_2d({0, -0.5f}, {40, 1});
    const Entity p = g.player_2d({0, 0.6f});
    const Entity chest = g.sprite("Chest", {1.5f, 0.6f});
    const Entity lid = g.scene.create("Lid", chest);
    g.scene.world().add<scene::SpriteComponent>(lid).tint = {0.2f, 0.2f, 0.2f, 1};
    const Entity lock = g.scene.create("Lock", lid); // a grandchild mesh
    g.scene.world().add<scene::MeshRendererComponent>(lock).base_color = {0, 0, 0, 1};
    const Entity gem = g.scene.create("Gem", chest); // its own Interactable: not tinted by the chest
    g.scene.world().add<scene::SpriteComponent>(gem).tint = {0, 0, 1, 1};
    g.scene.world().add<InteractableComponent>(gem).enabled = false;
    auto& ic = g.scene.world().add<InteractableComponent>(chest);
    ic.highlight = 0.5f;
    ic.highlight_color = {1, 1, 0, 1};
    auto lid_tint = [&] { return g.scene.world().get<scene::SpriteComponent>(lid)->tint; };
    auto lock_col = [&] { return g.scene.world().get<scene::MeshRendererComponent>(lock)->base_color; };
    g.run(3);
    REQUIRE(g.scene.world().get<InteractableComponent>(chest)->focused);
    CHECK(lid_tint().r == doctest::Approx(0.6f));
    CHECK(lid_tint().b == doctest::Approx(0.1f));
    CHECK(lock_col().g == doctest::Approx(0.5f));
    CHECK(g.scene.world().get<scene::SpriteComponent>(gem)->tint.b == doctest::Approx(1.0f));
    // A script turns the lid red while it is lit: that colour stays when focus goes; the rest is restored.
    g.scene.world().get<scene::SpriteComponent>(lid)->tint = {1, 0, 0, 1};
    g.scene.world().get<Transform>(p)->position = {-6, 0.6f, 0};
    g.run(3);
    REQUIRE_FALSE(g.scene.world().get<InteractableComponent>(chest)->focused);
    CHECK(lid_tint().r == doctest::Approx(1.0f));
    CHECK(lid_tint().g == doctest::Approx(0.0f));
    CHECK(lock_col().g == doctest::Approx(0.0f));
    CHECK(g.scene.world().get<scene::SpriteComponent>(chest)->tint.b == doctest::Approx(1.0f));
    // Lit again, it starts from the script's colour.
    g.scene.world().get<Transform>(p)->position = {0, 0.6f, 0};
    g.run(3);
    CHECK(lid_tint().g == doctest::Approx(0.5f));
}

TEST_CASE("behaviours: two players' Interactable prompts show side by side, each named") {
    Game g;
    g.ground_2d({0, -0.5f}, {80, 1});
    g.player_2d({0, 0.6f});
    const Entity p2 = g.sprite("Second", {20, 0.6f}, {0.8f, 1.0f});
    g.scene.world().add<PlatformerMovementComponent>(p2);
    g.scene.world().add<InteractableComponent>(g.sprite("Door", {1.5f, 0.6f})).prompt = "open door";
    g.scene.world().add<InteractableComponent>(g.sprite("Lift", {21.5f, 0.6f})).prompt = "call lift";
    g.run(3);
    const std::string m = shown_message(g.scene);
    CHECK(m.find("Player: open door") != std::string::npos);
    CHECK(m.find("Second: call lift") != std::string::npos);
    g.scene.world().get<Transform>(p2)->position = {40, 0.6f, 0};
    g.run(3);
    CHECK(shown_message(g.scene) == "open door");
}

// Issue #28: entity:set_look turns a first-person player from script, and the facing holds.
TEST_CASE("behaviours: entity:set_look turns a first-person view and mouse look continues from it") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity hero = g.scene.create("Player");
    auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
    fp.head_bob = 0;
    fp.sway = 0;
    const Entity cam = g.scene.create("Eyes", hero);
    g.scene.world().add<scene::CameraComponent>(cam);
    g.run(10);
    g.input.set_key("C", true); // crouched state must survive set_look
    g.run(2);
    REQUIRE(g.host->eval("scene.find('Player'):set_look(90, -20)", &g.scene).ok());
    const auto yaw_of = [&] { return math::to_euler(g.scene.world().get<Transform>(hero)->rotation).y / (3.14159265f / 180.0f); };
    const auto pitch_of = [&] { return math::to_euler(g.scene.world().get<Transform>(cam)->rotation).x / (3.14159265f / 180.0f); };
    CHECK(yaw_of() == doctest::Approx(90.0f).epsilon(1e-3)); // the same frame
    CHECK(pitch_of() == doctest::Approx(-20.0f).epsilon(1e-3));
    const auto* m = g.scene.world().get<FirstPersonMovementComponent>(hero);
    CHECK(m->crouched);
    g.run(10); // no input: the facing holds
    CHECK(yaw_of() == doctest::Approx(90.0f).epsilon(1e-3));
    CHECK(pitch_of() == doctest::Approx(-20.0f).epsilon(1e-3));
    auto look = g.host->eval("local y, p = scene.find('Player'):look() return { y = y, p = p }", &g.scene);
    REQUIRE(look.ok());
    CHECK((*look)["y"].as_number() == doctest::Approx(90.0));
    CHECK((*look)["p"].as_number() == doctest::Approx(-20.0));
    // Pitch is clamped, yaw wraps, and pitch is kept when omitted.
    REQUIRE(g.host->eval("scene.find('Player'):set_look(450, -400)", &g.scene).ok());
    CHECK(m->pitch == doctest::Approx(m->min_pitch));
    CHECK(m->yaw == doctest::Approx(90.0f));
    REQUIRE(g.host->eval("scene.find('Player'):set_look(10)", &g.scene).ok());
    CHECK(m->pitch == doctest::Approx(m->min_pitch));
    // Mouse look continues from the scripted yaw (0.12 degrees per pixel by default).
    REQUIRE(g.host->eval("scene.find('Player'):set_look(0, 0)", &g.scene).ok());
    g.run(1);
    g.input.set_mouse_position(g.input.mouse_position() + Vec2{-100, 0});
    g.run(1);
    CHECK(m->yaw == doctest::Approx(100 * m->look_sensitivity).epsilon(1e-3));
    // An entity without FirstPersonMovement raises a clear error.
    auto bad = g.host->eval("scene.find('Ground'):set_look(0)", &g.scene);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("FirstPersonMovement") != std::string::npos);
}

// Issue #34: set_visible / visible / set_peripheral with { recursive = true } act on model trees.
TEST_CASE("behaviours: set_visible and set_peripheral with recursive act on a whole model tree") {
    Game g(false);
    auto& w = g.scene.world();
    const Entity root = g.scene.create("Model"); // no renderer, like an imported glTF root
    const Entity body = g.scene.create("Body", root);
    w.add<scene::MeshRendererComponent>(body);
    const Entity arm = g.scene.create("Arm", body);
    w.add<scene::MeshRendererComponent>(arm);
    const Entity lamp = g.scene.create("Lamp", arm);
    w.add<scene::LightComponent>(lamp);
    const Entity sticker = g.scene.create("Sticker", body);
    w.add<gameplay::DecalComponent>(sticker);
    // Without the option, a renderer-less root still errors as before.
    CHECK_FALSE(g.host->eval("scene.find('Model'):set_visible(false)", &g.scene).ok());
    REQUIRE(g.host->eval("scene.find('Model'):set_visible(false, { recursive = true })", &g.scene).ok());
    CHECK_FALSE(w.get<scene::MeshRendererComponent>(body)->visible);
    CHECK_FALSE(w.get<scene::MeshRendererComponent>(arm)->visible);
    CHECK_FALSE(w.get<scene::LightComponent>(lamp)->enabled);
    CHECK_FALSE(w.get<gameplay::DecalComponent>(sticker)->visible);
    auto v = g.host->eval("return scene.find('Model'):visible({ recursive = true })", &g.scene);
    REQUIRE(v.ok());
    CHECK_FALSE(v->as_bool(true));
    REQUIRE(g.host->eval("scene.find('Model'):set_visible(true, { recursive = true })", &g.scene).ok());
    CHECK(w.get<scene::MeshRendererComponent>(body)->visible);
    CHECK(w.get<scene::MeshRendererComponent>(arm)->visible);
    CHECK(w.get<scene::LightComponent>(lamp)->enabled);
    CHECK(w.get<gameplay::DecalComponent>(sticker)->visible);
    v = g.host->eval("return scene.find('Model'):visible({ recursive = true })", &g.scene);
    REQUIRE(v.ok());
    CHECK(v->as_bool(false));
    // Peripheral: every MeshRenderer below the root, and (0, 0) clears them all.
    CHECK_FALSE(g.host->eval("scene.find('Model'):set_peripheral(10, 30)", &g.scene).ok());
    REQUIRE(g.host->eval("scene.find('Model'):set_peripheral(10, 30, { recursive = true })", &g.scene).ok());
    for (const Entity e : {body, arm}) {
        CHECK(w.get<scene::MeshRendererComponent>(e)->peripheral_inner == doctest::Approx(10.0f));
        CHECK(w.get<scene::MeshRendererComponent>(e)->peripheral_outer == doctest::Approx(30.0f));
    }
    REQUIRE(g.host->eval("scene.find('Model'):set_peripheral(0, 0, { recursive = true })", &g.scene).ok());
    for (const Entity e : {body, arm}) CHECK(w.get<scene::MeshRendererComponent>(e)->peripheral_outer == doctest::Approx(0.0f));
    CHECK_FALSE(g.host->eval("scene.find('Model'):set_visible(false, 3)", &g.scene).ok()); // options must be a table
}

// Issue #31: Interactable focus uses the collider box turned and scaled like the physics shape.
TEST_CASE("behaviours: an Interactable's offset collider turns with the entity for focus") {
    constexpr float kDeg = 3.14159265f / 180.0f;
    const auto focused_from = [](float cabinet_yaw, Vec3 offset_from_cabinet, float player_yaw, Vec3 parent_scale) {
        Game g;
        const Entity ground = g.scene.create("Ground");
        g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
        physics::ColliderComponent gc;
        gc.size = {80, 1, 80};
        g.scene.world().add<physics::ColliderComponent>(ground, gc);
        const Entity holder = g.scene.create("Holder");
        g.scene.world().get<Transform>(holder)->scale = parent_scale;
        const Entity cab = g.scene.create("Cabinet", holder);
        auto* ct = g.scene.world().get<Transform>(cab);
        ct->position = {0, 1.5f / parent_scale.y, 0};
        ct->rotation = math::Quat::euler(0, cabinet_yaw * kDeg, 0);
        physics::ColliderComponent cc;
        cc.size = {0.4f, 0.1f, 0.4f};
        cc.offset = {0, 0, 1.0f};
        cc.is_trigger = true;
        g.scene.world().add<physics::ColliderComponent>(cab, cc);
        g.scene.world().add<InteractableComponent>(cab).range = 1.0f;
        const Entity hero = g.scene.create("Player");
        auto* ht = g.scene.world().get<Transform>(hero);
        ht->position = {offset_from_cabinet.x, 0, offset_from_cabinet.z};
        ht->rotation = math::Quat::euler(0, player_yaw * kDeg, 0);
        auto& fp = g.scene.world().add<FirstPersonMovementComponent>(hero);
        fp.head_bob = 0;
        fp.sway = 0;
        g.run(20);
        return g.scene.world().get<InteractableComponent>(cab)->focused;
    };
    for (const float yaw : {0.0f, 90.0f, 180.0f, 270.0f}) {
        CAPTURE(yaw);
        const Vec3 front{std::sin(yaw * kDeg), 0, std::cos(yaw * kDeg)};
        // 0.5 m in front of the rotated front face, looking at it.
        CHECK(focused_from(yaw, front * 1.7f, yaw, {1, 1, 1}));
        // Where the unrotated offset lands (in front of +Z), looking at -Z: only at yaw 0.
        if (yaw != 0.0f) CHECK_FALSE(focused_from(yaw, {0, 0, 1.7f}, 0, {1, 1, 1}));
    }
    // A scaled parent: the offset and extents use the world scale (offset 1 * 3 = 3, half 0.6).
    CHECK(focused_from(0, {0, 0, 4.1f}, 0, {3, 1, 3}));
    CHECK_FALSE(focused_from(0, {0, 0, 4.1f}, 0, {1, 1, 1}));
}

// Issue #29: scripts pause the game, a pause menu runs in on_paused_update, and time scales.
TEST_CASE("behaviours: game.set_paused freezes the world while on_paused_update runs; time.set_scale slows game time") {
    Game g;
    const Entity ground = g.scene.create("Ground");
    g.scene.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {80, 1, 80};
    g.scene.world().add<physics::ColliderComponent>(ground, gc);
    const Entity ball = g.scene.create("Ball");
    g.scene.world().get<Transform>(ball)->position = {0, 50, 0};
    physics::ColliderComponent bc;
    bc.shape = physics::ColliderComponent::Shape::Sphere;
    bc.radius = 0.5f;
    g.scene.world().add<physics::ColliderComponent>(ball, bc);
    g.scene.world().add<physics::RigidBodyComponent>(ball).type = physics::BodyType::Dynamic;
    std::filesystem::create_directories(g.project.root / "assets" / "scripts");
    REQUIRE(fs::write_text_atomic(g.project.root / "assets" / "scripts" / "counter.luau", R"lua(
local C = {}
function C:start() self.n = 0 end
function C:update(dt) self.n = self.n + 1; self.entity.name = "C:" .. self.n end
return C
)lua").ok());
    REQUIRE(fs::write_text_atomic(g.project.root / "assets" / "scripts" / "menu.luau", R"lua(
local M = {}
function M:start() self.ticks = 0 end
function M:update(dt) if input.pressed("P") then game.set_paused(true) end end
function M:on_paused_update(real_dt)
    self.ticks = self.ticks + 1
    self.entity.name = "M:" .. self.ticks .. ":" .. string.format("%.3f", real_dt) .. ":" .. tostring(game.paused())
    if input.pressed("O") then game.set_paused(false) end
end
return M
)lua").ok());
    const Entity counter = g.scene.create("C");
    g.scene.world().add<ScriptComponent>(counter).script = "scripts/counter.luau";
    const Entity menu = g.scene.create("M");
    g.scene.world().add<ScriptComponent>(menu).script = "scripts/menu.luau";
    std::vector<std::string> events;
    gameplay::listen(g.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) {
        if (ev.name == "paused" || ev.name == "resumed") events.push_back(ev.name);
    });
    g.run(5);
    CHECK(g.scene.world().get<scene::Name>(counter)->value == "C:5");
    g.tap("P");
    REQUIRE(gameplay::game_paused(g.scene));
    const std::string frozen_counter = g.scene.world().get<scene::Name>(counter)->value;
    const float frozen_y = g.pos(ball).y;
    const double frozen_time = g.sim.time().time;
    const double real_before = g.sim.time().real_time;
    g.run(60);
    CHECK(g.scene.world().get<scene::Name>(counter)->value == frozen_counter); // update is not called
    CHECK(g.pos(ball).y == doctest::Approx(frozen_y)); // physics stands still
    CHECK(g.sim.time().time == doctest::Approx(frozen_time));
    CHECK(g.sim.time().real_time - real_before == doctest::Approx(1.0).epsilon(1e-3));
    CHECK(g.scene.world().get<scene::Name>(menu)->value == "M:60:0.017:true");
    g.tap("O"); // the paused menu script resumes the game
    CHECK_FALSE(gameplay::game_paused(g.scene));
    g.run(3);
    CHECK(g.scene.world().get<scene::Name>(counter)->value != frozen_counter);
    CHECK(g.pos(ball).y < frozen_y);
    CHECK(events == std::vector<std::string>{"paused", "resumed"});
    // Slow motion: game time advances at half speed, real time does not.
    REQUIRE(g.host->eval("time.set_scale(0.5)", &g.scene).ok());
    auto scale = g.host->eval("return time.scale()", &g.scene);
    REQUIRE(scale.ok());
    CHECK(scale->as_number() == doctest::Approx(0.5));
    const double t0 = g.sim.time().time, r0 = g.sim.time().real_time;
    g.run(60);
    CHECK(g.sim.time().time - t0 == doctest::Approx(0.5).epsilon(1e-3));
    CHECK(g.sim.time().real_time - r0 == doctest::Approx(1.0).epsilon(1e-3));
    auto real = g.host->eval("return time.real_now() - time.now()", &g.scene);
    REQUIRE(real.ok());
    CHECK(real->as_number() > 0.4);
    CHECK_FALSE(g.host->eval("time.set_scale(-1)", &g.scene).ok());
    REQUIRE(g.host->eval("time.set_scale(1000)", &g.scene).ok());
    CHECK(gameplay::game_time_scale(g.scene) == doctest::Approx(gameplay::kMaxGameTimeScale));
}
