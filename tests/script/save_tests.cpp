// SPDX-License-Identifier: Apache-2.0
// Save games: SaveStore files, backups, migrations; the Luau save API and scene checkpoints.
#include "gamut/core/compress.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/save.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>

using namespace gamut;
using gameplay::SaveStore;
using json::Value;
using scene::Entity;
using scene::Scene;
using scene::Transform;

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path / "scripts");
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& rel, const std::string& text) const {
        const auto p = path / rel;
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
};

Value obj(std::initializer_list<std::pair<const char*, Value>> kv) {
    Value v = Value::object();
    for (const auto& [k, x] : kv) v.set(k, x);
    return v;
}

std::unique_ptr<script::ScriptHost> make_host(const TempDir& d, bool saves = true, std::uint32_t version = 1) {
    script::HostOptions o;
    o.assets_root = d.path;
    if (saves) o.save_directory = d.path / "saves";
    o.save_version = version;
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

Entity scripted(Scene& s, const char* name, const char* path) {
    const Entity e = s.create(name);
    s.world().add<script::ScriptComponent>(e).script = path;
    return e;
}

} // namespace

TEST_CASE("save store: slots round trip, list newest first and validate names") {
    TempDir d("gamut_save_store");
    SaveStore store(d.path / "saves", 2);
    CHECK_FALSE(store.exists("one"));
    CHECK(store.read("one").error().code == ErrorCode::NotFound);
    REQUIRE(store.write("one", obj({{"gold", 12}, {"name", "Ada"}}), "Chapter 1").ok());
    REQUIRE(store.write("two", Value(json::Array{1, 2})).ok());
    CHECK(store.exists("one"));
    auto one = store.read("one");
    REQUIRE(one.ok());
    CHECK(one->data["gold"].as_int() == 12);
    CHECK(one->data["name"].as_string() == "Ada");
    CHECK(one->label == "Chapter 1");
    CHECK(one->data_version == 2);
    CHECK(one->saved_at > 1700000000);
    CHECK_FALSE(one->recovered);
    CHECK_FALSE(one->migrated);
    const auto slots = store.list();
    REQUIRE(slots.size() == 2);
    CHECK(slots[0].saved_at >= slots[1].saved_at);
    for (const auto& s : slots) CHECK_FALSE(s.damaged);

    for (const char* bad : {"", ".hidden", "a/b", "..", "with space", "x\\y"}) {
        CHECK_MESSAGE(!gameplay::valid_slot_name(bad), bad);
        CHECK(store.write(bad, Value(1)).error().code == ErrorCode::InvalidArgument);
    }
    CHECK(gameplay::valid_slot_name("slot-1_a.b"));
    CHECK(store.remove("two").ok());
    CHECK(store.remove("two").ok()); // already gone
    CHECK_FALSE(store.exists("two"));
    CHECK(store.list().size() == 1);
}

TEST_CASE("save store: damaged files recover from the backup; newer formats are refused") {
    TempDir d("gamut_save_recover");
    SaveStore store(d.path / "saves");
    REQUIRE(store.write("slot", obj({{"level", 1}})).ok());
    REQUIRE(store.write("slot", obj({{"level", 2}})).ok()); // level 1 becomes the backup
    auto good = store.read("slot");
    REQUIRE(good.ok());
    CHECK(good->data["level"].as_int() == 2);

    // A tampered or truncated main file: the checksum fails and the backup is read.
    const auto path = store.slot_path("slot");
    auto text = fs::read_text(path);
    REQUIRE(text.ok());
    std::string tampered = *text;
    tampered.replace(tampered.find("\"level\": 2"), 10, "\"level\": 9");
    REQUIRE(fs::write_text_atomic(path, tampered).ok());
    auto rec = store.read("slot");
    REQUIRE(rec.ok());
    CHECK(rec->recovered);
    CHECK(rec->data["level"].as_int() == 1);
    REQUIRE(fs::write_text_atomic(path, text->substr(0, text->size() / 2)).ok());
    rec = store.read("slot");
    REQUIRE(rec.ok());
    CHECK(rec->recovered);
    const auto listed = store.list();
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].damaged);

    // Writing over a damaged file keeps the last good backup (level 1), not the damaged file.
    REQUIRE(store.write("slot", obj({{"level", 3}})).ok());
    std::filesystem::remove(path);
    rec = store.read("slot");
    REQUIRE(rec.ok());
    CHECK(rec->recovered);
    CHECK(rec->data["level"].as_int() == 1);

    // A file from a future engine is refused, not misread.
    Value doc = gameplay::make_save_document(obj({{"x", 1}}), 1, 0, "");
    doc.set("version", gameplay::kSaveFormatVersion + 1);
    CHECK(gameplay::parse_save_document(json::stringify(doc)).error().code == ErrorCode::VersionMismatch);
    CHECK_FALSE(gameplay::parse_save_document("{}").ok());
    CHECK_FALSE(gameplay::parse_save_document("not json").ok());
}

TEST_CASE("save store: large saves are zstd-compressed, old text saves still load, damage is detected") {
    TempDir d("gamut_save_compress");
    SaveStore store(d.path / "saves");
    // A checkpoint-like document: many similar entities, about 90 KB of JSON.
    Value entities = Value::array();
    for (int i = 0; i < 600; ++i)
        entities.push(obj({{"name", "Coin " + std::to_string(i)}, {"x", i * 0.5}, {"y", 2.0}, {"active", true}}));
    Value data = obj({{"level", 4}});
    data.set("entities", entities);
    const std::string json_text = json::stringify(gameplay::make_save_document(data, 1, 0, "")) + "\n";
    REQUIRE(json_text.size() >= gameplay::kSaveCompressFrom);
    REQUIRE(store.write("big", data, "Chapter 4").ok());
    const auto path = store.slot_path("big");
    auto bytes = fs::read_text(path);
    REQUIRE(bytes.ok());
    CHECK(is_zstd_frame(*bytes));
    MESSAGE("save JSON " << json_text.size() << " bytes, stored " << bytes->size() << " bytes");
    CHECK(bytes->size() * 8 < json_text.size()); // at least 8x smaller
    auto back = store.read("big");
    REQUIRE(back.ok());
    CHECK(back->data == data);
    CHECK(back->label == "Chapter 4");
    REQUIRE(store.list().size() == 1);
    CHECK(store.list()[0].bytes == bytes->size());
    CHECK(store.list()[0].label == "Chapter 4");

    // Small saves stay plain JSON.
    REQUIRE(store.write("small", obj({{"hp", 3}})).ok());
    auto small = fs::read_text(store.slot_path("small"));
    REQUIRE(small.ok());
    CHECK_FALSE(is_zstd_frame(*small));
    CHECK(small->front() == '{');

    // A large save written as text before compression existed still loads.
    REQUIRE(fs::write_text_atomic(store.slot_path("legacy"), json_text).ok());
    auto legacy = store.read("legacy");
    REQUIRE(legacy.ok());
    CHECK(legacy->data == data);
    CHECK_FALSE(legacy->recovered);

    // A flipped byte or a truncated frame fails and the backup is read.
    REQUIRE(store.write("big", obj({{"level", 5}, {"entities", entities}})).ok()); // level 4 becomes the backup
    bytes = fs::read_text(path);
    REQUIRE(bytes.ok());
    std::string flipped = *bytes;
    flipped[flipped.size() / 2] = static_cast<char>(flipped[flipped.size() / 2] ^ 0x40);
    REQUIRE(fs::write_text_atomic(path, flipped).ok());
    auto rec = store.read("big");
    REQUIRE(rec.ok());
    CHECK(rec->recovered);
    CHECK(rec->data["level"].as_int() == 4);
    REQUIRE(fs::write_text_atomic(path, bytes->substr(0, bytes->size() - 7)).ok());
    rec = store.read("big");
    REQUIRE(rec.ok());
    CHECK(rec->recovered);
    CHECK_FALSE(gameplay::parse_save_document(bytes->substr(0, bytes->size() - 7)).ok());
    CHECK_FALSE(gameplay::parse_save_document(*bytes + "x").ok()); // trailing bytes
    CHECK(gameplay::parse_save_document(*bytes).ok());

    // A frame that claims to expand past the limit is refused before allocating.
    CHECK(zstd_decompress(zstd_compress(std::string(5000, 'a')), 4096).error().code == ErrorCode::LimitExceeded);
    CHECK(zstd_decompress(zstd_compress(std::string(5000, 'a')), 5000).value() == std::string(5000, 'a'));
    CHECK_FALSE(zstd_decompress(std::string_view("\x28\xb5\x2f\xfd"), 100).ok());
}

TEST_CASE("save store: migrations upgrade old data in order; newer data is refused") {
    TempDir d("gamut_save_migrate");
    {
        SaveStore v1(d.path / "saves", 1);
        REQUIRE(v1.write("slot", obj({{"hp", 10}})).ok());
    }
    SaveStore v3(d.path / "saves", 3);
    CHECK(v3.read("slot").error().code == ErrorCode::VersionMismatch); // no migrations registered
    v3.add_migration(1, [](Value data) -> Result<Value> {
        data.set("health", data["hp"]); // v2 renamed hp -> health
        return data;
    });
    v3.add_migration(2, [](Value data) -> Result<Value> {
        data.set("max_health", 100); // v3 added max_health
        return data;
    });
    auto up = v3.read("slot");
    REQUIRE(up.ok());
    CHECK(up->migrated);
    CHECK(up->data_version == 1);
    CHECK(up->data["health"].as_int() == 10);
    CHECK(up->data["max_health"].as_int() == 100);
    auto raw = v3.read("slot", false);
    REQUIRE(raw.ok());
    CHECK(raw->data.find("health") == nullptr);

    REQUIRE(v3.write("new", obj({{"health", 5}})).ok());
    SaveStore v2(d.path / "saves", 2);
    CHECK(v2.read("new").error().code == ErrorCode::VersionMismatch);

    SaveStore failing(d.path / "saves", 2);
    failing.add_migration(1, [](Value) -> Result<Value> { return make_error(ErrorCode::ParseError, "nope"); });
    auto f = failing.read("slot");
    REQUIRE_FALSE(f.ok());
    CHECK(f.error().message.find("nope") != std::string::npos);
}

TEST_CASE("script: save API writes, reads, lists, migrates and keeps entity references") {
    TempDir d("gamut_save_script");
    script::register_components();
    {
        auto v1 = make_host(d, true, 1);
        Scene s;
        const Entity hero = s.create("Hero");
        (void)hero;
        auto r = v1->eval(R"lua(
            assert(save.available())
            assert(save.version() == 1)
            assert(not save.exists("slot1"))
            local data, err = save.read("slot1")
            assert(data == nil and string.find(err, "slot1"), err)
            assert(save.write("slot1", { coins = 3, pos = vector.create(1, 2, 3), hero = scene.find("Hero") }, "First"))
            assert(save.write("profile", { volume = 0.5 }))
            local ok, werr = save.write("bad/name", {})
            assert(not ok and string.find(werr, "invalid"), werr)
            local back, info = save.read("slot1")
            assert(back.coins == 3 and back.pos == vector.create(1, 2, 3), "data")
            assert(back.hero == scene.find("Hero"), "entity reference")
            assert(info.label == "First" and info.version == 1 and not info.recovered and not info.migrated)
            local slots = save.list()
            assert(#slots == 2, "two slots")
            assert(save.delete("profile"))
            assert(#save.list() == 1)
            return true
        )lua", &s);
        REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
        CHECK(v1->stats().errors == 0);
    }
    // The game moves to save version 2 and upgrades old saves with a Luau migration.
    auto v2 = make_host(d, true, 2);
    Scene s2;
    auto r = v2->eval(R"lua(
        save.migrate(1, function(data)
            data.gold = data.coins * 10
            data.coins = nil
            return data
        end)
        local data, info = save.read("slot1")
        assert(data, info)
        assert(info.migrated and info.version == 1, "migrated from 1")
        assert(data.gold == 30 and data.coins == nil, "migrated data")
        assert(data.hero == nil, "entity from another scene is nil")
        return data.gold
    )lua", &s2);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->as_int() == 30);

    // Without a save directory every call fails softly.
    auto none = make_host(d, false);
    auto n = none->eval(R"lua(
        assert(not save.available())
        local ok, err = save.write("x", 1)
        assert(ok == nil and string.find(err, "not available"))
        assert(#save.list() == 0 and not save.exists("slot1"))
        local c, cerr = save.checkpoint("x")
        assert(c == nil and cerr)
        return true
    )lua", &s2);
    REQUIRE_MESSAGE(n.ok(), (n.ok() ? "" : n.error().message));
    CHECK(none->saves() == nullptr);
}

TEST_CASE("script: checkpoints restore the scene and every script's state") {
    TempDir d("gamut_save_checkpoint");
    script::register_components();
    // A counter that moves, spawns a marker at frame 3, saves at 5 and loads at 10.
    d.write("scripts/counter.luau", R"lua(
local C = {}
function C:start()
    self.count = 0
    self.starts = (self.starts or 0) + 1
    self.loaded = nil
end
function C:save_state()
    return { count = self.count, marker = self.marker }
end
function C:load_state(state)
    self.count = state.count
    self.marker = state.marker
    self.loaded = true
end
function C:update(dt)
    self.count += 1
    self.entity.position = vector.create(self.count, 0, 0)
    self.entity.name = "Counter " .. self.count
    if self.count == 3 then self.marker = scene.spawn("Marker") end
    if self.count == 5 and not self.loaded then assert(save.checkpoint("cp", "five")) end
    if self.count == 7 and self.marker then self.marker:destroy(); self.marker = nil; scene.spawn("Extra") end
    if self.count == 10 and not self.loaded then assert(save.restore("cp")) end
end
return C
)lua");
    Scene s;
    scripted(s, "Counter", "scripts/counter.luau");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(host->stats().errors == 0);
    // The restore applied at the end of frame 10: the scene is the frame-5 scene.
    CHECK(s.find_by_name("Extra").is_null());
    CHECK_FALSE(s.find_by_name("Marker").is_null());
    const Entity counter = s.find_by_name("Counter 5");
    REQUIRE_FALSE(counter.is_null());
    CHECK(s.world().get<Transform>(counter)->position.x == doctest::Approx(5.0f));
    CHECK(host->stats().instances == 0); // restarted on the next update
    sim.tick(s, 1.0f / 60.0f);
    // start ran again, then load_state restored count 5 and the marker reference; update -> 6.
    const Entity after = s.find_by_name("Counter 6");
    REQUIRE_FALSE(after.is_null());
    auto r = host->eval(R"lua(
        local c = scene.find("Counter 6")
        assert(c, "counter")
        local m = scene.find("Marker")
        assert(m and scene.find_id(m.id) == m, "find_id")
        assert(scene.find_id("not-a-uuid") == nil)
        return true
    )lua", &s);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    for (int i = 0; i < 4; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(host->stats().errors == 0);
    CHECK_FALSE(s.find_by_name("Counter 10").is_null()); // loaded: no second restore
    CHECK(s.find_by_name("Marker").is_null());           // the restored reference was destroyed at 7
    CHECK_FALSE(s.find_by_name("Extra").is_null());

    // The C++ API: checkpoint and restore outside update.
    REQUIRE(host->checkpoint(s, "cpp", "from C++").ok());
    for (int i = 0; i < 3; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK_FALSE(s.find_by_name("Counter 13").is_null());
    REQUIRE(host->restore(s, "cpp").ok());
    CHECK_FALSE(s.find_by_name("Counter 10").is_null());
    sim.tick(s, 1.0f / 60.0f);
    CHECK_FALSE(s.find_by_name("Counter 11").is_null());
    auto list = host->saves()->list();
    CHECK(list.size() == 2);

    // Restoring something that is not a checkpoint (or is missing) fails and keeps the scene.
    REQUIRE(host->saves()->write("plain", obj({{"a", 1}})).ok());
    CHECK_FALSE(host->restore(s, "plain").ok());
    CHECK_FALSE(host->restore(s, "missing").ok());
    CHECK_FALSE(s.find_by_name("Counter 11").is_null());
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: restoring a checkpoint rebuilds physics bodies") {
    TempDir d("gamut_save_physics");
    script::register_components();
    d.write("scripts/noop.luau", "local M = {}\nreturn M\n");
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->scale = {20, 1, 20};
    s.world().add<physics::ColliderComponent>(ground);
    const Entity box = s.create("Box");
    s.world().get<Transform>(box)->position = {0, 10, 0};
    s.world().add<physics::RigidBodyComponent>(box);
    s.world().add<physics::ColliderComponent>(box);
    scripted(s, "Logic", "scripts/noop.luau");
    auto host = make_host(d);
    auto world = physics::PhysicsWorld::create();
    REQUIRE(world.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, **world);
    for (int i = 0; i < 20; ++i) sim.tick(s, 1.0f / 60.0f);
    const float y_saved = s.world().get<Transform>(s.find_by_name("Box"))->position.y;
    CHECK(y_saved < 10.0f);
    REQUIRE(host->checkpoint(s, "fall").ok()); // default (empty) label
    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60.0f);
    const float y_landed = s.world().get<Transform>(s.find_by_name("Box"))->position.y;
    CHECK(y_landed < 1.6f); // resting on the ground
    REQUIRE(host->restore(s, "fall").ok());
    const Entity restored = s.find_by_name("Box");
    REQUIRE_FALSE(restored.is_null());
    CHECK(s.world().get<Transform>(restored)->position.y == doctest::Approx(y_saved));
    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60.0f);
    // The new entity got a body: it falls again and lands (bodies restart at rest).
    CHECK(s.world().get<Transform>(restored)->position.y == doctest::Approx(y_landed).epsilon(0.05));
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: checkpoints keep rigid body velocities (3D and 2D)") {
    TempDir d("gamut_save_velocity");
    script::register_components();
    d.write("scripts/noop.luau", "local M = {}\nreturn M\n");
    Scene s;
    const Entity box = s.create("Box");
    s.world().get<Transform>(box)->position = {0, 5, 0};
    auto& rb = s.world().add<physics::RigidBodyComponent>(box);
    rb.gravity_scale = 0;
    rb.linear_damping = 0;
    rb.angular_damping = 0;
    rb.linear_velocity = {3, 0, 0};
    rb.angular_velocity = {0, 1.5f, 0};
    s.world().add<physics::ColliderComponent>(box);
    const Entity disc = s.create("Disc");
    s.world().get<Transform>(disc)->position = {10, 5, 0};
    auto& rb2 = s.world().add<physics::RigidBody2DComponent>(disc);
    rb2.gravity_scale = 0;
    rb2.linear_damping = 0;
    rb2.angular_damping = 0;
    rb2.linear_velocity = {-2, 1};
    auto& col2 = s.world().add<physics::Collider2DComponent>(disc);
    col2.shape = physics::Collider2DComponent::Shape::Circle;
    scripted(s, "Logic", "scripts/noop.luau");
    auto host = make_host(d);
    auto world = physics::PhysicsWorld::create();
    REQUIRE(world.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, **world);
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60.0f);

    // Change the velocities at run time; the checkpoint must store these, not the authored ones.
    physics::PhysicsWorld& w = **world;
    w.set_linear_velocity(s.find_by_name("Box"), {0, 0, -4});
    w.set_linear_velocity(s.find_by_name("Disc"), {1, 2, 0});
    sim.tick(s, 1.0f / 60.0f);
    REQUIRE(host->checkpoint(s, "moving").ok());
    // The live components keep their authored initial velocity.
    CHECK(s.world().get<physics::RigidBodyComponent>(s.find_by_name("Box"))->linear_velocity.x == doctest::Approx(3));

    w.set_linear_velocity(s.find_by_name("Box"), {0, 0, 0});
    w.set_linear_velocity(s.find_by_name("Disc"), {0, 0, 0});
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    REQUIRE(host->restore(s, "moving").ok());
    const Entity rbox = s.find_by_name("Box");
    const Entity rdisc = s.find_by_name("Disc");
    const float z0 = s.world().get<Transform>(rbox)->position.z;
    const float y0 = s.world().get<Transform>(rdisc)->position.y;
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    const math::Vec3 v = w.linear_velocity(rbox);
    CHECK(v.x == doctest::Approx(0).epsilon(0.01));
    CHECK(v.z == doctest::Approx(-4).epsilon(0.01));
    CHECK(w.angular_velocity(rbox).y == doctest::Approx(1.5f).epsilon(0.02));
    CHECK(s.world().get<Transform>(rbox)->position.z == doctest::Approx(z0 - 2.0f).epsilon(0.02));
    const math::Vec3 v2 = w.linear_velocity(rdisc);
    CHECK(v2.x == doctest::Approx(1).epsilon(0.01));
    CHECK(v2.y == doctest::Approx(2).epsilon(0.01));
    CHECK(s.world().get<Transform>(rdisc)->position.y == doctest::Approx(y0 + 1.0f).epsilon(0.02));
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: checkpoints keep character controller velocities mid-jump (3D and 2D)") {
    TempDir d("gamut_save_character");
    script::register_components();
    d.write("scripts/noop.luau", "local M = {}\nreturn M\n");
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->scale = {40, 1, 40};
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    s.world().add<physics::ColliderComponent>(ground);
    const Entity hero = s.create("Hero");
    s.world().add<physics::CharacterControllerComponent>(hero);
    const Entity floor2 = s.create("Floor2D");
    s.world().get<Transform>(floor2)->position = {100, -0.5f, 0};
    s.world().get<Transform>(floor2)->scale = {40, 1, 1};
    s.world().add<physics::Collider2DComponent>(floor2);
    const Entity hero2 = s.create("Hero2D");
    s.world().get<Transform>(hero2)->position = {100, 0.6f, 0};
    s.world().add<physics::CharacterController2DComponent>(hero2);
    scripted(s, "Logic", "scripts/noop.luau");
    auto host = make_host(d);
    auto world = physics::PhysicsWorld::create();
    REQUIRE(world.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, **world);
    physics::PhysicsWorld& w = **world;
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    REQUIRE(w.character_state(s.find_by_name("Hero")).grounded);
    REQUIRE(w.character_state(s.find_by_name("Hero2D")).grounded);
    w.move_character(s.find_by_name("Hero"), {2, 0, 0});
    w.move_character(s.find_by_name("Hero2D"), {-1.5f, 0, 0});
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60.0f);
    REQUIRE(w.jump_character(s.find_by_name("Hero"), 8));
    REQUIRE(w.jump_character(s.find_by_name("Hero2D"), 8));
    for (int i = 0; i < 6; ++i) sim.tick(s, 1.0f / 60.0f);
    const math::Vec3 v3 = w.character_state(s.find_by_name("Hero")).velocity;
    const math::Vec3 v2 = w.character_state(s.find_by_name("Hero2D")).velocity;
    REQUIRE(v3.y > 4.0f); // rising
    REQUIRE(v2.y > 4.0f);
    const float y3 = s.world().get<Transform>(s.find_by_name("Hero"))->position.y;
    const float y2 = s.world().get<Transform>(s.find_by_name("Hero2D"))->position.y;
    REQUIRE(host->checkpoint(s, "jump").ok());
    // The live components keep their authored (zero) start velocity.
    CHECK(s.world().get<physics::CharacterControllerComponent>(s.find_by_name("Hero"))->velocity == math::Vec3{});

    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60.0f); // land
    CHECK(w.character_state(s.find_by_name("Hero")).grounded);
    REQUIRE(host->restore(s, "jump").ok());
    const Entity r3 = s.find_by_name("Hero"), r2 = s.find_by_name("Hero2D");
    CHECK(s.world().get<physics::CharacterControllerComponent>(r3)->velocity.y == doctest::Approx(v3.y));
    CHECK(s.world().get<physics::CharacterController2DComponent>(r2)->velocity.x == doctest::Approx(v2.x));
    CHECK(s.world().get<Transform>(r3)->position.y == doctest::Approx(y3));
    sim.tick(s, 1.0f / 60.0f);
    // The restored characters continue the jump: still rising, moving sideways, in the air.
    const physics::CharacterState c3 = w.character_state(r3), c2 = w.character_state(r2);
    CHECK_FALSE(c3.grounded);
    CHECK_FALSE(c2.grounded);
    CHECK(c3.velocity.y > 3.0f);
    CHECK(c2.velocity.y > 3.0f);
    CHECK(s.world().get<Transform>(r3)->position.y > y3 + 0.03f);
    CHECK(s.world().get<Transform>(r2)->position.y > y2 + 0.03f);
    // Sideways momentum carries on; with no move input this frame, air control eases it off
    // (by about 10 % in one 2D frame), it does not drop to zero.
    CHECK(c3.velocity.x == doctest::Approx(v3.x).epsilon(0.15));
    CHECK(c2.velocity.x == doctest::Approx(v2.x).epsilon(0.15));
    CHECK(c2.velocity.x < -1.0f);
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: checkpoints keep a character's walk input, pending jump and drop-through (ADR-1290)") {
    TempDir d("gamut_save_character_input");
    script::register_components();
    d.write("scripts/noop.luau", "local M = {}\nreturn M\n");
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->scale = {40, 1, 40};
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    s.world().add<physics::ColliderComponent>(ground);
    const Entity hero = s.create("Hero");
    s.world().add<physics::CharacterControllerComponent>(hero);
    const Entity floor2 = s.create("Floor2D");
    s.world().get<Transform>(floor2)->position = {100, -0.5f, 0};
    s.world().get<Transform>(floor2)->scale = {40, 1, 1};
    s.world().add<physics::Collider2DComponent>(floor2);
    const Entity plat = s.create("Platform2D");
    s.world().get<Transform>(plat)->position = {100, 3, 0};
    s.world().get<Transform>(plat)->scale = {8, 0.2f, 1};
    physics::Collider2DComponent pc;
    pc.one_way = true;
    s.world().add<physics::Collider2DComponent>(plat, pc);
    const Entity hero2 = s.create("Hero2D");
    s.world().get<Transform>(hero2)->position = {100, 3.7f, 0};
    s.world().add<physics::CharacterController2DComponent>(hero2);
    scripted(s, "Logic", "scripts/noop.luau");
    auto host = make_host(d);
    auto world = physics::PhysicsWorld::create();
    REQUIRE(world.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, **world);
    physics::PhysicsWorld& w = **world;
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60.0f);
    REQUIRE(w.character_state(hero).grounded);
    REQUIRE(w.character_state(hero2).ground == plat);
    w.move_character(hero, {2, 0, 0});
    w.move_character(hero2, {0.5f, 0, 0});
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60.0f);
    // Jump and drop requested, checkpoint taken before the step that would act on them.
    REQUIRE(w.jump_character(hero, 8));
    REQUIRE(w.drop_through(hero2, 0.3f));
    const physics::CharacterState before3 = w.character_state(hero), before2 = w.character_state(hero2);
    CHECK(before3.walk.x == doctest::Approx(2));
    CHECK(before3.pending_jump == doctest::Approx(8));
    CHECK(before2.walk.x == doctest::Approx(0.5f));
    CHECK(before2.drop_through == doctest::Approx(0.3f));
    const float y3 = s.world().get<Transform>(hero)->position.y;
    REQUIRE(host->checkpoint(s, "input").ok());
    CHECK(s.world().get<physics::CharacterControllerComponent>(hero)->walk == math::Vec3{}); // live component untouched

    // Diverge: stop walking, let the jump happen and land, end the drop.
    w.move_character(hero, {});
    w.move_character(hero2, {});
    for (int i = 0; i < 150; ++i) sim.tick(s, 1.0f / 60.0f);
    REQUIRE(host->restore(s, "input").ok());
    const Entity r3 = s.find_by_name("Hero"), r2 = s.find_by_name("Hero2D");
    CHECK(s.world().get<physics::CharacterControllerComponent>(r3)->walk.x == doctest::Approx(2));
    CHECK(s.world().get<physics::CharacterControllerComponent>(r3)->jump == doctest::Approx(8));
    CHECK(s.world().get<physics::CharacterController2DComponent>(r2)->drop_through == doctest::Approx(0.3f));
    sim.tick(s, 1.0f / 60.0f);
    const physics::CharacterState c3 = w.character_state(r3);
    CHECK(c3.velocity.y > 6.0f); // the pending jump fired on the first step
    CHECK(c3.pending_jump == 0);
    CHECK(s.world().get<Transform>(r3)->position.y > y3 + 0.05f);
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(w.character_state(r3).velocity.x == doctest::Approx(2).epsilon(0.05)); // still walking
    CHECK(w.character_state(r2).walk.x == doctest::Approx(0.5f));
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 60.0f);
    CHECK(s.world().get<Transform>(r2)->position.y < 1.0f); // dropped through the platform
    CHECK(w.character_state(r2).grounded);
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: checkpoints keep a vehicle's input, gear, engine speed and wheel spin (ADR-1293)") {
    TempDir d("gamut_save_vehicle");
    script::register_components();
    physics::register_components();
    d.write("scripts/noop.luau", "local M = {}\nreturn M\n");
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {400, 1, 400};
    s.world().add<physics::ColliderComponent>(ground, gc);
    const Entity car = s.create("Car");
    s.world().get<Transform>(car)->position = {0, 0.75f, 0};
    physics::ColliderComponent cc;
    cc.size = {1.8f, 0.6f, 4.0f};
    s.world().add<physics::ColliderComponent>(car, cc);
    physics::RigidBodyComponent rb;
    rb.mass = 1500;
    s.world().add<physics::RigidBodyComponent>(car, rb);
    s.world().add<physics::VehicleComponent>(car);
    const math::Vec3 at[4] = {{0.9f, -0.3f, 1.4f}, {-0.9f, -0.3f, 1.4f}, {0.9f, -0.3f, -1.4f}, {-0.9f, -0.3f, -1.4f}};
    for (int i = 0; i < 4; ++i) {
        const Entity w = s.create("Wheel" + std::to_string(i), car);
        s.world().get<Transform>(w)->position = at[i];
        physics::VehicleWheelComponent wc;
        wc.steer_degrees = i < 2 ? 30.0f : 0.0f;
        s.world().add<physics::VehicleWheelComponent>(w, wc);
    }
    scripted(s, "Logic", "scripts/noop.luau");
    auto host = make_host(d);
    auto world = physics::PhysicsWorld::create();
    REQUIRE(world.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, **world);
    physics::PhysicsWorld& w = **world;
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 60.0f);
    w.set_vehicle_input(car, {.forward = 0.8f, .steer = 0.2f});
    for (int i = 0; i < 240; ++i) sim.tick(s, 1.0f / 60.0f);
    const physics::VehicleState saved = w.vehicle_state(car);
    REQUIRE(saved.valid);
    REQUIRE(saved.gear >= 2);
    REQUIRE(saved.speed > 5.0f);
    REQUIRE(host->checkpoint(s, "drive").ok());

    w.set_vehicle_input(car, {.brake = 1.0f, .handbrake = 1.0f}); // diverge: stop the car
    for (int i = 0; i < 300; ++i) sim.tick(s, 1.0f / 60.0f);
    REQUIRE(std::abs(w.vehicle_state(car).speed) < 1.0f);
    REQUIRE(host->restore(s, "drive").ok());
    const Entity r = s.find_by_name("Car");
    // The restored drive state, read before any step: sync() rebuilds the vehicle from the
    // restored components. Comparing after a step instead measured one tick of clutch and tyre
    // slip (up to 17 % on a spinning wheel in optimized builds), not the checkpoint.
    w.sync(s, 1.0f / 60.0f);
    const physics::VehicleState rs = w.vehicle_state(r);
    REQUIRE(rs.valid);
    CHECK(rs.gear == saved.gear);
    CHECK(rs.engine_rpm == doctest::Approx(saved.engine_rpm).epsilon(0.01));
    REQUIRE(rs.wheels.size() == 4);
    for (std::size_t i = 0; i < 4; ++i) CHECK(rs.wheels[i].rpm == doctest::Approx(saved.wheels[i].rpm).epsilon(0.01));
    sim.tick(s, 1.0f / 60.0f);
    const physics::VehicleState st = w.vehicle_state(r);
    REQUIRE(st.valid);
    CHECK(st.gear == saved.gear);
    CHECK(st.speed == doctest::Approx(saved.speed).epsilon(0.05));
    CHECK(w.vehicle_input(r).forward == doctest::Approx(0.8f));
    CHECK(w.vehicle_input(r).steer == doctest::Approx(0.2f));
    CHECK(w.vehicle_input(r).brake == 0.0f);
    CHECK(host->stats().errors == 0);
}
