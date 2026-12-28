// SPDX-License-Identifier: Apache-2.0
// Luau bindings for embodied bodies (ADR-1321): state, hits, injuries, healing and requested steps.
#include "script_internal.hpp"

#include "gamut/embody/embody.hpp"

#include <cmath>

namespace gamut::script::detail {

namespace {

embody::Controller* controller_of(scene::Scene& s, Entity e) {
    embody::Embodiment* em = embody::embodiment_of(s);
    embody::Controller* c = em ? em->find(e) : nullptr;
    return c && c->ready() ? c : nullptr;
}

embody::Controller& check_controller(lua_State* L, scene::Scene& s, Entity e, const char* fn) {
    embody::Controller* c = controller_of(s, e);
    if (!c) luaL_error(L, "%s: the entity is not an embodied body yet (needs Embodied and Ragdoll, in Play)", fn);
    return *c;
}

std::size_t check_bone(lua_State* L, scene::Scene& s, embody::Controller& c, int idx, const char* fn) {
    const Entity bone = check_live(L, idx, s);
    const int i = c.bone_index(bone);
    if (i < 0) luaL_error(L, "%s: the entity is not a simulated bone of this body", fn);
    return static_cast<std::size_t>(i);
}

} // namespace

// entity:embody_state() -> {strategy, steps, total_steps, falls, margin, tilt, center_of_mass,
// velocity, contacts, get_ups} or nil when the entity is not embodied (yet).
int entity_embody_state(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    embody::Controller* c = controller_of(s, e);
    if (!c) {
        lua_pushnil(L);
        return 1;
    }
    const auto& t = c->telemetry();
    const auto& p = c->truth();
    lua_createtable(L, 0, 10);
    lua_pushstring(L, embody::strategy_name(t.strategy));
    lua_setfield(L, -2, "strategy");
    lua_pushinteger(L, t.steps);
    lua_setfield(L, -2, "steps");
    lua_pushinteger(L, t.total_steps);
    lua_setfield(L, -2, "total_steps");
    lua_pushinteger(L, static_cast<int>(t.falls));
    lua_setfield(L, -2, "falls");
    lua_pushnumber(L, p.margin);
    lua_setfield(L, -2, "margin");
    lua_pushnumber(L, p.tilt);
    lua_setfield(L, -2, "tilt");
    push_vec3(L, p.com);
    lua_setfield(L, -2, "center_of_mass");
    push_vec3(L, p.com_velocity);
    lua_setfield(L, -2, "velocity");
    lua_pushinteger(L, static_cast<int>(p.contacts));
    lua_setfield(L, -2, "contacts");
    lua_pushinteger(L, static_cast<int>(t.get_ups));
    lua_setfield(L, -2, "get_ups");
    return 1;
}

// entity:embody_hit(bone, impulse): pushes a bone now; the body reacts after its reflex latency.
int entity_embody_hit(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    embody::Controller& c = check_controller(L, s, e, "embody_hit");
    const std::size_t bone = check_bone(L, s, c, 2, "embody_hit");
    const math::Vec3 impulse = check_vec3(L, 3);
    if (auto* w = physics::world_of(s)) c.hit(*w, bone, impulse);
    return 0;
}

// entity:embody_injure(bone, amount): weakens a bone's joint (0 healthy .. 1 no strength).
int entity_embody_injure(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    embody::Controller& c = check_controller(L, s, e, "embody_injure");
    const std::size_t bone = check_bone(L, s, c, 2, "embody_injure");
    const float amount = static_cast<float>(luaL_checknumber(L, 3));
    c.injure(bone, amount);
    return 0;
}

// entity:embody_injury(bone) -> injury of a bone's joint, 0..1.
int entity_embody_injury(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    embody::Controller& c = check_controller(L, s, e, "embody_injury");
    lua_pushnumber(L, c.injury(check_bone(L, s, c, 2, "embody_injury")));
    return 1;
}

// entity:embody_heal(): removes every injury.
int entity_embody_heal(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    check_controller(L, s, e, "embody_heal").heal();
    return 0;
}

// entity:embody_step(bone, point) -> true when the leg holding `bone` starts a step to `point`.
int entity_embody_step(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    embody::Controller& c = check_controller(L, s, e, "embody_step");
    const std::size_t bone = check_bone(L, s, c, 2, "embody_step");
    const math::Vec3 point = check_vec3(L, 3);
    const auto& limb_of = c.morphology().limb_of;
    const int limb = bone < limb_of.size() ? limb_of[bone] : -1;
    lua_pushboolean(L, limb >= 0 && c.request_step(static_cast<std::size_t>(limb), point));
    return 1;
}

// entity:embody_reset(): back to balancing, e.g. after entity:ragdoll_get_up.
int entity_embody_reset(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    check_controller(L, s, e, "embody_reset").reset_balance();
    return 0;
}

} // namespace gamut::script::detail
