// SPDX-License-Identifier: Apache-2.0
// Script bindings: scene.*, input.*, time.*, log.* and graph trace bindings.
#include "script_internal.hpp"

#include "gamut/gameplay/framework.hpp"
#include "gamut/particles/effects.hpp"
#include "gamut/script/behaviours.hpp"

#include <cmath>
#include <optional>
#include <algorithm>
#include <string_view>

namespace gamut::script::detail {


// ---- global libraries --------------------------------------------------------------------------

int scene_find(lua_State* L) {
    auto& s = scene_of(L);
    push_entity(L, s.find_by_name(luaL_checkstring(L, 1)));
    return 1;
}


int scene_spawn(lua_State* L) {
    auto& s = scene_of(L);
    const char* name = luaL_optstring(L, 1, "Entity");
    const Entity parent = lua_isnoneornil(L, 2) ? Entity{} : check_live(L, 2, s);
    push_entity(L, s.create(name, parent));
    return 1;
}



// scene.effect(id, {position = vector, parent = Entity, lifetime = seconds}?) -> Entity | nil
// Builds a ready-made particle effect (ADR-0348: "fire", "explosion", "sparks", ...). One-shot
// effects destroy themselves once their last particle dies unless `lifetime` says otherwise
// (0 = keep). Unknown ids return nil and log the available ones.
int scene_effect(lua_State* L) {
    auto& s = scene_of(L);
    const std::string id = luaL_checkstring(L, 1);
    math::Vec3 position{};
    Entity parent{};
    double lifetime = -1;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_getfield(L, 2, "position");
        if (!lua_isnil(L, -1)) position = check_vec3(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "parent");
        if (!lua_isnil(L, -1)) parent = check_live(L, -1, s);
        lua_pop(L, 1);
        lua_getfield(L, 2, "lifetime");
        if (!lua_isnil(L, -1)) lifetime = luaL_checknumber(L, -1);
        lua_pop(L, 1);
    }
    auto root = particles::create_effect(s, id, parent, position);
    if (!root) {
        std::string known;
        for (const auto& p : particles::effect_presets()) known += (known.empty() ? "" : ", ") + std::string(p.id);
        GAMUT_LOG_WARN("script", "scene.effect: {} (available: {})", root.error().message, known);
        lua_pushnil(L);
        return 1;
    }
    const float seconds = lifetime >= 0 ? static_cast<float>(lifetime) : particles::effect_duration(s, *root);
    if (seconds > 0) s.world().add<LifetimeComponent>(*root).seconds = seconds;
    push_entity(L, *root);
    return 1;
}

// scene.instantiate(path, {position = vector, parent = Entity, name = string}?) -> Entity
int scene_instantiate(lua_State* L) {
    auto& h = host_of(L);
    auto& s = scene_of(L);
    const std::string path = luaL_checkstring(L, 1);
    scene::InstantiateOptions o;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_getfield(L, 2, "position");
        if (!lua_isnil(L, -1)) o.position = check_vec3(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "parent");
        if (!lua_isnil(L, -1)) o.parent = check_live(L, -1, s);
        lua_pop(L, 1);
        lua_getfield(L, 2, "name");
        if (!lua_isnil(L, -1)) o.name = luaL_checkstring(L, -1);
        lua_pop(L, 1);
    }
    auto it = h.prefabs.find(path);
    if (it == h.prefabs.end()) {
        auto loaded = h.options.prefab_loader ? h.options.prefab_loader(path) : read_prefab(h.options.assets_root, path);
        if (!loaded) luaL_error(L, "scene.instantiate: cannot load prefab '%s': %s", path.c_str(), loaded.error().message.c_str());
        it = h.prefabs.emplace(path, std::move(*loaded)).first;
    }
    auto e = scene::instantiate(s, it->second.prefab, it->second.asset, o);
    if (!e) luaL_error(L, "scene.instantiate('%s'): %s", path.c_str(), e.error().message.c_str());
    push_entity(L, *e);
    return 1;
}


int scene_destroy(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_entity(L, 1);
    if (s.world().alive(e)) s.destroy(e);
    return 0;
}


int scene_query(lua_State* L) {
    auto& s = scene_of(L);
    const auto* ser = check_serializer(L, 1);
    std::vector<Entity> found;
    s.world().each<scene::Transform>([&](Entity e, scene::Transform&) {
        if (s.world().get_raw(e, ser->id)) found.push_back(e);
    });
    lua_createtable(L, static_cast<int>(found.size()), 0);
    for (std::size_t i = 0; i < found.size(); ++i) {
        push_entity(L, found[i]);
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}


int scene_count(lua_State* L) {
    lua_pushinteger(L, static_cast<int>(scene_of(L).size()));
    return 1;
}


int input_down(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushboolean(L, in && in->key_down(luaL_checkstring(L, 1)));
    return 1;
}

int input_pressed(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushboolean(L, in && in->key_pressed(luaL_checkstring(L, 1)));
    return 1;
}

int input_released(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushboolean(L, in && in->key_released(luaL_checkstring(L, 1)));
    return 1;
}

int input_mouse_down(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushboolean(L, in && in->mouse_down(luaL_optinteger(L, 1, 0)));
    return 1;
}

int input_mouse_pressed(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushboolean(L, in && in->mouse_pressed(luaL_optinteger(L, 1, 0)));
    return 1;
}

int input_mouse_position(lua_State* L) {
    const auto* in = host_of(L).input;
    const math::Vec2 p = in ? in->mouse_position() : math::Vec2{};
    lua_pushvector(L, p.x, p.y, 0);
    return 1;
}

int input_mouse_delta(lua_State* L) {
    const auto* in = host_of(L).input;
    const math::Vec2 p = in ? in->mouse_delta() : math::Vec2{};
    lua_pushvector(L, p.x, p.y, 0);
    return 1;
}

// input.capture_mouse(on) hides and locks the cursor for mouse look (ADR-0343); Escape releases it
// until the player clicks the game again. input.mouse_captured() -> whether look input is live.
int input_capture_mouse(lua_State* L) {
    gameplay::set_mouse_capture_by_script(scene_of(L), lua_isnoneornil(L, 1) || lua_toboolean(L, 1));
    return 0;
}

int input_mouse_captured(lua_State* L) {
    auto& s = scene_of(L);
    lua_pushboolean(L, gameplay::mouse_capture_wanted(s) && !gameplay::mouse_look_suspended(s));
    return 1;
}

// input.mouse_wheel() -> wheel notches this frame (positive away from the user)
int input_mouse_wheel(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushnumber(L, in ? in->mouse_wheel() : 0.0);
    return 1;
}

// input.text() -> UTF-8 text typed this frame ("" when none), for custom name entry or chat (ADR-1056)
int input_text(lua_State* L) {
    const auto* in = host_of(L).input;
    const std::string_view t = in ? in->text_input() : std::string_view{};
    lua_pushlstring(L, t.data(), t.size());
    return 1;
}

// input.composition() -> text, cursor: what an input method is composing (a pinyin or kana
// reading before conversion; "" when none) and the bytes before its cursor. It is not typed yet:
// the converted text arrives through input.text() and the composition clears.
int input_composition(lua_State* L) {
    const auto* in = host_of(L).input;
    const std::string_view t = in ? in->text_composition() : std::string_view{};
    lua_pushlstring(L, t.data(), t.size());
    lua_pushinteger(L, in ? static_cast<int>(std::min(in->text_composition_cursor(), t.size())) : 0);
    return 2;
}

// input.touch_count() -> fingers currently on the screen
int input_touch_count(lua_State* L) {
    const auto* in = host_of(L).input;
    lua_pushinteger(L, in ? in->touch_count() : 0);
    return 1;
}

// input.touch(i) -> vector(x, y, pressure) normalized to the window, and the finger id; nil when
// there is no i-th finger (1-based, in touch order)
int input_touch(lua_State* L) {
    const auto* in = host_of(L).input;
    const int n = static_cast<int>(luaL_checkinteger(L, 1)); // 1-based; checked before the - 1 (ADR-1420)
    if (!in || n < 1 || n > in->touch_count()) {
        lua_pushnil(L);
        return 1;
    }
    const gameplay::Touch t = in->touch(n - 1);
    lua_pushvector(L, t.position.x, t.position.y, t.pressure);
    lua_pushnumber(L, static_cast<double>(t.id));
    return 2;
}

// input.axis("A", "D") -> -1, 0 or 1; extra pairs are alternatives: axis("A","D","Left","Right")
int input_axis(lua_State* L) {
    const auto* in = host_of(L).input;
    const int n = lua_gettop(L);
    float v = 0;
    for (int i = 1; i + 1 <= n; i += 2) {
        const char* neg = luaL_checkstring(L, i);
        const char* pos = luaL_checkstring(L, i + 1);
        if (in && in->key_down(neg)) v = -1;
        if (in && in->key_down(pos)) v = v < 0 ? 0.0f : 1.0f;
        if (v != 0) break;
    }
    lua_pushnumber(L, v);
    return 1;
}


const gameplay::InputAction& action_arg(lua_State* L, int idx) {
    const char* name = luaL_checkstring(L, idx);
    const auto* a = host_of(L).options.input_map.find(name);
    if (!a) luaL_error(L, "unknown input action '%s' (see the project's input actions)", name);
    return *a;
}

// input.action(name) -> held; action_pressed / action_released -> this frame's edges
int input_action(lua_State* L) {
    lua_pushboolean(L, gameplay::InputMap::down(host_of(L).input, action_arg(L, 1)));
    return 1;
}

int input_action_pressed(lua_State* L) {
    lua_pushboolean(L, gameplay::InputMap::pressed(host_of(L).input, action_arg(L, 1)));
    return 1;
}

int input_action_released(lua_State* L) {
    lua_pushboolean(L, gameplay::InputMap::released(host_of(L).input, action_arg(L, 1)));
    return 1;
}

// input.value(name) -> -1..1 (analog sticks give partial values)
int input_value(lua_State* L) {
    lua_pushnumber(L, gameplay::InputMap::value(host_of(L).input, action_arg(L, 1)));
    return 1;
}

// input.vector(x_action, y_action) -> vector(x, y, 0) with length <= 1
int input_vector(lua_State* L) {
    const auto* in = host_of(L).input;
    float x = gameplay::InputMap::value(in, action_arg(L, 1));
    float y = gameplay::InputMap::value(in, action_arg(L, 2));
    const float len = std::sqrt(x * x + y * y);
    if (len > 1.0f) x /= len, y /= len;
    lua_pushvector(L, x, y, 0);
    return 1;
}

// input.actions() -> {names}; input.bindings(name) -> {"Space", "Pad.South", ...} (negative
// bindings are prefixed with "-")
int input_actions(lua_State* L) {
    const auto& list = host_of(L).options.input_map.actions;
    lua_createtable(L, static_cast<int>(list.size()), 0);
    for (std::size_t i = 0; i < list.size(); ++i) {
        lua_pushstring(L, list[i].name.c_str());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

int input_bindings(lua_State* L) {
    const auto& a = action_arg(L, 1);
    lua_createtable(L, static_cast<int>(a.positive.size() + a.negative.size()), 0);
    int n = 0;
    for (const auto& b : a.positive) {
        lua_pushstring(L, gameplay::binding_to_string(b).c_str());
        lua_rawseti(L, -2, ++n);
    }
    for (const auto& b : a.negative) {
        lua_pushstring(L, ("-" + gameplay::binding_to_string(b)).c_str());
        lua_rawseti(L, -2, ++n);
    }
    return 1;
}

// input.rebind(name, {bindings...}) -> ok, error. Creates the action if needed; "-X" entries
// are negative bindings. Lasts for this session (projects keep their saved bindings).
int input_rebind(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    gameplay::InputAction a;
    a.name = name;
    if (const auto* old = host_of(L).options.input_map.find(name)) a.dead_zone = old->dead_zone;
    const int n = lua_objlen(L, 2);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, 2, i);
        const char* t = lua_tostring(L, -1);
        lua_pop(L, 1);
        if (!t) luaL_error(L, "input.rebind: bindings must be strings");
        std::string_view text = t;
        const bool negative = text.size() > 1 && text[0] == '-';
        if (negative) text.remove_prefix(1);
        auto b = gameplay::parse_binding(text);
        if (!b) {
            lua_pushboolean(L, false);
            lua_pushstring(L, b.error().message.c_str());
            return 2;
        }
        (negative ? a.negative : a.positive).push_back(std::move(*b));
    }
    auto& actions = host_of(L).options.input_map.actions;
    auto it = std::find_if(actions.begin(), actions.end(), [&](const auto& x) { return x.name == a.name; });
    if (it != actions.end()) *it = std::move(a);
    else actions.push_back(std::move(a));
    lua_pushboolean(L, true);
    return 1;
}

int pad_arg(lua_State* L, int idx) {
    if (lua_isnoneornil(L, idx)) return -1;
    const int p = luaL_checkinteger(L, idx);
    if (p < 0 || p >= gameplay::kMaxGamepads) luaL_error(L, "gamepad index %d out of range 0..%d", p, gameplay::kMaxGamepads - 1);
    return p;
}

// input.gamepad_connected(pad?) -> bool (any gamepad when pad is nil)
int input_gamepad_connected(lua_State* L) {
    const auto* in = host_of(L).input;
    const int pad = pad_arg(L, 1);
    bool c = false;
    for (int p = 0; in && p < gameplay::kMaxGamepads; ++p)
        if ((pad < 0 || p == pad) && in->gamepad_connected(p)) c = true;
    lua_pushboolean(L, c);
    return 1;
}

// input.gamepad_button("South", pad?) -> held on that (or any) gamepad
int input_gamepad_button(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const int b = gameplay::gamepad_button_index(name);
    if (b < 0) luaL_error(L, "unknown gamepad button '%s'", name);
    const auto* in = host_of(L).input;
    const int pad = pad_arg(L, 2);
    bool down = false;
    for (int p = 0; in && p < gameplay::kMaxGamepads; ++p)
        if ((pad < 0 || p == pad) && in->gamepad_connected(p) && in->gamepad_button(p, b)) down = true;
    lua_pushboolean(L, down);
    return 1;
}

// input.gamepad_axis("LeftX", pad?) -> -1..1 (triggers 0..1); the strongest pad when nil
int input_gamepad_axis(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const int a = gameplay::gamepad_axis_index(name);
    if (a < 0) luaL_error(L, "unknown gamepad axis '%s'", name);
    const auto* in = host_of(L).input;
    const int pad = pad_arg(L, 2);
    float v = 0;
    for (int p = 0; in && p < gameplay::kMaxGamepads; ++p) {
        if ((pad >= 0 && p != pad) || !in->gamepad_connected(p)) continue;
        const float x = in->gamepad_axis(p, a);
        if (std::fabs(x) > std::fabs(v)) v = x;
    }
    lua_pushnumber(L, v);
    return 1;
}


// --- xr (ADR-2450): the VR headset and controllers in world space --------------------------------

namespace {
const gameplay::XrState* xr_state(lua_State* L) {
    const auto* in = host_of(L).input;
    const gameplay::XrState* s = in ? in->xr() : nullptr;
    return s && s->active ? s : nullptr;
}
int hand_arg(lua_State* L, int idx) {
    const std::string_view h = luaL_checkstring(L, idx);
    if (h == "left") return 0;
    if (h == "right") return 1;
    // luaL_error never returns; a fallback return is unreachable code to MSVC (C4702).
    luaL_error(L, "xr hand must be \"left\" or \"right\", got '%s'", std::string(h).c_str());
}
// {position, rotation (Euler degrees), forward} of a pose, into fields `prefix`position etc.
void set_pose_fields(lua_State* L, const gameplay::XrPoseState& p, const char* position, const char* rotation, const char* forward) {
    push_vec3(L, p.position);
    lua_setfield(L, -2, position);
    push_vec3(L, euler_degrees(p.rotation));
    lua_setfield(L, -2, rotation);
    push_vec3(L, p.rotation.rotate(math::Vec3{0, 0, -1}));
    lua_setfield(L, -2, forward);
}
void set_bool(lua_State* L, const char* k, bool v) {
    lua_pushboolean(L, v);
    lua_setfield(L, -2, k);
}
void set_number(lua_State* L, const char* k, float v) {
    lua_pushnumber(L, v);
    lua_setfield(L, -2, k);
}
} // namespace

// xr.active() -> true while the game runs in a headset (gamut run --xr)
int xr_active(lua_State* L) {
    lua_pushboolean(L, xr_state(L) != nullptr);
    return 1;
}

// xr.head() -> {position, rotation, forward} of the headset in world space; nil without one or
// while tracking is lost
int xr_head(lua_State* L) {
    const auto* s = xr_state(L);
    if (!s || !s->head.tracked) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 3);
    set_pose_fields(L, s->head, "position", "rotation", "forward");
    return 1;
}

// xr.hand("left"|"right") -> {tracked, position, rotation, forward (grip), aim_position,
// aim_rotation, aim_forward, trigger, squeeze, thumbstick, thumbstick_click, primary, secondary,
// menu}; nil without a controller in that hand
int xr_hand(lua_State* L) {
    const int h = hand_arg(L, 1);
    const auto* s = xr_state(L);
    if (!s || !s->hands[h].active) {
        lua_pushnil(L);
        return 1;
    }
    const gameplay::XrHandState& c = s->hands[h];
    lua_createtable(L, 0, 14);
    set_bool(L, "tracked", c.grip.tracked);
    set_pose_fields(L, c.grip, "position", "rotation", "forward");
    set_pose_fields(L, c.aim, "aim_position", "aim_rotation", "aim_forward");
    set_number(L, "trigger", c.trigger);
    set_number(L, "squeeze", c.squeeze);
    lua_pushvector(L, c.thumbstick.x, c.thumbstick.y, 0.0f);
    lua_setfield(L, -2, "thumbstick");
    set_bool(L, "thumbstick_click", c.thumbstick_click);
    set_bool(L, "primary", c.primary);
    set_bool(L, "secondary", c.secondary);
    set_bool(L, "menu", c.menu);
    return 1;
}

// xr.vibrate("left"|"right", amplitude 0..1, seconds = 0.1): rumble a controller
int xr_vibrate(lua_State* L) {
    const int h = hand_arg(L, 1);
    const float amplitude = std::clamp(static_cast<float>(luaL_checknumber(L, 2)), 0.0f, 1.0f);
    const float seconds = std::clamp(static_cast<float>(luaL_optnumber(L, 3, 0.1)), 0.0f, 10.0f);
    if (xr_state(L)) host_of(L).input->xr_vibrate(h, amplitude, seconds);
    return 0;
}

int time_delta(lua_State* L) {
    lua_pushnumber(L, host_of(L).time.dt);
    return 1;
}

int time_now(lua_State* L) {
    lua_pushnumber(L, host_of(L).time.time);
    return 1;
}

int time_frame(lua_State* L) {
    lua_pushnumber(L, static_cast<double>(host_of(L).time.frame));
    return 1;
}

int time_fixed_delta(lua_State* L) {
    lua_pushnumber(L, host_of(L).fixed_dt);
    return 1;
}

// ---- pause and time scale (ADR-2412, issue #29) ----------------------------------------------

int time_scale(lua_State* L) {
    lua_pushnumber(L, gameplay::game_time_scale(scene_of(L)));
    return 1;
}

int time_set_scale(lua_State* L) {
    const double s = luaL_checknumber(L, 1);
    if (!std::isfinite(s) || s < 0) luaL_error(L, "time.set_scale: expected a finite number >= 0, got %f", s);
    gameplay::set_game_time_scale(scene_of(L), static_cast<float>(s));
    return 0;
}

int time_real_delta(lua_State* L) {
    lua_pushnumber(L, host_of(L).time.real_dt);
    return 1;
}

int time_real_now(lua_State* L) {
    lua_pushnumber(L, host_of(L).time.real_time);
    return 1;
}


std::string concat_args(lua_State* L) {
    std::string out;
    const int n = lua_gettop(L);
    for (int i = 1; i <= n; ++i) {
        std::size_t len = 0;
        const char* s = luaL_tolstring(L, i, &len);
        if (i > 1) out += ' ';
        out.append(s, len);
        lua_pop(L, 1);
    }
    return out;
}


int log_info(lua_State* L) {
    GAMUT_LOG_INFO("script", "{}", concat_args(L));
    return 0;
}

int log_warn(lua_State* L) {
    GAMUT_LOG_WARN("script", "{}", concat_args(L));
    return 0;
}

int log_error(lua_State* L) {
    GAMUT_LOG_ERROR("script", "{}", concat_args(L));
    return 0;
}

// ---- profiler (ADR-0602) ----
namespace {
std::string_view counter_name(lua_State* L, int idx) {
    std::size_t len = 0;
    const char* s = luaL_checklstring(L, idx, &len);
    if (len == 0 || len > 64) luaL_error(L, "profiler: names are 1 to 64 characters");
    return {s, len};
}
void track_counter(lua_State* L, std::string_view name) {
    auto& h = host_of(L);
    if (h.profiler_counters.size() < profiler::kMaxCounters) h.profiler_counters.emplace(name);
}
} // namespace

// profiler.set(name, value): a counter that keeps its value until set again.
int profiler_set(lua_State* L) {
    const std::string_view name = counter_name(L, 1);
    const double v = luaL_checknumber(L, 2);
    if (!std::isfinite(v)) luaL_error(L, "profiler.set: value must be finite");
    lua_pushboolean(L, profiler::counter_set(name, v));
    if (lua_toboolean(L, -1)) track_counter(L, name);
    return 1;
}

// profiler.add(name, delta = 1): a per-frame counter summed over the frame and reset each frame.
int profiler_add(lua_State* L) {
    const std::string_view name = counter_name(L, 1);
    const double v = luaL_optnumber(L, 2, 1.0);
    if (!std::isfinite(v)) luaL_error(L, "profiler.add: delta must be finite");
    lua_pushboolean(L, profiler::counter_add(name, v));
    if (lua_toboolean(L, -1)) track_counter(L, name);
    return 1;
}

int profiler_get(lua_State* L) {
    const auto v = profiler::counter_get(counter_name(L, 1));
    if (v) lua_pushnumber(L, *v);
    else lua_pushnil(L);
    return 1;
}

// profiler.scope(name, fn, ...) -> fn's results: times fn as a Profiler zone "script:<name>".
// At most 128 zone names per host; further names run untimed.
int profiler_scope(lua_State* L) {
    const std::string_view name = counter_name(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    auto& h = host_of(L);
    const std::string zone = "script:" + std::string(name);
    const bool timed = h.profiler_zones.contains(zone) || h.profiler_zones.size() < 128;
    if (timed) h.profiler_zones.insert(zone);
    const int base = lua_gettop(L);
    lua_pushvalue(L, 2);
    for (int i = 3; i <= base; ++i) lua_pushvalue(L, i);
    {
        std::optional<profiler::ScopedZone> z;
        if (timed) z.emplace(profiler::intern(zone));
        lua_call(L, base - 2, LUA_MULTRET);
    }
    return lua_gettop(L) - base;
}

// Visual script tracing (ADR-0060): `__vg_trace_for(graph)` returns `function(node)` counting runs.
int graph_trace_hit(lua_State* L) {
    const char* graph = lua_tostring(L, lua_upvalueindex(1));
    const auto node = static_cast<std::uint32_t>(luaL_checkinteger(L, 1));
    auto* h = static_cast<ScriptHost::Impl*>(lua_callbacks(L)->userdata);
    if (h && graph && h->options.trace_graphs) ++h->graph_hits[graph][node];
    return 0;
}

int graph_trace_for(lua_State* L) {
    luaL_checkstring(L, 1);
    lua_pushvalue(L, 1);
    lua_pushcclosure(L, graph_trace_hit, "__vg_trace", 1);
    return 1;
}

// ---- game (ADR-0344): the GameRules score and outcome, Health damage and healing ---------------------

// game.add_score(amount): adds to the GameRules score (sends score_changed); no GameRules = nothing.
int game_add_score(lua_State* L) {
    behaviours_add_score(scene_of(L), static_cast<float>(luaL_checknumber(L, 1)));
    return 0;
}

// game.score() -> the GameRules score, or nil without GameRules.
int game_score(lua_State* L) {
    if (const auto sc = behaviours_score(scene_of(L))) lua_pushnumber(L, *sc);
    else lua_pushnil(L);
    return 1;
}

// game.win() / game.lose() -> true when a game in progress ended (shows the GameRules message).
int game_win(lua_State* L) {
    lua_pushboolean(L, behaviours_end_game(scene_of(L), true));
    return 1;
}

int game_lose(lua_State* L) {
    lua_pushboolean(L, behaviours_end_game(scene_of(L), false));
    return 1;
}

// game.quit() asks the host to close the game after this frame (a main menu's Quit, ADR-0404).
// Headless runs have no window: the request is recorded and ignored.
int game_quit(lua_State* L) {
    gameplay::graphics_settings(scene_of(L)).quit_requested = true;
    return 0;
}

int game_set_paused(lua_State* L) {
    luaL_checktype(L, 1, LUA_TBOOLEAN);
    const bool on = lua_toboolean(L, 1) != 0;
    scene::Scene& s = scene_of(L);
    if (gameplay::game_paused(s) == on) return 0;
    gameplay::set_game_paused(s, on);
    gameplay::emit_event(s, on ? "paused" : "resumed", json::Value::object());
    return 0;
}

int game_paused(lua_State* L) {
    lua_pushboolean(L, gameplay::game_paused(scene_of(L)));
    return 1;
}

// ---- graphics settings (ADR-0404) -------------------------------------------------------------

namespace {
bool known_quality(std::string_view q) {
    return q == "low" || q == "medium" || q == "high" || q == "ultra" || q == "auto";
}
} // namespace

// graphics.quality() -> the tier being asked for, else the tier in effect, else nil (headless).
int graphics_quality(lua_State* L) {
    const auto& g = gameplay::graphics_settings(scene_of(L));
    const std::string& q = !g.requested_quality.empty() ? g.requested_quality : g.quality;
    if (q.empty()) lua_pushnil(L);
    else lua_pushlstring(L, q.data(), q.size());
    return 1;
}

// graphics.set_quality(name) switches the render tier ("low", "medium", "high", "ultra" or
// "auto") from the next frame. Returns false for an unknown name.
int graphics_set_quality(lua_State* L) {
    size_t n = 0;
    const char* q = luaL_checklstring(L, 1, &n);
    const std::string_view name(q, n);
    if (!known_quality(name)) {
        lua_pushboolean(L, false);
        return 1;
    }
    gameplay::graphics_settings(scene_of(L)).requested_quality.assign(name);
    lua_pushboolean(L, true);
    return 1;
}

// graphics.render_scale() -> the 3D resolution scale asked for or in effect (nil when unknown).
int graphics_render_scale(lua_State* L) {
    const auto& g = gameplay::graphics_settings(scene_of(L));
    const float s = g.requested_render_scale > 0.0f ? g.requested_render_scale : g.render_scale;
    if (s > 0.0f) lua_pushnumber(L, s);
    else lua_pushnil(L);
    return 1;
}

// graphics.set_render_scale(s) sets the 3D resolution scale (clamped to 0.25..2; dynamic
// resolution, when the project uses it, then stays at or below it).
int graphics_set_render_scale(lua_State* L) {
    const double s = luaL_checknumber(L, 1);
    if (!(s == s)) luaL_argerror(L, 1, "render scale is NaN");
    gameplay::graphics_settings(scene_of(L)).requested_render_scale = static_cast<float>(std::clamp(s, 0.25, 2.0));
    return 0;
}

// graphics.set_draw_world(on): false skips the 3D world (the frame is black under the UI), for a
// menu that covers the whole screen; true draws it again from the next frame.
int graphics_set_draw_world(lua_State* L) {
    gameplay::graphics_settings(scene_of(L)).draw_world = lua_toboolean(L, 1) != 0;
    return 0;
}

// graphics.draw_world() -> whether the 3D world is drawn.
int graphics_draw_world(lua_State* L) {
    lua_pushboolean(L, gameplay::graphics_settings(scene_of(L)).draw_world);
    return 1;
}

// graphics.fps() -> frames per second measured by the host, smoothed over about a second (nil
// headless or before the first second).
int graphics_fps(lua_State* L) {
    const auto& g = gameplay::graphics_settings(scene_of(L));
    if (g.fps > 0.0f) lua_pushnumber(L, g.fps);
    else lua_pushnil(L);
    return 1;
}

// ---- conversations (ADR-0351) -----------------------------------------------------------------

// entity:talk([section]) -> true when the entity's Conversation will start on the next update
// (in range or not; walking away does not end it). False: no Conversation, or already talking.
int entity_talk(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::size_t n = 0;
    const char* section = luaL_optlstring(L, 2, "", &n);
    lua_pushboolean(L, behaviours_talk(s, e, std::string_view{section, n}));
    return 1;
}

// entity:is_talking() -> true while the entity's Conversation is playing.
int entity_is_talking(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* c = s.world().get<ConversationComponent>(e);
    lua_pushboolean(L, c && (c->talking || c->requested));
    return 1;
}

// ---- Interactables (ADR-1339) ----------------------------------------------------------------

// entity:interact([by]) -> true when the entity's Interactable was used now (in reach or not):
// counts the use, starts its cooldown, plays its sound and sends `interacted` (and
// `interacted_with` to `by`). False: no Interactable, or disabled, used up (once) or cooling down.
// entity:set_look(yaw_deg, pitch_deg?) (issue #28): turns a FirstPersonMovement player's view.
// The yaw wraps to (-360, 360) and the pitch is clamped to min_pitch..max_pitch; the body and the
// camera are posed at once, and mouse look continues from the new angles. Without pitch the
// current pitch is kept.
int entity_set_look(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto yaw = static_cast<float>(luaL_checknumber(L, 2));
    std::optional<float> pitch;
    if (!lua_isnoneornil(L, 3)) pitch = static_cast<float>(luaL_checknumber(L, 3));
    if (!std::isfinite(yaw) || (pitch && !std::isfinite(*pitch))) luaL_error(L, "set_look: angles must be finite numbers (degrees)");
    if (!behaviours_set_look(s, e, yaw, pitch)) luaL_error(L, "set_look: the entity has no FirstPersonMovement component");
    return 0;
}

// entity:look() -> yaw_deg, pitch_deg of a FirstPersonMovement player.
int entity_look(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto l = behaviours_look(s, e);
    if (!l) luaL_error(L, "look: the entity has no FirstPersonMovement component");
    lua_pushnumber(L, l->first);
    lua_pushnumber(L, l->second);
    return 2;
}

int entity_interact(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const Entity by = lua_isnoneornil(L, 2) ? Entity{} : check_live(L, 2, s);
    lua_pushboolean(L, behaviours_interact(host_of(L), s, e, by));
    return 1;
}

// player:interact_focus() -> the Interactable this player would use now, or nil.
int entity_interact_focus(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const Entity f = behaviours_interact_focus(host_of(L), s, e);
    if (f.is_null()) lua_pushnil(L);
    else push_entity(L, f);
    return 1;
}

// entity:interactable_state() -> {enabled, focused, uses, hold, cooldown} or nil without an
// Interactable. `hold` is 0..1 of hold_time, `cooldown` the seconds left.
int entity_interactable_state(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* c = s.world().get<InteractableComponent>(e);
    if (!c) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 5);
    lua_pushboolean(L, c->enabled && !(c->once && c->uses > 0));
    lua_setfield(L, -2, "enabled");
    lua_pushboolean(L, c->focused);
    lua_setfield(L, -2, "focused");
    lua_pushnumber(L, c->uses);
    lua_setfield(L, -2, "uses");
    lua_pushnumber(L, c->hold_time > 0 ? std::min(c->hold / c->hold_time, 1.0f) : 0.0f);
    lua_setfield(L, -2, "hold");
    lua_pushnumber(L, c->cooldown_left);
    lua_setfield(L, -2, "cooldown");
    return 1;
}

// dialogue.get(name) -> the conversation variable (nil when never set).
int dialogue_get(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const auto& vars = host_of(L).behaviours.dialogue_vars;
    auto it = vars.find(std::string_view{name});
    if (it == vars.end() || it->second.is_null()) lua_pushnil(L);
    else push_json(L, it->second);
    return 1;
}

// dialogue.set(name, value): sets a variable every conversation in the scene reads (number,
// boolean, string or nil). Running conversations see it on their next condition.
int dialogue_set(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    auto& h = host_of(L);
    Value v = to_json(L, 2);
    if (!v.is_null() && !v.is_number() && !v.is_bool() && !v.is_string()) luaL_error(L, "dialogue.set: value must be a number, boolean, string or nil");
    h.behaviours.dialogue_vars[name] = v;
    for (auto& [e, t] : h.behaviours.talks)
        if (t.runner) t.runner->set_variable(name, v);
    return 0;
}

// dialogue.active() -> the entity whose conversation is on screen, or nil.
int dialogue_active(lua_State* L) {
    auto& h = host_of(L);
    auto& s = scene_of(L);
    const Entity e = h.behaviours.talking;
    if (e.is_null() || !s.world().alive(e)) lua_pushnil(L);
    else push_entity(L, e);
    return 1;
}

// dialogue.stop(): ends the conversation on screen.
int dialogue_stop(lua_State* L) {
    behaviours_stop_talk(host_of(L), scene_of(L));
    return 0;
}

// dialogue.check(text) -> true, or false and the first error ("line 3: ...") of a screenplay.
int dialogue_check(lua_State* L) {
    std::size_t n = 0;
    const char* text = luaL_checklstring(L, 1, &n);
    auto d = gameplay::parse_dialogue(std::string_view{text, n});
    lua_pushboolean(L, d.ok());
    if (d.ok()) return 1;
    lua_pushstring(L, d.error().message.c_str());
    return 2;
}

// entity:hurt(amount [, source]) -> true when the hit landed (Health, not invulnerable or dead).
int entity_hurt(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const float amount = static_cast<float>(luaL_checknumber(L, 2));
    const Entity source = lua_isnoneornil(L, 3) ? Entity{} : check_entity(L, 3);
    auto& h = host_of(L);
    lua_pushboolean(L, behaviours_hurt(h, s, e, amount, source));
    return 1;
}

// entity:heal(amount [, source]) -> true when the entity has Health and is alive (up to its max).
int entity_heal(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const float amount = static_cast<float>(luaL_checknumber(L, 2));
    const Entity source = lua_isnoneornil(L, 3) ? Entity{} : check_entity(L, 3);
    lua_pushboolean(L, behaviours_heal(s, e, amount, source));
    return 1;
}

} // namespace gamut::script::detail

namespace gamut::script {



scene::PrefabLoader meta_prefab_loader(const std::filesystem::path& assets_root) {
    struct Index {
        bool scanned{false};
        std::unordered_map<Uuid, sfs::path, UuidHash> paths;
    };
    auto index = std::make_shared<Index>();
    return [assets_root, index](const Uuid& asset) -> Result<scene::Prefab> {
        if (!index->scanned) {
            index->scanned = true;
            std::error_code ec;
            for (auto it = sfs::recursive_directory_iterator(assets_root, sfs::directory_options::skip_permission_denied, ec);
                 !ec && it != sfs::recursive_directory_iterator(); it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (it->is_directory(ec)) {
                    if (name.starts_with(".")) it.disable_recursion_pending();
                    continue;
                }
                if (!name.ends_with(std::string(scene::kPrefabExtension) + ".meta")) continue;
                auto text = fs::read_text(it->path(), 1u << 20);
                if (!text) continue;
                Uuid u;
                if (auto doc = json::parse(*text); doc && (*doc)["uuid"].is_string() && Uuid::parse((*doc)["uuid"].as_string(), u)) {
                    sfs::path file = it->path();
                    file.replace_extension(); // drop ".meta"
                    index->paths.emplace(u, file);
                }
            }
        }
        const auto it = index->paths.find(asset);
        if (it == index->paths.end()) return make_error(ErrorCode::NotFound, "no prefab with asset UUID " + asset.to_string());
        return scene::load_prefab_file(it->second);
    };
}

Result<PrefabSource> read_prefab(const std::filesystem::path& assets_root, std::string_view path) {
    return read_prefab(assets_root, path, {});
}

Result<PrefabSource> read_prefab(const std::filesystem::path& assets_root, std::string_view path, const scene::PrefabLoader& load) {
    auto file = fs::resolve_under(assets_root, path);
    if (!file) return std::move(file).error();
    auto prefab = scene::load_prefab_file(*file);
    if (!prefab) return std::move(prefab).error();
    PrefabSource src;
    sfs::path meta = *file;
    meta += ".meta";
    if (auto text = fs::read_text(meta, 1u << 20)) {
        if (auto doc = json::parse(*text); doc && (*doc)["uuid"].is_string()) (void)Uuid::parse((*doc)["uuid"].as_string(), src.asset);
    }
    if (prefab->has_links()) {
        const scene::PrefabLoader fallback = load ? scene::PrefabLoader{} : meta_prefab_loader(assets_root);
        auto resolved = scene::resolve_prefab(*prefab, load ? load : fallback, src.asset);
        if (!resolved) return make_error(resolved.error().code, std::format("{}: {}", path, resolved.error().message));
        prefab = std::move(*resolved);
    }
    src.prefab = std::move(*prefab);
    return src;
}

} // namespace gamut::script
