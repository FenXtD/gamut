// SPDX-License-Identifier: Apache-2.0
// Luau scripting: lifecycle, entity/scene/input API, sandboxing, budgets, errors, hot reload.
#include "gamut/animation/ik.hpp"
#include "gamut/animation/hand_pose.hpp"
#include "gamut/animation/body_shape.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/audio/microphone.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/gameplay/water.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/accessibility.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/script.hpp"
#include "../embody/embody_rig.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/world/world.hpp"
#include "gamut/traffic/traffic.hpp"

#include "doctest.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <ostream>
#include <set>
#include <vector>

using namespace gamut;
using scene::Entity;
using scene::Scene;
using scene::Transform;
using script::ScriptComponent;
using script::ScriptHost;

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
    void write(const std::string& rel, const std::string& text, int age_offset_s = 0) const {
        REQUIRE(fs::write_text_atomic(path / rel, text).ok());
        if (age_offset_s != 0) {
            std::filesystem::last_write_time(path / rel, std::filesystem::file_time_type::clock::now() +
                                                             std::chrono::seconds(age_offset_s));
        }
    }
};

struct FakeInput final : gameplay::InputSource {
    std::set<std::string, std::less<>> down, pressed;
    bool key_down(std::string_view k) const override { return down.contains(k); }
    bool key_pressed(std::string_view k) const override { return pressed.contains(k); }
    bool key_released(std::string_view) const override { return false; }
    bool mouse_down(int b) const override { return b == 0; }
    bool mouse_pressed(int) const override { return false; }
    math::Vec2 mouse_position() const override { return {12, 34}; }
    math::Vec2 mouse_delta() const override { return {1, -1}; }
};

std::unique_ptr<ScriptHost> make_host(const TempDir& d, double budget = 0.25) {
    script::HostOptions o;
    o.assets_root = d.path;
    o.call_budget_seconds = budget;
    auto h = ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

Entity scripted(Scene& s, const char* name, const char* path, json::Value props = json::Value::object()) {
    const Entity e = s.create(name);
    auto& c = s.world().add<ScriptComponent>(e);
    c.script = path;
    c.properties = std::move(props);
    return e;
}

} // namespace

TEST_CASE("script: lifecycle, properties and transforms") {
    TempDir d("gamut_script_life");
    d.write("scripts/mover.luau", R"lua(
local Mover = {}
Mover.speed = 2
Mover.label = "default"
Mover.direction = vector.create(1, 0, 0)
function Mover:start()
    self.starts = (self.starts or 0) + 1
    self.ticks = 0
    self.fixed = 0
end
function Mover:update(dt)
    self.ticks += 1
    self.entity.position += self.direction * self.speed * dt
    self.entity:set("MeshRenderer", { primitive = "sphere" })
    self.entity.name = self.label .. ":" .. self.ticks
end
function Mover:fixed_update(dt)
    self.fixed += 1
end
return Mover
)lua");
    Scene s;
    script::register_components();
    const Entity a = scripted(s, "A", "scripts/mover.luau");
    json::Value props = json::Value::object();
    props.set("speed", 10);
    props.set("label", "fast");
    const Entity b = scripted(s, "B", "scripts/mover.luau", props);

    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    for (int i = 0; i < 10; ++i) sim.tick(s, 0.1f);

    const auto* ta = s.world().get<Transform>(a);
    const auto* tb = s.world().get<Transform>(b);
    CHECK(ta->position.x == doctest::Approx(2.0f).epsilon(1e-4));
    CHECK(tb->position.x == doctest::Approx(10.0f).epsilon(1e-4));
    CHECK(s.world().get<scene::Name>(a)->value == "default:10");
    CHECK(s.world().get<scene::Name>(b)->value == "fast:10");
    REQUIRE(s.world().get<scene::MeshRendererComponent>(a));
    CHECK(s.world().get<scene::MeshRendererComponent>(a)->primitive == "sphere");

    auto starts = host->eval("return 0", &s);
    REQUIRE(starts.ok());
    const auto st = host->stats();
    CHECK(st.modules == 1);
    CHECK(st.instances == 2);
    CHECK(st.errors == 0);
    // 10 ticks x 0.1 s at 50 Hz = 50 fixed steps. Instances start in the first Update phase, which
    // runs after that tick's 5 fixed steps, so each instance sees 45 fixed_update calls.
    // Calls = per instance (start + 10 updates + 45 fixed) + module chunk + eval chunk.
    CHECK(sim.fixed_steps() == 50);
    CHECK(st.calls == 2 * (1 + 10 + 45) + 2);

    // describe() lists editable fields, sorted.
    auto props_info = host->describe("scripts/mover.luau");
    REQUIRE(props_info.ok());
    REQUIRE(props_info->size() == 3);
    CHECK((*props_info)[0].name == "direction");
    CHECK((*props_info)[0].default_value.size() == 3);
    CHECK((*props_info)[1].name == "label");
    CHECK((*props_info)[2].name == "speed");
    CHECK((*props_info)[2].default_value.as_number() == 2);

    // Removing the component drops the instance; re-adding starts it again.
    s.world().remove<ScriptComponent>(a);
    sim.tick(s, 0.1f);
    CHECK(host->stats().instances == 1);
}

TEST_CASE("script: world_forward, world_right and world_up include the parent's rotation (ADR-0285)") {
    TempDir d("gamut_script_world_axes");
    d.write("scripts/axes.luau", R"lua(
local M = {}
local function near(a, b) return vector.magnitude(a - b) < 1e-4 end
function M:update()
    local e = self.entity
    -- The parent turns 90 degrees left (yaw +90) and is scaled 3x; the child has no rotation.
    assert(near(e.forward, vector.create(0, 0, -1)), "local forward")
    assert(near(e.world_forward, vector.create(-1, 0, 0)), "world forward " .. tostring(e.world_forward))
    assert(near(e.world_right, vector.create(0, 0, -1)), "world right " .. tostring(e.world_right))
    assert(near(e.world_up, vector.create(0, 1, 0)), "world up")
    e.name = "ok"
end
return M
)lua");
    Scene s;
    script::register_components();
    const Entity parent = s.create("Body");
    s.world().get<Transform>(parent)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(90.0f));
    s.world().get<Transform>(parent)->scale = {3, 3, 3};
    const Entity child = scripted(s, "Eyes", "scripts/axes.luau");
    s.set_parent(child, parent);
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(child)->value == "ok");
}

TEST_CASE("script: entity:make_ik_rig and remove_ik_rig build and drop a humanoid hand rig (ADR-1344)") {
    TempDir d("gamut_script_ik_rig");
    d.write("scripts/rig.luau", R"lua(
local M = {}
local function bone(name, parent, x, y)
    local b = scene.spawn(name, parent)
    b.position = vector.create(x, y, 0)
    return b
end
function M:start()
    local e = self.entity
    local hips = bone("Hips", e, 0, 1)
    local spine = bone("Spine", hips, 0, 0.3)
    local neck = bone("Neck", spine, 0, 0.3)
    bone("HeadEnd", bone("Head", neck, 0, 0.1), 0, 0.2)
    for _, side in { "L", "R" } do
        local x = if side == "L" then 0.2 else -0.2
        local hand = bone("Hand." .. side, bone("LowerArm." .. side, bone("UpperArm." .. side, spine, x, 0.2), 0, -0.3), 0, -0.3)
        bone("Index1." .. side, hand, 0, -0.08)
    end
    local ok, err = pcall(function() e:make_ik_rig({ hands = "yes" }) end)
    assert(not ok and string.find(tostring(err), "hands must be a boolean"), tostring(err))
    local r = e:make_ik_rig({ hands = true, feet = false, head = false, full_body = false, weight = 0.25 })
    assert(r.constraints == 2, "two hand constraints, got " .. r.constraints)
    assert(r.targets >= 2 and r.full_body == false, "targets " .. r.targets)
    local hand = e:find_descendant("Hand.R")
    assert(e:find_descendant("IK Target Hand.R") ~= nil, "target marker")
    assert(e:find_descendant("IK Target Hand.L") ~= nil, "left target marker")
    assert(e:find_descendant("IK Target Foot.R") == nil, "no feet asked for")
    assert(math.abs(hand:get("IKConstraint").weight - 0.25) < 1e-4, "weight is applied")
    local again = e:make_ik_rig({ hands = true, feet = false, head = false, weight = 1 })
    assert(again.constraints == 0 and again.skipped == 2, "rigged limbs are skipped")
    assert(math.abs(hand:get("IKConstraint").weight - 0.25) < 1e-4, "a second call keeps the weight")
    assert(e:remove_ik_rig() == 2, "removes both")
    assert(not hand:has("IKConstraint") and e:find_descendant("IK Target Hand.R") == nil, "rig gone")
    assert(e:remove_ik_rig() == 0, "nothing left")
    e:make_ik_rig({ hands = true, feet = false, head = false, weight = 5 })
    assert(math.abs(hand:get("IKConstraint").weight - 1) < 1e-4, "weight is clamped")
    assert(e:remove_ik_rig() == 2, "removes the new rig")
    e.name = "ok"
end
return M
)lua");
    Scene s;
    animation::register_ik_components();
    const Entity root = scripted(s, "Hero", "scripts/rig.luau");
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    sim.tick(s, 1.0f / 60.0f);
    for (const auto& e : host->recent_errors()) MESSAGE(e);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(root)->value == "ok");
}

TEST_CASE("script: scene, entity and input API") {
    TempDir d("gamut_script_api");
    d.write("scripts/api.luau", R"lua(
local M = {}
function M:start()
    local child = scene.spawn("Child", self.entity)
    child.position = vector.create(0, 1, 0)
    child:set("Light", { type = "point", intensity = 5 })
    assert(child.parent == self.entity, "parent")
    assert(self.entity:find_child("Child") == child, "find_child")
    assert(#self.entity:children() == 1, "children")
    local sock = scene.spawn("Socket.Hand.R", child)
    local sword = scene.spawn("Sword")
    sword.position = vector.create(5, 5, 5)
    assert(self.entity:find_child("Socket.Hand.R") == nil, "find_child is direct children only")
    assert(self.entity:find_descendant("Socket.Hand.R") == sock, "find_descendant")
    assert(self.entity:find_descendant("Nope") == nil, "find_descendant miss")
    assert(self.entity:attach(sword, "Socket.Hand.R") == sock, "attach")
    assert(sword.parent == sock and sword.position.x == 0, "attach snaps to the socket")
    assert(self.entity:attach(sword, "Socket.Missing") == nil, "attach miss")
    assert(sword.parent == sock, "a failed attach leaves the item")
    scene.destroy(sword)
    scene.destroy(sock)
    assert(child:has("Light") and not child:has("MeshRenderer"), "has")
    assert(child:get("Light").intensity == 5, "get")
    local temp = scene.spawn("Temp")
    scene.destroy(temp)
    assert(not temp.valid, "destroyed entity is invalid")
    assert(scene.find("Temp") == nil, "find after destroy")
    assert(#scene.query("Light") == 1, "query")
    self.entity:rotate(vector.create(0, 1, 0), 90)
    assert(math.abs(self.entity.rotation.y - 90) < 0.01, "rotation")
    assert(tostring(self.entity) == "Entity(Root)", tostring(self.entity))
end
function M:update(dt)
    local x = input.axis("A", "D", "Left", "Right")
    self.entity:translate(vector.create(x, 0, 0))
    if input.pressed("Space") then self.jumps = (self.jumps or 0) + 1 end
    self.mouse = input.mouse_position()
    self.clicking = input.mouse_down(0)
    -- One vector each, as gamut.d.luau declares (ADR-2522), also without input.
    assert(select("#", input.mouse_position()) == 1 and typeof(self.mouse) == "vector", "mouse_position is one vector")
    local md = input.mouse_delta()
    assert(select("#", input.mouse_delta()) == 1 and typeof(md) == "vector", "mouse_delta is one vector")
    assert(self.mouse == vector.create(0, 0, 0) or (self.mouse.x == 12 and self.mouse.y == 34 and md.x == 1 and md.y == -1), "mouse values")
end
return M
)lua");
    Scene s;
    const Entity root = scripted(s, "Root", "scripts/api.luau");
    auto host = make_host(d);
    FakeInput in;
    gameplay::Simulation sim;
    sim.input = &in;
    script::add_script_systems(sim, *host);

    in.down = {"D"};
    in.pressed = {"Space"};
    sim.tick(s, 1.0f / 60.0f);
    CHECK(host->stats().errors == 0);
    for (const auto& e : host->recent_errors()) MESSAGE(e);
    CHECK(s.world().get<Transform>(root)->position.x == doctest::Approx(1.0f));
    in.down = {"Left"};
    in.pressed.clear();
    sim.tick(s, 1.0f / 60.0f);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(s.world().get<Transform>(root)->position.x == doctest::Approx(-1.0f));
    const Entity child = s.find_by_name("Child");
    REQUIRE_FALSE(child.is_null());
    CHECK(s.parent(child) == root);
    REQUIRE(s.world().get<scene::LightComponent>(child));
    CHECK(s.world().get<scene::LightComponent>(child)->type == scene::LightComponent::Type::Point);
    CHECK(s.find_by_name("Temp").is_null());

    // Without input every query is false/zero rather than an error.
    sim.input = nullptr;
    sim.tick(s, 1.0f / 60.0f);
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: graphics settings and game.quit (ADR-0404)") {
    TempDir d("gamut_script_graphics");
    d.write("scripts/gfx.luau", R"lua(
local M = {}
function M:start()
    assert(graphics.quality() == "high", "host-reported tier")
    assert(math.abs(graphics.render_scale() - 0.8) < 1e-6, "host-reported scale")
    assert(graphics.fps() == nil, "no rate yet")
    assert(graphics.set_quality("ultra-max") == false, "unknown tier refused")
    assert(graphics.quality() == "high", "a refused tier changes nothing")
    assert(graphics.set_quality("low") == true, "known tier")
    assert(graphics.quality() == "low", "the request is visible at once")
    graphics.set_render_scale(9)
    assert(graphics.render_scale() == 2, "clamped to 2")
    graphics.set_render_scale(0.7)
    assert(graphics.draw_world() == true, "the world is drawn by default")
    graphics.set_draw_world(false)
    assert(graphics.draw_world() == false, "a full-screen menu hides it")
    game.quit()
end
return M
)lua");
    Scene s;
    {
        auto& g = gameplay::graphics_settings(s);
        g.quality = "high";
        g.render_scale = 0.8f;
    }
    scripted(s, "Root", "scripts/gfx.luau");
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    sim.tick(s, 1.0f / 60.0f);
    for (const auto& e : host->recent_errors()) MESSAGE(e);
    CHECK(host->stats().errors == 0);
    const auto& g = gameplay::graphics_settings(s);
    CHECK(g.requested_quality == "low");
    CHECK(g.requested_render_scale == doctest::Approx(0.7f));
    CHECK(g.quit_requested);
    CHECK_FALSE(g.draw_world);
    CHECK(g.quality == "high"); // only the host changes what is in effect
}

TEST_CASE("script: xr reads the headset and controllers and vibrates them (ADR-2450)") {
    TempDir d("gamut_script_xr");
    d.write("scripts/vr.luau", R"lua(
local M = {}
function M:update(dt)
    assert(not pcall(xr.hand, "middle"), "bad hand raises")
    if not xr.active() then
        assert(xr.head() == nil and xr.hand("left") == nil, "nothing without a headset")
        self.entity.position = vector.create(-1, -1, -1)
        return
    end
    local head = xr.head()
    local right = xr.hand("right")
    -- Hold the entity in the right hand; report the rest through scale.
    self.entity.position = right.position
    self.entity.scale = vector.create(head.position.y, right.trigger, (xr.hand("left") == nil) and 1 or 0)
    assert(math.abs(right.aim_forward.x + 1) < 1e-4, "aim forward follows the aim rotation")
    assert(right.thumbstick.y == 0.5 and right.primary and not right.menu, "buttons")
    assert(math.abs(head.forward.z + 1) < 1e-4, "identity head looks along -Z")
    if right.trigger > 0.5 then xr.vibrate("right", 0.8, 0.2) end
end
return M
)lua");
    Scene s;
    const Entity e = scripted(s, "Sword", "scripts/vr.luau");
    auto host = make_host(d);
    gameplay::ManualInput in;
    gameplay::Simulation sim;
    sim.input = &in;
    script::add_script_systems(sim, *host);
    const auto errors = [&] {
        for (const auto& m : host->recent_errors()) MESSAGE(m);
        return host->stats().errors;
    };

    sim.tick(s, 1.0f / 60);
    REQUIRE(errors() == 0);
    CHECK(s.world().get<Transform>(e)->position.x == doctest::Approx(-1));

    gameplay::XrState xs;
    xs.active = true;
    xs.head = {true, {0, 1.7f, 0}, {}};
    auto& r = xs.hands[1];
    r.active = true;
    r.grip = {true, {0.3f, 1.2f, -0.4f}, {}};
    r.aim = {true, {0.3f, 1.2f, -0.45f}, math::Quat::axis_angle({0, 1, 0}, 1.5707964f)}; // turned left: -Z becomes -X
    r.trigger = 0.9f;
    r.thumbstick = {0, 0.5f};
    r.primary = true;
    in.set_xr(xs);
    sim.tick(s, 1.0f / 60);
    REQUIRE(errors() == 0);
    const auto* t = s.world().get<Transform>(e);
    CHECK(t->position.x == doctest::Approx(0.3f));
    CHECK(t->position.y == doctest::Approx(1.2f));
    CHECK(t->position.z == doctest::Approx(-0.4f));
    CHECK(t->scale.x == doctest::Approx(1.7f));
    CHECK(t->scale.y == doctest::Approx(0.9f));
    CHECK(t->scale.z == doctest::Approx(1.0f)); // no left controller
    REQUIRE(in.vibrations.size() == 1);
    CHECK(in.vibrations[0].hand == 1);
    CHECK(in.vibrations[0].amplitude == doctest::Approx(0.8f));
    CHECK(in.vibrations[0].seconds == doctest::Approx(0.2f));
}

TEST_CASE("script: input actions, gamepads and rebinding") {
    TempDir d("gamut_script_actions");
    d.write("scripts/actions.luau", R"lua(
local M = {}
function M:start()
    local names = input.actions()
    assert(#names >= 10, "default actions")
    local b = input.bindings("move_x")
    assert(b[1] == "D" and b[#b] == "-Pad.DpadLeft", table.concat(b, ","))
    assert(not pcall(input.action, "no_such_action"), "unknown action raises")
    local ok, err = input.rebind("jump", { "J", "Pad.North" })
    assert(ok, err)
    ok, err = input.rebind("bad", { "Pad.Nope" })
    assert(not ok and string.find(err, "Pad.Nope"), "bad rebind reports")
    assert(input.rebind("throttle", { "Pad.RightTrigger", "-Pad.LeftTrigger" }))
    self.jumps = 0
end
function M:update(dt)
    local v = input.vector("move_x", "move_y")
    if input.action_pressed("jump") then self.jumps += 1 end
    local pad = input.gamepad_connected() and 1 or 0
    -- Report through the transform: x/y = move vector, z = jumps; scale.x = throttle,
    -- scale.y = gamepad connected, scale.z = raw South button.
    self.entity.position = vector.create(v.x, v.y, self.jumps)
    self.entity.scale = vector.create(input.value("throttle"), pad, input.gamepad_button("A") and 1 or 0)
end
return M
)lua");
    Scene s;
    const Entity root = scripted(s, "Root", "scripts/actions.luau");
    auto host = make_host(d);
    gameplay::ManualInput in;
    gameplay::Simulation sim;
    sim.input = &in;
    script::add_script_systems(sim, *host);
    const auto step = [&] {
        sim.tick(s, 1.0f / 60.0f);
        in.end_frame();
    };
    const auto pos = [&] { return s.world().get<Transform>(root)->position; };
    const auto scl = [&] { return s.world().get<Transform>(root)->scale; };

    step();
    for (const auto& e : host->recent_errors()) MESSAGE(e);
    REQUIRE(host->stats().errors == 0);
    CHECK(scl().y == 0.0f);

    // Diagonal keys are clamped to unit length.
    in.set_key("D", true);
    in.set_key("W", true);
    step();
    CHECK(pos().x == doctest::Approx(0.7071f).epsilon(0.01));
    CHECK(pos().y == doctest::Approx(0.7071f).epsilon(0.01));
    in.set_key("D", false);
    in.set_key("W", false);

    // Left stick half-left and pushed up (SDL +Y is down).
    in.set_gamepad_axis(0, gameplay::gamepad_axis_index("LeftX"), -0.6f);
    in.set_gamepad_axis(0, gameplay::gamepad_axis_index("LeftY"), -0.2f);
    step();
    CHECK(pos().x == doctest::Approx(-0.5f));
    CHECK(pos().y == doctest::Approx(0.0f)); // within the dead zone
    CHECK(scl().y == 1.0f);

    // Rebound jump: Space no longer jumps, J and the North button do; edges count once.
    in.set_key("Space", true);
    step();
    CHECK(pos().z == 0.0f);
    in.set_key("J", true);
    step();
    step();
    CHECK(pos().z == 1.0f);
    in.set_key("J", false);
    in.set_gamepad_button(0, gameplay::gamepad_button_index("North"), true);
    step();
    CHECK(pos().z == 1.0f); // J then North with no gap is one continuous hold
    in.set_gamepad_button(0, gameplay::gamepad_button_index("North"), false);
    step();
    in.set_gamepad_button(0, gameplay::gamepad_button_index("North"), true);
    step();
    CHECK(pos().z == 2.0f);

    // Negative trigger binding and raw button query.
    in.set_gamepad_axis(0, gameplay::gamepad_axis_index("LeftTrigger"), 1.0f);
    in.set_gamepad_button(0, gameplay::gamepad_button_index("South"), true);
    step();
    CHECK(scl().x == doctest::Approx(-1.0f));
    CHECK(scl().z == 1.0f);
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: sandbox, budgets and error isolation") {
    TempDir d("gamut_script_safety");
    d.write("scripts/bad_runtime.luau", R"lua(
local M = {}
function M:update(dt)
    self.n = (self.n or 0) + 1
    if self.n == 2 then error("boom") end
end
return M
)lua");
    d.write("scripts/bad_syntax.luau", "local M = {\nfunction M:update( end\nreturn M\n");
    d.write("scripts/not_table.luau", "return 42\n");
    d.write("scripts/forever.luau", "local M = {}\nfunction M:update() while true do end end\nreturn M\n");
    d.write("scripts/good.luau", "local M = {}\nfunction M:update(dt) self.n = (self.n or 0) + 1 end\nreturn M\n");
    d.write("scripts/self_destruct.luau", "local M = {}\nfunction M:update() self.entity:destroy() end\nreturn M\n");
    Scene s;
    scripted(s, "Runtime", "scripts/bad_runtime.luau");
    scripted(s, "Syntax", "scripts/bad_syntax.luau");
    scripted(s, "NotTable", "scripts/not_table.luau");
    scripted(s, "Forever", "scripts/forever.luau");
    scripted(s, "Missing", "scripts/missing.luau");
    scripted(s, "Escape", "../outside.luau");
    scripted(s, "Boom", "scripts/self_destruct.luau");
    const Entity good = scripted(s, "Good", "scripts/good.luau");
    auto host = make_host(d, 0.05);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    for (int i = 0; i < 5; ++i) sim.tick(s, 1.0f / 60.0f);

    const auto& errs = host->recent_errors();
    auto has = [&](std::string_view needle) {
        return std::any_of(errs.begin(), errs.end(), [&](const std::string& e) { return e.find(needle) != std::string::npos; });
    };
    CHECK(has("bad_runtime.luau:5: boom"));
    CHECK(has("bad_syntax.luau"));
    CHECK(has("must return a table"));
    CHECK(has("time budget"));
    CHECK(has("missing.luau"));
    CHECK(has("outside.luau"));
    // Faulted instances do not spam: one error each, despite 5 ticks.
    CHECK(std::count_if(errs.begin(), errs.end(), [](const std::string& e) { return e.find("boom") != std::string::npos; }) == 1);
    CHECK(std::count_if(errs.begin(), errs.end(), [](const std::string& e) { return e.find("time budget") != std::string::npos; }) == 1);
    CHECK(s.find_by_name("Boom").is_null());
    CHECK(s.world().alive(good));
    auto n = host->eval("return 1 + 1");
    REQUIRE(n.ok());
    CHECK(n->as_number() == 2);

    // Sandbox: dangerous libraries are absent, shared libraries are read-only.
    auto libs = host->eval("return { os = os == nil or os.execute == nil, io = io == nil, package = package == nil, "
                           "loadstring = loadstring == nil, dbg = debug == nil or debug.sethook == nil }");
    REQUIRE(libs.ok());
    CHECK(libs->find("io")->as_bool());
    CHECK(libs->find("package")->as_bool());
    CHECK(libs->find("os")->as_bool());
    CHECK(libs->find("dbg")->as_bool());
    CHECK_FALSE(host->eval("math.pi = 3").ok());
    CHECK_FALSE(host->eval("scene.find = nil").ok());
    // Globals written by one chunk are not visible to another.
    REQUIRE(host->eval("shared_value = 7").ok());
    auto other = host->eval("return shared_value == nil");
    REQUIRE(other.ok());
    CHECK(other->as_bool());

    CHECK(script::check_syntax("local x = 1", "ok.luau").ok());
    const auto bad = script::check_syntax("local = 1", "bad.luau");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("bad.luau:1") != std::string::npos);
}

TEST_CASE("script: memory limit") {
    TempDir d("gamut_script_mem");
    script::HostOptions o;
    o.assets_root = d.path;
    o.memory_limit_bytes = 8u << 20;
    o.call_budget_seconds = 5.0;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    auto r = (*host)->eval("local t = {} for i = 1, 1e8 do t[i] = tostring(i) end");
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("memory") != std::string::npos);
    CHECK((*host)->stats().heap_bytes <= o.memory_limit_bytes);
    // The VM is still usable afterwards.
    auto ok = (*host)->eval("local t = {} for i = 1, 1000 do t[i] = i end return #t / 200");
    if (!ok.ok()) MESSAGE(ok.error().message);
    REQUIRE(ok.ok());
    CHECK(ok->as_number() == 5);
}

TEST_CASE("script: hot reload keeps instance state") {
    TempDir d("gamut_script_reload");
    d.write("scripts/counter.luau", R"lua(
local M = {}
function M:update(dt) self.count = (self.count or 0) + 1 ; self.entity.position = vector.create(self.count, 0, 0) end
return M
)lua");
    Scene s;
    const Entity e = scripted(s, "Counter", "scripts/counter.luau");
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    for (int i = 0; i < 3; ++i) sim.tick(s, 0.016f);
    CHECK(s.world().get<Transform>(e)->position.x == doctest::Approx(3));
    CHECK(host->reload_changed() == 0);

    // New version: counts by 10 and records that reload() ran; state (count) survives.
    d.write("scripts/counter.luau", R"lua(
local M = {}
function M:reload() self.reloaded = true end
function M:update(dt)
    self.count += 10
    self.entity.position = vector.create(self.count, self.reloaded and 1 or 0, 0)
end
return M
)lua", 5);
    CHECK(host->reload_changed() == 1);
    sim.tick(s, 0.016f);
    CHECK(s.world().get<Transform>(e)->position.x == doctest::Approx(13));
    CHECK(s.world().get<Transform>(e)->position.y == doctest::Approx(1));

    // A broken edit is reported and the previous version keeps running.
    d.write("scripts/counter.luau", "local M = {\n", 10);
    CHECK(host->reload_changed() == 0);
    sim.tick(s, 0.016f);
    CHECK(s.world().get<Transform>(e)->position.x == doctest::Approx(23));
    CHECK(host->stats().reloads == 1);
}

TEST_CASE("script: component serialization round trip") {
    script::register_components();
    Scene s;
    json::Value props = json::Value::object();
    props.set("speed", 3.5);
    props.set("tint", json::Value(json::Array{1, 0.5, 0}));
    const Entity e = scripted(s, "S", "scripts/x.luau", props);
    s.world().get<ScriptComponent>(e)->enabled = false;
    const json::Value doc = s.save();
    Scene t;
    REQUIRE(t.load(doc).ok());
    const Entity e2 = t.find_by_name("S");
    const auto* c = t.world().get<ScriptComponent>(e2);
    REQUIRE(c);
    CHECK(c->script == "scripts/x.luau");
    CHECK_FALSE(c->enabled);
    CHECK(c->properties["speed"].as_number() == 3.5);
    CHECK(c->properties["tint"].size() == 3);
}

TEST_CASE("script: physics queries, velocities and collision/trigger callbacks") {
    TempDir d("gamut_script_physics");
    // Callbacks record into the Name of a "Probe" entity so the test can observe them.
    d.write("scripts/ball.luau", R"lua(
local Ball = {}
local probe = nil
local function note(text)
    probe.name = probe.name .. text .. ";"
end
function Ball:start()
    probe = scene.find("Probe")
end
function Ball:update(dt)
    if self.entity.position.y < 3 and not self.kicked then
        self.kicked = true
        self.entity:add_impulse(vector.create(0, 0, 0))
        self.entity.velocity = self.entity.velocity + vector.create(0, -1, 0)
    end
end
function Ball:on_collision_enter(other, info)
    note("hit:" .. other.name .. ":" .. (info.normal.y < -0.5 and "down" or "other"))
end
function Ball:on_trigger_enter(other) note("enter:" .. other.name) end
function Ball:on_trigger_exit(other) note("exit:" .. other.name) end
return Ball
)lua");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity probe_e = s.create("Probe");
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {20, 1, 20};
    s.world().add<physics::ColliderComponent>(ground, gc);
    const Entity zone = s.create("Zone");
    s.world().get<Transform>(zone)->position = {0, 2, 0};
    physics::ColliderComponent zc;
    zc.size = {3, 0.3f, 3};
    zc.is_trigger = true;
    s.world().add<physics::ColliderComponent>(zone, zc);
    const Entity ball = scripted(s, "Ball", "scripts/ball.luau");
    s.world().get<Transform>(ball)->position = {0, 4, 0};
    physics::ColliderComponent bc;
    bc.shape = physics::ColliderComponent::Shape::Sphere;
    bc.radius = 0.5f;
    s.world().add<physics::ColliderComponent>(ball, bc);
    s.world().add<physics::RigidBodyComponent>(ball, physics::RigidBodyComponent{});
    for (int i = 0; i < 150; ++i) sim.tick(s, 1.0f / 60);
    CHECK(world.has_body(ball));
    CHECK(s.world().get<Transform>(ball)->position.y == doctest::Approx(0.5f).epsilon(0.03));
    CHECK(s.world().get<scene::Name>(probe_e)->value == "Probeenter:Zone;exit:Zone;hit:Ground:down;");
    auto q = host->eval(R"lua(
local hit = physics.raycast(vector.create(0, 10, 0), vector.create(0, -1, 0), 100)
local zone = physics.overlap_box(vector.create(0, 2, 0), vector.create(1, 0.5, 1))
local b = scene.find("Ball")
return { hit = hit.entity.name, n = #zone, available = physics.available(), g = physics.gravity().y,
         vy = b.velocity.y }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["hit"].as_string() == "Ball");
    CHECK(q.value()["n"].as_number() == 0); // triggers are excluded from queries
    CHECK(q.value()["available"].as_bool());
    CHECK(q.value()["g"].as_number() == doctest::Approx(-9.81));
    CHECK(std::abs(q.value()["vy"].as_number()) < 0.1);

    // entity:mass_properties() (ADR-1507): the ball's 1 kg sits at its centre; the ground is static.
    (void)s.create("Plain");
    auto mp = host->eval(R"lua(
local b = scene.find("Ball"):mass_properties()
local g = scene.find("Ground"):mass_properties()
return { m = b.mass, dyn = b.dynamic, cy = b.center_of_mass.y, ly = b.local_center_of_mass.y, ix = b.inertia.x,
         gdyn = g.dynamic, gm = g.mass, none = scene.find("Plain"):mass_properties() == nil }
)lua", &s);
    REQUIRE(mp.ok());
    CHECK(mp.value()["m"].as_number() == doctest::Approx(1.0));
    CHECK(mp.value()["dyn"].as_bool());
    CHECK(mp.value()["cy"].as_number() == doctest::Approx(0.5).epsilon(0.03));
    CHECK(mp.value()["ly"].as_number() == doctest::Approx(0.0).epsilon(0.001));
    CHECK(mp.value()["ix"].as_number() == doctest::Approx(0.4 * 0.25).epsilon(0.02)); // 2/5 m r^2
    CHECK_FALSE(mp.value()["gdyn"].as_bool());
    CHECK(mp.value()["gm"].as_number() == 0.0);
    CHECK(mp.value()["none"].as_bool());
}

TEST_CASE("script: physics.layer, physics.mask and physics.layer_name use the project's layer names (ADR-0505)") {
    TempDir d("gamut_script_layers");
    script::HostOptions o;
    o.assets_root = d.path;
    o.physics_layer_names[3] = "Enemies";
    o.physics_layer_names[5] = "Player Bullets";
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    auto q = host.value()->eval(R"lua(
return { e = physics.layer("Enemies"), d = physics.layer("Default"), n = physics.layer(7),
         m = physics.mask("Enemies", "Player Bullets", 0), all = physics.mask(),
         name = physics.layer_name(5), none = physics.layer_name(9) == nil, def = physics.layer_name(0) }
)lua");
    REQUIRE(q.ok());
    CHECK(q.value()["e"].as_number() == 3);
    CHECK(q.value()["d"].as_number() == 0);
    CHECK(q.value()["n"].as_number() == 7);
    CHECK(q.value()["m"].as_number() == ((1 << 3) | (1 << 5) | 1));
    CHECK(q.value()["all"].as_number() == 0xFFFF);
    CHECK(q.value()["name"].as_string() == "Player Bullets");
    CHECK(q.value()["none"].as_bool());
    CHECK(q.value()["def"].as_string() == "Default");
    auto bad = host.value()->eval("return physics.layer('Nope')");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("Enemies") != std::string::npos); // the error lists the named layers
    CHECK_FALSE(host.value()->eval("return physics.layer(16)").ok());
}

TEST_CASE("script: physics.query_mask follows the project's collision matrix (ADR-1288)") {
    TempDir d("gamut_script_query_mask");
    script::HostOptions o;
    o.assets_root = d.path;
    o.physics_layer_names[1] = "World";
    o.physics_layer_names[2] = "Ghosts";
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    physics::PhysicsSettings ps;
    ps.layer_matrix[1] &= ~(1u << 2);
    ps.layer_matrix[2] &= ~(1u << 1);
    auto pw = physics::PhysicsWorld::create(ps);
    REQUIRE(pw.ok());
    gameplay::Simulation sim;
    physics::add_physics_systems(sim, *pw.value());
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {20, 1, 20};
    gc.layer = 1;
    s.world().add<physics::ColliderComponent>(ground, gc);
    const Entity ghost = s.create("Ghost"); // a kinematic box on the Ghosts layer, off the ray
    s.world().get<Transform>(ghost)->position = {5, 3, 0};
    physics::ColliderComponent ghc;
    ghc.layer = 2;
    s.world().add<physics::ColliderComponent>(ghost, ghc);
    s.world().add<physics::RigidBodyComponent>(ghost, physics::RigidBodyComponent{.type = physics::BodyType::Kinematic});
    sim.tick(s, 1.0f / 60);
    auto q = host.value()->eval(R"lua(
local down = vector.create(0, -1, 0)
local top = vector.create(0, 10, 0)
local ghost = scene.find("Ghost")
return { ghost = physics.query_mask("Ghosts"), def = physics.query_mask(0),
         -- ADR-2691: without a mask a ray ignoring the ghost passes through what it passes through.
         as_ghost_miss = physics.raycast(top, down, 100, nil, ghost) == nil,
         as_ghost_all_hit = physics.raycast(top, down, 100, physics.mask(), ghost) ~= nil,
         as_ghost_bnot_hit = physics.raycast(top, down, 100, bit32.bnot(0), ghost) ~= nil,
         no_ignore_hit = physics.raycast(top, down, 100) ~= nil,
         masked = physics.query_mask("Default", physics.mask("World", 5)),
         ghost_hit = physics.raycast(top, down, 100, physics.query_mask("Ghosts")) == nil,
         default_hit = physics.raycast(top, down, 100, physics.query_mask(0)) ~= nil,
         -- bit32 masks with the top bit (everything but a layer) became 0x80000000 and hit nothing (ADR-1432).
         not_ghosts_hit = physics.raycast(top, down, 100, bit32.bnot(physics.mask("Ghosts"))) ~= nil,
         not_world_hit = physics.raycast(top, down, 100, bit32.bnot(physics.mask("World"))) == nil,
         all_bits = physics.query_mask(0, 0xFFFFFFFF), minus_one = physics.query_mask(0, -1),
         not_world = physics.query_mask(0, bit32.bnot(physics.mask("World"))),
         bad_mask = not pcall(physics.raycast, top, down, 100, math.huge) }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["ghost"].as_number() == (0xFFFF & ~(1 << 1)));
    CHECK(q.value()["as_ghost_miss"].as_bool());
    CHECK(q.value()["as_ghost_all_hit"].as_bool());
    CHECK(q.value()["as_ghost_bnot_hit"].as_bool());
    CHECK(q.value()["no_ignore_hit"].as_bool());
    CHECK(q.value()["def"].as_number() == 0xFFFF);
    CHECK(q.value()["masked"].as_number() == ((1 << 1) | (1 << 5)));
    CHECK(q.value()["ghost_hit"].as_bool());
    CHECK(q.value()["default_hit"].as_bool());
    CHECK(q.value()["not_ghosts_hit"].as_bool());
    CHECK(q.value()["not_world_hit"].as_bool());
    CHECK(q.value()["all_bits"].as_number() == 0xFFFF);
    CHECK(q.value()["minus_one"].as_number() == 0xFFFF);
    CHECK(q.value()["not_world"].as_number() == (0xFFFF & ~(1 << 1)));
    CHECK(q.value()["bad_mask"].as_bool());
    // A client id past 65535 wrapped onto another client, and -1 onto every client (ADR-1432).
    for (const char* to : {"70000", "-1", "1.5", "0/0"})
        CHECK_FALSE(host.value()->eval(std::string("return net.send('hello', 1, ") + to + ")", &s).ok());
    CHECK_FALSE(host.value()->eval("return physics.query_mask('Nope')", &s).ok());
}

TEST_CASE("script: character controller and joint motor") {
    TempDir d("gamut_script_character");
    d.write("scripts/walker.luau", R"lua(
local Walker = {}
function Walker:update(dt)
    self.t = (self.t or 0) + dt
    self.entity:move_character(vector.create(2, 0, 0))
    if self.t > 0.5 and self.entity.grounded and not self.jumped then
        self.jumped = self.entity:jump(4)
        self.entity.name = "Walker:jumped"
    end
    local door = scene.find("Door")
    if self.t > 0.2 and not self.motor then
        self.motor = true
        door:set_motor(true, 90)
    end
end
return Walker
)lua");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {40, 1, 40};
    s.world().add<physics::ColliderComponent>(ground, gc);
    const Entity door = s.create("Door");
    s.world().get<Transform>(door)->position = {0.5f, 1, 5};
    physics::ColliderComponent dc;
    dc.size = {1, 2, 0.1f};
    s.world().add<physics::ColliderComponent>(door, dc);
    s.world().add<physics::RigidBodyComponent>(door, physics::RigidBodyComponent{});
    physics::JointComponent j;
    j.anchor = {-0.5f, 0, 0};
    s.world().add<physics::JointComponent>(door, j);
    const Entity walker = scripted(s, "Walker", "scripts/walker.luau");
    s.world().add<physics::CharacterControllerComponent>(walker, physics::CharacterControllerComponent{});
    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(walker)->value == "Walker:jumped");
    CHECK(s.world().get<Transform>(walker)->position.x == doctest::Approx(4.0f).epsilon(0.1));
    CHECK(s.world().get<physics::JointComponent>(door)->motor);
    auto q = host->eval(R"lua(
local w = scene.find("Walker:jumped")
local cs = w:character_state()
local js = scene.find("Door"):joint_state()
return { valid = cs.valid, grounded = cs.grounded, ny = cs.ground_normal.y, ground = cs.ground and cs.ground.name or "",
         active = js.active, angle = js.angle, jvalid = js.valid }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["valid"].as_bool());
    CHECK(q.value()["grounded"].as_bool());
    CHECK(q.value()["ground"].as_string() == "Ground");
    CHECK(q.value()["ny"].as_number() == doctest::Approx(1.0).epsilon(0.01));
    CHECK(q.value()["jvalid"].as_bool());
    CHECK(q.value()["active"].as_bool());
    CHECK(std::abs(q.value()["angle"].as_number()) > 60.0); // ~90 deg/s for ~1.7 s, wraps at 180
}

TEST_CASE("script: vehicle input and state (ADR-0166)") {
    TempDir d("gamut_script_vehicle");
    d.write("scripts/driver.luau", R"lua(
local Driver = {}
function Driver:update(dt)
    self.entity:set_vehicle_input(1, 0.5)
end
return Driver
)lua");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {200, 1, 200};
    s.world().add<physics::ColliderComponent>(ground, gc);
    const Entity car = scripted(s, "Car", "scripts/driver.luau");
    s.world().get<Transform>(car)->position = {0, 1.2f, 0};
    physics::ColliderComponent cc;
    cc.size = {1.8f, 0.6f, 4};
    s.world().add<physics::ColliderComponent>(car, cc);
    physics::RigidBodyComponent rb;
    rb.mass = 1500;
    s.world().add<physics::RigidBodyComponent>(car, rb);
    s.world().add<physics::VehicleComponent>(car);
    const math::Vec3 at[4] = {{0.9f, -0.3f, 1.4f}, {-0.9f, -0.3f, 1.4f}, {0.9f, -0.3f, -1.4f}, {-0.9f, -0.3f, -1.4f}};
    for (int i = 0; i < 4; ++i) {
        const Entity w = s.create("Wheel", car);
        s.world().get<Transform>(w)->position = at[i];
        physics::VehicleWheelComponent wc;
        wc.steer_degrees = i < 2 ? 30.0f : 0.0f;
        s.world().add<physics::VehicleWheelComponent>(w, wc);
    }
    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60);
    CHECK(world.vehicle_input(car).forward == 1.0f);
    CHECK(world.vehicle_input(car).steer == 0.5f);
    auto q = host->eval(R"lua(
local v = scene.find("Car"):vehicle_state()
local bad = scene.find("Ground"):vehicle_state()
return { valid = v.valid, speed = v.speed, gear = v.gear, contacts = v.wheels_in_contact, wheels = #v.wheels,
         steer = v.wheels[1].steer, bad = bad.valid, err = bad.error or "" }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["valid"].as_bool());
    CHECK(q.value()["speed"].as_number() > 1.0);
    CHECK(q.value()["gear"].as_number() >= 1);
    CHECK(q.value()["wheels"].as_number() == 4);
    CHECK(q.value()["contacts"].as_number() >= 3);
    CHECK(q.value()["steer"].as_number() != doctest::Approx(0.0));
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK(!q.value()["err"].as_string().empty());
}

TEST_CASE("script: ragdoll mode, state and bone lookup") {
    TempDir d("gamut_script_ragdoll");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity root = s.create("Dummy");
    const Entity hips = s.create("Hips", root);
    s.world().get<Transform>(hips)->position = {0, 1, 0};
    const Entity spine = s.create("Spine", hips);
    s.world().get<Transform>(spine)->position = {0, 0.2f, 0};
    const Entity chest = s.create("Chest", spine);
    s.world().get<Transform>(chest)->position = {0, 0.25f, 0};
    const Entity head = s.create("Head", chest);
    s.world().get<Transform>(head)->position = {0, 0.3f, 0};
    REQUIRE(physics::make_humanoid_ragdoll(s, root) == 4);
    for (int i = 0; i < 2; ++i) sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local d = scene.find("Dummy")
local before = d:ragdoll_state()
d:set_ragdoll("passive", 0.5)
return { before_valid = before.valid, before_mode = before.mode,
         bad = pcall(function() d:set_ragdoll("floppy") end) }
)lua", &s);
    REQUIRE(q.ok());
    CHECK_FALSE(q.value()["before_valid"].as_bool()); // mode Off builds no bodies
    CHECK(q.value()["before_mode"].as_string() == "off");
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK(s.world().get<physics::RagdollComponent>(root)->mode == physics::RagdollComponent::Mode::Passive);
    CHECK(s.world().get<physics::RagdollComponent>(root)->blend == doctest::Approx(0.5f));
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 60);
    auto st = host->eval(R"lua(
local rs = scene.find("Dummy"):ragdoll_state()
local owner = scene.find("Chest"):ragdoll_root()
return { valid = rs.valid, mode = rs.mode, bodies = rs.bodies, vy = rs.velocity.y, cy = rs.center_of_mass.y,
         root = owner and owner.name or "", none = scene.find("Dummy"):ragdoll_root() == nil }
)lua", &s);
    REQUIRE(st.ok());
    CHECK(st.value()["valid"].as_bool());
    CHECK(st.value()["mode"].as_string() == "passive");
    CHECK(st.value()["bodies"].as_number() == doctest::Approx(4));
    CHECK(st.value()["vy"].as_number() < -1.0); // falling freely
    CHECK(st.value()["cy"].as_number() < 1.2);
    CHECK(st.value()["root"].as_string() == "Dummy");
    CHECK(st.value()["none"].as_bool()); // the owner itself is not a bone

    // No ground: the dummy falls freely; get-up places the root under the hips anyway.
    auto gu = host->eval(R"lua(
local d = scene.find("Dummy")
local g, why = d:ragdoll_get_up(0.25)
local rs = d:ragdoll_state()
local off, reason = scene.find("Chest"):ragdoll_get_up()
return { started = g ~= nil, face_up = g and g.face_up or false, gy = g and g.position.y or 0,
         rpy = d.position.y, getting_up = rs.getting_up, progress = rs.get_up_progress,
         mode = rs.mode, off = off == nil, reason = reason or "",
         bad = pcall(function() d:ragdoll_get_up(-1) end) }
)lua", &s);
    REQUIRE(gu.ok());
    CHECK(gu.value()["started"].as_bool());
    CHECK(gu.value()["rpy"].as_number() == doctest::Approx(gu.value()["gy"].as_number()).epsilon(0.001));
    CHECK(gu.value()["getting_up"].as_bool());
    CHECK(gu.value()["progress"].as_number() == doctest::Approx(0.0));
    CHECK(gu.value()["mode"].as_string() == "kinematic");
    CHECK(gu.value()["off"].as_bool());
    CHECK_FALSE(gu.value()["reason"].as_string().empty());
    CHECK_FALSE(gu.value()["bad"].as_bool());
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60);
    auto done = host->eval(R"lua(return { getting_up = scene.find("Dummy"):ragdoll_state().getting_up })lua", &s);
    REQUIRE(done.ok());
    CHECK_FALSE(done.value()["getting_up"].as_bool());
}

TEST_CASE("script: damaging a destructible breaks it into fragments") {
    TempDir d("gamut_script_destruction");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity crate = s.create("Crate");
    s.world().add<physics::ColliderComponent>(crate, physics::ColliderComponent{});
    physics::RigidBodyComponent rb;
    rb.type = physics::BodyType::Static;
    s.world().add<physics::RigidBodyComponent>(crate, rb);
    physics::DestructibleComponent dc;
    dc.pieces = 6;
    dc.strength = 5.0f;
    s.world().add<physics::DestructibleComponent>(crate, dc);
    for (int i = 0; i < 2; ++i) sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local c = scene.find("Crate")
local before = c:destructible_state()
c:damage(vector.create(0, 0.5, 0), 1)   -- too weak
c:damage(vector.create(0, 0.5, 0), 50)
return { before = before.broken }
)lua", &s);
    REQUIRE(q.ok());
    CHECK_FALSE(q.value()["before"].as_bool());
    for (int i = 0; i < 2; ++i) sim.tick(s, 1.0f / 60);
    auto st = host->eval(R"lua(
local st = scene.find("Crate"):destructible_state()
return { broken = st.broken, fragments = st.fragments, loose = st.loose }
)lua", &s);
    REQUIRE(st.ok());
    CHECK(st.value()["broken"].as_bool());
    CHECK(st.value()["fragments"].as_number() == doctest::Approx(6));
    CHECK(st.value()["loose"].as_number() >= 1);
}

TEST_CASE("script: cloth state, wind and impulses") {
    TempDir d("gamut_script_cloth");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity banner = s.create("Banner");
    s.world().get<scene::Transform>(banner)->position = {0, 3, 0};
    s.world().add<scene::MeshRendererComponent>(banner);
    physics::ClothComponent cc;
    cc.segments_x = cc.segments_y = 6;
    s.world().add<physics::ClothComponent>(banner, cc);
    const Entity plain = s.create("Plain");
    (void)plain;
    for (int i = 0; i < 3; ++i) sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local b = scene.find("Banner")
local st = b:cloth_state()
b:set_wind(vector.create(4, 0, 2))
b:cloth_impulse(b.position, vector.create(0, 0, 3), 2)
return { simulated = st.simulated, particles = st.particles, pinned = st.pinned,
         none = scene.find("Plain"):cloth_state() == nil,
         bad = pcall(function() b:cloth_impulse(b.position, vector.create(0, 0, 1), 0) end) }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["simulated"].as_bool());
    CHECK(q.value()["particles"].as_number() == doctest::Approx(49));
    CHECK(q.value()["pinned"].as_number() == doctest::Approx(7));
    CHECK(q.value()["none"].as_bool());
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK(s.world().get<physics::ClothComponent>(banner)->wind == math::Vec3{4, 0, 2});
}

TEST_CASE("script: 2D character, one-way drop-through and 2D joint motor") {
    TempDir d("gamut_script_character2d");
    d.write("scripts/runner.luau", R"lua(
local Runner = {}
function Runner:update(dt)
    self.t = (self.t or 0) + dt
    if self.t > 0.5 and not self.dropped and self.entity.grounded then
        self.dropped = self.entity:drop_through()
        self.entity.name = "Runner:dropped"
    end
    if self.t > 0.2 and not self.motor then
        self.motor = true
        scene.find("Wheel"):set_motor(true, 180)
    end
end
return Runner
)lua");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const auto box = [&](const char* name, math::Vec2 p, math::Vec2 size, bool one_way) {
        const Entity e = s.create(name);
        s.world().get<Transform>(e)->position = {p.x, p.y, 0};
        physics::Collider2DComponent c;
        c.size = size;
        c.one_way = one_way;
        s.world().add<physics::Collider2DComponent>(e, c);
        return e;
    };
    box("Floor", {0, -0.5f}, {40, 1}, false);
    box("Ledge", {0, 2}, {4, 0.2f}, true);
    const Entity wheel = box("Wheel", {10, 3}, {1, 1}, false);
    s.world().add<physics::RigidBody2DComponent>(wheel, physics::RigidBody2DComponent{});
    s.world().add<physics::Joint2DComponent>(wheel, physics::Joint2DComponent{});
    const Entity runner = scripted(s, "Runner", "scripts/runner.luau");
    s.world().get<Transform>(runner)->position = {0, 2.7f, 0};
    s.world().add<physics::CharacterController2DComponent>(runner, physics::CharacterController2DComponent{});
    for (int i = 0; i < 150; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(runner)->value == "Runner:dropped");
    CHECK(s.world().get<Transform>(runner)->position.y == doctest::Approx(0.5f).epsilon(0.05)); // on the floor
    CHECK(s.world().get<physics::Joint2DComponent>(wheel)->motor);
    auto q = host->eval(R"lua(
local r = scene.find("Runner:dropped")
local cs = r:character_state()
local js = scene.find("Wheel"):joint_state()
return { grounded = cs.grounded, ground = cs.ground and cs.ground.name or "", active = js.active,
         spin = scene.find("Wheel").angular_velocity.z, floor = scene.find("Floor"):drop_through() }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["grounded"].as_bool());
    CHECK(q.value()["ground"].as_string() == "Floor");
    CHECK(q.value()["active"].as_bool());
    CHECK(q.value()["spin"].as_number() == doctest::Approx(3.14159).epsilon(0.02));
    CHECK_FALSE(q.value()["floor"].as_bool());
}

TEST_CASE("script: hand pose API") {
    TempDir d("gamut_script_hands");
    auto host = make_host(d);
    Scene s;
    const Entity root = s.create("Hero");
    const Entity model = s.create("Model", root);
    s.world().add<animation::AnimatorComponent>(model);
    (void)s.create("Prop");
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local ok1 = h:set_hand_pose("right", "point")
local ok2 = h:set_hand_pose("left", "grip", 0.5)
local bad = h:set_hand_pose("both", "jazz_hands")
local none = scene.find("Prop"):set_hand_pose("both", "fist")
local curl = h:set_hand_curl({ index = 0.2, pinky = 1 }, "left")
local hp = h:hand_pose()
return { ok1 = ok1, ok2 = ok2, bad = bad, none = none, curl = curl, left = hp.left, right = hp.right,
         lw = hp.left_weight, nohp = scene.find("Prop"):hand_pose() == nil }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["ok1"].as_bool());
    CHECK(q.value()["ok2"].as_bool());
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK_FALSE(q.value()["none"].as_bool()); // no Animator on or below Prop
    CHECK(q.value()["curl"].as_bool());
    CHECK(q.value()["left"].as_string() == "custom");
    CHECK(q.value()["right"].as_string() == "point");
    CHECK(q.value()["lw"].as_number() == doctest::Approx(0.5));
    CHECK(q.value()["nohp"].as_bool());
    const auto* hp = s.world().get<animation::HandPoseComponent>(model); // on the Animator, not the root
    REQUIRE(hp);
    CHECK(hp->index == doctest::Approx(0.2f));
    CHECK(hp->pinky == doctest::Approx(1.0f));
    CHECK_FALSE(s.world().has<animation::HandPoseComponent>(root));
}

TEST_CASE("script: body shape API (entity:set_body, entity:body)") {
    TempDir d("gamut_script_body");
    auto host = make_host(d);
    Scene s;
    const Entity root = s.create("Hero");
    const Entity model = s.create("Model", root);
    s.world().add<animation::AnimatorComponent>(model);
    (void)s.create("Prop");
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local before = h:body()
local ok1 = h:set_body("heroic")
local ok2 = h:set_body({ height = 1.1, muscle = 2, legs = -4 })
local bad = h:set_body("blob")
local none = scene.find("Prop"):set_body("giant")
local from = h:set_body({ preset = "child", head = 1.2, jaw = 1.15, eyes = 1.05 })
local b = h:body()
return { before = before.height, ok1 = ok1, ok2 = ok2, bad = bad, none = none, from = from, head = b.head,
         height = b.height, muscle = b.muscle, jaw = b.jaw, eyes = b.eyes, nobody = scene.find("Prop"):body() == nil }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["before"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["ok1"].as_bool());
    CHECK(q.value()["ok2"].as_bool());
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK_FALSE(q.value()["none"].as_bool());
    CHECK(q.value()["from"].as_bool());
    CHECK(q.value()["head"].as_number() == doctest::Approx(1.2));
    CHECK(q.value()["height"].as_number() == doctest::Approx(0.62)); // the child preset
    CHECK(q.value()["muscle"].as_number() == doctest::Approx(0.3));
    CHECK(q.value()["jaw"].as_number() == doctest::Approx(1.15)); // face fields (ADR-0410)
    CHECK(q.value()["eyes"].as_number() == doctest::Approx(1.05));
    CHECK(q.value()["nobody"].as_bool());
    const auto* b = s.world().get<animation::BodyShapeComponent>(model); // on the Animator
    REQUIRE(b);
    CHECK(b->head == doctest::Approx(1.2f));
    CHECK_FALSE(s.world().has<animation::BodyShapeComponent>(root));
}

TEST_CASE("script: eyes API (entity:set_gaze, entity:blink, entity:gaze)") {
    TempDir d("gamut_script_eyes");
    auto host = make_host(d);
    Scene s;
    const Entity root = s.create("Hero");
    const Entity model = s.create("Model", root);
    s.world().add<animation::AnimatorComponent>(model);
    const Entity lamp = s.create("Lamp");
    (void)s.create("Prop");
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local before = h:gaze()
local ok = h:set_gaze(scene.find("Lamp"))
local b = h:blink()
local none = scene.find("Prop"):blink()
local back = h:set_gaze(nil)
return { before = before == nil, ok = ok, b = b, none = none, back = back }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["before"].as_bool());
    CHECK(q.value()["ok"].as_bool());
    CHECK(q.value()["b"].as_bool());
    CHECK_FALSE(q.value()["none"].as_bool());
    CHECK(q.value()["back"].as_bool());
    const auto* e = s.world().get<animation::EyesComponent>(model); // added on the Animator
    REQUIRE(e);
    CHECK(e->target.is_nil());
    CHECK_FALSE(s.world().has<animation::EyesComponent>(root));
    auto q2 = host->eval(R"lua(return scene.find("Hero"):set_gaze(scene.find("Lamp")))lua", &s);
    REQUIRE(q2.ok());
    CHECK(s.world().get<animation::EyesComponent>(model)->target == s.uuid(lamp));
}

TEST_CASE("script: expression API (entity:set_emotion, entity:emotion, entity:react)") {
    TempDir d("gamut_script_expression");
    auto host = make_host(d);
    Scene s;
    const Entity root = s.create("Hero");
    const Entity model = s.create("Model", root);
    s.world().add<animation::AnimatorComponent>(model);
    (void)s.create("Prop");
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local before = h:emotion()
local ok = h:set_emotion("happy 0.6, surprised 0.3", 0.8)
local now = h:emotion()
local r = h:react("nod")
local bad = h:react("cartwheel")
local none = scene.find("Prop"):emotion()
return { before = before == nil, ok = ok, emotion = now.emotion, dominant = now.dominant, r = r, bad = bad, none = none == nil }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["before"].as_bool());
    CHECK(q.value()["ok"].as_bool());
    CHECK(q.value()["emotion"].as_string() == "happy 0.6, surprised 0.3");
    CHECK(q.value()["dominant"].as_string() == "happy");
    CHECK(q.value()["r"].as_bool());
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK(q.value()["none"].as_bool());
    const auto* x = s.world().get<animation::ExpressionComponent>(model); // added on the Animator
    REQUIRE(x);
    CHECK(x->intensity == doctest::Approx(0.8f));
    CHECK_FALSE(s.world().has<animation::ExpressionComponent>(root));
    auto q2 = host->eval(R"lua(return scene.find("Hero"):set_emotion("banana"))lua", &s);
    CHECK_FALSE(q2.ok()); // typos surface
}

TEST_CASE("script: face performance API (entity:set_face_weights, entity:face_performance; ADR-1193)") {
    TempDir d("gamut_script_face_performance");
    auto host = make_host(d);
    Scene s;
    const Entity root = s.create("Hero");
    const Entity model = s.create("Model", root);
    s.world().add<animation::AnimatorComponent>(model);
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local before = h:face_performance()
local ok = h:set_face_weights({ eyeBlinkLeft = 1, jawOpen = 0.4, [1] = 5 })
local now = h:face_performance()
return { before = before == nil, ok = ok, frames = now.frames, active = now.active }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["before"].as_bool());
    CHECK(q.value()["ok"].as_bool());
    CHECK(q.value()["frames"].as_number() == 1);
    CHECK(q.value()["active"].as_bool());
    CHECK(s.world().has<animation::FacePerformanceComponent>(model)); // on the Animator
    CHECK_FALSE(s.world().has<animation::FacePerformanceComponent>(root));
    CHECK_FALSE(host->eval(R"lua(return scene.find("Hero"):set_face_weights(3))lua", &s).ok());
}

TEST_CASE("script: animation playback API") {
    TempDir d("gamut_script_animation");
    d.write("scripts/dancer.luau", R"lua(
local Dancer = {}
function Dancer:start()
    local clips = self.entity:animation_clips()
    self.entity.name = "Dancer:" .. #clips .. ":" .. clips[1] .. ":" .. clips[2]
end
function Dancer:update(dt)
    self.t = (self.t or 0) + dt
    if self.t > 0.25 and not self.switched then
        self.switched = self.entity:play_animation("Spin", 0)
        self.bad = self.entity:play_animation("Missing")
    end
end
return Dancer
)lua");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {.translation = {0, 1, 0}}});
    animation::Clip slide{.name = "Slide", .duration = 1.0f};
    slide.channels.push_back({.node = 0, .path = animation::Path::Translation, .interpolation = animation::Interpolation::Linear,
                              .times = {0, 1}, .values = {0, 1, 0, 2, 1, 0}});
    animation::Clip spin{.name = "Spin", .duration = 1.0f};
    const math::Quat q1 = math::Quat::axis_angle({0, 1, 0}, 1.0f);
    spin.channels.push_back({.node = 0, .path = animation::Path::Rotation, .interpolation = animation::Interpolation::Linear,
                             .times = {0, 1}, .values = {0, 0, 0, 1, q1.x, q1.y, q1.z, q1.w}});
    set->clips = {slide, spin};
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);

    gameplay::Simulation sim;
    animation::add_animation_systems(sim, anim);
    script::add_script_systems(sim, *host);
    Scene s;
    const Entity dancer = scripted(s, "Dancer", "scripts/dancer.luau");
    const Entity hips = s.create("Hips", dancer);
    auto& a = s.world().add<animation::AnimatorComponent>(dancer);
    a.model = model;
    a.clip = "Slide";
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(dancer)->value == "Dancer:2:Slide:Spin");
    CHECK(s.world().get<animation::AnimatorComponent>(dancer)->clip == "Spin");
    auto q = host->eval(R"lua(
local d = scene.find("Dancer:2:Slide:Spin")
local st = d:animation()
return { valid = st.valid, clip = st.clip, playing = st.playing, looping = st.looping, duration = st.duration,
         time = st.time, none = scene.find("Hips"):play_animation("Spin") }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["valid"].as_bool());
    CHECK(q.value()["clip"].as_string() == "Spin");
    CHECK(q.value()["playing"].as_bool());
    CHECK(q.value()["looping"].as_bool());
    CHECK(q.value()["duration"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["time"].as_number() > 0.0);
    CHECK_FALSE(q.value()["none"].as_bool()); // no Animator on Hips
    // Spin was switched in with no fade: Hips rotates about Y and has left the slide.
    const auto* t = s.world().get<Transform>(hips);
    CHECK(std::abs(t->rotation.y) > 0.01f);
}

TEST_CASE("script: animation controller API") {
    TempDir d("gamut_script_anim_controller");
    d.write("scripts/hero.luau", R"lua(
local Hero = {}
function Hero:update(dt)
    self.frames = (self.frames or 0) + 1
    if self.frames == 2 then
        self.ok_speed = self.entity:set_anim_param("speed", 4)
        self.ok_bool = self.entity:set_anim_param("grounded", false)
        self.bad = self.entity:set_anim_param("nope", 1)
    elseif self.frames == 4 then
        self.ok_trigger = self.entity:anim_trigger("jump")
        self.bad_trigger = self.entity:anim_trigger("speed") -- not a trigger
        scene.find("Hips").name = "Result:" .. tostring(self.ok_speed) .. tostring(self.ok_bool) .. tostring(self.bad) ..
                                  tostring(self.ok_trigger) .. tostring(self.bad_trigger)
    end
end
return Hero
)lua");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {}});
    for (const char* n : {"Idle", "Run", "Jump"}) {
        animation::Clip c{.name = n, .duration = 1.0f};
        c.channels.push_back({.node = 0, .path = animation::Path::Translation, .interpolation = animation::Interpolation::Linear,
                              .times = {0, 1}, .values = {0, 0, 0, 0, 0, 0}});
        set->clips.push_back(std::move(c));
    }
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    auto ctrl = animation::Controller::parse(R"({
      "version": 1,
      "parameters": [ { "name": "speed", "type": "float" }, { "name": "grounded", "type": "bool", "default": true },
                      { "name": "jump", "type": "trigger" } ],
      "default_state": "Move",
      "states": [ { "name": "Move", "blend1d": { "parameter": "speed",
                      "points": [ { "clip": "Idle", "at": 0 }, { "clip": "Run", "at": 4 } ] } },
                  { "name": "Jump", "clip": "Jump", "loop": false } ],
      "transitions": [ { "from": "Move", "to": "Jump", "duration": 0, "conditions": [ { "parameter": "jump" } ] } ]
    })");
    REQUIRE(ctrl.ok());
    anim.add_controller("anim/hero.vanim", ctrl.value());

    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    animation::add_animation_systems(sim, anim);
    Scene s;
    const Entity hero = scripted(s, "Hero", "scripts/hero.luau");
    const Entity hips = s.create("Hips", hero);
    auto& a = s.world().add<animation::AnimatorComponent>(hero);
    a.model = model;
    a.controller = "anim/hero.vanim";
    for (int i = 0; i < 3; ++i) sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local c = h:anim_controller()
local st = h:animation()
return { state = h:anim_state(), speed = h:anim_param("speed"), grounded = h:anim_param("grounded"),
         missing = h:anim_param("nope") == nil, valid = c.valid, path = c.controller, nstates = #c.states,
         speed_type = c.types.speed, w_run = c.weights[2] and c.weights[2].weight or -1, run_clip = c.weights[2] and c.weights[2].clip or "",
         controlled = st.controlled, st_state = st.state, none = scene.find("Hips"):anim_state() == nil,
         none_set = scene.find("Hips"):set_anim_param("speed", 1) }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["state"].as_string() == "Move");
    CHECK(q.value()["speed"].as_number() == doctest::Approx(4.0));
    CHECK_FALSE(q.value()["grounded"].as_bool());
    CHECK(q.value()["missing"].as_bool());
    CHECK(q.value()["valid"].as_bool());
    CHECK(q.value()["path"].as_string() == "anim/hero.vanim");
    CHECK(q.value()["nstates"].as_number() == doctest::Approx(2));
    CHECK(q.value()["speed_type"].as_string() == "float");
    CHECK(q.value()["run_clip"].as_string() == "Run");
    CHECK(q.value()["w_run"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["controlled"].as_bool());
    CHECK(q.value()["st_state"].as_string() == "Move");
    CHECK(q.value()["none"].as_bool());
    CHECK_FALSE(q.value()["none_set"].as_bool());
    for (int i = 0; i < 3; ++i) sim.tick(s, 1.0f / 60);
    auto r = host->eval(R"lua(
local h = scene.find("Hero")
return { state = h:anim_state(), jump = h:anim_param("jump") }
)lua", &s);
    REQUIRE(r.ok());
    CHECK(r.value()["state"].as_string() == "Jump");
    CHECK_FALSE(r.value()["jump"].as_bool()); // consumed by the transition
    CHECK(s.world().get<scene::Name>(hips)->value == "Result:truetruefalsetruefalse");
}

TEST_CASE("script: entity:anim_events reads the markers of the latest animation update") {
    TempDir d("gamut_script_anim_events");
    d.write("scripts/steps.luau", R"lua(
local Steps = {}
function Steps:update(dt)
    for _, ev in ipairs(self.entity:anim_events()) do
        self.log = (self.log or "") .. ev.name .. "/" .. ev.clip .. "/" .. ev.state .. "/" .. ev.layer .. "/" ..
                   string.format("%.2f", ev.weight) .. ";"
    end
    self.hips = self.hips or scene.find("Hips")
    self.hips.name = self.log or ""
end
return Steps
)lua");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {}});
    animation::Clip walk{.name = "Walk", .duration = 1.0f};
    walk.channels.push_back({.node = 0, .path = animation::Path::Translation, .interpolation = animation::Interpolation::Linear,
                             .times = {0, 1}, .values = {0, 0, 0, 1, 0, 0}});
    walk.markers = {{"foot_l", 0.25f}};
    set->clips.push_back(std::move(walk));
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    auto ctrl = animation::Controller::parse(R"({ "version": 1, "states": [ { "name": "Move", "clip": "Walk" } ],
        "markers": [ { "clip": "Walk", "name": "foot_r", "at": 0.75 } ] })");
    REQUIRE(ctrl.ok());
    anim.add_controller("anim/steps.vanim", ctrl.value());
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    animation::add_animation_systems(sim, anim);
    Scene s;
    const Entity hero = scripted(s, "Hero", "scripts/steps.luau");
    const Entity hips = s.create("Hips", hero);
    auto& a = s.world().add<animation::AnimatorComponent>(hero);
    a.model = model;
    a.controller = "anim/steps.vanim";
    s.create("Prop");
    for (int i = 0; i < 70; ++i) sim.tick(s, 1.0f / 60); // 70 frames: passes 0.25 s and 0.75 s once each
    CHECK(s.world().get<scene::Name>(hips)->value == "foot_l/Walk/Move//1.00;foot_r/Walk/Move//1.00;");
    auto q = host->eval(R"lua(return { n = #scene.find("Prop"):anim_events() })lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q.value()["n"].as_number() == doctest::Approx(0)); // no Animator
}

TEST_CASE("script: sprite animation API") {
    TempDir d("gamut_script_sprites");
    d.write("scripts/hero.luau", R"lua(
local Hero = {}
function Hero:start()
    local clips = self.entity:sprite_clips()
    self.entity.name = "Hero:" .. #clips .. ":" .. clips[1]
    self.bad = self.entity:play_sprite("fly")
end
function Hero:update(dt)
    self.t = (self.t or 0) + dt
    if self.t > 0.2 and not self.jumped then self.jumped = self.entity:play_sprite("jump") end
end
return Hero
)lua");
    auto host = make_host(d);
    auto sheet = std::make_shared<animation::SpriteSheet>();
    sheet->texture = Uuid::generate();
    sheet->columns = 4;
    sheet->rows = 1;
    sheet->clips.push_back({.name = "walk", .frames = {0, 1}, .fps = 8, .loop = true});
    sheet->clips.push_back({.name = "jump", .frames = {2, 3}, .fps = 4, .loop = false});
    const Uuid sheet_id = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_sheet(sheet_id, sheet);
    gameplay::Simulation sim;
    animation::add_animation_systems(sim, anim); // binds the system before scripts start
    script::add_script_systems(sim, *host);
    Scene s;
    const Entity hero = scripted(s, "Hero", "scripts/hero.luau");
    s.world().add<scene::SpriteComponent>(hero);
    auto& a = s.world().add<animation::SpriteAnimatorComponent>(hero);
    a.sheet = sheet_id;
    a.clip = "walk";
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(hero)->value == "Hero:2:walk");
    CHECK(s.world().get<animation::SpriteAnimatorComponent>(hero)->clip == "jump");
    auto q = host->eval(R"lua(
local h = scene.find("Hero:2:walk")
local st = h:sprite_animation()
return { valid = st.valid, clip = st.clip, frame = st.frame, looping = st.looping, finished = st.finished,
         duration = st.duration, other = scene.spawn("Plain"):sprite_animation().valid }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["valid"].as_bool());
    CHECK(q.value()["clip"].as_string() == "jump");
    CHECK(q.value()["frame"].as_number() >= 2);
    CHECK_FALSE(q.value()["looping"].as_bool());
    CHECK(q.value()["duration"].as_number() == doctest::Approx(0.5));
    CHECK_FALSE(q.value()["other"].as_bool());
    // The jump frames sit in the right half of the sheet.
    CHECK(s.world().get<scene::SpriteComponent>(hero)->uv.x >= 0.5f);
}

TEST_CASE("script: particle emitter API") {
    TempDir d("gamut_script_particles");
    d.write("scripts/fx.luau", R"lua(
local Fx = {}
function Fx:update(dt)
    self.frames = (self.frames or 0) + 1
    if self.frames == 1 then
        self.ok = self.entity:emit_particles(7)
        self.stopped = self.entity:set_emitting(false)
        self.plain = scene.find("Plain"):emit_particles(3)
    elseif self.frames == 3 then
        local st = self.entity:particles()
        self.entity.name = string.format("Fx|%s|%s|%s|%d|%s|%s", tostring(self.ok), tostring(self.stopped),
            tostring(self.plain), st.alive, tostring(st.emitting), tostring(st.valid))
    end
end
return Fx
)lua");
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    particles::ParticleSystem ps;
    particles::add_particle_systems(sim, ps);
    Scene s;
    s.create("Plain");
    const Entity fx = scripted(s, "Fx", "scripts/fx.luau");
    auto& c = s.world().add<particles::ParticleEmitterComponent>(fx);
    c.rate = 0; // only the scripted burst
    c.lifetime_min = c.lifetime_max = 10;
    for (int i = 0; i < 3; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(fx)->value == "Fx|true|true|false|7|false|true");
    CHECK(particles::status(s, fx).alive == 7);
    auto q = host->eval(R"lua(
local fx = scene.find("Fx|true|true|false|7|false|true")
local reset = fx:reset_particles()
local none = scene.find("Plain"):particles()
return { reset = reset, none = none.valid, alive = fx:particles().alive }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["reset"].as_bool());
    CHECK_FALSE(q.value()["none"].as_bool());
    CHECK(q.value()["alive"].as_number() == doctest::Approx(0.0));
}

TEST_CASE("script: scene.effect builds ready-made particle effects (ADR-0348)") {
    TempDir d("gamut_script_effects");
    auto host = make_host(d);
    Scene s;
    auto q = host->eval(R"lua(
local boom = scene.effect("explosion", { position = vector.create(1, 2, 3) })
local fire = scene.effect("fire")
local kept = scene.effect("confetti", { lifetime = 0 })
local bad = scene.effect("no_such_effect")
return { boom = boom ~= nil, name = boom.name, x = boom.position.x, fire = fire.name, bad = bad == nil, kept = kept.name }
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q.value()["boom"].as_bool());
    CHECK(q.value()["name"].as_string() == "Explosion");
    CHECK(q.value()["x"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["fire"].as_string() == "Fire");
    CHECK(q.value()["bad"].as_bool());
    // One-shots clean themselves up; loops and lifetime = 0 stay.
    const auto* life = s.world().get<script::LifetimeComponent>(s.find_by_name("Explosion"));
    REQUIRE(life);
    CHECK(life->seconds > 1.0f);
    CHECK(s.world().get<script::LifetimeComponent>(s.find_by_name("Fire")) == nullptr);
    CHECK(s.world().get<script::LifetimeComponent>(s.find_by_name("Confetti")) == nullptr);
}

TEST_CASE("script: audio one-shots, entity sources and bus control") {
    TempDir d("gamut_script_audio");
    std::vector<float> tone(4800);
    for (std::size_t i = 0; i < tone.size(); ++i) tone[i] = 0.5f * std::sin(static_cast<float>(i) * 0.0576f);
    REQUIRE(audio::write_wav(d.path / "tone.wav", tone.data(), tone.size(), 1, 48000).ok());
    d.write("scripts/speaker.luau", R"lua(
local Speaker = {}
function Speaker:update(dt)
    if not self.started then
        self.started = true
        self.ok_entity = self.entity:play_audio()
        self.ok_shot = audio.play("tone.wav", { volume = 0.5, bus = "Ui", position = vector.create(1, 0, 0), priority = 200, max_instances = 2 })
        self.ok_missing = audio.play("missing.wav")
        audio.set_volume("Music", 0.25)
        audio.set_muted("Voice", true)
    end
    self.entity.name = string.format("%s|%s|%s|%s|%.2f|%s", tostring(self.ok_entity), tostring(self.ok_shot),
        tostring(self.ok_missing), tostring(self.entity:audio_playing()), audio.volume("Music"), tostring(audio.muted("Voice")))
end
return Speaker
)lua");
    auto host = make_host(d);
    // Without an engine the API is inert.
    {
        Scene empty;
        auto r = host->eval("return { audio.available(), audio.play('tone.wav'), audio.volume() }", &empty);
        REQUIRE(r.ok());
        CHECK(json::stringify(*r, false) == "[false,false,0]");
    }
    audio::register_components();
    audio::EngineOptions o;
    o.assets_root = d.path;
    o.null_device = true;
    auto a = audio::AudioEngine::create(o);
    REQUIRE(a.ok());
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    audio::add_audio_systems(sim, **a);
    Scene s;
    const Entity e = scripted(s, "Speaker", "scripts/speaker.luau");
    auto& src = s.world().add<audio::AudioSourceComponent>(e);
    src.clip = "tone.wav";
    src.play_on_start = false;
    src.spatial = false;
    sim.tick(s, 1.0f / 60);
    sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(e)->value == "true|true|false|true|0.25|true");
    CHECK((*a)->stats().one_shots == 1);
    CHECK((*a)->bus_volume(audio::Bus::Music) == doctest::Approx(0.25f));
    // Bus effects.
    auto fx = host->eval(R"lua(
audio.set_lowpass("Sfx", 800)
audio.set_reverb_send("Ambient", 0.4)
audio.set_reverb_decay(0.5)
audio.set_reverb_damping(0.8)
audio.set_reverb_send("Master", 1)
return { audio.lowpass("Sfx"), audio.reverb_send("Ambient"), audio.reverb_decay(), audio.reverb_send("Master"), audio.reverb_damping() }
)lua", &s);
    REQUIRE(fx.ok());
    CHECK((*a)->bus_lowpass(audio::Bus::Sfx) == doctest::Approx(800.0f));
    CHECK((*a)->bus_reverb_send(audio::Bus::Ambient) == doctest::Approx(0.4f));
    CHECK((*a)->reverb_decay() == doctest::Approx(0.5f));
    CHECK(fx.value()[std::size_t{0}].as_number() == doctest::Approx(800.0));
    CHECK(fx.value()[std::size_t{3}].as_number() == doctest::Approx(0.0));
    CHECK((*a)->reverb_damping() == doctest::Approx(0.8f));
    CHECK(fx.value()[std::size_t{4}].as_number() == doctest::Approx(0.8));
    { // Convolution reverb (ADR-1297): any clip is an impulse response.
        auto ir = host->eval(R"lua(
local ok = audio.set_reverb_impulse("tone.wav")
local cur = audio.reverb_impulse()
local bad, err = audio.set_reverb_impulse("nope.wav")
local still = audio.reverb_impulse()
audio.set_reverb_impulse("")
return { ok, cur, bad, type(err), still, audio.reverb_impulse() }
)lua", &s);
        REQUIRE(ir.ok());
        CHECK(json::stringify(*ir, false) == R"([true,"tone.wav",false,"string","tone.wav",""])");
        CHECK((*a)->reverb_impulse().empty());
    }
    // Microphone (ADR-0393): a null-device engine refuses to open one, the state stays inert, and
    // samples fed by the host go through the detector with the script's settings.
    {
        auto mic = host->eval(R"lua(
local ok, err = audio.microphone_start({ onset = 0.02, hangover = 0.1 })
local m = audio.microphone()
return { ok, err ~= nil, m.active, m.speaking, m.utterances }
)lua", &s);
        REQUIRE(mic.ok());
        CHECK(json::stringify(*mic, false) == "[false,true,false,false,0]");
        std::vector<float> quiet(1600, 0.0005f), loud(4800);
        for (std::size_t i = 0; i < loud.size(); ++i) loud[i] = 0.3f * std::sin(0.157f * static_cast<float>(i));
        (*a)->microphone().feed(quiet.data(), quiet.size(), 16000);
        (*a)->microphone().feed(loud.data(), loud.size(), 16000);
        auto on = host->eval("local m = audio.microphone() return { m.active, m.speaking, m.level_db > -20 }", &s);
        REQUIRE(on.ok());
        CHECK(json::stringify(*on, false) == "[true,true,true]");
        std::vector<float> silence(3200, 0.0f);
        (*a)->microphone().feed(silence.data(), silence.size(), 16000);
        auto off = host->eval("local m = audio.microphone() return { m.speaking, m.utterances }", &s);
        REQUIRE(off.ok());
        CHECK(json::stringify(*off, false) == "[false,1]");
        auto stopped = host->eval("audio.microphone_stop() return audio.microphone().active", &s);
        REQUIRE(stopped.ok());
        CHECK(stopped->as_bool() == false);
    }
    // Acoustics: the listener (origin) is inside a reverb zone; an entity without a voice has no occlusion.
    const Entity hall = s.create("Hall");
    s.world().add<audio::ReverbZoneComponent>(hall);
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 60);
    auto ac = host->eval(R"lua(
local st = audio.acoustics()
return { st.zone ~= nil, st.zone_weight, st.decay, st.zone:audio_occlusion() == nil }
)lua", &s);
    REQUIRE(ac.ok());
    CHECK(ac.value()[std::size_t{0}].as_bool());
    CHECK(ac.value()[std::size_t{1}].as_number() > 0.9);
    CHECK(ac.value()[std::size_t{2}].as_number() > 0.6);
    CHECK(ac.value()[std::size_t{3}].as_bool());
    // Sidechain ducking (ADR-0281): set, read back, refuse bad rules, remove.
    auto duck = host->eval(R"lua(
audio.set_ducking("Music", "Voice", { depth = 0.6, attack = 0.1, release = 0.5 })
local d = audio.ducking("Music")
return { d.trigger, d.depth, d.attack, d.release, d.gain, audio.ducking("Sfx") == nil }
)lua", &s);
    REQUIRE(duck.ok());
    CHECK(duck.value()[std::size_t{0}].as_string() == "Voice");
    CHECK(duck.value()[std::size_t{1}].as_number() == doctest::Approx(0.6));
    CHECK(duck.value()[std::size_t{2}].as_number() == doctest::Approx(0.1));
    CHECK(duck.value()[std::size_t{3}].as_number() == doctest::Approx(0.5));
    CHECK(duck.value()[std::size_t{4}].as_number() == doctest::Approx(1.0)); // no voice playing
    CHECK(duck.value()[std::size_t{5}].as_bool());
    CHECK((*a)->bus_ducking(audio::Bus::Music).enabled);
    CHECK((*a)->bus_ducking(audio::Bus::Music).trigger == audio::Bus::Voice);
    auto self = host->eval("audio.set_ducking('Music', 'Music')", &s);
    REQUIRE_FALSE(self.ok());
    CHECK(self.error().message.find("cannot duck itself") != std::string::npos);
    auto master = host->eval("audio.set_ducking('Master', 'Voice')", &s);
    REQUIRE_FALSE(master.ok());
    auto off = host->eval("audio.set_ducking('Music', nil) return audio.ducking('Music') == nil", &s);
    REQUIRE(off.ok());
    CHECK(off.value().as_bool());
    CHECK_FALSE((*a)->bus_ducking(audio::Bus::Music).enabled);
    // Mix snapshots (ADR-1238): define, start at once, read the weight, stop.
    auto snap = host->eval(R"lua(
audio.define_snapshot("pause", { Music = { volume = 0.25, lowpass = 800 }, sfx = { reverb_send = 0.5 } })
local missing = audio.start_snapshot("nope")
local ok = audio.start_snapshot("pause", 0)
local w = audio.snapshot_weight("pause")
audio.stop_snapshot("pause", 0)
return { missing, ok, w, audio.snapshot_weight("pause") }
)lua", &s);
    REQUIRE(snap.ok());
    CHECK_FALSE(snap.value()[std::size_t{0}].as_bool());
    CHECK(snap.value()[std::size_t{1}].as_bool());
    CHECK(snap.value()[std::size_t{2}].as_number() == doctest::Approx(1.0));
    CHECK(snap.value()[std::size_t{3}].as_number() == doctest::Approx(0.0));
    const auto def = (*a)->snapshot("pause");
    REQUIRE(def);
    CHECK(def->buses[static_cast<std::size_t>(audio::Bus::Music)].volume == doctest::Approx(0.25f));
    CHECK(def->buses[static_cast<std::size_t>(audio::Bus::Music)].lowpass == doctest::Approx(800.0f));
    CHECK(def->buses[static_cast<std::size_t>(audio::Bus::Sfx)].reverb_send == doctest::Approx(0.5f));
    REQUIRE_FALSE(host->eval("audio.define_snapshot('x', { Radio = {} })", &s).ok());
    // ADR-1647: a snapshot can also move the shared reverb's tail.
    REQUIRE(host->eval("audio.define_snapshot('cave', { reverb = { decay = 0.9, damping = 0.6 }, Sfx = { reverb_send = 0.7 } })", &s).ok());
    const auto cave = (*a)->snapshot("cave");
    REQUIRE(cave);
    CHECK(cave->reverb_decay == doctest::Approx(0.9f));
    CHECK(cave->reverb_damping == doctest::Approx(0.6f));
    CHECK(cave->buses[static_cast<std::size_t>(audio::Bus::Sfx)].reverb_send == doctest::Approx(0.7f));
    REQUIRE(host->eval("audio.define_snapshot('dry', { Reverb = { decay = 0.1 } })", &s).ok());
    CHECK((*a)->snapshot("dry")->reverb_damping < 0.0f);
    REQUIRE_FALSE(host->eval("audio.define_snapshot('x', { reverb = 3 })", &s).ok());
    auto bad = host->eval("audio.set_volume('Nope', 1)", &s);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("unknown audio bus") != std::string::npos);
}

TEST_CASE("script: in-game UI text, visibility, state and on_click") {
    TempDir d("gamut_script_ui");
    // The menu script sits on the canvas: clicks on its buttons bubble up to it.
    d.write("scripts/menu.luau", R"lua(
local Menu = {}
function Menu:start()
    self.score = 0
    scene.find("Score"):set_text("Score 0")
    scene.find("Banner"):set_visible(false)
end
function Menu:on_click(button, action)
    if action == "add" then
        self.score += 1
        scene.find("Score"):set_text("Score " .. self.score)
        if self.score >= 2 then scene.find("Banner"):set_visible(true) end
    end
    self.last = button.name .. ":" .. action
end
function Menu:update(dt)
    local w, h = ui.screen_size()
    self.entity.name = (self.last or "none") .. "|" .. w .. "x" .. h
end
return Menu
)lua");
    auto host = make_host(d);
    gameui::register_components();
    gameplay::Simulation sim;
    gameui::add_ui_systems(sim);
    script::add_script_systems(sim, *host);
    gameplay::ManualInput input;
    sim.input = &input;
    Scene s;
    gameui::set_screen_size(s, {640, 360});
    const Entity canvas = scripted(s, "Menu", "scripts/menu.luau");
    auto& cc = s.world().add<gameui::UiCanvasComponent>(canvas);
    cc.reference_size = {640, 360};
    const auto rect = [&](const char* name, math::Vec2 pos) {
        const Entity e = s.create(name, canvas);
        gameui::UiRectComponent r;
        r.anchor_min = r.anchor_max = {0, 0};
        r.pivot = {0, 0};
        r.position = pos;
        r.size = {100, 40};
        s.world().add<gameui::UiRectComponent>(e, r);
        return e;
    };
    const Entity score = rect("Score", {10, 10});
    s.world().add<gameui::UiTextComponent>(score);
    const Entity add = rect("Add", {10, 100});
    s.world().add<gameui::UiButtonComponent>(add).action = "add";
    const Entity banner = rect("Banner", {200, 10});
    s.world().add<gameui::UiPanelComponent>(banner);

    sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<gameui::UiTextComponent>(score)->text == "Score 0");
    CHECK_FALSE(s.world().get<gameui::UiRectComponent>(banner)->visible);
    // Two real mouse clicks on the button (press + release inside it).
    input.set_mouse_position({50, 120});
    for (int i = 0; i < 2; ++i) {
        input.set_mouse(0, true);
        sim.tick(s, 1.0f / 60);
        input.set_mouse(0, false);
        sim.tick(s, 1.0f / 60);
    }
    CHECK(s.world().get<gameui::UiTextComponent>(score)->text == "Score 2");
    CHECK(s.world().get<gameui::UiRectComponent>(banner)->visible);
    CHECK(s.world().get<scene::Name>(canvas)->value == "Add:add|640x360");

    auto q = host->eval(R"lua(
local b = scene.find("Add")
local st = b:ui_state()
local clicked = ui.click(b)
local banner = scene.find("Banner")
return { hovered = st.hovered, x = st.x, w = st.width, clicks = st.clicks, clicked = clicked,
         text = scene.find("Score"):text(), visible = banner:visible(), over = ui.pointer_over_ui(),
         none = scene.find("Banner"):ui_state().pressed }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["hovered"].as_bool());
    CHECK(q.value()["x"].as_number() == doctest::Approx(10));
    CHECK(q.value()["w"].as_number() == doctest::Approx(100));
    CHECK(q.value()["clicks"].as_number() == doctest::Approx(2));
    CHECK(q.value()["clicked"].as_bool());
    CHECK(q.value()["text"].as_string() == "Score 2");
    CHECK(q.value()["visible"].as_bool());
    CHECK(q.value()["over"].as_bool());
    CHECK_FALSE(q.value()["none"].as_bool());
    // The scripted click is delivered to on_click on the next update.
    sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<gameui::UiTextComponent>(score)->text == "Score 3");
    auto bad = host->eval("scene.find('Banner'):set_text('x')", &s);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("no UiText") != std::string::npos);
}

TEST_CASE("script: UI widgets report on_value_changed and on_submit; ui_value reads and writes") {
    TempDir d("gamut_script_ui_widgets");
    d.write("scripts/options.luau", R"lua(
local Options = {}
function Options:start()
    self.log = {}
end
function Options:on_value_changed(widget, action, value)
    table.insert(self.log, widget.name .. ":" .. action .. "=" .. tostring(value))
end
function Options:on_submit(widget, action, text)
    table.insert(self.log, "submit:" .. action .. "=" .. text)
end
function Options:update(dt)
    scene.find("Log"):set_text(table.concat(self.log, ","))
end
return Options
)lua");
    auto host = make_host(d);
    gameui::register_components();
    gameplay::Simulation sim;
    gameui::add_ui_systems(sim);
    script::add_script_systems(sim, *host);
    gameplay::ManualInput input;
    sim.input = &input;
    Scene s;
    gameui::set_screen_size(s, {640, 360});
    const Entity canvas = scripted(s, "Options", "scripts/options.luau");
    s.world().add<gameui::UiCanvasComponent>(canvas).reference_size = {640, 360};
    const auto rect = [&](const char* name, math::Vec2 pos, math::Vec2 size) {
        const Entity e = s.create(name, canvas);
        gameui::UiRectComponent r;
        r.anchor_min = r.anchor_max = {0, 0};
        r.pivot = {0, 0};
        r.position = pos;
        r.size = size;
        s.world().add<gameui::UiRectComponent>(e, r);
        return e;
    };
    const Entity volume = rect("Volume", {10, 10}, {200, 30});
    auto& sl = s.world().add<gameui::UiSliderComponent>(volume);
    sl.action = "volume";
    sl.max_value = 10;
    sl.step = 1;
    const Entity mute = rect("Mute", {10, 60}, {60, 30});
    s.world().add<gameui::UiToggleComponent>(mute).action = "mute";
    const Entity name = rect("Name", {10, 110}, {200, 40});
    s.world().add<gameui::UiTextInputComponent>(name).action = "name";
    const Entity bar = rect("Bar", {10, 170}, {200, 20});
    s.world().add<gameui::UiProgressBarComponent>(bar);
    const Entity log = rect("Log", {300, 10}, {300, 40});
    s.world().add<gameui::UiTextComponent>(log);
    const auto tick = [&] {
        sim.tick(s, 1.0f / 60);
        input.end_frame();
    };
    const auto click = [&](math::Vec2 p) {
        input.set_mouse_position(p);
        input.set_mouse(0, true);
        tick();
        input.set_mouse(0, false);
        tick();
    };
    tick();
    // Script writes: the slider snaps to its step and reports the change; the bar clamps.
    auto w = host->eval(R"lua(
scene.find("Volume"):set_ui_value(6.6)
scene.find("Bar"):set_ui_value(2)
return { scene.find("Volume"):ui_value(), scene.find("Bar"):ui_value(), scene.find("Mute"):ui_value(),
         scene.find("Name"):ui_value(), scene.find("Log"):ui_value() == nil }
)lua", &s);
    REQUIRE(w.ok());
    CHECK(w.value()[std::size_t{0}].as_number() == doctest::Approx(7));
    CHECK(w.value()[std::size_t{1}].as_number() == doctest::Approx(1));
    CHECK_FALSE(w.value()[std::size_t{2}].as_bool());
    CHECK(w.value()[std::size_t{3}].as_string().empty());
    CHECK(w.value()[std::size_t{4}].as_bool());
    tick();
    // A real click flips the toggle; typing then Enter submits the field.
    click({40, 75});
    CHECK(s.world().get<gameui::UiToggleComponent>(mute)->on);
    click({50, 130});
    REQUIRE(gameui::editing(s) == name);
    input.add_text("Ada");
    tick();
    input.set_key("Enter", true);
    tick();
    input.set_key("Enter", false);
    tick();
    CHECK(gameui::editing(s).is_null());
    CHECK(s.world().get<gameui::UiTextComponent>(log)->text ==
          "Volume:volume=7,Mute:mute=true,Name:name=Ada,submit:name=Ada");
    auto r = host->eval("return scene.find('Name'):ui_value()", &s);
    REQUIRE(r.ok());
    CHECK(r.value().as_string() == "Ada");
    auto bad = host->eval("scene.find('Log'):set_ui_value(1)", &s);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("no UiSlider") != std::string::npos);
}

TEST_CASE("script: on_link_clicked reports rich-text links (ADR-1458)") {
    TempDir d("gamut_script_ui_links");
    d.write("scripts/dialog.luau", R"lua(
local Dialog = {}
function Dialog:on_link_clicked(text, link)
    self.entity.name = "Clicked:" .. text.name .. ":" .. link
end
return Dialog
)lua");
    auto host = make_host(d);
    gameui::register_components();
    gameplay::Simulation sim;
    gameui::add_ui_systems(sim);
    script::add_script_systems(sim, *host);
    gameplay::ManualInput input;
    sim.input = &input;
    Scene s;
    gameui::set_screen_size(s, {640, 360});
    const Entity canvas = scripted(s, "Dialog", "scripts/dialog.luau");
    s.world().add<gameui::UiCanvasComponent>(canvas).reference_size = {640, 360};
    const Entity line = s.create("Line", canvas);
    gameui::UiRectComponent r;
    r.anchor_min = r.anchor_max = {0, 0};
    r.pivot = {0, 0};
    r.position = {10, 10};
    r.size = {400, 40};
    s.world().add<gameui::UiRectComponent>(line, r);
    auto& t = s.world().add<gameui::UiTextComponent>(line);
    t.rich = true;
    t.text = "Ask about <link=quest>the quest</link>";
    const auto tick = [&] {
        sim.tick(s, 1.0f / 60);
        input.end_frame();
    };
    tick();
    gameui::set_link_spans(s, {{line, "quest", {150, 10, 90, 40}}}); // as the renderer would
    input.set_mouse_position({200, 30});
    input.set_mouse(0, true);
    tick();
    input.set_mouse(0, false);
    tick();
    CHECK(s.world().get<scene::Name>(canvas)->value == "Clicked:Line:quest");
}

TEST_CASE("script: ui.focus_link, ui.focused_link and ui.hovered_link (ADR-1461)") {
    TempDir d("gamut_script_ui_link_focus");
    d.write("scripts/dialog.luau", R"lua(
local Dialog = {}
function Dialog:update()
    local ht, hid = ui.hovered_link()
    if ht and not self.tried then
        -- Focus the hovered link from the script; a link that was never drawn is refused.
        self.tried = true
        self.result = tostring(ui.focus_link(ht, hid)) .. tostring(ui.focus_link(ht, "nope"))
    end
    local ft, fid = ui.focused_link()
    self.entity.name = (ft and (ft.name .. "=" .. fid) or "none") .. "|" .. (ht and (ht.name .. "=" .. hid) or "none")
        .. "|" .. (self.result or "")
end
return Dialog
)lua");
    auto host = make_host(d);
    gameui::register_components();
    gameplay::Simulation sim;
    gameui::add_ui_systems(sim);
    script::add_script_systems(sim, *host);
    gameplay::ManualInput input;
    sim.input = &input;
    Scene s;
    gameui::set_screen_size(s, {640, 360});
    const Entity canvas = scripted(s, "Dialog", "scripts/dialog.luau");
    s.world().add<gameui::UiCanvasComponent>(canvas).reference_size = {640, 360};
    const Entity line = s.create("Line", canvas);
    gameui::UiRectComponent r;
    r.anchor_min = r.anchor_max = {0, 0};
    r.pivot = {0, 0};
    r.position = {10, 10};
    r.size = {400, 40};
    s.world().add<gameui::UiRectComponent>(line, r);
    auto& t = s.world().add<gameui::UiTextComponent>(line);
    t.rich = true;
    t.text = "Ask about <link=quest>the quest</link>";
    const auto tick = [&] {
        sim.tick(s, 1.0f / 60);
        input.end_frame();
    };
    input.set_mouse_position({500, 300});
    tick();
    const auto name = [&] { return s.world().get<scene::Name>(canvas)->value; };
    CHECK(name() == "none|none|");
    gameui::set_link_spans(s, {{line, "quest", {150, 10, 90, 40}}}); // as the renderer would
    input.set_mouse_position({200, 30});
    tick(); // the UI update sees the hover first (PreUpdate), then the script focuses it
    CHECK(name() == "Line=quest|Line=quest|truefalse");
    input.set_mouse_position({500, 300});
    tick();
    CHECK(name() == "Line=quest|none|truefalse"); // focus stays after the pointer leaves
    CHECK(gameui::focused_link(s) == gameui::LinkRef{line, "quest"});
}

TEST_CASE("script: navigation queries and agents (nav.*, set_destination, nav_state)") {
    TempDir d("gamut_script_nav");
    d.write("scripts/walker.luau", R"lua(
local Walker = {}
Walker.goal = vector.create(4, 0, 0)
function Walker:start()
    self.ok = self.entity:set_destination(self.goal)
end
function Walker:update(dt)
    local st = self.entity:nav_state()
    -- link_waiting (ADR-1457) is always present: false, not nil, when not queued at a NavLink
    if st.reached and not self.done and st.link_waiting == false then
        self.done = true
        self.entity.name = "Arrived:" .. tostring(self.ok)
    end
end
return Walker
)lua");
    auto host = make_host(d);
    navigation::register_components();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    navigation::NavigationSystem nav;
    navigation::add_navigation_systems(sim, nav);
    Scene s;
    const Entity floor = s.create("Floor");
    s.world().get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    s.world().add<physics::ColliderComponent>(floor).size = {12, 1, 12};
    const Entity wall = s.create("Wall");
    s.world().get<scene::Transform>(wall)->position = {0, 1, 1};
    s.world().add<physics::ColliderComponent>(wall).size = {1, 2, 8}; // z in [-3, 5]
    const Entity walker = scripted(s, "Walker", "scripts/walker.luau");
    s.world().get<scene::Transform>(walker)->position = {-4, 0, 0};
    s.world().add<navigation::NavAgentComponent>(walker);

    // Before any update (bound by hand here; the installed systems bind it each frame) the navmesh
    // is built on demand by the first query.
    navigation::bind(s, &nav);
    auto q = host->eval(R"lua(
local path, partial = nav.find_path(vector.create(-4, 0, 0), vector.create(4, 0, 0))
local near = nav.nearest(vector.create(-4, 3, 0))
local hit, at, normal = nav.raycast(vector.create(-4, 0, 0), vector.create(4, 0, 0))
local free = nav.raycast(vector.create(-4, 0, 0), vector.create(-4, 0, 4))
local r = nav.random_point(3)
local r2 = nav.random_point(3)
-- Seeds past 2^31 were an undefined cast that gave every one the same point (ADR-1432).
local big = { nav.random_point(3000000000), nav.random_point(3000000001), nav.random_point(3500000000), nav.random_point(4000000000) }
local distinct = 0
for i = 1, #big do
    local seen = false
    for j = 1, i - 1 do seen = seen or big[j] == big[i] end
    if not seen then distinct += 1 end
end
return { available = nav.available(), corners = #path, partial = partial, near_y = near.y,
         hit = hit, hit_x = at.x, normal_x = normal.x, free = free,
         same = r == r2, rx = r.x, distinct = distinct, wrapped = nav.random_point(4294967296 + 3) == r,
         bad_seed = not pcall(nav.random_point, math.huge), off = nav.nearest(vector.create(50, 0, 50)) == nil,
         none = nav.find_path(vector.create(50, 0, 50), vector.create(0, 0, 0)) == nil }
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q.value()["available"].as_bool());
    CHECK(q.value()["corners"].as_number() >= 3); // around the wall's -z end
    CHECK_FALSE(q.value()["partial"].as_bool());
    CHECK(std::fabs(q.value()["near_y"].as_number()) < 0.25);
    CHECK(q.value()["hit"].as_bool());
    CHECK(q.value()["hit_x"].as_number() < -0.5);
    CHECK(q.value()["normal_x"].as_number() < -0.5);
    CHECK_FALSE(q.value()["free"].as_bool());
    CHECK(q.value()["same"].as_bool());
    CHECK(q.value()["distinct"].as_number() >= 3);
    CHECK(q.value()["wrapped"].as_bool()); // seeds are taken modulo 2^32, like bit32
    CHECK(q.value()["bad_seed"].as_bool());
    CHECK(std::fabs(q.value()["rx"].as_number()) <= 6.0);
    CHECK(q.value()["off"].as_bool());
    CHECK(q.value()["none"].as_bool());

    for (int i = 0; i < 60 * 8 && s.world().get<scene::Name>(walker)->value == "Walker"; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(walker)->value == "Arrived:true");
    const math::Vec3 p = s.world().get<scene::Transform>(walker)->position;
    CHECK(std::hypot(p.x - 4, p.z) < 0.3f);

    auto st = host->eval(R"lua(
local w = scene.find("Arrived:true")
w:set_destination(vector.create(-4, 0, 4))
local a = w:nav_state()
w:stop()
local b = w:nav_state()
return { active = a.active, moving = a.has_destination, stopped = not b.has_destination,
         dx = a.destination.x, rebuilt = nav.rebuild() }
)lua", &s);
    REQUIRE(st.ok());
    CHECK(st.value()["active"].as_bool());
    CHECK(st.value()["moving"].as_bool());
    CHECK(st.value()["stopped"].as_bool());
    CHECK(st.value()["dx"].as_number() == doctest::Approx(-4));
    CHECK(st.value()["rebuilt"].as_bool());
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: nav queries take an agent type (ADR-2699)") {
    TempDir d("gamut_script_nav_types");
    auto host = make_host(d);
    navigation::register_components();
    navigation::NavigationSystem nav;
    Scene s;
    const auto solid = [&](math::Vec3 at, math::Vec3 size) {
        const Entity e = s.create("Solid");
        s.world().get<scene::Transform>(e)->position = at;
        s.world().add<physics::ColliderComponent>(e).size = size;
    };
    solid({0, -0.5f, 0}, {20, 1, 20});
    solid({0, 1, -3.85f}, {1, 2, 6.3f}); // wall z in [-7, -0.7]
    solid({0, 1, 5.35f}, {1, 2, 9.3f});  // wall z in [0.7, 10]: a 1.4 m doorway at z = 0
    s.world().add<navigation::NavMeshSurfaceComponent>(s.create("Default")).agent_radius = 0.3f;
    auto& large = s.world().add<navigation::NavMeshSurfaceComponent>(s.create("Large"));
    large.agent_radius = 0.8f;
    large.agent_type = "Large";
    navigation::bind(s, &nav);
    auto q = host->eval(R"lua(
local function longest_z(path)
    local z = 0
    for _, p in path do z = math.min(z, p.z) end
    return z
end
local a, b = vector.create(-5, 0, 0), vector.create(5, 0, 0)
local thin = nav.find_path(a, b)
local wide = nav.find_path(a, b, "Large")
local unknown = nav.find_path(a, b, "Giant")
local post = vector.create(-0.55, 0, 0)
local hit = nav.raycast(a, b, "Large")
local types = nav.agent_types()
return { types = #types, first = types[1], thin_z = longest_z(thin), wide_z = longest_z(wide),
         unknown_z = longest_z(unknown), thin_x = nav.nearest(post, vector.create(1, 2, 1)).x,
         wide_x = nav.nearest(post, vector.create(1, 2, 1), "Large").x, wide_hit = hit,
         thin_hit = nav.raycast(a, b), random = nav.random_point(4, "Large") ~= nil,
         bad = not pcall(nav.find_path, a, b, {} :: any) }
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q.value()["types"].as_number() == 1);
    CHECK(q.value()["first"].as_string() == "Large");
    CHECK(q.value()["thin_z"].as_number() > -1.0);   // through the doorway
    CHECK(q.value()["wide_z"].as_number() < -7.0);   // round by the opening
    CHECK(q.value()["unknown_z"].as_number() > -1.0); // unknown types use the default navmesh
    CHECK(q.value()["thin_x"].as_number() > q.value()["wide_x"].as_number() + 0.3);
    CHECK(q.value()["wide_hit"].as_bool());
    CHECK_FALSE(q.value()["thin_hit"].as_bool());
    CHECK(q.value()["random"].as_bool());
    CHECK(q.value()["bad"].as_bool());
}

TEST_CASE("script: 2D grid navigation (nav.find_path_2d, NavAgent2D via set_destination)") {
    TempDir d("gamut_script_nav2d");
    d.write("scripts/chaser.luau", R"lua(
local Chaser = {}
function Chaser:start()
    self.ok = self.entity:set_destination(vector.create(3, 0, 0))
end
function Chaser:update(dt)
    local st = self.entity:nav_state()
    if st.reached and not self.done then
        self.done = true
        self.entity.name = "Arrived:" .. tostring(self.ok)
    end
end
return Chaser
)lua");
    auto host = make_host(d);
    navigation::register_components();
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    navigation::NavigationSystem nav;
    navigation::add_navigation_systems(sim, nav);
    Scene s;
    const Entity wall = s.create("Wall");
    s.world().get<scene::Transform>(wall)->position = {0, 1, 0};
    s.world().add<physics::Collider2DComponent>(wall).size = {1, 10}; // y in [-4, 6]
    const Entity chaser = scripted(s, "Chaser", "scripts/chaser.luau");
    s.world().get<scene::Transform>(chaser)->position = {-3, 0, 0};
    s.world().add<navigation::NavAgent2DComponent>(chaser).speed = 5;
    navigation::bind(s, &nav);
    auto q = host->eval(R"lua(
local path, partial = nav.find_path_2d(vector.create(-3, 0, 0), vector.create(3, 0, 0))
return { corners = #path, partial = partial, last_x = path[#path].x, low = path[2].y }
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q.value()["corners"].as_number() >= 3);
    CHECK_FALSE(q.value()["partial"].as_bool());
    CHECK(q.value()["last_x"].as_number() == doctest::Approx(3));
    CHECK(q.value()["low"].as_number() < -4); // around the wall's bottom end
    for (int i = 0; i < 60 * 8 && s.world().get<scene::Name>(chaser)->value == "Chaser"; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(chaser)->value == "Arrived:true");
    const math::Vec3 p = s.world().get<scene::Transform>(chaser)->position;
    CHECK(std::hypot(p.x - 3, p.y) < 0.15f);
    auto st = host->eval(R"lua(
local c = scene.find("Arrived:true")
c:set_destination(vector.create(-3, 0, 0))
local a = c:nav_state()
c:stop()
return { moving = a.has_destination, stopped = not c:nav_state().has_destination, rebuilt = nav.rebuild() }
)lua", &s);
    REQUIRE(st.ok());
    CHECK(st.value()["moving"].as_bool());
    CHECK(st.value()["stopped"].as_bool());
    CHECK(st.value()["rebuilt"].as_bool());
    CHECK(host->stats().errors == 0);
}

TEST_CASE("script: scene.instantiate creates prefab instances whose scripts run") {
    TempDir d("gamut_script_prefab");
    script::register_components();
    // Build the prefab: a "Coin" root with a spinning script and a "Glow" child light.
    {
        Scene src;
        const Entity coin = scripted(src, "Coin", "scripts/spin.luau");
        src.create("Glow", coin);
        const scene::Prefab p = scene::make_prefab(src, coin);
        REQUIRE(scene::save_prefab_file(p, d.path / "prefabs/coin.vprefab").ok());
        d.write("prefabs/coin.vprefab.meta", R"({"uuid": "6f1e2d3c-4b5a-4978-8a1b-2c3d4e5f6a7b", "version": 1})");
    }
    d.write("scripts/spin.luau", R"lua(
local Spin = {}
function Spin:update(dt) self.entity.name = "Spun" end
return Spin
)lua");
    d.write("scripts/spawner.luau", R"lua(
local M = {}
function M:start()
    self.a = scene.instantiate("prefabs/coin.vprefab", { position = vector.create(3, 0, 0) })
    self.b = scene.instantiate("prefabs/coin.vprefab", { parent = self.entity, name = "Child coin" })
    assert(self.a.position.x == 3, "position")
    assert(self.b.parent == self.entity, "parent")
    local ok, err = pcall(scene.instantiate, "prefabs/missing.vprefab")
    assert(not ok and string.find(err, "missing.vprefab"), "missing prefab error: " .. tostring(err))
end
return M
)lua");
    Scene s;
    const Entity spawner = scripted(s, "Spawner", "scripts/spawner.luau");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    sim.tick(s, 0.02f);
    sim.tick(s, 0.02f);
    CHECK(host->stats().errors == 0);
    const auto instances = scene::find_instances(s);
    REQUIRE(instances.size() == 2);
    Uuid expected;
    REQUIRE(Uuid::parse("6f1e2d3c-4b5a-4978-8a1b-2c3d4e5f6a7b", expected));
    for (const Entity e : instances) {
        CHECK(s.world().get<scene::PrefabInstance>(e)->prefab == expected);
        CHECK(s.world().get<scene::Name>(e)->value == "Spun"); // the instance's script ran
        CHECK(s.children(e).size() == 1);
    }
    CHECK(s.parent(instances[0]) == spawner); // hierarchy order: the spawner (and its child) come first
    CHECK(s.parent(instances[1]).is_null());
}

TEST_CASE("script: rendering API swaps materials, meshes, colors and sprites") {
    TempDir d("gamut_script_render");
    script::register_components();
    d.write("materials/gold.vmat", R"({"gamut_material": 1})");
    d.write("materials/gold.vmat.meta", R"({"uuid": "7a1e2d3c-4b5a-4978-8a1b-2c3d4e5f6a01", "version": 1})");
    d.write("models/ship.glb", "x");
    d.write("models/ship.glb.meta", R"({"uuid": "7a1e2d3c-4b5a-4978-8a1b-2c3d4e5f6a02", "version": 1})");
    d.write("textures/coin.png", "x");
    d.write("textures/coin.png.meta", R"({"uuid": "7a1e2d3c-4b5a-4978-8a1b-2c3d4e5f6a03", "version": 1})");
    d.write("materials/raw.vmat", R"({"gamut_material": 1})"); // no .meta: not imported
    d.write("scripts/render.luau", R"lua(
local M = {}
function M:start()
    local e, sp = self.entity, scene.find("Sprite")
    assert(e:material() == nil, "no material yet")
    e:set_material("materials/gold.vmat")
    assert(e:material() == "materials/gold.vmat", "material path")
    local ok, err = pcall(e.set_material, e, "textures/coin.png")
    assert(not ok and string.find(err, "vmat"), "non-material rejected: " .. tostring(err))
    ok, err = pcall(e.set_material, e, "materials/raw.vmat")
    assert(not ok and string.find(err, "not an imported asset"), "unimported rejected: " .. tostring(err))
    e:set_mesh("models/ship.glb", 2)
    local m, i = e:mesh()
    assert(m == "models/ship.glb" and i == 2, "model mesh")
    e:set_color(vector.create(1, 0.5, 0.25), 0.5)
    local c, a = e:color()
    assert(c.y == 0.5 and a == 0.5, "color")
    e:set_color(vector.create(0, 1, 0))
    c, a = e:color()
    assert(c.x == 0 and a == 0.5, "alpha kept")
    e:set_visible(false)
    assert(e:visible() == false, "visible")
    e:set_cast_shadows(false)
    assert(e:render_layer() == "all", "default layer")
    e:set_render_layer("shadow_only")
    assert(e:render_layer() == "shadow_only", "shadow-only layer (ADR-0392)")
    e:set_render_layer("reflection_only")
    assert(e:render_layer() == "reflection_only", "layer")
    ok = pcall(e.set_render_layer, e, "mirror")
    assert(not ok, "bad layer rejected")
    local pi, po = e:peripheral()
    assert(pi == 0 and po == 0, "peripheral off by default")
    e:set_peripheral(12, 35)
    pi, po = e:peripheral()
    assert(pi == 12 and po == 35, "peripheral angles")
    ok = pcall(e.set_peripheral, e, 40, 10)
    assert(not ok, "inner beyond outer rejected")
    sp:set_sprite("textures/coin.png")
    assert(sp:sprite() == "textures/coin.png", "sprite")
    sp:set_color(vector.create(1, 0, 0), 1)
    ok = pcall(scene.find("Empty").set_color, scene.find("Empty"), vector.create(1, 1, 1))
    assert(not ok, "no renderer error")
    assert(scene.find("Empty"):material() == nil, "material of plain entity")
end
function M:update()
    local e = self.entity
    e:set_mesh("sphere")
    e:set_material(nil)
    local m = e:mesh()
    assert(m == "sphere" and e:material() == nil, "primitive reset")
end
return M
)lua");
    Scene s;
    const Entity e = scripted(s, "Ship", "scripts/render.luau");
    s.world().add<scene::MeshRendererComponent>(e).primitive = "cube";
    const Entity sp = s.create("Sprite");
    s.world().add<scene::SpriteComponent>(sp);
    s.create("Empty");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    sim.tick(s, 0.02f); // start + update
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    const auto* m = s.world().get<scene::MeshRendererComponent>(e);
    CHECK(m->primitive == "sphere");
    CHECK(m->mesh_asset.is_nil());
    CHECK(m->material_asset.is_nil());
    CHECK_FALSE(m->visible);
    CHECK_FALSE(m->cast_shadows);
    CHECK(m->layer == scene::RenderLayer::ReflectionOnly);
    CHECK(m->peripheral_inner == doctest::Approx(12.0f));
    CHECK(m->peripheral_outer == doctest::Approx(35.0f));
    CHECK(m->base_color.g == doctest::Approx(1.0f));
    CHECK(m->base_color.a == doctest::Approx(0.5f));
    const auto* spr = s.world().get<scene::SpriteComponent>(sp);
    CHECK(spr->texture_asset.to_string() == "7a1e2d3c-4b5a-4978-8a1b-2c3d4e5f6a03");
    CHECK(spr->tint.g == doctest::Approx(0.0f));
}

TEST_CASE("script: uv offset, scroll and emissive overrides") {
    TempDir d("gamut_script_overrides");
    script::register_components();
    gameplay::register_components();
    d.write("scripts/glow.luau", R"lua(
local M = {}
function M:start()
    local e = self.entity
    assert(not e:has("MaterialOverrides"), "starts without overrides")
    e:set_uv_offset(vector.create(0.25, 0.5, 0))
    e:set_uv_scroll(vector.create(1, 0, 0))
    e:set_emissive(vector.create(1, 0.5, 0), 4)
    local o = e:get("MaterialOverrides")
    assert(o.override_emissive and o.emissive_strength == 4, "emissive")
    assert(o.uv_offset[2] == 0.5, "offset")
end
function M:update()
    if time.frame() == 2 then self.entity:set_emissive(nil) end
end
return M
)lua");
    Scene s;
    const Entity e = scripted(s, "Lava", "scripts/glow.luau");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    const auto* o = s.world().get<gameplay::MaterialOverridesComponent>(e);
    REQUIRE(o);
    CHECK(o->uv_offset.x == doctest::Approx(0.25f));
    CHECK(o->uv_scroll.x == doctest::Approx(1.0f));
    CHECK(o->emissive.g == doctest::Approx(0.5f));
    for (int i = 0; i < 4; ++i) sim.tick(s, 0.02f);
    CHECK(host->stats().errors == 0);
    CHECK_FALSE(o->override_emissive);
}

TEST_CASE("script: tilemap painting, queries and coordinates") {
    TempDir d("gamut_script_tilemap");
    script::register_components();
    gameplay::register_components();
    tilemap::register_components();
    d.write("scripts/level.luau", R"lua(
local M = {}
function M:start()
    local e = self.entity
    e:set_tile(0, 0, 3)
    e:set_tile(1, 0, 4, true, false)
    local t, fx, fy = e:tile(1, 0)
    assert(t == 4 and fx == true and fy == false, "tile read back")
    assert(e:tile(5, 5) == nil, "empty cell")
    assert(e:fill_tiles(0, -2, 9, -2, 1) == 10, "fill count")
    local x0, y0, x1, y1 = e:tile_bounds()
    assert(x0 == 0 and y0 == -2 and x1 == 9 and y1 == 0, "bounds")
    e:set_tile(0, 0, nil)
    assert(e:tile(0, 0) == nil, "erase")
    local tx, ty = e:world_to_tile(vector.create(10 + 2.5, 20 - 1.5, 0))
    assert(tx == 2 and ty == -2, "world_to_tile " .. tx .. "," .. ty)
    local p = e:tile_to_world(3, 0)
    assert(math.abs(p.x - (10 + 3.5)) < 1e-4 and math.abs(p.y - 20.5) < 1e-4, "tile_to_world")
    assert(not pcall(e.set_tile, e, 1e9, 0, 1), "coordinate range")
    assert(not pcall(e.world_to_tile, e, vector.create(1e30, 0, 0)), "world_to_tile range")
    assert(not pcall(e.world_to_tile, e, vector.create(0/0, 0, 0)), "world_to_tile NaN")
    assert(not pcall(e.paint_terrain, e, 0, 5, "lava"), "unknown terrain")
    local other = scene.spawn("Plain")
    assert(not pcall(other.set_tile, other, 0, 0, 1), "needs a Tilemap")
end
function M:update()
    if time.frame() == 1 then
        local e = self.entity
        e:clear_tiles()
        e:paint_terrain(0, 5, "ground")
        e:paint_terrain(1, 5, "ground")
        assert(e:tile(0, 5) == 2 and e:tile(1, 5) == 8, "terrain masks")
        e:paint_terrain(1, 5, nil)
        assert(e:tile(0, 5) == 0, "terrain erase")
    end
end
return M
)lua");
    Scene s;
    const Entity e = scripted(s, "Level", "scripts/level.luau");
    s.world().get<scene::Transform>(e)->position = {10, 20, 0};
    const Uuid tsid = Uuid::generate();
    auto ts = std::make_shared<tilemap::Tileset>();
    ts->columns = 4;
    ts->rows = 4;
    tilemap::Terrain ground;
    ground.name = "ground";
    for (int i = 0; i < 16; ++i) ground.tiles[static_cast<std::size_t>(i)] = i;
    ts->terrains.push_back(ground);
    tilemap::TilemapComponent map;
    map.tileset = tsid;
    s.world().add<tilemap::TilemapComponent>(e, map);
    tilemap::TilemapSystem tiles;
    tiles.add_tileset(tsid, ts);
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    tilemap::add_tilemap_systems(sim, tiles);
    script::add_script_systems(sim, *host);
    for (int i = 0; i < 4; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    const auto* m = s.world().get<tilemap::TilemapComponent>(e);
    CHECK(m->cells.size() == 1);
    CHECK(m->tile(0, 5) == 0);
}

TEST_CASE("script: set_tile and fill_tiles take a quarter-turn rotation and tile() returns it (ADR-2685)") {
    TempDir d("gamut_script_tileturn");
    script::register_components();
    gameplay::register_components();
    tilemap::register_components();
    d.write("scripts/turn.luau", R"lua(
local M = {}
function M:start()
    local e = self.entity
    e:set_tile(0, 0, 2, false, true, 1)
    local t, fx, fy, rot = e:tile(0, 0)
    assert(t == 2 and fx == false and fy == true and rot == 1, "turned tile read back")
    e:set_tile(1, 0, 2, true, false, -1) -- a clockwise quarter turn
    assert(select(4, e:tile(1, 0)) == 3, "negative turns wrap")
    e:set_tile(2, 0, 2, false, false, 6)
    assert(select(4, e:tile(2, 0)) == 2, "turns are taken modulo 4")
    e:set_tile(3, 0, 2)
    assert(select(4, e:tile(3, 0)) == 0, "unturned by default")
    assert(e:fill_tiles(0, 1, 2, 1, 1, true, true, 2) == 3, "fill count")
    local ft, ffx, ffy, frot = e:tile(1, 1)
    assert(ft == 1 and ffx and ffy and frot == 2, "filled cells keep the orientation")
    assert(not pcall(e.set_tile, e, 0, 0, 1, false, false, 0.5), "half turns are rejected")
    assert(not pcall(e.set_tile, e, 0, 0, 1, false, false, 0/0), "NaN turns are rejected")
    assert(not pcall(e.fill_tiles, e, 0, 0, 1, 1, 1, false, false, math.huge), "infinite turns are rejected")
end
return M
)lua");
    Scene s;
    const Entity e = scripted(s, "Turned", "scripts/turn.luau");
    const Uuid tsid = Uuid::generate();
    auto ts = std::make_shared<tilemap::Tileset>();
    ts->columns = 4;
    ts->rows = 1;
    tilemap::TilemapComponent map;
    map.tileset = tsid;
    s.world().add<tilemap::TilemapComponent>(e, map);
    tilemap::TilemapSystem tiles;
    tiles.add_tileset(tsid, ts);
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    tilemap::add_tilemap_systems(sim, tiles);
    script::add_script_systems(sim, *host);
    for (int i = 0; i < 2; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    const auto* m = s.world().get<tilemap::TilemapComponent>(e);
    REQUIRE(m->cell(0, 0));
    CHECK(m->cell(0, 0)->rotation == 1);
    CHECK(m->cell(0, 0)->flip_y);
    REQUIRE(m->cell(1, 1));
    CHECK(m->cell(1, 1)->rotation == 2);
}

TEST_CASE("script: terrain height, sample and raycast queries") {
    TempDir d("gamut_script_terrain");
    script::register_components();
    gameplay::register_components();
    terrain::register_components();
    d.write("scripts/probe.luau", R"lua(
local M = {}
function M:update()
    local h = terrain.height(4, -3)
    assert(h ~= nil and math.abs(h - (5 + 0.25 * 20)) < 1e-3, "height " .. tostring(h))
    assert(terrain.height(500, 0) == nil, "off the terrain")
    local s = terrain.sample(4, -3)
    assert(s ~= nil and s.entity.name == "Ground", "sample entity")
    assert(math.abs(s.height - h) < 1e-4, "sample height")
    assert(s.normal.y > 0.999, "flat normal")
    assert(s.weights[3] > 0.99 and s.weights[1] < 0.01, "painted layer 2")
    local hit = terrain.raycast(vector.create(4, 50, -3), vector.create(0, -1, 0))
    assert(hit ~= nil and math.abs(hit.point.y - h) < 1e-2, "raycast point")
    assert(math.abs(hit.distance - (50 - h)) < 1e-2, "raycast distance")
    assert(terrain.raycast(vector.create(4, 50, -3), vector.create(0, 1, 0)) == nil, "raycast miss")
    assert(terrain.height(4, -3, s.entity) == h, "explicit entity")
    assert(not pcall(terrain.height, 4, -3, self.entity), "needs a Terrain")
    assert(not pcall(terrain.raycast, vector.create(0, 0, 0), vector.create(0, -1, 0), -1), "bad distance")
    self.entity.name = "ok"
end
return M
)lua");
    Scene s;
    const Entity probe = scripted(s, "Probe", "scripts/probe.luau");
    const Entity ground = s.create("Ground");
    s.world().get<scene::Transform>(ground)->position = {0, 5, 0};
    auto hf = terrain::make_flat(33, 0.25f);
    REQUIRE(hf.ok());
    for (auto& w : hf->splat) w = terrain::pack_weights({0, 0, 1, 0});
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem terrains;
    terrains.add_data(id, std::make_shared<terrain::Heightfield>(std::move(*hf)));
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {64, 20, 64};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(ground, comp);
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    terrain::add_terrain_systems(sim, terrains);
    script::add_script_systems(sim, *host);
    s.update_transforms();
    for (int i = 0; i < 2; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(probe)->value == "ok");
}

TEST_CASE("script: terrain.brush digs, levels and paints a private copy; terrain.reset restores it (ADR-0406)") {
    TempDir d("gamut_script_terrain_edit");
    script::register_components();
    gameplay::register_components();
    terrain::register_components();
    d.write("scripts/digger.luau", R"lua(
local M = {}
function M:update()
    if self.done then return end
    self.done = true
    local h = terrain.height(4, -3)
    local n = terrain.brush(4, -3, { mode = "lower", radius = 3, depth = 2 })
    assert(n > 0, "dug samples " .. tostring(n))
    local dug = terrain.height(4, -3)
    assert(math.abs(dug - (h - 2)) < 0.05, "crater depth " .. tostring(h - dug))
    terrain.brush(-10, 10, { mode = "raise", radius = 4, depth = 1.5 })
    assert(math.abs(terrain.height(-10, 10) - (h + 1.5)) < 0.05, "mound")
    for i = 1, 20 do terrain.brush(20, 20, { mode = "flatten", radius = 4, height = 7, falloff = 0 }) end
    assert(math.abs(terrain.height(20, 20) - 7) < 0.1, "flatten " .. tostring(terrain.height(20, 20)))
    for i = 1, 10 do terrain.brush(20, 20, { mode = "paint", layer = 1, radius = 4 }) end
    for i = 1, 10 do terrain.brush(-20, 8, { mode = "paint", layer = 9, radius = 4 }) end -- ADR-1286
    local painted = terrain.sample(-20, 8)
    assert(#painted.layers == 16 and painted.layers[10] > 0.9, "layer 9 " .. tostring(painted.layers[10]))
    assert(painted.weights[1] < 0.1, "layers 0..3 are fractions of all 16")
    for i = 1, 4 do terrain.brush(-20, -20, { mode = "clear", radius = 5 }) end -- a clearing (ADR-0409)
    assert(terrain.brush(-20, 20, { mode = "hole", radius = 3, falloff = 0 }) > 0, "cave mouth") -- ADR-0411
    assert(terrain.height(-20, 20) == nil, "no ground in a hole")
    assert(terrain.height(-20, 26) ~= nil, "ground beside it")
    terrain.brush(-20, 20, { mode = "fill", radius = 1 })
    assert(terrain.height(-20, 20) == nil, "a small fill leaves the rim's triangles cut")
    terrain.brush(-20, 20, { mode = "fill", radius = 5 })
    assert(terrain.height(-20, 20) ~= nil, "filled")
    assert(terrain.brush(500, 500, { radius = 2 }) == 0, "off every terrain")
    assert(not pcall(terrain.brush, 0, 0, { mode = "dig" }), "unknown mode")
    assert(terrain.brush(10, -20, { mode = "noise", radius = 6, scale = 3, seed = 4 }) > 0, "noise") -- ADR-0599
    assert(terrain.brush(-10, 10, { mode = "erode", radius = 6 }) > 0, "erode the mound")
    assert(terrain.brush(10, -20, { mode = "terrace", radius = 6, step = 0.7 }) > 0, "terrace")
    assert(not pcall(terrain.brush, 0, 0, { mode = "terrace", step = 0 }), "step must be > 0")
    local base = terrain.height(-5, -26)
    assert(terrain.brush(-5, -26, { mode = "stamp", shape = "hill", radius = 5, height = 3, falloff = 0 }) > 0, "stamp") -- ADR-0971
    local top = -1e9
    for dx = -3, 3 do for dz = -3, 3 do top = math.max(top, terrain.height(-5 + dx, -26 + dz)) end end
    assert(math.abs(top - (base + 3)) < 0.4, "stamped hill " .. tostring(top - base))
    assert(not pcall(terrain.brush, 0, 0, { mode = "stamp", shape = "castle" }), "unknown stamp shape")
    assert(not pcall(terrain.brush, 0, 0, { mode = "flatten" }), "flatten needs height")
    assert(not pcall(terrain.brush, 0, 0, { layer = 16 }), "bad layer")
    assert(not pcall(terrain.brush, 0, 0, { layer = 0/0 }), "NaN layer") -- ADR-1399
    assert(not pcall(terrain.brush, 0, 0, { radius = 0 }), "bad radius")
    assert(not pcall(terrain.brush, 0, 0, { entity = self.entity }), "needs a Terrain")
    self.entity.name = "dug"
end
return M
)lua");
    Scene s;
    const Entity digger = scripted(s, "Digger", "scripts/digger.luau");
    const Entity ground = s.create("Ground");
    s.world().get<scene::Transform>(ground)->position = {0, 5, 0};
    auto hf = terrain::make_flat(65, 0.25f);
    REQUIRE(hf.ok());
    const auto shared = std::make_shared<terrain::Heightfield>(std::move(*hf));
    const auto original = shared->heights;
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem terrains;
    terrains.add_data(id, shared);
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {64, 20, 64};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(ground, comp);
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    terrain::add_terrain_systems(sim, terrains);
    script::add_script_systems(sim, *host);
    s.update_transforms();
    for (int i = 0; i < 3; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(digger)->value == "dug");
    CHECK(shared->heights == original); // the asset data never changes
    CHECK(terrain::has_edits(s, ground));
    CHECK(terrain::sample_at(s, ground, 20, 20)->weights[1] > 0.9f);
    {
        const terrain::Heightfield* own = s.world().get<terrain::TerrainRuntime>(ground)->local.get();
        REQUIRE(own);
        CHECK(own->foliage_density(12.0f / 64.0f, 12.0f / 64.0f) == 0.0f); // world (-20, -20)
        CHECK_FALSE(shared->has_foliage_mask());
    }
    CHECK(terrain::height_at(s, ground, 4, -3).value_or(0) == doctest::Approx(10 - 2).epsilon(0.01));
    // terrain.reset from a script.
    d.write("scripts/reset.luau", R"lua(
local M = {}
-- After the reset, one noise brush per tick (a reset takes effect on the next tick): brush seeds are whole
-- uint32 values, so 2^24 and 2^24 + 1 give different noise and past 2^32 they clamp (ADR-1429).
local seeds = { 4, 4, 16777216, 16777217, 5e9, 4294967295, -3, 0 }
function M:update()
    self.step = (self.step or 0) + 1
    if self.step == 1 then
        assert(terrain.reset()); assert(not terrain.reset())
        self.got = {}
    elseif self.step <= #seeds + 1 then
        assert(terrain.brush(0, 0, { mode = "noise", radius = 6, scale = 3, seed = seeds[self.step - 1] }) > 0, "noise")
        local t = {}
        for dx = -4, 4 do t[#t + 1] = tostring(terrain.height(dx, 0)) end
        self.got[self.step - 1] = table.concat(t, ",")
        assert(terrain.reset())
    elseif self.step == #seeds + 2 then
        local g = self.got
        assert(g[1] == g[2], "the same seed gives the same noise")
        assert(g[1] ~= g[3], "a different seed gives different noise")
        assert(g[3] ~= g[4], "seeds past 2^24 are told apart")
        assert(g[5] == g[6], "seeds past 2^32 clamp")
        assert(g[7] == g[8], "negative seeds are 0")
        assert(not pcall(terrain.brush, 0, 0, { mode = "noise", seed = 0 / 0 }), "NaN seed")
        self.entity.name = "seeds checked"
    end
end
return M
)lua");
    s.world().remove<script::ScriptComponent>(digger);
    const Entity resetter = scripted(s, "Resetter", "scripts/reset.luau");
    for (int i = 0; i < 14; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(resetter)->value == "seeds checked");
    CHECK_FALSE(terrain::has_edits(s, ground));
    CHECK(terrain::height_at(s, ground, 4, -3).value_or(0) == doctest::Approx(10.0f));
}

TEST_CASE("script: AI blackboards, perception, noises and Luau behaviour tree tasks") {
    TempDir d("gamut_script_ai");
    script::register_components();
    gameplay::register_components();
    ai::register_components();
    d.write("scripts/guard.luau", R"lua(
local Guard = {}
function Guard:start()
    assert(ai.available(), "ai available")
    self.entity:bb_set("speed", 3)
    self.entity:bb_set("home", vector.create(1, 2, 3))
    self.entity:bb_set("tmp", true)
    self.entity:bb_set("tmp", nil)
    assert(self.entity:bb_get("tmp") == nil, "nil erases")
    assert(not pcall(function() self.entity:bb_set("bad", {}) end), "tables rejected")
    self.waves = 0
    self.firsts = 0
end
function Guard:wave(dt, first)
    assert(dt > 0, "task dt")
    if first then self.firsts += 1 end
    self.waves += 1
    if self.waves < 3 then return "running" end
    return "success"
end
function Guard:update(dt)
    local bb = self.entity:blackboard()
    local p = self.entity:perception()
    if bb.waved and bb.speed == 3 and p and p.visible and p.target and p.target.name == "Player"
        and p.seen[1] == p.target and not self.reported then
        self.reported = true
        self.entity.name = "Done:" .. self.waves .. ":" .. self.firsts
        ai.report_noise(vector.create(0, 0, -2), 1, nil)
    end
end
return Guard
)lua");
    d.write("scripts/idle.luau", R"lua(
local M = {}
function M:aborting() return "running" end
function M:bogus() return "maybe" end
function M:on_task_abort(name) self.entity.name = "Aborted:" .. name end
return M
)lua");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    ai::AiSystem brain;
    ai::add_ai_systems(sim, brain);
    Scene s;
    const Entity guard = scripted(s, "Guard", "scripts/guard.luau");
    ai::PerceptionComponent pc;
    pc.line_of_sight = false;
    s.world().add<ai::PerceptionComponent>(guard, pc);
    const Entity player = s.create("Player");
    s.world().get<scene::Transform>(player)->position = {0, 0, 5};
    s.world().add<ai::PerceptibleComponent>(player);
    auto tree = ai::BehaviorTree::parse(R"({"root": {"type": "sequence", "children": [
        {"type": "action", "action": "wave"}, {"type": "set", "key": "waved", "value": true}]}})");
    REQUIRE(tree.ok());
    brain.set_tree(s, guard, *tree);

    // A running script task is aborted when a reactive selector's earlier branch succeeds; an
    // invalid return value fails the leaf and is reported.
    const Entity other = scripted(s, "Other", "scripts/idle.luau");
    auto reactive = ai::BehaviorTree::parse(R"({"root": {"type": "selector", "reactive": true, "children": [
        {"type": "check", "key": "stop", "value": true}, {"type": "action", "action": "aborting"}]}})");
    REQUIRE(reactive.ok());
    brain.set_tree(s, other, *reactive);
    const Entity bogus = scripted(s, "Bogus", "scripts/idle.luau");
    auto bad = ai::BehaviorTree::parse(R"({"root": {"type": "action", "action": "bogus"}})");
    REQUIRE(bad.ok());
    brain.set_tree(s, bogus, *bad);

    s.update_transforms();
    for (int i = 0; i < 3; ++i) sim.tick(s, 0.02f);
    brain.blackboard(s, other)->set("stop", true);
    for (int i = 0; i < 3; ++i) sim.tick(s, 0.02f);
    CHECK(s.world().get<scene::Name>(guard)->value == "Done:3:1");
    CHECK(s.world().get<scene::Name>(other)->value == "Aborted:aborting");
    CHECK(brain.blackboard(s, guard)->vec3("home")->z == 3.0f);
    CHECK(brain.blackboard(s, guard)->boolean("waved"));
    CHECK_FALSE(brain.blackboard(s, guard)->has("tmp"));
    const auto bogus_debug = brain.debug(s, bogus);
    REQUIRE(bogus_debug.has_value());
    CHECK(bogus_debug->nodes.at(0).status == ai::NodeStatus::Failure);
    bool reported = false;
    for (const auto& err : host->recent_errors()) reported |= err.find("task returned \"maybe\"") != std::string::npos;
    CHECK(reported);
    sim.tick(s, 0.02f);
    const ai::PerceptionState* ps = brain.perception(s, guard);
    REQUIRE(ps);
    CHECK(ps->heard);
    CHECK(ps->noise_position.z == doctest::Approx(-2.0f));

    // ai.query: a literal vector, an entity and a blackboard key as references.
    auto found = host->eval(R"lua(
local g = scene.find("Bogus")
g:bb_set("home", vector.create(1, 2, 3))
local p, score = ai.query(g, {radius = 4, rings = 1, tests = {
    {test = "distance", from = vector.create(10, 0, 0), prefer = "near"},
    {test = "distance", from = scene.find("Player"), min = 3}}})
assert(p and score, "a point")
local q = ai.query(g, {around = "home", radius = 0, tests = {}})
local none, why = ai.query(g, {tests = {{test = "distance", from = "ghost"}}})
assert(none == nil and string.find(why, "ghost"), why)
local empty, reason = ai.query(g, {radius = 1, tests = {{test = "distance", min = 50}}})
assert(empty == nil and reason == "no point passed the tests", reason)
assert(not pcall(ai.query, g, {generator = "sphere"}), "bad specs raise")
return {p.x, p.z, q.x, q.y, q.z}
)lua", &s);
    if (!found.ok()) FAIL_CHECK(found.error().message);
    REQUIRE(found.ok());
    CHECK((*found)[0].as_float() == doctest::Approx(4.0f)); // nearest to (10, 0, 0) on the 4 m ring
    CHECK((*found)[1].as_float() == doctest::Approx(0.0f).epsilon(0.01));
    CHECK((*found)[2].as_float() == doctest::Approx(1.0f));
    CHECK((*found)[3].as_float() == doctest::Approx(2.0f));
    CHECK((*found)[4].as_float() == doctest::Approx(3.0f));

    // Smart objects (ADR-2683): reserve, inspect and release a slot from Luau.
    const Entity chair = s.create("Chair");
    s.world().get<scene::Transform>(chair)->position = {0, 0, 5};
    ai::SmartObjectComponent so;
    so.activity = "sit";
    so.slots = {{1, 0, 0}};
    s.world().add<ai::SmartObjectComponent>(chair, so);
    s.update_transforms();
    auto seat = host->eval(R"lua(
local g, o = scene.find("Bogus"), scene.find("Player")
local chair = scene.find("Chair")
local p, obj, slot = ai.reserve_object(g, "sit")
assert(p and obj == chair and slot == 0, "reserved")
assert(ai.reservation(g).object == chair and ai.reservation(g).slot == 0)
local none, why = ai.reserve_object(o, "sit")
assert(none == nil and why == "no free slot", why)
assert(not ai.reserve_slot(o, chair, 0), "taken")
local slots = ai.object_slots(chair)
assert(#slots == 1 and slots[1].state == "reserved" and slots[1].user == g)
assert(ai.release_object(g) and not ai.release_object(g))
assert(ai.reservation(g) == nil)
assert(ai.reserve_slot(o, chair, 0) and not ai.reserve_slot(o, chair, 7))
assert(#ai.object_slots(g) == 0, "not a smart object")
return {p.x, p.z}
)lua", &s);
    if (!seat.ok()) FAIL_CHECK(seat.error().message);
    REQUIRE(seat.ok());
    CHECK((*seat)[0].as_float() == doctest::Approx(1.0f));
    CHECK((*seat)[1].as_float() == doctest::Approx(5.0f));
    REQUIRE(brain.smart_object_reservation(s, player));
    CHECK(brain.smart_object_reservation(s, player)->object == chair);

    // Without an AI system the queries are harmless and writes report an error.
    Scene bare;
    const Entity lone = bare.create("Lone");
    auto q = host->eval(R"lua(
local e = scene.find("Lone")
assert(not ai.available())
assert(e:bb_get("x") == nil and e:perception() == nil and next(e:blackboard()) == nil)
ai.report_noise(vector.create(0, 0, 0))
assert(ai.query(e, {}) == nil)
assert(ai.reserve_object(e, "sit") == nil and not ai.release_object(e) and ai.reservation(e) == nil)
return pcall(function() e:bb_set("x", 1) end)
)lua", &bare);
    REQUIRE(q.ok());
    CHECK(q->is_bool());
    CHECK_FALSE(q->as_bool());
    (void)lone;
}

TEST_CASE("script: sequencer playback control, state and on_sequence_event") {
    TempDir d("gamut_script_sequencer");
    script::register_components();
    gameplay::register_components();
    sequencer::register_components();
    d.write("seq/intro.vseq", R"({"duration": 0.3, "tracks": [
        {"type": "event", "target": "Door", "keys": [{"t": 0.1, "name": "open", "payload": "fast"}]},
        {"type": "event", "keys": [{"t": 0.2, "name": "done", "payload": "x"}]}]})");
    d.write("scripts/director.luau", R"lua(
local M = {}
function M:start()
    assert(sequencer.available(), "sequencer available")
    assert(self.entity:play_sequence("seq/intro.vseq"), "plays")
    assert(not self.entity:play_sequence("seq/missing.vseq"), "missing fails")
    assert(self.entity:play_sequence("seq/intro.vseq"), "plays again")
    self.entity:pause_sequence()
    assert(self.entity:sequence_state().paused, "paused")
    self.entity:pause_sequence(false)
    self.log = ""
end
function M:on_sequence_event(name, payload, player)
    assert(player == self.entity, "player")
    self.log ..= name .. "=" .. payload .. ";"
end
function M:update(dt)
    local st = self.entity:sequence_state()
    if st.finished and not self.reported then
        self.reported = true
        self.entity.name = "Finished:" .. self.log .. st.sequence
        assert(self.entity:seek_sequence(0.05))
        assert(self.entity:sequence_state().time > 0.04)
        self.entity:stop_sequence()
        assert(not self.entity:sequence_state().playing)
    end
end
return M
)lua");
    d.write("scripts/door.luau", R"lua(
local M = {}
function M:on_sequence_event(name, payload, player)
    self.entity.name = "Door:" .. name .. ":" .. payload .. ":" .. player.name
end
return M
)lua");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    sequencer::SequencerSystem seqs(sequencer::directory_loader(d.path));
    sequencer::add_sequencer_systems(sim, seqs);
    Scene s;
    const Entity director = scripted(s, "Director", "scripts/director.luau");
    s.world().add<sequencer::SequencePlayerComponent>(director, sequencer::SequencePlayerComponent{.play_on_start = false});
    const Entity door = s.create("Door", director);
    s.world().add<script::ScriptComponent>(door, script::ScriptComponent{.script = "scripts/door.luau"});
    for (int i = 0; i < 25; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(door)->value == "Door:open:fast:Director");
    CHECK(s.world().get<scene::Name>(director)->value == "Finished:open=fast;done=x;seq/intro.vseq");
    CHECK(seqs.stats().events == 2);

    // Without a sequencer the calls are harmless.
    Scene bare;
    bare.create("Lone");
    auto q = host->eval(R"lua(
local e = scene.find("Lone")
assert(not sequencer.available())
e:stop_sequence()
e:pause_sequence(true)
return not e:play_sequence() and not e:seek_sequence(1) and e:sequence_state() == nil
)lua", &bare);
    REQUIRE(q.ok());
    CHECK(q->as_bool());
}

TEST_CASE("script: root motion API reports world-space travel") {
    TempDir d("gamut_script_root_motion");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {}});
    animation::Clip walk{.name = "Walk", .duration = 1.0f};
    walk.channels.push_back({.node = 0, .path = animation::Path::Translation, .interpolation = animation::Interpolation::Linear,
                             .times = {0, 1}, .values = {0, 0, 0, 0, 0, 3}});
    set->clips.push_back(std::move(walk));
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    auto ctrl = animation::Controller::parse(R"({ "version": 1, "default_state": "Walk",
      "states": [ { "name": "Walk", "clip": "Walk", "root_motion": true } ] })");
    REQUIRE(ctrl.ok());
    anim.add_controller("anim/walker.vanim", ctrl.value());
    gameplay::Simulation sim;
    animation::add_animation_systems(sim, anim);
    Scene s;
    // The player turned to face +X; its child model reports motion for the player to apply.
    const Entity player = s.create("Player");
    s.world().get<Transform>(player)->rotation = math::Quat::axis_angle({0, 1, 0}, 1.5707963f);
    const Entity model_e = s.create("Model", player);
    s.create("Hips", model_e);
    auto& a = s.world().add<animation::AnimatorComponent>(model_e);
    a.model = model;
    a.controller = "anim/walker.vanim";
    a.apply_root_motion = false;
    auto before = host->eval(R"lua(local m = scene.find("Model"):root_motion() return { active = m.active })lua", &s);
    REQUIRE(before.ok());
    CHECK_FALSE(before.value()["active"].as_bool());
    for (int i = 0; i < 6; ++i) sim.tick(s, 0.1f);
    auto q = host->eval(R"lua(
local m = scene.find("Model"):root_motion()
return { active = m.active, applied = m.applied, x = m.position.x, z = m.position.z, yaw = m.yaw,
         none = scene.find("Player"):root_motion().active }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["active"].as_bool());
    CHECK_FALSE(q.value()["applied"].as_bool());
    CHECK(q.value()["x"].as_number() == doctest::Approx(0.3).epsilon(0.01)); // 3 m/s * 0.1 s, turned to +X
    CHECK(q.value()["z"].as_number() == doctest::Approx(0.0).epsilon(0.01));
    CHECK(q.value()["yaw"].as_number() == doctest::Approx(0.0));
    CHECK_FALSE(q.value()["none"].as_bool());
    CHECK(s.world().get<Transform>(model_e)->position.z == doctest::Approx(0.0));
}

TEST_CASE("script: root motion drives a character controller (docs/ANIMATION.md pattern)") {
    TempDir d("gamut_script_root_motion_cc");
    d.write("scripts/player.luau", R"lua(
local Player = {}
function Player:start() self.robot = scene.find("Model") end
function Player:update(dt)
    local m = self.robot:root_motion()
    self.root_velocity = (m.active and dt > 0) and m.position / dt or nil
end
function Player:fixed_update(dt)
    if self.root_velocity then self.entity:move_character(self.root_velocity) end
end
return Player
)lua");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {}});
    animation::Clip walk{.name = "Walk", .duration = 1.0f};
    walk.channels.push_back({.node = 0, .path = animation::Path::Translation, .interpolation = animation::Interpolation::Linear,
                             .times = {0, 1}, .values = {0, 0, 0, 0, 0, 3}});
    set->clips.push_back(std::move(walk));
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    auto ctrl = animation::Controller::parse(R"({ "version": 1, "default_state": "Walk",
      "states": [ { "name": "Walk", "clip": "Walk", "root_motion": true } ] })");
    REQUIRE(ctrl.ok());
    anim.add_controller("anim/walker.vanim", ctrl.value());
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    animation::add_animation_systems(sim, anim);
    physics::add_physics_systems(sim, *pw.value());
    Scene s;
    const Entity ground = s.create("Ground");
    s.world().get<Transform>(ground)->position = {0, -0.5f, 0};
    physics::ColliderComponent gc;
    gc.size = {40, 1, 40};
    s.world().add<physics::ColliderComponent>(ground, gc);
    const Entity player = scripted(s, "Player", "scripts/player.luau");
    s.world().add<physics::CharacterControllerComponent>(player, physics::CharacterControllerComponent{});
    const Entity model_e = s.create("Model", player);
    s.create("Hips", model_e);
    auto& a = s.world().add<animation::AnimatorComponent>(model_e);
    a.model = model;
    a.controller = "anim/walker.vanim";
    a.apply_root_motion = false;
    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60);
    // 2 s of a 3 m/s root-motion walk (one frame of latency); the model stays on its collider.
    CHECK(s.world().get<Transform>(player)->position.z == doctest::Approx(6.0f).epsilon(0.05));
    CHECK(s.world().get<Transform>(model_e)->position.z == doctest::Approx(0.0f));
}

TEST_CASE("script: IK targets from Luau (set_ik_target, ik_state, generic set)") {
    TempDir d("gamut_script_ik");
    animation::register_components();
    auto host = make_host(d);
    animation::AnimationSystem anim;
    gameplay::Simulation sim;
    animation::add_animation_systems(sim, anim);
    Scene s;
    const Entity hip = s.create("Hip");
    const Entity knee = s.create("Knee", hip);
    const Entity foot = s.create("Foot", knee);
    s.world().get<Transform>(hip)->position = {0, 2, 0};
    s.world().get<Transform>(hip)->rotation = math::Quat::axis_angle({1, 0, 0}, -0.2f);
    s.world().get<Transform>(knee)->position = {0, -1, 0};
    s.world().get<Transform>(knee)->rotation = math::Quat::axis_angle({1, 0, 0}, 0.4f);
    s.world().get<Transform>(foot)->position = {0, -1, 0};
    const Entity ball = s.create("Ball");
    s.world().get<Transform>(ball)->position = {-0.3f, 0.6f, 0.1f};
    s.world().add<animation::IkConstraintComponent>(foot);

    auto q = host->eval(R"lua(
local foot = scene.find("Foot")
assert(not scene.find("Hip"):set_ik_target(vector.create(0, 0, 0))) -- no IKConstraint there
assert(foot:set_ik_target(vector.create(0.3, 0.5, 0.1), 1))
return foot:ik_state().solver
)lua", &s);
    if (!q.ok()) FAIL(q.error().message);
    CHECK(q->as_string() == "two_bone");
    sim.tick(s, 0.02f);
    const math::Vec3 p = s.world_matrix(foot).transform_point({});
    CHECK(math::length(p - math::Vec3{0.3f, 0.5f, 0.1f}) < 1e-3f);

    auto r = host->eval(R"lua(
local foot = scene.find("Foot")
local st = foot:ik_state()
assert(st.reached and st.enabled and st.weight == 1)
foot:set_ik_target(scene.find("Ball"))
return true
)lua", &s);
    REQUIRE(r.ok());
    sim.tick(s, 0.02f);
    CHECK(math::length(s.world_matrix(foot).transform_point({}) - math::Vec3{-0.3f, 0.6f, 0.1f}) < 1e-3f);

    auto off = host->eval(R"lua(
local foot = scene.find("Foot")
foot:set_ik_target(nil)
local st = foot:ik_state()
foot:set("IKConstraint", { solver = "look_at", enabled = true, max_angle = 45 })
return { enabled = st.enabled, solver = foot:ik_state().solver, none = scene.find("Ball"):ik_state() == nil }
)lua", &s);
    REQUIRE(off.ok());
    CHECK_FALSE(off.value()["enabled"].as_bool());
    CHECK(off.value()["solver"].as_string() == "look_at");
    CHECK(off.value()["none"].as_bool());
}

TEST_CASE("script: animation layer weights (set_anim_layer_weight, anim_layer_weight, anim_controller().layers)") {
    TempDir d("gamut_script_anim_layers");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Hips", .parent = -1, .rest = {}});
    set->nodes.push_back({.name = "Spine", .parent = 0, .rest = {}});
    for (const auto& [n, x] : {std::pair{"Idle", 1.0f}, std::pair{"Aim", 5.0f}}) {
        animation::Clip c{.name = n, .duration = 1.0f};
        for (std::uint32_t node : {0u, 1u})
            c.channels.push_back({.node = node, .path = animation::Path::Translation,
                                  .interpolation = animation::Interpolation::Linear, .times = {0, 1},
                                  .values = {x, 0, 0, x, 0, 0}});
        set->clips.push_back(std::move(c));
    }
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    auto ctrl = animation::Controller::parse(R"({
      "states": [ { "name": "Idle", "clip": "Idle" } ],
      "layers": [ { "name": "Upper", "mask": ["Spine"], "states": [ { "name": "Aim", "clip": "Aim" } ] } ]
    })");
    REQUIRE(ctrl.ok());
    anim.add_controller("anim/hero.vanim", ctrl.value());
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    animation::add_animation_systems(sim, anim);
    Scene s;
    const Entity hero = s.create("Hero");
    s.create("Hips", hero);
    const Entity spine = s.create("Spine", s.children(hero).front());
    auto& a = s.world().add<animation::AnimatorComponent>(hero);
    a.model = model;
    a.controller = "anim/hero.vanim";
    sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Transform>(spine)->position.x == doctest::Approx(5.0f));
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local ok = h:set_anim_layer_weight("Upper", 0.5)
local bad = h:set_anim_layer_weight("Nope", 1)
local c = h:anim_controller()
return { ok = ok, bad = bad, w = h:anim_layer_weight("Upper"), none = h:anim_layer_weight("Nope") == nil,
         n = #c.layers, name = c.layers[1].name, state = c.layers[1].state, blend = c.layers[1].blend }
)lua", &s);
    if (!q.ok()) FAIL(q.error().message);
    CHECK(q.value()["ok"].as_bool());
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK(q.value()["w"].as_number() == doctest::Approx(0.5));
    CHECK(q.value()["none"].as_bool());
    CHECK(q.value()["n"].as_number() == doctest::Approx(1));
    CHECK(q.value()["name"].as_string() == "Upper");
    CHECK(q.value()["state"].as_string() == "Aim");
    CHECK(q.value()["blend"].as_string() == "override");
    sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Transform>(spine)->position.x == doctest::Approx(3.0f));
}

TEST_CASE("script: morph target weights (morph_targets, set_morph_weight, morph_weight)") {
    TempDir d("gamut_script_morphs");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Face", .parent = -1, .rest = {}});
    set->mesh_morphs.push_back({.names = {"Smile", "Blink"}, .defaults = {0.0f, 0.25f}});
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    animation::add_animation_systems(sim, anim);
    Scene s;
    const Entity face = s.create("Face");
    auto& mr = s.world().add<scene::MeshRendererComponent>(face);
    mr.mesh_asset = model;
    sim.tick(s, 1.0f / 60); // attaches the animation system to the scene
    auto q = host->eval(R"lua(
local f = scene.find("Face")
local names = f:morph_targets()
local a = f:set_morph_weight("Smile", 0.75)
local b = f:set_morph_weight(2, 0.5)
local bad = f:set_morph_weight("Frown", 1)
local zero = f:set_morph_weight(0, 1)
return { n = #names, first = names[1], a = a, b = b, bad = bad, zero = zero,
         smile = f:morph_weight(1), blink = f:morph_weight("Blink"), none = f:morph_weight("Frown") == nil }
)lua", &s);
    if (!q.ok()) FAIL(q.error().message);
    CHECK(q.value()["n"].as_number() == doctest::Approx(2));
    CHECK(q.value()["first"].as_string() == "Smile");
    CHECK(q.value()["a"].as_bool());
    CHECK(q.value()["b"].as_bool());
    CHECK_FALSE(q.value()["bad"].as_bool());
    CHECK_FALSE(q.value()["zero"].as_bool()); // indices are 1-based
    CHECK(q.value()["smile"].as_number() == doctest::Approx(0.75));
    CHECK(q.value()["blink"].as_number() == doctest::Approx(0.5));
    CHECK(q.value()["none"].as_bool());
    const auto* mw = s.world().get<animation::MorphWeightsComponent>(face);
    REQUIRE(mw);
    CHECK(mw->weights == std::vector<float>{0.75f, 0.5f});
}

TEST_CASE("script: plugins.call crosses to native plugin functions as JSON") {
    script::HostOptions o;
    std::string last_args;
    o.plugin_call = [&last_args](std::string_view name, std::string_view args) -> Result<std::string> {
        last_args = std::string(args);
        if (name == "demo.echo") return std::string(args);
        if (name == "demo.answer") return std::string(R"({"value":42,"tags":["a","b"]})");
        return make_error(ErrorCode::NotFound, "no plugin function '" + std::string(name) + "'");
    };
    o.plugin_has = [](std::string_view name) { return name == "demo.echo" || name == "demo.answer"; };
    auto host = script::ScriptHost::create(o);
    REQUIRE(host);
    auto r = (*host)->eval(R"(
        local e = plugins.call("demo.echo", { n = 3, list = { 1, 2 } })
        local a = plugins.call("demo.answer")
        return { n = e.n, second = e.list[2], value = a.value, tag = a.tags[2],
                 has = plugins.has("demo.echo"), missing = plugins.has("demo.nope") }
    )");
    REQUIRE(r.ok());
    CHECK(r->find("n")->as_number() == 3);
    CHECK(r->find("second")->as_number() == 2);
    CHECK(r->find("value")->as_number() == 42);
    CHECK(r->find("tag")->as_string() == "b");
    CHECK(r->find("has")->as_bool());
    CHECK_FALSE(r->find("missing")->as_bool());
    CHECK(last_args == "null"); // no argument -> JSON null
    auto missing = (*host)->eval(R"(return plugins.call("demo.nope"))");
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().message.find("no plugin function 'demo.nope'") != std::string::npos);

    // Without a plugin host, calls fail with a clear message and has() is false.
    auto bare = script::ScriptHost::create({});
    REQUIRE(bare);
    auto none = (*bare)->eval(R"(return plugins.has("demo.echo"))");
    if (!none.ok()) MESSAGE(none.error().message);
    REQUIRE(none.ok());
    CHECK_FALSE(none->as_bool());
    auto fails = (*bare)->eval(R"(return plugins.call("demo.echo"))");
    REQUIRE_FALSE(fails.ok());
    CHECK(fails.error().message.find("no native plugins are loaded") != std::string::npos);
}

TEST_CASE("script: gameplay events, tags, timers, attributes, abilities and items") {
    TempDir d("gamut_script_gameplay");
    d.write("scripts/sender.luau", R"lua(
local S = {}
function S:start()
    self.entity:add_tag("Team.Red")
    self.entity:start_timer("ping", 0.05)
end
function S:on_event(name, payload, sender)
    if name == "ping" then
        local r = scene.find("Receiver")
        events.emit("hit", { damage = 15 }, r)
        events.emit("announce", { text = "hello" })
    end
end
return S
)lua");
    d.write("scripts/receiver.luau", R"lua(
local R = {}
function R:on_event(name, payload, sender)
    local e = self.entity
    if name == "hit" then
        assert(sender ~= nil and sender:has_tag("Team"), "sender is tagged")
        e:modify_attribute("health", -payload.damage)
        e:apply_effect{ name = "burn", attribute = "health", magnitude = -1, duration = 0.5, period = 0.1, tag = "Status.Burning" }
    elseif name == "announce" then
        e:add_tag("Heard." .. payload.text)
        local ok, why = e:activate_ability{ name = "shout", cooldown = 2, cost = { stamina = 5 } }
        assert(ok and why == "activated")
        local again, why2 = e:activate_ability{ name = "shout", cooldown = 2 }
        assert(not again and why2 == "cooldown")
        e:add_item("coin", 3)
        assert(e:item_count("coin") == 3)
        assert(#scene.tagged("Team") == 1)
    end
end
return R
)lua");
    auto host = make_host(d);
    gameplay::Simulation sim;
    gameplay::add_builtin_systems(sim);
    script::add_script_systems(sim, *host);
    Scene s;
    (void)scripted(s, "Sender", "scripts/sender.luau");
    const Entity r = scripted(s, "Receiver", "scripts/receiver.luau");
    s.world().add<gameplay::AttributeSetComponent>(r).definition = "health = 100 [0..100]; stamina = 10";
    for (int i = 0; i < 30; ++i) sim.tick(s, 1.0f / 60);
    CHECK(gameplay::has_tag(s, r, "Heard.hello"));
    CHECK(gameplay::item_count(s, r, "coin") == 3);
    CHECK(*gameplay::attribute(s, r, "stamina") == doctest::Approx(5));
    CHECK(gameplay::ability_cooldown(s, r, "shout") > 1.0f);
    const float health = *gameplay::attribute(s, r, "health");
    CHECK(health < 85.0f); // hit plus burn ticks
    CHECK(health > 75.0f);
    for (int i = 0; i < 60; ++i) sim.tick(s, 1.0f / 60);
    CHECK_FALSE(gameplay::has_tag(s, r, "Status.Burning"));
    auto q = host->eval(R"lua(
local r = scene.find("Receiver")
return { left = r:timer_left("ping"), tags = #r:tags(), fx = r:effect("burn") == nil, hp = r:attribute("health") }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["fx"].as_bool());
    CHECK(q.value()["tags"].as_number() >= 2); // Heard.hello + Cooldown.shout

    // NaN, negative, fractional and huge numbers are handled without undefined casts (ADR-1399).
    auto odd = host->eval(R"lua(
local r = scene.find("Receiver")
local id = r:apply_effect{ name = "odd", max_stacks = 0/0, duration = 5 }
local bad = r:remove_effect(0/0) + r:remove_effect(-1) + r:remove_effect(1e300) + r:remove_effect(id + 0.5)
return { bad = bad, good = r:remove_effect(id) }
)lua", &s);
    if (!odd.ok()) MESSAGE(odd.error().message);
    REQUIRE(odd.ok());
    CHECK(odd.value()["bad"].as_number() == 0);
    CHECK(odd.value()["good"].as_number() == 1);

    // A stack size past uint32 (math.huge for "unlimited") is clamped, not cast out of range (ADR-1427).
    auto big = host->eval(R"lua(
local r = scene.find("Receiver")
return { gem = r:add_item("gem", 500, math.huge), ore = r:add_item("ore", 500, 5e9), dust = r:add_item("dust", 5, 0/0) }
)lua", &s);
    if (!big.ok()) MESSAGE(big.error().message);
    REQUIRE(big.ok());
    CHECK(big.value()["gem"].as_number() == 500);
    CHECK(big.value()["ore"].as_number() == 500);
    CHECK(big.value()["dust"].as_number() == 5);
    const auto* inv = s.world().get<gameplay::InventoryComponent>(r);
    REQUIRE(inv != nullptr);
    const auto slots = [&](std::string_view item) {
        return std::count_if(inv->slots.begin(), inv->slots.end(), [&](const gameplay::ItemStack& st) { return st.item == item; });
    };
    CHECK(slots("gem") == 1);
    CHECK(slots("ore") == 1);
}

TEST_CASE("script: water queries and floating body state") {
    TempDir d("gamut_script_water");
    d.write("scripts/float.luau", R"lua(
local F = {}
function F:on_event(name, payload, sender)
    if name == "water_entered" then
        self.entity.name = "Float:entered:" .. sender.name
    end
end
return F
)lua");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    auto& world = *pw.value();
    gameplay::Simulation sim;
    gameplay::add_builtin_systems(sim);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, world);
    Scene s;
    const Entity pool = s.create("Pool");
    auto& w = s.world().add<gameplay::WaterComponent>(pool);
    w.size = {20, 20};
    w.wave_height = 0;
    w.current = {0.5f, 0};
    const Entity box = scripted(s, "Float", "scripts/float.luau");
    s.world().get<Transform>(box)->position = {0, 1, 0};
    physics::ColliderComponent bc;
    bc.size = {1, 1, 1};
    s.world().add<physics::ColliderComponent>(box, bc);
    physics::RigidBodyComponent rb;
    rb.mass = 500;
    s.world().add<physics::RigidBodyComponent>(box, rb);
    for (int i = 0; i < 240; ++i) sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<scene::Name>(box)->value == "Float:entered:Pool");
    auto q = host->eval(R"lua(
local q = water.query(vector.create(1, -2, 1))
local st = scene.find("Float:entered:Pool"):water_state()
return { surface = q.surface, depth = q.depth, ny = q.normal.y, cx = q.current.x, name = q.water.name,
         h = water.height(2, 2), none = water.query(vector.create(50, 0, 0)) == nil and water.height(50, 0) == nil,
         sub = st.submerged, sw = st.water.name }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["surface"].as_number() == doctest::Approx(0.0).epsilon(1e-6).scale(1));
    CHECK(q.value()["depth"].as_number() == doctest::Approx(2.0));
    CHECK(q.value()["ny"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["cx"].as_number() == doctest::Approx(0.5));
    CHECK(q.value()["name"].as_string() == "Pool");
    CHECK(q.value()["h"].as_number() == doctest::Approx(0.0).epsilon(1e-6).scale(1));
    CHECK(q.value()["none"].as_bool());
    CHECK(q.value()["sub"].as_number() == doctest::Approx(0.5).epsilon(0.2));
    CHECK(q.value()["sw"].as_string() == "Pool");
}

TEST_CASE("script: spline.length, spline.sample and spline.closest (ADR-0596)") {
    TempDir d("gamut_script_spline");
    auto host = make_host(d);
    Scene s;
    const Entity track = s.create("Track");
    auto& sc = s.world().add<gameplay::SplineComponent>(track);
    sc.points = {{0, 0, 0}, {0, 0, -10}, {10, 0, -10}};
    sc.type = gameplay::SplineType::Linear;
    s.world().get<Transform>(track)->position = {0, 2, 0};
    s.create("Plain");
    s.update_transforms();
    auto q = host->eval(R"lua(
local t = scene.find("Track")
local a = spline.sample(t, 13)
local c = spline.closest(t, vector.create(4, 7, -14))
return { len = spline.length(t), ax = a.position.x, ay = a.position.y, az = a.position.z, tx = a.tangent.x,
         ad = a.distance, cx = c.position.x, cz = c.position.z, cd = c.distance, uy = c.up.y,
         none = spline.length(scene.find("Plain")) == nil and spline.sample(scene.find("Plain"), 1) == nil }
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q.value()["len"].as_number() == doctest::Approx(20.0));
    CHECK(q.value()["ax"].as_number() == doctest::Approx(3.0));
    CHECK(q.value()["ay"].as_number() == doctest::Approx(2.0));
    CHECK(q.value()["az"].as_number() == doctest::Approx(-10.0));
    CHECK(q.value()["tx"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["ad"].as_number() == doctest::Approx(13.0));
    CHECK(q.value()["cx"].as_number() == doctest::Approx(4.0));
    CHECK(q.value()["cz"].as_number() == doctest::Approx(-10.0));
    CHECK(q.value()["cd"].as_number() == doctest::Approx(14.0));
    CHECK(q.value()["uy"].as_number() == doctest::Approx(1.0));
    CHECK(q.value()["none"].as_bool());
}

TEST_CASE("script: profiler.set, add, get and scope (ADR-0602)") {
    profiler::counters_clear();
    TempDir d("gamut_script_profiler");
    {
        auto host = make_host(d);
        auto q = host->eval(R"lua(
profiler.set("enemies", 12)
profiler.add("spawns")
profiler.add("spawns", 2)
local a, b = profiler.scope("ai", function(x, y) return x + y, x * y end, 3, 4)
local bad = pcall(profiler.set, "", 1)
local inf = pcall(profiler.set, "x", math.huge)
return { e = profiler.get("enemies"), s = profiler.get("spawns"), a = a, b = b,
         none = profiler.get("missing") == nil, bad = bad, inf = inf }
)lua");
        REQUIRE(q.ok());
        CHECK(q.value()["e"].as_number() == doctest::Approx(12));
        CHECK(q.value()["s"].as_number() == doctest::Approx(3));
        CHECK(q.value()["a"].as_number() == doctest::Approx(7));
        CHECK(q.value()["b"].as_number() == doctest::Approx(12));
        CHECK(q.value()["none"].as_bool());
        CHECK_FALSE(q.value()["bad"].as_bool());
        CHECK_FALSE(q.value()["inf"].as_bool());
        CHECK(profiler::counter_get("enemies"));
        auto err = host->eval(R"lua(profiler.scope("boom", function() error("x") end))lua");
        CHECK_FALSE(err.ok()); // errors pass through and the zone still closes
    }
    // The host removes its counters when it goes.
    CHECK_FALSE(profiler::counter_get("enemies"));
    CHECK_FALSE(profiler::counter_get("spawns"));
}

TEST_CASE("script: lip sync (speak, is_speaking, speech, stop_speaking)") {
    TempDir d("gamut_script_lipsync");
    auto host = make_host(d);
    auto set = std::make_shared<animation::AnimationSet>();
    set->nodes.push_back({.name = "Head", .parent = -1, .rest = {}});
    set->mesh_morphs.push_back({.names = {"jawOpen", "mouthClose", "mouthPucker"}, .defaults = {0.0f, 0.0f, 0.0f}});
    const Uuid model = Uuid::generate();
    animation::AnimationSystem anim;
    anim.add_set(model, set);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    animation::add_animation_systems(sim, anim);
    Scene s;
    const Entity hero = s.create("Hero");
    const Entity head = s.create("Head", hero);
    s.world().add<scene::MeshRendererComponent>(head).mesh_asset = model;
    sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local ok = h:speak("Hello, how are you?")
local sp = h:speech()
return { ok = ok, speaking = h:is_speaking(), duration = sp.duration, phonemes = sp.phonemes,
         none = scene.find("Head"):speech() == nil }
)lua", &s);
    if (!q.ok()) FAIL(q.error().message);
    CHECK(q.value()["ok"].as_bool());
    CHECK(q.value()["speaking"].as_bool());
    CHECK(q.value()["duration"].as_number() > 0.5);
    CHECK(q.value()["phonemes"].as_string().starts_with("HH AH L OW"));
    CHECK(q.value()["none"].as_bool());
    float jaw = 0;
    for (int i = 0; i < 30; ++i) {
        sim.tick(s, 1.0f / 60);
        jaw = std::max(jaw, anim.morph_weight(s, head, "jawOpen").value_or(0.0f));
    }
    CHECK(jaw > 0.3f);
    auto r = host->eval(R"lua(
local h = scene.find("Hero")
h:stop_speaking()
return { speaking = h:is_speaking(), fit = h:speak("Hi", 2) and h:speech().duration }
)lua", &s);
    if (!r.ok()) FAIL(r.error().message);
    CHECK_FALSE(r.value()["speaking"].as_bool());
    CHECK(r.value()["fit"].as_number() == doctest::Approx(2.0));
}

TEST_CASE("script: entity:speak follows a voice clip or the entity's AudioSource (ADR-0395)") {
    TempDir d("gamut_script_lipsync_voice");
    // 0.4 s tone, 0.3 s silence, 0.4 s tone at 16 kHz: 1.1 s with two phrases.
    constexpr std::uint32_t rate = 16000;
    std::vector<float> pcm(static_cast<std::size_t>(rate * 1.1));
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        const float t = static_cast<float>(i) / rate;
        if (t < 0.4f || t >= 0.7f) pcm[i] = 0.4f * std::sin(t * 2.0f * 3.14159265f * 220.0f);
    }
    REQUIRE(audio::write_wav(d.path / "line.wav", pcm.data(), pcm.size(), 1, rate).ok());
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    Scene s;
    s.create("Hero");
    s.world().add<audio::AudioSourceComponent>(s.create("Radio")).clip = "line.wav";
    s.create("Mute");
    sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local h = scene.find("Hero")
local ok = h:speak("", { voice = "line.wav", play = false })
local a = h:speech()
local r = scene.find("Radio")
local ok2 = r:speak("Hello there", { voice = true, play = false })
local b = r:speech()
local ok3 = h:speak("Hi", { voice = "missing.wav", duration = 2 })
local c = h:speech()
local err = not pcall(function() scene.find("Mute"):speak("Hi", { voice = true }) end)
local badbus = not pcall(function() h:speak("Hi", { bus = "Nope" }) end)
return { ok = ok, voiced = a.voiced, dur = a.duration, ok2 = ok2, voiced2 = b.voiced, dur2 = b.duration,
         ok3 = ok3, voiced3 = c.voiced, dur3 = c.duration, err = err, badbus = badbus }
)lua", &s);
    if (!q.ok()) FAIL(q.error().message);
    const auto& v = q.value();
    CHECK(v["ok"].as_bool());
    CHECK(v["voiced"].as_bool());
    CHECK(v["dur"].as_number() == doctest::Approx(1.1).epsilon(0.05));
    CHECK(v["ok2"].as_bool());
    CHECK(v["voiced2"].as_bool());
    CHECK(v["dur2"].as_number() == doctest::Approx(1.1).epsilon(0.05));
    // An unreadable clip still lip-syncs from the text, fitted to `duration`.
    CHECK(v["ok3"].as_bool());
    CHECK_FALSE(v["voiced3"].as_bool());
    CHECK(v["dur3"].as_number() == doctest::Approx(2.0));
    CHECK(v["err"].as_bool());
    CHECK(v["badbus"].as_bool());
}

TEST_CASE("script: conversations (entity:talk, is_talking, dialogue.get/set/active/stop/check)") {
    TempDir d("gamut_script_dialogue");
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    Scene s;
    const Entity player = s.create("Player");
    gameplay::add_tag(s, player, "Player");
    const Entity npc = s.create("Guard");
    s.world().get<Transform>(npc)->position = {50, 0, 0}; // far away: talk() ignores range
    auto& cv = s.world().add<script::ConversationComponent>(npc);
    cv.script = "Guard: Hello {name}.\n<<if met>>\nGuard: Again?\n<<endif>>\n<<set met = true>>\n";
    cv.text_speed = 0;
    sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local g = scene.find("Guard")
dialogue.set("name", "Ada")
local ok, err = dialogue.check("A: hi\n-> nowhere")
return { started = g:talk(), again = g:talk(), name = dialogue.get("name"), ok = ok, err = err,
         none = scene.find("Player"):talk(), good = dialogue.check("A: hi") }
)lua", &s);
    if (!q.ok()) FAIL(q.error().message);
    CHECK(q.value()["started"].as_bool());
    CHECK(q.value()["again"].as_bool()); // still only requested
    CHECK(q.value()["name"].as_string() == "Ada");
    CHECK_FALSE(q.value()["ok"].as_bool());
    CHECK(q.value()["err"].as_string().find("line 2") != std::string::npos);
    CHECK_FALSE(q.value()["none"].as_bool());
    CHECK(q.value()["good"].as_bool());
    sim.tick(s, 1.0f / 60);
    CHECK(s.world().get<script::ConversationComponent>(npc)->talking);
    auto r = host->eval(R"lua(
local a = dialogue.active()
return { active = a ~= nil and a.name == "Guard", talking = scene.find("Guard"):is_talking() }
)lua", &s);
    if (!r.ok()) FAIL(r.error().message);
    CHECK(r.value()["active"].as_bool());
    CHECK(r.value()["talking"].as_bool());
    REQUIRE(host->eval("dialogue.stop()", &s).ok());
    sim.tick(s, 1.0f / 60);
    CHECK_FALSE(s.world().get<script::ConversationComponent>(npc)->talking);
    auto t = host->eval(R"lua(return { met = dialogue.get("met"), active = dialogue.active() == nil })lua", &s);
    if (!t.ok()) FAIL(t.error().message);
    CHECK(t.value()["active"].as_bool());
    CHECK(t.value()["met"].is_null()); // stopped before <<set met>>
}

TEST_CASE("script: world.* reports streamed cells and on_cell_loaded/on_cell_unloaded fire (ADR-0472)") {
    TempDir d("gamut_script_world");
    world::register_components();
    world::WorldDesc desc;
    desc.name = "Line";
    desc.load_radius = 60.0f;
    desc.unload_margin = 20.0f;
    std::vector<Uuid> props;
    for (int i = 0; i < 2; ++i) {
        Scene cs;
        const Entity p = cs.create("prop_" + std::to_string(i));
        cs.world().get<Transform>(p)->position = {100.0f * static_cast<float>(i) + 50.0f, 0, 0};
        props.push_back(cs.uuid(p));
        world::CellDesc c;
        c.id = Uuid::generate();
        c.name = "cell_" + std::to_string(i);
        c.scene = "cells/" + c.name + ".vscene";
        c.bounds.min = {100.0f * static_cast<float>(i), -10, -50};
        c.bounds.max = {100.0f * static_cast<float>(i + 1), 10, 50};
        std::filesystem::create_directories(d.path / "cells");
        REQUIRE(cs.save_file(d.path / c.scene).ok());
        desc.cells.push_back(std::move(c));
    }
    d.write("scripts/watch.luau", R"lua(
local M = {}
function M:start() self.log = {} end
function M:on_cell_loaded(name, id)
    assert(#id == 36 and world.is_loaded(name) and world.state(id) == "active")
    table.insert(self.log, "+" .. name)
end
function M:on_cell_unloaded(name, id)
    assert(not world.is_loaded(name))
    table.insert(self.log, "-" .. name)
end
function M:update() self.entity.name = table.concat(self.log, ",") end
return M
)lua");
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    script::add_script_systems(sim, *host);
    Scene s;
    const Entity watcher = scripted(s, "Watcher", "scripts/watch.luau");
    s.create("Ground");

    // No world bound: the API answers without errors.
    auto none = host->eval(R"lua(
return not world.available() and world.name() == nil and #world.cells() == 0 and world.stats() == nil
   and world.state("cell_0") == nil and not world.is_loaded("cell_0") and world.cell_at(vector.create(1, 0, 1)) == nil
)lua", &s);
    REQUIRE(none.ok());
    CHECK(none->as_bool());

    world::WorldStreamer st(desc, d.path);
    world::bind(s, &st);
    const std::vector<world::StreamingSource> near0{world::StreamingSource{{50, 0, 0}, 1.0f}};
    sim.tick(s, 0.02f); // scripts start before any cell event
    st.update(s, near0); // cell_0 active, cell_1 (50 away) waiting
    sim.tick(s, 0.02f);
    st.update(s, near0); // cell_1 active
    sim.tick(s, 0.02f);
    sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(watcher)->value == "+cell_0,+cell_1");

    auto q = host->eval(R"lua(
local cells = world.cells()
assert(#cells == 2 and cells[1].name == "cell_0" and cells[1].state == "active" and cells[1].entities == 1)
assert(cells[2].min.x == 100 and cells[2].max.x == 200)
local name, id = world.cell_at(vector.create(150, 0, 0))
assert(name == "cell_1" and id == cells[2].id)
assert(world.cell_at(vector.create(500, 0, 0)) == nil)
local prop = scene.find("prop_1")
assert(world.cell_of(prop) == "cell_1")
assert(world.cell_of(scene.find("Ground")) == nil)
local st = world.stats()
assert(st.active == 2 and st.loads == 2 and st.entities == 2)
assert(not pcall(world.state, "nope"))
return world.available() and world.name() == "Line"
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q->as_bool());

    // Far away: both cells unload, and each event is delivered exactly once.
    st.update(s, std::vector<world::StreamingSource>{world::StreamingSource{{5000, 0, 0}, 1.0f}});
    sim.tick(s, 0.02f);
    sim.tick(s, 0.02f);
    const std::string log = s.world().get<scene::Name>(watcher)->value; // unload order is not specified
    CHECK((log == "+cell_0,+cell_1,-cell_0,-cell_1" || log == "+cell_0,+cell_1,-cell_1,-cell_0"));
    CHECK(st.events().size() == 4);
    CHECK(st.events().back().id == 4);
    world::bind(s, nullptr);
    CHECK(world::streamer_of(s) == nullptr);
}

TEST_CASE("script: world.pin and world.set_layer drive the streamer (ADR-0713)") {
    TempDir d("gamut_script_world_control");
    world::register_components();
    world::WorldDesc desc;
    desc.name = "Line";
    desc.load_radius = 60.0f;
    desc.layers = {{"night", false}};
    for (int i = 0; i < 3; ++i) {
        Scene cs;
        const Entity p = cs.create("prop_" + std::to_string(i));
        cs.world().get<Transform>(p)->position = {100.0f * static_cast<float>(i) + 50.0f, 0, 0};
        world::CellDesc c;
        c.id = Uuid::generate();
        c.name = "cell_" + std::to_string(i);
        c.scene = "cells/" + c.name + ".vscene";
        c.bounds.min = {100.0f * static_cast<float>(i), -10, -50};
        c.bounds.max = {100.0f * static_cast<float>(i + 1), 10, 50};
        if (i == 1) c.layers = {"night"};
        std::filesystem::create_directories(d.path / "cells");
        REQUIRE(cs.save_file(d.path / c.scene).ok());
        desc.cells.push_back(std::move(c));
    }
    auto host = make_host(d);
    Scene s;
    // No world bound: control calls answer false/nil/{} without errors.
    auto none = host->eval(R"lua(
return not world.pin("cell_0") and not world.unpin("cell_0") and not world.is_pinned("cell_0")
   and not world.set_layer("night", true) and world.layer("night") == nil and #world.layers() == 0
)lua", &s);
    REQUIRE(none.ok());
    CHECK(none->as_bool());

    world::WorldStreamer st(desc, d.path);
    world::bind(s, &st);
    auto setup = host->eval(R"lua(
local layers = world.layers()
assert(#layers == 1 and layers[1].name == "night" and layers[1].enabled == false)
assert(world.layer("night") == false and world.layer("day") == nil)
assert(not pcall(world.set_layer, "day", true))
assert(not pcall(world.set_layer, "night"))
assert(not pcall(world.pin, "nope"))
assert(world.pin("cell_2") and world.is_pinned("cell_2"))
local cells = world.cells()
assert(cells[2].layers[1] == "night" and #cells[1].layers == 0 and cells[3].pinned)
return world.set_layer("night", true) and world.layer("night")
)lua", &s);
    if (!setup.ok()) MESSAGE(setup.error().message);
    REQUIRE(setup.ok());
    CHECK(setup->as_bool());
    for (int i = 0; i < 3; ++i) st.update(s, {}); // no sources: only the pin loads
    CHECK(st.state(desc.cells[2].id) == world::CellState::Active);
    CHECK(st.state(desc.cells[0].id) == world::CellState::Unloaded);
    const std::vector<world::StreamingSource> mid{world::StreamingSource{{150, 0, 0}, 1.0f}};
    for (int i = 0; i < 3; ++i) st.update(s, mid);
    CHECK(st.state(desc.cells[1].id) == world::CellState::Active);

    auto off = host->eval(R"lua(return world.set_layer("night", false) and world.unpin("cell_2"))lua", &s);
    REQUIRE(off.ok());
    st.update(s, std::vector<world::StreamingSource>{world::StreamingSource{{50, 0, 0}, 1.0f}});
    CHECK(st.state(desc.cells[1].id) == world::CellState::Unloaded);
    CHECK(st.state(desc.cells[2].id) == world::CellState::Unloaded);
    CHECK(st.state(desc.cells[0].id) == world::CellState::Active);
    world::bind(s, nullptr);
}

TEST_CASE("script: a script sends a car to a destination and traffic.* queries the roads (ADR-0473)") {
    TempDir d("gamut_script_traffic");
    traffic::register_components();
    d.write("scripts/taxi.luau", R"lua(
local M = {}
function M:start()
    assert(traffic.available())
    local road = traffic.nearest_road(vector.create(150, 0, 140))
    assert(road and road.speed_limit > 0 and road.light ~= nil and road.travel_time > 0)
    self.eta = traffic.route_time(self.entity.position, vector.create(150, 0, 140))
    assert(self.eta and self.eta > 0)
    self.entity:set("TrafficAgent", {route = true, destination = {150, 0, 140}})
end
function M:on_event(name, payload)
    if name == "traffic_arrived" then self.entity.name = "Arrived:" .. tostring(payload.lane) end
end
return M
)lua");
    auto host = make_host(d);
    Scene s;
    // No traffic: the queries answer nil.
    auto none = host->eval(R"lua(
return not traffic.available() and traffic.stats() == nil and traffic.nearest_road(vector.create(0, 0, 0)) == nil
   and traffic.route_time(vector.create(0, 0, 0), vector.create(1, 0, 1)) == nil
)lua", &s);
    if (!none.ok()) MESSAGE(none.error().message);
    REQUIRE(none.ok());
    CHECK(none->as_bool());

    traffic::set_traffic_graph(s, std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(traffic::grid_network(4, 4, 100.0f))));
    const auto cars = traffic::spawn_traffic(s, 1, 9);
    REQUIRE(cars.size() == 1);
    auto& sc = s.world().add<ScriptComponent>(cars[0]);
    sc.script = "scripts/taxi.luau";
    gameplay::Simulation sim(1.0f / 30.0f);
    script::add_script_systems(sim, *host);
    sim.add_system("traffic", gameplay::Phase::Update, [](Scene& sc2, const gameplay::FrameTime& t) {
        traffic::update_traffic(sc2, static_cast<float>(t.dt));
    });
    for (int f = 0; f < 30 * 300 && !s.world().get<traffic::TrafficAgentComponent>(cars[0])->arrived; ++f) sim.tick(s, 1.0f / 30.0f);
    for (int f = 0; f < 3; ++f) sim.tick(s, 1.0f / 30.0f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    const auto* c = s.world().get<traffic::TrafficAgentComponent>(cars[0]);
    REQUIRE(c->arrived);
    CHECK(s.world().get<scene::Name>(cars[0])->value.starts_with("Arrived:"));
    auto q = host->eval(R"lua(
local st = traffic.stats()
return st.agents == 1 and st.routed == 1
)lua", &s);
    REQUIRE(q.ok());
    CHECK(q->as_bool());
}

TEST_CASE("script: traffic.signals, traffic.set_signal_timing and traffic.spawn (ADR-1436)") {
    TempDir d("gamut_script_traffic_control");
    traffic::register_components();
    auto host = make_host(d);
    Scene s;
    // No traffic: nothing to list, retime or spawn on.
    auto none = host->eval(R"lua(
return traffic.signals() == nil and traffic.set_signal_timing(20) == 0 and #traffic.spawn(5) == 0
)lua", &s);
    if (!none.ok()) MESSAGE(none.error().message);
    REQUIRE(none.ok());
    CHECK(none->as_bool());

    // The network lives under a frame entity moved 1000 m along X: positions come back in world space.
    const Entity frame = s.create("City");
    s.world().get<scene::Transform>(frame)->position = {1000, 0, 0};
    const Entity car_body = s.create("Car Body");
    traffic::set_traffic_graph(s, std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(traffic::grid_network(3, 3, 60.0f))),
                               frame);
    auto q = host->eval(R"lua(
local list = traffic.signals()
assert(#list == 5, "five signalled intersections")
for _, sg in list do
    assert(math.abs(sg.position.x - 1000) < 130, "world-space position " .. tostring(sg.position))
    assert(sg.phases >= 2 and sg.green > 0 and sg.amber >= 0 and sg.all_red >= 0)
    assert(sg.plan == "split")
    assert(math.abs(sg.cycle - sg.phases * (sg.green + sg.amber + sg.all_red)) < 1e-3)
end
-- One intersection, then all of them; nil keeps amber and all-red.
assert(traffic.set_signal_timing(25, nil, nil, list[1].node) == 1)
local one = traffic.signals()[1]
assert(one.green == 25 and one.amber == list[1].amber and one.all_red == list[1].all_red)
assert(traffic.set_signal_timing(8, 2, 0.5) == 5)
for _, sg in traffic.signals() do assert(sg.green == 8 and sg.amber == 2 and sg.all_red == 0.5) end
assert(traffic.set_signal_timing(0) == 5 and traffic.signals()[1].green == 1, "green is clamped to 1 s")
assert(not pcall(traffic.set_signal_timing, 0 / 0), "NaN green is refused")
assert(not pcall(traffic.set_signal_timing, 10, math.huge), "infinite amber is refused")
-- Spawning: children of the network's frame, each with a copy of the template.
local body = scene.find("Car Body")
local cars = traffic.spawn(4, { seed = 7, template = body })
assert(#cars == 4)
for _, car in cars do
    assert(car.parent == scene.find("City"), "cars are children of the network entity")
    local kids = car:children()
    assert(#kids == 1 and kids[1].name == "Car Body")
end
assert(not pcall(traffic.spawn, 10001), "at most 10000 cars per call")
assert(not pcall(traffic.spawn, 1, { template = 12345 }), "the template must be a live entity")
return true
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q->as_bool());
    CHECK(s.world().alive(car_body)); // the template itself is left as it was
    std::size_t agents = 0;
    s.world().each<traffic::TrafficAgentComponent>([&](const traffic::TrafficAgentComponent&) { ++agents; });
    CHECK(agents == 4);
}

TEST_CASE("script: traffic.signals reports protected-turn plans and retimes their turns (ADR-1703)") {
    TempDir d("gamut_script_traffic_protected");
    traffic::register_components();
    auto host = make_host(d);
    Scene s;
    traffic::LaneGraphSettings ls;
    ls.protected_turns = true;
    traffic::set_traffic_graph(s, std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(traffic::grid_network(3, 3, 60.0f, 2), ls)));
    auto q = host->eval(R"lua(
local list = traffic.signals()
assert(#list == 5)
for _, sg in list do
    assert(sg.plan == "protected", sg.plan)
    assert(sg.turn_green == 6)
    assert(sg.cycle < sg.phases * (sg.green + sg.amber + sg.all_red), "turn phases are shorter than through ones")
end
assert(traffic.set_signal_timing(10, nil, nil, nil, 4) == 5)
for _, sg in traffic.signals() do assert(sg.green == 10 and sg.turn_green == 4) end
assert(traffic.set_signal_timing(10) == 5 and traffic.signals()[1].turn_green == 4, "nil keeps the turn green")
assert(not pcall(traffic.set_signal_timing, 10, nil, nil, nil, 0 / 0), "NaN turn green is refused")
return true
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q->as_bool());
}

TEST_CASE("script: traffic.signals reports permissive plans (ADR-1704)") {
    TempDir d("gamut_script_traffic_permissive");
    traffic::register_components();
    auto host = make_host(d);
    Scene s;
    traffic::LaneGraphSettings ls;
    ls.permissive_turns = true;
    traffic::set_traffic_graph(s, std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(traffic::grid_network(3, 3, 60.0f), ls)));
    auto q = host->eval(R"lua(
for _, sg in traffic.signals() do assert(sg.plan == "permissive" and sg.phases == 2, sg.plan) end
return true
)lua", &s);
    if (!q.ok()) MESSAGE(q.error().message);
    REQUIRE(q.ok());
    CHECK(q->as_bool());
}

TEST_CASE("script: traffic.signals reports actuated signals (ADR-1706)") {
    TempDir d("gamut_script_traffic_actuated");
    traffic::register_components();
    auto host = make_host(d);
    for (const bool actuated : {false, true}) {
        Scene s;
        traffic::LaneGraphSettings ls;
        ls.actuated = actuated;
        traffic::set_traffic_graph(s, std::make_shared<traffic::LaneGraph>(traffic::build_lane_graph(traffic::grid_network(3, 3, 60.0f), ls)));
        auto q = host->eval(R"lua(
local n, on = 0, 0
for _, sg in traffic.signals() do
  n = n + 1
  if sg.actuated then on = on + 1 end
end
return n > 0 and (on == 0 and 0 or (on == n and 1 or -1))
)lua", &s);
        if (!q.ok()) MESSAGE(q.error().message);
        REQUIRE(q.ok());
        CHECK(q->as_number() == (actuated ? 1.0 : 0.0));
    }
}

TEST_CASE("script: accessibility settings, subtitles, announcements and names (ADR-0609)") {
    gameui::register_components();
    TempDir d("gamut_script_access");
    auto host = make_host(d);
    Scene s;
    const Entity c = s.create("Canvas");
    s.world().add<gameui::UiCanvasComponent>(c);
    const Entity b = s.create("Play", c);
    s.world().add<gameui::UiRectComponent>(b);
    s.world().add<gameui::UiButtonComponent>(b);
    s.world().add<gameui::UiAccessibleComponent>(b).name = "Start";
    auto q = host->eval(R"lua(
local before = accessibility.settings()
local now = accessibility.set{ text_scale = 1.5, color_vision = "deuteranopia", subtitles = false }
local bad_key = pcall(accessibility.set, { colour = 1 })
local bad_mode = pcall(accessibility.set, { color_vision = "purple" })
local bad_type = pcall(accessibility.set, { text_scale = "big" })
local clamped = accessibility.set{ text_scale = 10 }.text_scale
local id = accessibility.subtitle("Over here!", 3, "Mira")
accessibility.subtitle("Second")
local removed = accessibility.clear_subtitles(id)
accessibility.announce("Checkpoint")
return { before = before.text_scale, scale = now.text_scale, mode = now.color_vision, subs = now.subtitles,
         filter = now.color_filter, bad_key = bad_key, bad_mode = bad_mode, bad_type = bad_type,
         clamped = clamped, removed = removed, name = accessibility.name(scene.find("Play")) }
)lua",
                        &s);
    REQUIRE(q.ok());
    const auto& v = q.value();
    CHECK(v["before"].as_number() == doctest::Approx(1.0));
    CHECK(v["scale"].as_number() == doctest::Approx(1.5));
    CHECK(v["mode"].as_string() == "deuteranopia");
    CHECK_FALSE(v["subs"].as_bool(true));
    CHECK(v["filter"].as_string() == "correct");
    CHECK_FALSE(v["bad_key"].as_bool(true));
    CHECK_FALSE(v["bad_mode"].as_bool(true));
    CHECK_FALSE(v["bad_type"].as_bool(true));
    CHECK(v["clamped"].as_number() == doctest::Approx(3.0));
    CHECK(v["removed"].as_bool());
    CHECK(v["name"].as_string() == "Start, button");
    CHECK(gameui::accessibility(s).color_vision == gameui::ColorVision::Deuteranopia);
    REQUIRE(gameui::subtitles(s).size() == 1);
    CHECK(gameui::subtitles(s)[0].text == "Second");
    CHECK(gameui::take_announcements(s) == std::vector<std::string>{"Checkpoint"});
}

TEST_CASE("script: ui.safe_area follows the safe insets the host sets (ADR-1155)") {
    TempDir d("gamut_script_safe_area");
    d.write("scripts/safe.luau", R"lua(
local Safe = {}
function Safe:update(dt)
    local a = ui.safe_area()
    self.entity.name = a.x .. "," .. a.y .. "," .. a.width .. "," .. a.height
end
return Safe
)lua");
    Scene s;
    script::register_components();
    const Entity e = scripted(s, "Safe", "scripts/safe.luau");
    auto host = make_host(d);
    gameplay::Simulation sim;
    script::add_script_systems(sim, *host);
    gameui::set_screen_size(s, {1179, 2556});
    sim.tick(s, 0.016f);
    CHECK(s.world().get<scene::Name>(e)->value == "0,0,1179,2556");
    gameui::set_safe_insets(s, {0, 177, 0, 102});
    sim.tick(s, 0.016f);
    CHECK(s.world().get<scene::Name>(e)->value == "0,177,1179,2277");
}
TEST_CASE("script: terrain.set_paint_detail resamples a run-time copy; terrain.reset restores the saved detail (ADR-1295)") {
    TempDir d("gamut_script_terrain_detail");
    script::register_components();
    gameplay::register_components();
    terrain::register_components();
    d.write("scripts/detail.luau", R"lua(
local M = {}
function M:update()
    if self.done then return end
    self.done = true
    assert(terrain.paint_detail() == 1, "saved detail " .. tostring(terrain.paint_detail()))
    for i = 1, 10 do terrain.brush(-20, 8, { mode = "paint", layer = 2, radius = 4 }) end
    assert(terrain.set_paint_detail(4) == true)
    assert(terrain.paint_detail() == 4)
    assert(terrain.sample(-20, 8).layers[3] > 0.9, "earlier paint is resampled")
    for i = 1, 10 do terrain.brush(4.5, -3.5, { mode = "paint", layer = 9, radius = 0.4, falloff = 0 }) end
    assert(terrain.sample(4.5, -3.5).layers[10] > 0.5, "a dab finer than one height cell")
    assert(terrain.sample(5.5, -3.5).layers[10] < 0.1, "one metre away is untouched")
    assert(terrain.set_paint_detail(4) == true, "same detail")
    assert(not pcall(terrain.set_paint_detail, 3), "1, 2 or 4")
    assert(not pcall(terrain.set_paint_detail, 2, self.entity), "needs a Terrain")
    self.entity.name = "detailed"
end
return M
)lua");
    Scene s;
    const Entity painter = scripted(s, "Painter", "scripts/detail.luau");
    const Entity ground = s.create("Ground");
    s.world().get<scene::Transform>(ground)->position = {0, 5, 0};
    auto hf = terrain::make_flat(65, 0.25f);
    REQUIRE(hf.ok());
    const auto shared = std::make_shared<terrain::Heightfield>(std::move(*hf));
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem terrains;
    terrains.add_data(id, shared);
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {64, 20, 64};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(ground, comp);
    auto host = make_host(d);
    gameplay::Simulation sim(1.0f / 50.0f);
    terrain::add_terrain_systems(sim, terrains);
    script::add_script_systems(sim, *host);
    s.update_transforms();
    for (int i = 0; i < 3; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK(s.world().get<scene::Name>(painter)->value == "detailed");
    CHECK(shared->splat_scale == 1); // the asset keeps its detail
    {
        const terrain::Heightfield* own = s.world().get<terrain::TerrainRuntime>(ground)->local.get();
        REQUIRE(own);
        CHECK(own->splat_scale == 4);
        CHECK(own->splat_resolution() == 257);
    }
    d.write("scripts/reset.luau", R"lua(
local M = {}
function M:update() if not self.done then self.done = true; assert(terrain.reset()); end end
return M
)lua");
    s.world().remove<script::ScriptComponent>(painter);
    scripted(s, "Resetter", "scripts/reset.luau");
    for (int i = 0; i < 3; ++i) sim.tick(s, 0.02f);
    for (const auto& err : host->recent_errors()) MESSAGE(err);
    CHECK(host->stats().errors == 0);
    CHECK_FALSE(terrain::has_edits(s, ground));
    CHECK(s.world().get<terrain::TerrainRuntime>(ground)->data->splat_scale == 1);
}

TEST_CASE("script: embodied characters report balance, take hits, injuries and step requests") {
    TempDir d("gamut_script_embody");
    auto host = make_host(d);
    auto pw = physics::PhysicsWorld::create();
    REQUIRE(pw.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    script::add_script_systems(sim, *host);
    physics::add_physics_systems(sim, *pw.value());
    embody::Embodiment bodies;
    embody::add_embody_systems(sim, bodies);
    Scene s;
    embody_test::ground(s);
    const embody_test::Body b = embody_test::humanoid(s);
    s.world().add<embody::EmbodiedComponent>(b.root, embody::EmbodiedComponent{});
    for (int i = 0; i < 90; ++i) sim.tick(s, 1.0f / 60);
    auto q = host->eval(R"lua(
local root = scene.find("Character")
local st = root:embody_state()
local none = scene.find("Ground"):embody_state() == nil
root:embody_injure(scene.find("LowerLeg.L"), 0.5)
local inj = root:embody_injury(scene.find("LowerLeg.L"))
local bad = pcall(function() root:embody_injure(scene.find("Ground"), 0.5) end)
return { get_ups = st.get_ups, strategy = st.strategy, margin = st.margin, cy = st.center_of_mass.y, contacts = st.contacts,
         none = none, inj = inj, bad = bad }
)lua", &s);
    REQUIRE(q.ok());
    CHECK((q.value()["strategy"].as_string() == "ankle" || q.value()["strategy"].as_string() == "hip"));
    CHECK(q.value()["get_ups"].as_number() == 0.0);
    CHECK(q.value()["margin"].as_number() > 0.0);
    CHECK(q.value()["cy"].as_number() > 0.8);
    CHECK(q.value()["contacts"].as_number() >= 2);
    CHECK(q.value()["none"].as_bool());
    CHECK(q.value()["inj"].as_number() == doctest::Approx(0.5));
    CHECK_FALSE(q.value()["bad"].as_bool());
    auto h = host->eval(R"lua(
local root = scene.find("Character")
root:embody_heal()
local healed = root:embody_injury(scene.find("LowerLeg.L"))
local stepped = root:embody_step(scene.find("Foot.R"), vector.create(-0.1, 0, -0.25))
root:embody_hit(scene.find("Chest"), vector.create(0, 0, -40))
return { healed = healed, stepped = stepped }
)lua", &s);
    REQUIRE(h.ok());
    CHECK(h.value()["healed"].as_number() == doctest::Approx(0.0));
    CHECK(h.value()["stepped"].as_bool());
    for (int i = 0; i < 120; ++i) sim.tick(s, 1.0f / 60);
    auto after = host->eval(R"lua(local st = scene.find("Character"):embody_state()
return { steps = st.total_steps, falls = st.falls })lua", &s);
    REQUIRE(after.ok());
    CHECK(after.value()["steps"].as_number() >= 1);
    CHECK(after.value()["falls"].as_number() == doctest::Approx(0));
}
