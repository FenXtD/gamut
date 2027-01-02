// SPDX-License-Identifier: Apache-2.0
// Script bindings: In-game UI (ui.*), materials, colours, sprites, tilemaps, animation and particle entity methods.
#include "script_internal.hpp"
#include "gamut/gameui/accessibility.hpp"
#include "gamut/gameui/style.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/animation/hand_pose.hpp"
#include "gamut/animation/body_shape.hpp"
#include "gamut/animation/motion_matching.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace gamut::script::detail {


// ---- In-game UI ---------------------------------------------------------------------------------

// entity:set_text(value): sets the entity's UiText (numbers and booleans are converted).
int entity_set_text(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    size_t len = 0;
    const char* text = luaL_tolstring(L, 2, &len);
    if (auto* field = s.world().get<gameui::UiTextInputComponent>(e); field && !s.world().has<gameui::UiTextComponent>(e)) {
        field->text.assign(text, len); // text fields: no change event (scripts already know)
        return 0;
    }
    if (auto* tr = s.world().get<gameplay::TextRenderComponent>(e); tr && !s.world().has<gameui::UiTextComponent>(e)) {
        tr->text.assign(text, len); // world-space text (ADR-0424)
        tr->key.clear();
        return 0;
    }
    auto* t = s.world().get<gameui::UiTextComponent>(e);
    if (!t) luaL_error(L, "entity has no UiText, UiTextInput or TextRender component");
    t->text.assign(text, len);
    t->key.clear(); // literal text from a script replaces any localization key
    return 0;
}

// entity:ui_value() -> a UiSlider's number, a UiToggle's boolean, a UiTextInput's string or a
// UiProgressBar's number; nil for other entities.
int entity_ui_value(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const ecs::World& w = s.world();
    if (const auto* sl = w.get<gameui::UiSliderComponent>(e)) lua_pushnumber(L, sl->value);
    else if (const auto* tg = w.get<gameui::UiToggleComponent>(e)) lua_pushboolean(L, tg->on);
    else if (const auto* ti = w.get<gameui::UiTextInputComponent>(e)) lua_pushlstring(L, ti->text.data(), ti->text.size());
    else if (const auto* pb = w.get<gameui::UiProgressBarComponent>(e)) lua_pushnumber(L, pb->value);
    else lua_pushnil(L);
    return 1;
}

// entity:set_ui_value(v): slider number (snapped, sends on_value_changed when it changes), toggle
// boolean (same), text field string, progress bar number (clamped to 0..1).
int entity_set_ui_value(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    ecs::World& w = s.world();
    if (w.has<gameui::UiSliderComponent>(e)) (void)gameui::set_value(s, e, static_cast<float>(luaL_checknumber(L, 2)));
    else if (w.has<gameui::UiToggleComponent>(e)) (void)gameui::set_value(s, e, lua_toboolean(L, 2) ? 1.0f : 0.0f);
    else if (auto* ti = w.get<gameui::UiTextInputComponent>(e)) {
        size_t len = 0;
        const char* text = luaL_tolstring(L, 2, &len);
        ti->text.assign(text, len);
    } else if (auto* pb = w.get<gameui::UiProgressBarComponent>(e)) {
        pb->value = std::clamp(static_cast<float>(luaL_checknumber(L, 2)), 0.0f, 1.0f);
    } else {
        luaL_error(L, "entity has no UiSlider, UiToggle, UiTextInput or UiProgressBar component");
    }
    return 0;
}

// entity:scroll_to(x, y) scrolls a UiScroll view (canvas units, clamped to its content).
int entity_scroll_to(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto x = static_cast<float>(luaL_checknumber(L, 2));
    const auto y = static_cast<float>(luaL_checknumber(L, 3));
    if (!gameui::scroll_to(s, e, {x, y})) luaL_error(L, "entity has no UiScroll component");
    return 0;
}

// entity:scroll() -> x, y, max_x, max_y (canvas units; max is 0 on an axis that cannot scroll).
int entity_scroll(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* sc = s.world().get<gameui::UiScrollComponent>(e);
    if (!sc) luaL_error(L, "entity has no UiScroll component");
    const auto* st = s.world().get<gameui::UiStateComponent>(e);
    lua_pushnumber(L, sc->offset.x);
    lua_pushnumber(L, sc->offset.y);
    lua_pushnumber(L, st ? st->scroll_max.x : 0.0);
    lua_pushnumber(L, st ? st->scroll_max.y : 0.0);
    return 4;
}

// entity:set_text_key(key?) -> shows the key's translation (loc) and follows locale changes;
// nil or "" goes back to the literal text.
int entity_set_text_key(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::string key = lua_isnoneornil(L, 2) ? std::string() : std::string(luaL_checkstring(L, 2));
    if (auto* t = s.world().get<gameui::UiTextComponent>(e)) t->key = std::move(key);
    else if (auto* tr = s.world().get<gameplay::TextRenderComponent>(e)) tr->key = std::move(key);
    else luaL_error(L, "entity has no UiText or TextRender component");
    return 0;
}

// entity:add_class(name) / remove_class(name) / has_class(name) (ADR-2513): the UiStyle classes
// a canvas's style sheet selects; add_class gives the entity a UiStyle when it has none. add and
// remove return whether the list changed.
int entity_add_class(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string_view name = luaL_checkstring(L, 2);
    if (name.find_first_of(" \t,") != std::string_view::npos) luaL_error(L, "add_class: a class name is one word");
    auto* c = s.world().get<gameui::UiStyleComponent>(e);
    if (!c) c = &s.world().add<gameui::UiStyleComponent>(e);
    lua_pushboolean(L, gameui::add_style_class(c->classes, name));
    return 1;
}

int entity_remove_class(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string_view name = luaL_checkstring(L, 2);
    auto* c = s.world().get<gameui::UiStyleComponent>(e);
    lua_pushboolean(L, c && gameui::remove_style_class(c->classes, name));
    return 1;
}

int entity_has_class(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string_view name = luaL_checkstring(L, 2);
    const auto* c = s.world().get<gameui::UiStyleComponent>(e);
    lua_pushboolean(L, c && gameui::has_style_class(c->classes, name));
    return 1;
}

// entity:set_text_count(n, kind?) (ADR-0296): a keyed UiText shows the key's plural form for n
// with {count} filled. kind is "cardinal" (default) or "ordinal"; "none" stops using the count.
int entity_set_text_count(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* t = s.world().get<gameui::UiTextComponent>(e);
    auto* tr = t ? nullptr : s.world().get<gameplay::TextRenderComponent>(e);
    if (!t && !tr) luaL_error(L, "entity has no UiText or TextRender component");
    const auto n = static_cast<float>(luaL_checknumber(L, 2));
    const gameui::TextCount was = t ? t->plural : static_cast<gameui::TextCount>(tr->plural);
    gameui::TextCount kind = was == gameui::TextCount::None ? gameui::TextCount::Cardinal : was;
    if (!lua_isnoneornil(L, 3)) {
        const std::string_view k = luaL_checkstring(L, 3);
        if (k == "cardinal") kind = gameui::TextCount::Cardinal;
        else if (k == "ordinal") kind = gameui::TextCount::Ordinal;
        else if (k == "none") kind = gameui::TextCount::None;
        else luaL_error(L, "set_text_count: kind must be \"cardinal\", \"ordinal\" or \"none\"");
    }
    if (t) {
        t->count = n;
        t->plural = kind;
    } else {
        tr->count = n;
        tr->plural = static_cast<gameplay::TextRenderComponent::Count>(kind);
    }
    return 0;
}

// Applies `fn` to the entity's UiText or TextRender keyed-text fields (ADR-1574).
template <class Fn>
static void with_keyed_text(lua_State* L, const char* what, Fn&& fn) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (auto* t = s.world().get<gameui::UiTextComponent>(e)) {
        gameui::TextCount mode = t->plural;
        fn(mode, t->count, t->count_end, t->choice, t->params);
        t->plural = mode;
    } else if (auto* tr = s.world().get<gameplay::TextRenderComponent>(e)) {
        auto mode = static_cast<gameui::TextCount>(tr->plural);
        fn(mode, tr->count, tr->count_end, tr->choice, tr->params);
        tr->plural = static_cast<gameplay::TextRenderComponent::Count>(mode);
    } else {
        luaL_error(L, "%s: entity has no UiText or TextRender component", what);
    }
}

// entity:set_text_range(start, end) (ADR-1574): a keyed UiText or TextRender shows the key's
// plural-range form for start..end (as loc.plural_range) with {start} and {end} filled.
int entity_set_text_range(lua_State* L) {
    const auto start = static_cast<float>(luaL_checknumber(L, 2));
    const auto end = static_cast<float>(luaL_checknumber(L, 3));
    with_keyed_text(L, "set_text_range", [&](gameui::TextCount& mode, float& count, float& count_end, std::string&, std::string&) {
        mode = gameui::TextCount::Range;
        count = start;
        count_end = end;
    });
    return 0;
}

// entity:set_text_choice(choice?) (ADR-1574): a keyed text shows `key.<choice>`, then
// `key.other` (as loc.select); nil or "" goes back to the plain key.
int entity_set_text_choice(lua_State* L) {
    const std::string choice = lua_isnoneornil(L, 2) ? std::string() : std::string(luaL_checkstring(L, 2));
    with_keyed_text(L, "set_text_choice", [&](gameui::TextCount& mode, float&, float&, std::string& c, std::string&) {
        mode = choice.empty() ? gameui::TextCount::None : gameui::TextCount::Select;
        c = choice;
    });
    return 0;
}

// entity:set_text_params(params?) (ADR-1574): fills `{name}` placeholders of a keyed text from
// the table's string, number and boolean values (other values are skipped), in every mode; nil
// clears them. {count}, {start} and {end} keep coming from the text's numbers.
int entity_set_text_params(lua_State* L) {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_pushnil(L);
        while (lua_next(L, 2) != 0) {
            if (lua_type(L, -2) == LUA_TSTRING) {
                std::string name = lua_tostring(L, -2);
                std::optional<std::string> value;
                if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER) {
                    size_t len = 0;
                    const char* str = luaL_tolstring(L, -1, &len);
                    value.emplace(str, len);
                    lua_pop(L, 1);
                } else if (lua_isboolean(L, -1)) {
                    value.emplace(lua_toboolean(L, -1) ? "true" : "false");
                }
                if (value) pairs.emplace_back(std::move(name), std::move(*value));
            }
            lua_pop(L, 1);
        }
        std::sort(pairs.begin(), pairs.end()); // table order is not stable; the saved text should be
    }
    const std::string text = gameui::format_text_params(pairs);
    with_keyed_text(L, "set_text_params", [&](gameui::TextCount&, float&, float&, std::string&, std::string& p) { p = text; });
    return 0;
}

// entity:shown_text() -> the string a UiText displays now (translation, plural form, or text).
int entity_shown_text(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::string out;
    if (const auto* t = s.world().get<gameui::UiTextComponent>(e)) out = gameui::shown_text(*t, &host_of(L).loc());
    else if (const auto* tr = s.world().get<gameplay::TextRenderComponent>(e))
        out = gameui::shown_text(*tr, &host_of(L).loc());
    else luaL_error(L, "entity has no UiText or TextRender component");
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int entity_text(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* t = s.world().get<gameui::UiTextComponent>(e);
    if (t) lua_pushlstring(L, t->text.data(), t->text.size());
    else if (const auto* tr = s.world().get<gameplay::TextRenderComponent>(e)) lua_pushlstring(L, tr->text.data(), tr->text.size());
    else if (const auto* field = s.world().get<gameui::UiTextInputComponent>(e)) lua_pushlstring(L, field->text.data(), field->text.size());
    else lua_pushnil(L);
    return 1;
}

bool opt_recursive(lua_State* L, int idx, const char* fn) {
    if (lua_isnoneornil(L, idx)) return false;
    if (!lua_istable(L, idx)) luaL_error(L, "%s: options must be a table such as { recursive = true }", fn);
    lua_getfield(L, idx, "recursive");
    const bool r = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return r;
}

namespace {

// Whether one entity shows something, for entity:visible({ recursive = true }): the components
// Trigger Show / Hide switch (ADR-0394, ADR-1368). nullopt when it has none of them.
std::optional<bool> part_visible(scene::Scene& s, Entity e) {
    auto& w = s.world();
    std::optional<bool> any;
    const auto see = [&](bool v) { any = any.value_or(false) || v; };
    if (const auto* m = w.get<scene::MeshRendererComponent>(e)) see(m->visible);
    if (const auto* sp = w.get<scene::SpriteComponent>(e)) see(sp->visible);
    if (const auto* l = w.get<scene::LightComponent>(e)) see(l->enabled);
    if (const auto* l2 = w.get<gameplay::Light2DComponent>(e)) see(l2->enabled);
    if (const auto* tr = w.get<gameplay::TextRenderComponent>(e)) see(tr->visible);
    if (const auto* pe = w.get<particles::ParticleEmitterComponent>(e)) see(pe->emitting);
    if (const auto* d = w.get<gameplay::DecalComponent>(e)) see(d->visible);
    if (const auto* fv = w.get<gameplay::FogVolumeComponent>(e)) see(fv->visible);
    if (const auto* lr = w.get<gameplay::LineRendererComponent>(e)) see(lr->enabled);
    if (const auto* trl = w.get<gameplay::TrailRendererComponent>(e)) see(trl->enabled);
    return any;
}

} // namespace

// entity:set_visible(bool): the UiCanvas when the entity is a canvas root, else its UiRect, else
// its MeshRenderer, else its Sprite, else its Light or Light2D (`enabled`, ADR-0394), else its
// TextRender, else its ParticleEmitter (hiding stops emission and clears live particles, ADR-1055),
// else its Decal, FogVolume, LineRenderer or TrailRenderer (ADR-1368).
// With { recursive = true } (issue #34) it shows or hides the entity and everything under it the
// way Trigger Show / Hide does (meshes, sprites, lights, text, particles, decals, fog volumes, line
// and trail renderers; audio pauses and resumes; at most 4096 entities) and never errors on parts
// without such a component, so a model root without a renderer works.
int entity_set_visible(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const bool v = lua_toboolean(L, 2) != 0;
    if (opt_recursive(L, 3, "set_visible")) {
        behaviours_set_visible_tree(s, e, v);
        return 0;
    }
    if (auto* c = s.world().get<gameui::UiCanvasComponent>(e)) c->visible = v;
    else if (auto* r = s.world().get<gameui::UiRectComponent>(e)) r->visible = v;
    else if (auto* m = s.world().get<scene::MeshRendererComponent>(e)) m->visible = v;
    else if (auto* sp = s.world().get<scene::SpriteComponent>(e)) sp->visible = v;
    else if (auto* l = s.world().get<scene::LightComponent>(e)) l->enabled = v;
    else if (auto* l2 = s.world().get<gameplay::Light2DComponent>(e)) l2->enabled = v;
    else if (auto* tr = s.world().get<gameplay::TextRenderComponent>(e)) tr->visible = v;
    else if (auto* pe = s.world().get<particles::ParticleEmitterComponent>(e)) {
        if (pe->emitting != v) (void)particles::reset(s, e);
        pe->emitting = v;
    } else if (auto* d = s.world().get<gameplay::DecalComponent>(e)) d->visible = v;
    else if (auto* fv = s.world().get<gameplay::FogVolumeComponent>(e)) fv->visible = v;
    else if (auto* lr = s.world().get<gameplay::LineRendererComponent>(e)) lr->enabled = v;
    else if (auto* trl = s.world().get<gameplay::TrailRendererComponent>(e)) trl->enabled = v;
    else luaL_error(L, "entity has no UiRect, UiCanvas, MeshRenderer, Sprite, Light, Light2D, TextRender, ParticleEmitter, Decal, FogVolume, LineRenderer or TrailRenderer component");
    return 0;
}

// entity:visible() reads this entity only; entity:visible({ recursive = true }) is true when any
// part of the tree shows something (issue #34).
int entity_visible(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (opt_recursive(L, 2, "visible")) {
        bool any = false;
        (void)behaviours_visit_tree(s, e, [&](Entity part) { any = any || part_visible(s, part).value_or(false); });
        lua_pushboolean(L, any);
        return 1;
    }
    if (const auto* c = s.world().get<gameui::UiCanvasComponent>(e)) lua_pushboolean(L, c->visible);
    else if (const auto* r = s.world().get<gameui::UiRectComponent>(e)) lua_pushboolean(L, r->visible);
    else if (const auto* m = s.world().get<scene::MeshRendererComponent>(e)) lua_pushboolean(L, m->visible);
    else if (const auto* sp = s.world().get<scene::SpriteComponent>(e)) lua_pushboolean(L, sp->visible);
    else if (const auto* l = s.world().get<scene::LightComponent>(e)) lua_pushboolean(L, l->enabled);
    else if (const auto* l2 = s.world().get<gameplay::Light2DComponent>(e)) lua_pushboolean(L, l2->enabled);
    else if (const auto* tr = s.world().get<gameplay::TextRenderComponent>(e)) lua_pushboolean(L, tr->visible);
    else if (const auto* pe = s.world().get<particles::ParticleEmitterComponent>(e)) lua_pushboolean(L, pe->emitting);
    else if (const auto* d = s.world().get<gameplay::DecalComponent>(e)) lua_pushboolean(L, d->visible);
    else if (const auto* fv = s.world().get<gameplay::FogVolumeComponent>(e)) lua_pushboolean(L, fv->visible);
    else if (const auto* lr = s.world().get<gameplay::LineRendererComponent>(e)) lua_pushboolean(L, lr->enabled);
    else if (const auto* trl = s.world().get<gameplay::TrailRendererComponent>(e)) lua_pushboolean(L, trl->enabled);
    else lua_pushnil(L);
    return 1;
}

// ---- Rendering ----------------------------------------------------------------------------------

constexpr const char* kPrimitives[] = {"cube", "sphere", "plane", "cylinder"};


bool is_primitive(std::string_view name) {
    return std::ranges::any_of(kPrimitives, [&](const char* p) { return name == p; });
}


// Resolves an asset path (or a UUID string) to the asset's UUID; raises a Luau error on failure.
Uuid resolve_asset(lua_State* L, std::string_view path, const char* fn) {
    auto& h = host_of(L);
    const std::string key(path);
    if (const auto it = h.asset_uuids.find(key); it != h.asset_uuids.end()) return it->second;
    Uuid id;
    if (!Uuid::parse(path, id)) {
        if (h.options.asset_resolver) {
            auto r = h.options.asset_resolver(path);
            if (!r) luaL_error(L, "%s: cannot resolve '%s': %s", fn, key.c_str(), r.error().message.c_str());
            id = *r;
        } else {
            auto file = fs::resolve_under(h.options.assets_root, path);
            if (!file) luaL_error(L, "%s: cannot resolve '%s': %s", fn, key.c_str(), file.error().message.c_str());
            sfs::path meta = *file;
            meta += ".meta";
            bool found = false;
            if (auto text = fs::read_text(meta, 1u << 20))
                if (auto doc = json::parse(*text); doc && (*doc)["uuid"].is_string()) found = Uuid::parse((*doc)["uuid"].as_string(), id);
            if (!found) luaL_error(L, "%s: '%s' is not an imported asset (no UUID in its .meta file)", fn, key.c_str());
        }
        if (id.is_nil()) luaL_error(L, "%s: '%s' has no asset UUID", fn, key.c_str());
    }
    h.asset_uuids.emplace(key, id);
    h.asset_paths.emplace(id, key);
    return id;
}


void push_asset(lua_State* L, const Uuid& id) {
    if (id.is_nil()) {
        lua_pushnil(L);
        return;
    }
    auto& h = host_of(L);
    const auto it = h.asset_paths.find(id);
    const std::string text = it != h.asset_paths.end() ? it->second : id.to_string();
    lua_pushlstring(L, text.data(), text.size());
}


scene::MeshRendererComponent& check_mesh_renderer(lua_State* L, scene::Scene& s, Entity e) {
    auto* m = s.world().get<scene::MeshRendererComponent>(e);
    if (!m) luaL_error(L, "entity has no MeshRenderer component");
    return *m;
}


// entity:set_material(path | uuid | nil): the MeshRenderer's .vmat material (nil: the mesh's own).
int entity_set_material(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto& m = check_mesh_renderer(L, s, e);
    if (lua_isnoneornil(L, 2)) {
        m.material_asset = {};
        return 0;
    }
    const std::string_view path = luaL_checkstring(L, 2);
    Uuid tmp;
    if (!Uuid::parse(path, tmp) && !path.ends_with(".vmat")) luaL_error(L, "set_material: '%s' is not a .vmat material", std::string(path).c_str());
    m.material_asset = resolve_asset(L, path, "set_material");
    return 0;
}

// entity:material() -> path (or UUID string when set outside scripts) | nil
int entity_material(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* m = s.world().get<scene::MeshRendererComponent>(e);
    if (!m) lua_pushnil(L);
    else push_asset(L, m->material_asset);
    return 1;
}

// ---- tilemaps ------------------------------------------------------------------------------
tilemap::TilemapComponent& tilemap_of(lua_State* L, scene::Scene& s, Entity e) {
    auto* m = s.world().get<tilemap::TilemapComponent>(e);
    if (!m) luaL_error(L, "entity has no Tilemap component");
    return *m;
}

std::int32_t check_cell(lua_State* L, int idx) {
    const double v = luaL_checknumber(L, idx);
    if (!(v >= -tilemap::kMaxCoordinate && v <= tilemap::kMaxCoordinate))
        luaL_error(L, "tile coordinate %f is out of range", v);
    return static_cast<std::int32_t>(std::floor(v));
}

std::int32_t opt_tile(lua_State* L, int idx) {
    if (lua_isnoneornil(L, idx)) return -1;
    const double v = luaL_checknumber(L, idx);
    if (!(v >= -1 && v < tilemap::kMaxTiles)) luaL_error(L, "tile index %f is out of range", v);
    return static_cast<std::int32_t>(v);
}

// Quarter turns counter-clockwise (ADR-2685), any whole number, taken modulo 4.
std::uint8_t opt_rotation(lua_State* L, int idx) {
    if (lua_isnoneornil(L, idx)) return 0;
    const double v = luaL_checknumber(L, idx);
    if (!(std::isfinite(v) && v == std::floor(v) && std::abs(v) <= 1e9))
        luaL_error(L, "rotation must be a whole number of quarter turns, got %f", v);
    return static_cast<std::uint8_t>(((static_cast<std::int64_t>(v) % 4) + 4) % 4);
}

// entity:set_tile(x, y, tile | nil, flip_x?, flip_y?, rotation?): paints (or erases with nil)
// one cell; rotation is quarter turns counter-clockwise, applied after the flips (ADR-2685).
int entity_set_tile(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto& m = tilemap_of(L, s, e);
    const std::int32_t x = check_cell(L, 2), y = check_cell(L, 3);
    tilemap::set_tile(m, x, y, opt_tile(L, 4), lua_toboolean(L, 5) != 0, lua_toboolean(L, 6) != 0, opt_rotation(L, 7));
    return 0;
}

// entity:tile(x, y) -> tile index or nil, flip_x, flip_y, rotation
int entity_tile(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto& m = tilemap_of(L, s, e);
    const tilemap::Cell* c = m.cell(check_cell(L, 2), check_cell(L, 3));
    if (!c || c->tile < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, c->tile);
    lua_pushboolean(L, c->flip_x);
    lua_pushboolean(L, c->flip_y);
    lua_pushinteger(L, c->rotation & 3);
    return 4;
}

// entity:fill_tiles(x0, y0, x1, y1, tile | nil, flip_x?, flip_y?, rotation?) -> cells changed
// (inclusive rectangle).
int entity_fill_tiles(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto& m = tilemap_of(L, s, e);
    const std::int32_t x0 = check_cell(L, 2), y0 = check_cell(L, 3), x1 = check_cell(L, 4), y1 = check_cell(L, 5);
    const std::uint64_t area = static_cast<std::uint64_t>(std::abs(static_cast<std::int64_t>(x1) - x0) + 1) *
                               static_cast<std::uint64_t>(std::abs(static_cast<std::int64_t>(y1) - y0) + 1);
    if (area > tilemap::kMaxFillCells) luaL_error(L, "fill_tiles: rectangle has more than %d cells", static_cast<int>(tilemap::kMaxFillCells));
    lua_pushnumber(L, static_cast<double>(tilemap::fill_tiles(m, x0, y0, x1, y1, opt_tile(L, 6), lua_toboolean(L, 7) != 0,
                                                                          lua_toboolean(L, 8) != 0, opt_rotation(L, 9))));
    return 1;
}

// entity:clear_tiles()
int entity_clear_tiles(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    tilemap::clear_tiles(tilemap_of(L, s, e));
    return 0;
}

// entity:paint_terrain(x, y, name | nil): autotiled painting with the tile set's terrain rules.
int entity_paint_terrain(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    tilemap_of(L, s, e);
    const std::int32_t x = check_cell(L, 2), y = check_cell(L, 3);
    const auto* rt = s.world().get<tilemap::TilemapRuntime>(e);
    if (!rt || !rt->tileset) luaL_error(L, "paint_terrain: the tilemap's tile set is not loaded");
    std::int32_t terrain = -1;
    if (!lua_isnoneornil(L, 4)) {
        const char* name = luaL_checkstring(L, 4);
        terrain = rt->tileset->terrain_index(name);
        if (terrain < 0) luaL_error(L, "paint_terrain: the tile set has no terrain '%s'", name);
    }
    const auto ts = rt->tileset; // keep alive while painting
    tilemap::paint_terrain(tilemap_of(L, s, e), *ts, x, y, terrain);
    return 0;
}

// entity:world_to_tile(point) -> x, y of the cell containing a world position.
int entity_world_to_tile(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto& m = tilemap_of(L, s, e);
    const math::Vec3 local = math::inverse(s.world_matrix(e)).transform_point(check_vec3(L, 2));
    // A point outside the tile coordinate range (or not finite) errors as set_tile does, instead of
    // converting an out-of-range float to int (ADR-1325).
    const double cx = std::floor(static_cast<double>(local.x) / std::max(m.cell_size.x, 1e-6f));
    const double cy = std::floor(static_cast<double>(local.y) / std::max(m.cell_size.y, 1e-6f));
    const double lim = tilemap::kMaxCoordinate;
    if (!(cx >= -lim && cx <= lim && cy >= -lim && cy <= lim))
        luaL_error(L, "world_to_tile: the point is outside the tile coordinate range");
    lua_pushinteger(L, static_cast<int>(cx));
    lua_pushinteger(L, static_cast<int>(cy));
    return 2;
}

// entity:tile_to_world(x, y) -> world position of the cell's centre.
int entity_tile_to_world(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto& m = tilemap_of(L, s, e);
    const double x = luaL_checknumber(L, 2), y = luaL_checknumber(L, 3);
    const math::Vec3 local{(static_cast<float>(std::floor(x)) + 0.5f) * m.cell_size.x,
                           (static_cast<float>(std::floor(y)) + 0.5f) * m.cell_size.y, 0.0f};
    push_vec3(L, s.world_matrix(e).transform_point(local));
    return 1;
}

// entity:tile_bounds() -> min_x, min_y, max_x, max_y (inclusive) or nil when empty.
int entity_tile_bounds(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const tilemap::TileBounds b = tilemap::bounds(tilemap_of(L, s, e));
    if (b.empty()) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, b.min_x);
    lua_pushinteger(L, b.min_y);
    lua_pushinteger(L, b.max_x);
    lua_pushinteger(L, b.max_y);
    return 4;
}

// entity:set_uv_scroll(vector): UV units per second.
int entity_set_uv_scroll(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const math::Vec3 v = check_vec3(L, 2);
    overrides_of(s, e).uv_scroll = {v.x, v.y};
    return 0;
}

// entity:set_emissive(vector | nil, strength?): overrides the material's emissive colour (nil
// restores the material's).
int entity_set_emissive(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (lua_isnoneornil(L, 2)) {
        if (auto* o = s.world().get<gameplay::MaterialOverridesComponent>(e)) o->override_emissive = false;
        return 0;
    }
    const math::Vec3 c = check_vec3(L, 2);
    auto& o = overrides_of(s, e);
    o.override_emissive = true;
    o.emissive = {c.x, c.y, c.z, 1};
    if (!lua_isnoneornil(L, 3)) o.emissive_strength = std::max(0.0f, static_cast<float>(luaL_checknumber(L, 3)));
    return 0;
}


// entity:ui_state() -> {visible, hovered, pressed, focused, x, y, width, height, clicks}
// (pixels, from the last layout) or nil before the first layout.
int entity_ui_state(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* st = s.world().get<gameui::UiStateComponent>(e);
    if (!st) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 9);
    const auto set_b = [&](const char* k, bool v) {
        lua_pushboolean(L, v);
        lua_setfield(L, -2, k);
    };
    const auto set_n = [&](const char* k, double v) {
        lua_pushnumber(L, v);
        lua_setfield(L, -2, k);
    };
    set_b("visible", st->visible);
    set_b("hovered", st->hovered);
    set_b("pressed", st->pressed);
    set_b("focused", st->focused);
    set_n("x", st->rect.x);
    set_n("y", st->rect.y);
    set_n("width", st->rect.w);
    set_n("height", st->rect.h);
    set_n("clicks", static_cast<double>(st->clicks));
    return 1;
}

// ui.screen_size() -> width, height (pixels the UI is laid out for).
int ui_screen_size(lua_State* L) {
    const math::Vec2 sz = gameui::screen_size(scene_of(L));
    lua_pushnumber(L, sz.x);
    lua_pushnumber(L, sz.y);
    return 2;
}

// ui.safe_area() -> {x, y, width, height}: the part of the screen clear of notches, cutouts,
// rounded corners and system bars, in the pixels of ui.screen_size() (ADR-1155).
int ui_safe_area(lua_State* L) {
    const gameui::Rect r = gameui::safe_area(scene_of(L));
    lua_createtable(L, 0, 4);
    const auto set_n = [&](const char* k, double v) {
        lua_pushnumber(L, v);
        lua_setfield(L, -2, k);
    };
    set_n("x", r.x);
    set_n("y", r.y);
    set_n("width", r.w);
    set_n("height", r.h);
    return 1;
}

int ui_pointer_over(lua_State* L) {
    lua_pushboolean(L, gameui::pointer_over_ui(scene_of(L)));
    return 1;
}

int ui_focus(lua_State* L) {
    auto& s = scene_of(L);
    gameui::focus(s, lua_isnoneornil(L, 1) ? Entity{} : check_live(L, 1, s));
    return 0;
}

int ui_focused(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = gameui::focused(s);
    push_entity(L, s.world().alive(e) ? e : Entity{});
    return 1;
}

// ui.focused_link() / ui.hovered_link() -> text entity, id (nil when none) (ADR-1461).
static int push_link_ref(lua_State* L, scene::Scene& s, const gameui::LinkRef& r) {
    if (r.text.is_null() || !s.world().alive(r.text)) {
        lua_pushnil(L);
        return 1;
    }
    push_entity(L, r.text);
    lua_pushlstring(L, r.id.data(), r.id.size());
    return 2;
}

int ui_focused_link(lua_State* L) {
    auto& s = scene_of(L);
    return push_link_ref(L, s, gameui::focused_link(s));
}

int ui_hovered_link(lua_State* L) {
    auto& s = scene_of(L);
    return push_link_ref(L, s, gameui::hovered_link(s));
}

// ui.focus_link(text?, id) -> boolean: false when that link was not drawn last frame.
int ui_focus_link(lua_State* L) {
    auto& s = scene_of(L);
    if (lua_isnoneornil(L, 1)) {
        (void)gameui::focus_link(s, {}, {});
        lua_pushboolean(L, true);
        return 1;
    }
    const Entity e = check_live(L, 1, s);
    lua_pushboolean(L, gameui::focus_link(s, e, luaL_checkstring(L, 2)));
    return 1;
}

int ui_click(lua_State* L) {
    auto& s = scene_of(L);
    lua_pushboolean(L, gameui::click(s, check_live(L, 1, s)));
    return 1;
}

// ---- accessibility (ADR-0609) ----
// accessibility.settings() -> table of the player's options (see gameui::settings_to_json).
int access_settings(lua_State* L) {
    const json::Value v = gameui::settings_to_json(gameui::accessibility(scene_of(L)));
    lua_createtable(L, 0, static_cast<int>(v.size()));
    for (const auto& [k, f] : v.as_object()) {
        if (f.is_bool()) lua_pushboolean(L, f.as_bool());
        else if (f.is_number()) lua_pushnumber(L, f.as_number());
        else lua_pushstring(L, f.as_string_or("").c_str());
        lua_setfield(L, -2, k.c_str());
    }
    return 1;
}

// accessibility.set{text_scale = 1.25, color_vision = "deuteranopia", ...}: changes only the
// keys given; unknown keys and bad values raise an error. Returns the settings now in force.
int access_set(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    auto& sc = scene_of(L);
    json::Value v = gameui::settings_to_json(gameui::accessibility(sc));
    lua_pushnil(L);
    while (lua_next(L, 1) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) luaL_error(L, "accessibility.set: keys are option names");
        const std::string key = lua_tostring(L, -2);
        const json::Value* cur = v.find(key);
        if (!cur) luaL_error(L, "accessibility.set: unknown option '%s'", key.c_str());
        if (cur->is_bool()) {
            if (!lua_isboolean(L, -1)) luaL_error(L, "accessibility.set: %s must be true or false", key.c_str());
            v.set(key, json::Value(static_cast<bool>(lua_toboolean(L, -1))));
        } else if (cur->is_number()) {
            if (lua_type(L, -1) != LUA_TNUMBER) luaL_error(L, "accessibility.set: %s must be a number", key.c_str());
            v.set(key, json::Value(static_cast<double>(lua_tonumber(L, -1))));
        } else {
            if (lua_type(L, -1) != LUA_TSTRING) luaL_error(L, "accessibility.set: %s must be a string", key.c_str());
            const std::string val = lua_tostring(L, -1);
            gameui::ColorVision cv;
            if (key == "color_vision" && !gameui::parse_color_vision(val, cv))
                luaL_error(L, "accessibility.set: color_vision is none, protanopia, deuteranopia, tritanopia or achromatopsia");
            if (key == "color_filter" && val != "correct" && val != "simulate")
                luaL_error(L, "accessibility.set: color_filter is correct or simulate");
            v.set(key, json::Value(val));
        }
        lua_pop(L, 1);
    }
    gameui::set_accessibility(sc, gameui::settings_from_json(v));
    return access_settings(L);
}

// accessibility.subtitle(text, seconds?, speaker?) -> id
int access_subtitle(lua_State* L) {
    std::size_t n = 0;
    const char* text = luaL_checklstring(L, 1, &n);
    const double secs = luaL_optnumber(L, 2, 0.0);
    std::size_t sn = 0;
    const char* speaker = luaL_optlstring(L, 3, "", &sn);
    lua_pushinteger(L, static_cast<int>(gameui::show_subtitle(scene_of(L), {text, n}, static_cast<float>(secs), {speaker, sn})));
    return 1;
}

// accessibility.clear_subtitles(id?): one line, or every line without an id.
int access_clear_subtitles(lua_State* L) {
    auto& sc = scene_of(L);
    if (lua_isnoneornil(L, 1)) {
        gameui::clear_subtitles(sc);
        lua_pushboolean(L, 1);
    } else {
        lua_pushboolean(L, gameui::remove_subtitle(sc, static_cast<std::uint32_t>(luaL_checkinteger(L, 1))));
    }
    return 1;
}

// accessibility.announce(text): queued for the screen reader / speech output.
int access_announce(lua_State* L) {
    std::size_t n = 0;
    const char* text = luaL_checklstring(L, 1, &n);
    gameui::announce(scene_of(L), {text, n});
    return 0;
}

// accessibility.name(entity) -> the element's spoken name with its state.
int access_name(lua_State* L) {
    auto& sc = scene_of(L);
    const std::string n = gameui::accessible_name(sc, check_live(L, 1, sc));
    lua_pushlstring(L, n.data(), n.size());
    return 1;
}


// Fills `{name}` placeholders of `pattern` from the table at stack index `params` (0: none).
// `count`, when given, fills `{count}` unless the table sets it.
static std::string loc_format(lua_State* L, std::string_view pattern, int params, const std::string* count = nullptr) {
    return gameui::format_text(pattern, [L, params, count](std::string_view name) -> std::optional<std::string> {
        std::optional<std::string> v;
        if (params != 0) {
            lua_pushlstring(L, name.data(), name.size());
            lua_rawget(L, params);
            if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER) {
                size_t len = 0;
                const char* str = luaL_tolstring(L, -1, &len);
                v.emplace(str, len);
                lua_pop(L, 1);
            } else if (lua_isboolean(L, -1)) {
                v.emplace(lua_toboolean(L, -1) ? "true" : "false");
            }
            lua_pop(L, 1);
        }
        if (!v && count && name == "count") v = *count;
        return v;
    });
}

// loc.text(key, params?) -> string: the key's text in the current locale (then the fallback
// locale) with `{name}` placeholders filled from `params`. Unknown keys return the key itself,
// so a missing translation is visible on screen.
int loc_text(lua_State* L) {
    const std::string_view key = luaL_checkstring(L, 1);
    const std::string* s = host_of(L).loc().find(key);
    const std::string_view pattern = s ? std::string_view(*s) : key;
    if (lua_isnoneornil(L, 2)) {
        lua_pushlstring(L, pattern.data(), pattern.size());
        return 1;
    }
    luaL_checktype(L, 2, LUA_TTABLE);
    const std::string out = loc_format(L, pattern, 2);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

// loc.plural(key, count, params?) -> string (ADR-0286): the plural form of `key` for `count` in
// the current locale (`key.=N`, then the locale's CLDR category such as `key.few`, then
// `key.other`, then `key`; the fallback locale after that), with `{count}` filled from `count`
// unless `params` sets it. Unknown keys return the key itself.
static int loc_plural_of(lua_State* L, gameui::PluralType type) {
    const std::string_view key = luaL_checkstring(L, 1);
    const double count = luaL_checknumber(L, 2);
    if (!lua_isnoneornil(L, 3)) luaL_checktype(L, 3, LUA_TTABLE);
    size_t len = 0;
    lua_pushvalue(L, 2);
    const char* count_str = luaL_tolstring(L, -1, &len);
    const std::string count_text(count_str, len);
    lua_pop(L, 2);
    const std::string* s = host_of(L).loc().find_plural(key, count, type);
    const std::string_view pattern = s ? std::string_view(*s) : key;
    const std::string out = loc_format(L, pattern, lua_isnoneornil(L, 3) ? 0 : 3, &count_text);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}
int loc_plural(lua_State* L) { return loc_plural_of(L, gameui::PluralType::Cardinal); }
// loc.ordinal(key, count, params?) -> string (ADR-0294): as loc.plural with the locale's ordinal
// categories, for ranks such as "{count}st" / "{count}nd" / "{count}rd" / "{count}th".
int loc_ordinal(lua_State* L) { return loc_plural_of(L, gameui::PluralType::Ordinal); }

// loc.select(key, choice, params?) -> string (ADR-1196): `key.<choice>`, then `key.other`, then
// `key` (for grammatical gender: "pronoun.female", "pronoun.male", "pronoun.other").
int loc_select(lua_State* L) {
    const std::string_view key = luaL_checkstring(L, 1);
    const std::string_view choice = luaL_checkstring(L, 2);
    if (!lua_isnoneornil(L, 3)) luaL_checktype(L, 3, LUA_TTABLE);
    const std::string* s = host_of(L).loc().find_select(key, choice);
    const std::string_view pattern = s ? std::string_view(*s) : key;
    const std::string out = loc_format(L, pattern, lua_isnoneornil(L, 3) ? 0 : 3);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

// loc.plural_range(key, start, end, params?) -> string (ADR-1194): the plural form of `key` for the
// range start..end in the current locale (CLDR plural ranges, then `key.other`, then `key`), with
// `{start}` and `{end}` filled from the numbers unless `params` sets them.
int loc_plural_range(lua_State* L) {
    const std::string_view key = luaL_checkstring(L, 1);
    const double start = luaL_checknumber(L, 2);
    const double end = luaL_checknumber(L, 3);
    const bool has_params = !lua_isnoneornil(L, 4);
    if (has_params) luaL_checktype(L, 4, LUA_TTABLE);
    lua_createtable(L, 0, 4); // the params with start and end added
    const int params = lua_gettop(L);
    if (has_params) {
        lua_pushnil(L);
        while (lua_next(L, 4) != 0) {
            lua_pushvalue(L, -2);
            lua_insert(L, -2);
            lua_settable(L, params);
        }
    }
    for (const auto& [name, index] : {std::pair{"start", 2}, std::pair{"end", 3}}) {
        lua_getfield(L, params, name);
        const bool set = !lua_isnil(L, -1);
        lua_pop(L, 1);
        if (!set) {
            lua_pushvalue(L, index);
            lua_setfield(L, params, name);
        }
    }
    const std::string* s = host_of(L).loc().find_plural_range(key, start, end);
    const std::string_view pattern = s ? std::string_view(*s) : key;
    const std::string out = loc_format(L, pattern, params);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

// loc.plural_range_category(start, end, locale?) -> category name (ADR-1194).
int loc_plural_range_category(lua_State* L) {
    const double start = luaL_checknumber(L, 1);
    const double end = luaL_checknumber(L, 2);
    const std::string locale = lua_isnoneornil(L, 3) ? host_of(L).loc().locale() : std::string(luaL_checkstring(L, 3));
    const std::string_view name = gameui::plural_category_name(gameui::plural_range_category(locale, start, end));
    lua_pushlstring(L, name.data(), name.size());
    return 1;
}

// loc.plural_category(count, locale?) -> "zero" | "one" | "two" | "few" | "many" | "other": the
// CLDR cardinal category of `count` in `locale` (default: the current locale).
static int loc_category_of(lua_State* L, gameui::PluralType type) {
    const double count = luaL_checknumber(L, 1);
    const std::string locale = lua_isnoneornil(L, 2) ? host_of(L).loc().locale() : std::string(luaL_checkstring(L, 2));
    const std::string_view name = gameui::plural_category_name(gameui::plural_category(locale, count, type));
    lua_pushlstring(L, name.data(), name.size());
    return 1;
}
int loc_plural_category(lua_State* L) { return loc_category_of(L, gameui::PluralType::Cardinal); }
// loc.ordinal_category(count, locale?) -> category name (ADR-0294): the CLDR ordinal category.
int loc_ordinal_category(lua_State* L) { return loc_category_of(L, gameui::PluralType::Ordinal); }

int loc_has(lua_State* L) {
    lua_pushboolean(L, host_of(L).loc().has(luaL_checkstring(L, 1)));
    return 1;
}

int loc_locale(lua_State* L) {
    const std::string& code = host_of(L).loc().locale();
    lua_pushlstring(L, code.data(), code.size());
    return 1;
}

// loc.set_locale(code) -> bool: switches every keyed UiText and later loc.text calls for the rest
// of the session (scene loads keep it). False when there is no table for `code`.
int loc_set_locale(lua_State* L) {
    lua_pushboolean(L, host_of(L).loc().set_locale(luaL_checkstring(L, 1)));
    return 1;
}

int loc_locales(lua_State* L) {
    const auto codes = host_of(L).loc().locales();
    lua_createtable(L, static_cast<int>(codes.size()), 0);
    for (std::size_t i = 0; i < codes.size(); ++i) {
        lua_pushlstring(L, codes[i].data(), codes[i].size());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

// loc.name(code?) -> the table's display name ("name" in the file), else the code.
int loc_name(lua_State* L) {
    gameui::Localization& l = host_of(L).loc();
    const std::string code = lua_isnoneornil(L, 1) ? l.locale() : std::string(luaL_checkstring(L, 1));
    const gameui::StringTable* t = l.table(code);
    const std::string& name = t && !t->display_name().empty() ? t->display_name() : code;
    lua_pushlstring(L, name.data(), name.size());
    return 1;
}

// entity:play_animation(clip, fade?, restart?) -> bool. Cross-fades the entity's Animator to
// `clip` over `fade` seconds (default: the Animator's crossfade). Before the animation system
// has run on this scene the clip is only recorded on the component (applied next update).
int entity_play_animation(lua_State* L) {
    const AssetLoadPause pause{L, "play_animation"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string clip = luaL_checkstring(L, 2);
    const float fade = static_cast<float>(luaL_optnumber(L, 3, -1.0));
    const bool restart = lua_isnoneornil(L, 4) ? true : lua_toboolean(L, 4) != 0;
    if (auto* sys = animation::system_of(s)) {
        lua_pushboolean(L, sys->play(s, e, clip, fade, restart));
        return 1;
    }
    auto* a = s.world().get<animation::AnimatorComponent>(e);
    if (a) {
        a->clip = clip;
        a->playing = true;
    }
    lua_pushboolean(L, a != nullptr);
    return 1;
}


// --- Hand poses (animation/hand_pose.hpp) ---------------------------------------------------

namespace {
// The entity's Animator, or the first one below it (a character's root holds its model).
Entity hand_target(scene::Scene& s, Entity e) {
    if (s.world().has<animation::AnimatorComponent>(e)) return e;
    for (const Entity c : s.children(e)) {
        const Entity a = hand_target(s, c);
        if (a != Entity{}) return a;
    }
    return Entity{};
}
} // namespace

// entity:set_hand_pose(side, preset, weight?) -> bool. `side` is "left", "right" or "both";
// `preset` a hand preset ("relaxed", "open", "spread", "fist", "point", "grip", "pinch",
// "thumbs_up", "peace", "rock", "claw", "ok"), "custom" or "none". Adds a HandPose to the entity's
// Animator if it has none. False when there is no Animator or the preset is unknown.
int entity_set_hand_pose(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string side = luaL_checkstring(L, 2);
    const std::string preset = luaL_checkstring(L, 3);
    const float weight = std::clamp(static_cast<float>(luaL_optnumber(L, 4, 1.0)), 0.0f, 1.0f);
    if (side != "left" && side != "right" && side != "both") luaL_error(L, "set_hand_pose: side must be \"left\", \"right\" or \"both\"");
    if (preset != "custom" && preset != "none" && !animation::hand_preset(preset)) {
        lua_pushboolean(L, false);
        return 1;
    }
    const Entity a = hand_target(s, e);
    if (a == Entity{}) {
        lua_pushboolean(L, false);
        return 1;
    }
    if (!s.world().has<animation::HandPoseComponent>(a)) s.world().add<animation::HandPoseComponent>(a);
    auto* hp = s.world().get<animation::HandPoseComponent>(a);
    hp->enabled = true;
    if (side != "right") {
        hp->left = preset;
        hp->left_weight = weight;
    }
    if (side != "left") {
        hp->right = preset;
        hp->right_weight = weight;
    }
    lua_pushboolean(L, true);
    return 1;
}

// entity:set_hand_curl({thumb, index, middle, ring, pinky, spread}, side?) -> bool. Sets the
// "custom" shape (curl 0 = straight, 1 = closed) and switches `side` (default "both") to it.
int entity_set_hand_curl(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    luaL_checktype(L, 2, LUA_TTABLE);
    const std::string side = luaL_optstring(L, 3, "both");
    const Entity a = hand_target(s, e);
    if (a == Entity{}) {
        lua_pushboolean(L, false);
        return 1;
    }
    if (!s.world().has<animation::HandPoseComponent>(a)) s.world().add<animation::HandPoseComponent>(a);
    auto* hp = s.world().get<animation::HandPoseComponent>(a);
    auto field = [&](const char* k, float& out) {
        lua_getfield(L, 2, k);
        if (lua_isnumber(L, -1)) out = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    };
    field("thumb", hp->thumb);
    field("index", hp->index);
    field("middle", hp->middle);
    field("ring", hp->ring);
    field("pinky", hp->pinky);
    field("spread", hp->spread);
    hp->enabled = true;
    if (side != "right") hp->left = "custom";
    if (side != "left") hp->right = "custom";
    lua_pushboolean(L, true);
    return 1;
}

// entity:hand_pose() -> {left, right, left_weight, right_weight} or nil without a HandPose.
int entity_hand_pose(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const Entity a = hand_target(s, e);
    const auto* hp = a == Entity{} ? nullptr : s.world().get<animation::HandPoseComponent>(a);
    if (!hp) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 4);
    lua_pushstring(L, hp->left.c_str());
    lua_setfield(L, -2, "left");
    lua_pushstring(L, hp->right.c_str());
    lua_setfield(L, -2, "right");
    lua_pushnumber(L, hp->left_weight);
    lua_setfield(L, -2, "left_weight");
    lua_pushnumber(L, hp->right_weight);
    lua_setfield(L, -2, "right_weight");
    return 1;
}

// --- Body shape (animation/body_shape.hpp, ADR-0352) ------------------------------------------

namespace {
struct BodyField {
    const char* name;
    float animation::BodyShapeComponent::*field;
};
constexpr BodyField kBodyFields[] = {
    {"height", &animation::BodyShapeComponent::height},       {"head", &animation::BodyShapeComponent::head},
    {"neck", &animation::BodyShapeComponent::neck},           {"torso", &animation::BodyShapeComponent::torso},
    {"shoulders", &animation::BodyShapeComponent::shoulders}, {"chest", &animation::BodyShapeComponent::chest},
    {"waist", &animation::BodyShapeComponent::waist},         {"hips", &animation::BodyShapeComponent::hips},
    {"arms", &animation::BodyShapeComponent::arms},           {"legs", &animation::BodyShapeComponent::legs},
    {"hands", &animation::BodyShapeComponent::hands},         {"feet", &animation::BodyShapeComponent::feet},
    {"muscle", &animation::BodyShapeComponent::muscle},       {"weight", &animation::BodyShapeComponent::weight},
    {"face_width", &animation::BodyShapeComponent::face_width}, {"face_length", &animation::BodyShapeComponent::face_length},
    {"jaw", &animation::BodyShapeComponent::jaw},             {"chin", &animation::BodyShapeComponent::chin},
    {"eyes", &animation::BodyShapeComponent::eyes},
};
} // namespace

// entity:set_body(preset_or_table) -> bool. A preset name ("average", "athletic", "heroic",
// "slender", "heavy", "stocky", "child", "elder", "giant") replaces the whole shape; a table sets
// only the listed fields (height, head, neck, torso, shoulders, chest, waist, hips, arms, legs,
// hands, feet: 0.25..3, 1 = as authored; muscle, weight: 0..1, 0.5 = average; face_width,
// face_length, jaw, chin: 0.75..1.25 and eyes: 0.85..1.15, applied at evaluation) and may name a
// `preset` to start from. Adds a BodyShape to the entity's Animator if it has none. False when
// there is no Animator or the preset is unknown.
int entity_set_body(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (!lua_isstring(L, 2) && !lua_istable(L, 2)) luaL_error(L, "set_body: expected a preset name or a table");
    const Entity a = hand_target(s, e);
    if (a == Entity{}) {
        lua_pushboolean(L, false);
        return 1;
    }
    animation::BodyShapeComponent shape;
    if (const auto* cur = s.world().get<animation::BodyShapeComponent>(a)) shape = *cur;
    shape.enabled = true;
    if (lua_type(L, 2) == LUA_TSTRING) {
        if (!animation::apply_body_preset(shape, lua_tostring(L, 2))) {
            lua_pushboolean(L, false);
            return 1;
        }
    } else {
        lua_getfield(L, 2, "preset");
        if (lua_isstring(L, -1) && !animation::apply_body_preset(shape, lua_tostring(L, -1))) {
            lua_pop(L, 1);
            lua_pushboolean(L, false);
            return 1;
        }
        lua_pop(L, 1);
        for (const BodyField& f : kBodyFields) {
            lua_getfield(L, 2, f.name);
            if (lua_isnumber(L, -1)) {
                const bool macro = std::string_view(f.name) == "muscle" || std::string_view(f.name) == "weight";
                const float v = static_cast<float>(lua_tonumber(L, -1));
                shape.*f.field = std::isfinite(v) ? std::clamp(v, macro ? 0.0f : 0.25f, macro ? 1.0f : 3.0f) : (macro ? 0.5f : 1.0f);
            }
            lua_pop(L, 1);
        }
    }
    if (!s.world().has<animation::BodyShapeComponent>(a)) s.world().add<animation::BodyShapeComponent>(a);
    *s.world().get<animation::BodyShapeComponent>(a) = shape;
    lua_pushboolean(L, true);
    return 1;
}

// entity:body() -> table of the shape's fields (all neutral without a BodyShape), or nil when
// the entity has no Animator.
int entity_body(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const Entity a = hand_target(s, e);
    if (a == Entity{}) {
        lua_pushnil(L);
        return 1;
    }
    animation::BodyShapeComponent shape;
    if (const auto* cur = s.world().get<animation::BodyShapeComponent>(a)) shape = *cur;
    lua_createtable(L, 0, static_cast<int>(std::size(kBodyFields)) + 1);
    for (const BodyField& f : kBodyFields) {
        lua_pushnumber(L, shape.*f.field);
        lua_setfield(L, -2, f.name);
    }
    lua_pushboolean(L, shape.enabled);
    lua_setfield(L, -2, "enabled");
    return 1;
}

// entity:animation() -> {valid, clip, time, duration, playing, looping, finished, blend,
// controlled, state, normalized_time}
int entity_animation(lua_State* L) {
    const AssetLoadPause pause{L, "animation"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    animation::AnimatorStatus st;
    if (auto* sys = animation::system_of(s)) st = sys->status(s, e);
    else if (const auto* a = s.world().get<animation::AnimatorComponent>(e)) {
        st.clip = a->clip;
        st.time = a->time;
        st.playing = a->playing;
        st.looping = a->loop;
    }
    lua_createtable(L, 0, 11);
    lua_pushboolean(L, st.valid);
    lua_setfield(L, -2, "valid");
    lua_pushstring(L, st.clip.c_str());
    lua_setfield(L, -2, "clip");
    lua_pushnumber(L, st.time);
    lua_setfield(L, -2, "time");
    lua_pushnumber(L, st.duration);
    lua_setfield(L, -2, "duration");
    lua_pushboolean(L, st.playing);
    lua_setfield(L, -2, "playing");
    lua_pushboolean(L, st.looping);
    lua_setfield(L, -2, "looping");
    lua_pushboolean(L, st.finished);
    lua_setfield(L, -2, "finished");
    lua_pushnumber(L, st.blend);
    lua_setfield(L, -2, "blend");
    lua_pushboolean(L, st.controlled);
    lua_setfield(L, -2, "controlled");
    lua_pushlstring(L, st.state.data(), st.state.size());
    lua_setfield(L, -2, "state");
    lua_pushnumber(L, st.normalized_time);
    lua_setfield(L, -2, "normalized_time");
    return 1;
}


// --- Animation controllers (.vanim, ADR-0068) ------------------------------------------------
// All of these need the animation system (they return false/nil before it runs on the scene) and an
// Animator whose `controller` loaded. Bool and trigger parameters read back as booleans.

namespace {
void push_param_value(lua_State* L, animation::ParamType t, float v) {
    if (t == animation::ParamType::Bool || t == animation::ParamType::Trigger) lua_pushboolean(L, v != 0.0f);
    else lua_pushnumber(L, v);
}
} // namespace

// entity:set_anim_param(name, value) -> bool. `value` is a number or boolean; ints round, bools
// and triggers treat non-zero as true. False when there is no such parameter.
int entity_set_anim_param(lua_State* L) {
    const AssetLoadPause pause{L, "set_anim_param"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    float value = 0;
    if (lua_isboolean(L, 3)) value = lua_toboolean(L, 3) != 0 ? 1.0f : 0.0f;
    else value = static_cast<float>(luaL_checknumber(L, 3));
    auto* sys = animation::system_of(s);
    lua_pushboolean(L, sys != nullptr && sys->set_parameter(s, e, name, value));
    return 1;
}

// entity:anim_param(name) -> number | boolean | nil
int entity_anim_param(lua_State* L) {
    const AssetLoadPause pause{L, "anim_param"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    auto* sys = animation::system_of(s);
    const auto* a = s.world().get<animation::AnimatorComponent>(e);
    const std::optional<float> v = sys ? sys->parameter(s, e, name) : std::nullopt;
    if (!v || !a) {
        lua_pushnil(L);
        return 1;
    }
    animation::ParamType t = animation::ParamType::Float;
    if (auto c = sys->controller(a->controller)) {
        const std::int32_t i = c->find_parameter(name);
        if (i >= 0) t = c->parameters[static_cast<std::size_t>(i)].type;
    }
    push_param_value(L, t, *v);
    return 1;
}

// entity:anim_trigger(name) -> bool. Sets a trigger; the transition that uses it consumes it.
int entity_anim_trigger(lua_State* L) {
    const AssetLoadPause pause{L, "anim_trigger"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* sys = animation::system_of(s);
    lua_pushboolean(L, sys != nullptr && sys->set_trigger(s, e, luaL_checkstring(L, 2)));
    return 1;
}

// entity:reset_anim_trigger(name) -> bool. Clears a trigger that has not fired yet.
int entity_reset_anim_trigger(lua_State* L) {
    const AssetLoadPause pause{L, "reset_anim_trigger"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* sys = animation::system_of(s);
    lua_pushboolean(L, sys != nullptr && sys->reset_trigger(s, e, luaL_checkstring(L, 2)));
    return 1;
}

// entity:anim_state() -> current controller state name, or nil without a running controller.
int entity_anim_state(lua_State* L) {
    const AssetLoadPause pause{L, "anim_state"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* sys = animation::system_of(s);
    if (!sys) {
        lua_pushnil(L);
        return 1;
    }
    const animation::ControllerStatus st = sys->controller_status(s, e);
    if (!st.valid || st.state.empty()) lua_pushnil(L);
    else lua_pushlstring(L, st.state.data(), st.state.size());
    return 1;
}

// entity:anim_events() -> array of {name, clip, state, layer, weight, time}: the clip markers the
// latest animation update passed (ADR-0321), empty when none fired or there is no Animator.
int entity_anim_events(lua_State* L) {
    const AssetLoadPause pause{L, "anim_events"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::vector<animation::AnimationEvent> events;
    if (auto* sys = animation::system_of(s)) events = sys->events(s, e);
    lua_createtable(L, static_cast<int>(events.size()), 0);
    int i = 1;
    for (const animation::AnimationEvent& ev : events) {
        lua_createtable(L, 0, 6);
        lua_pushlstring(L, ev.name.data(), ev.name.size());
        lua_setfield(L, -2, "name");
        lua_pushlstring(L, ev.clip.data(), ev.clip.size());
        lua_setfield(L, -2, "clip");
        lua_pushlstring(L, ev.state.data(), ev.state.size());
        lua_setfield(L, -2, "state");
        lua_pushlstring(L, ev.layer.data(), ev.layer.size());
        lua_setfield(L, -2, "layer");
        lua_pushnumber(L, ev.weight);
        lua_setfield(L, -2, "weight");
        lua_pushnumber(L, ev.time);
        lua_setfield(L, -2, "time");
        lua_rawseti(L, -2, i++);
    }
    return 1;
}

// entity:root_motion() -> {active, applied, position = world-space travel of the latest animation
// update (vector), yaw = radians}. Zero/false until a root-motion state runs.
int entity_root_motion(lua_State* L) {
    const AssetLoadPause pause{L, "root_motion"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    animation::RootMotion m;
    if (auto* sys = animation::system_of(s)) m = sys->root_motion(s, e);
    math::Vec3 world = m.position;
    if (const Entity p = s.parent(e); p != Entity{}) world = s.world_matrix(p).transform_vector(m.position);
    lua_createtable(L, 0, 4);
    lua_pushboolean(L, m.active);
    lua_setfield(L, -2, "active");
    lua_pushboolean(L, m.applied);
    lua_setfield(L, -2, "applied");
    push_vec3(L, world);
    lua_setfield(L, -2, "position");
    lua_pushnumber(L, m.yaw);
    lua_setfield(L, -2, "yaw");
    return 1;
}

// entity:set_ik_target(target, weight?) -> bool. `target` is a world position (vector), an
// entity to follow, or nil to switch the IKConstraint off. False without an IKConstraint.
int entity_set_ik_target(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* c = s.world().get<animation::IkConstraintComponent>(e);
    if (!c) {
        lua_pushboolean(L, false);
        return 1;
    }
    if (lua_isnil(L, 2) || lua_isnone(L, 2)) {
        c->enabled = false;
    } else if (const Entity t = opt_entity(L, 2); t != Entity{}) {
        if (!s.world().alive(t)) luaL_argerror(L, 2, "entity was destroyed");
        c->target = s.uuid(t);
        c->enabled = true;
    } else {
        c->target = {};
        c->target_position = check_vec3(L, 2);
        c->enabled = true;
    }
    if (!lua_isnoneornil(L, 3)) c->weight = std::clamp(static_cast<float>(luaL_checknumber(L, 3)), 0.0f, 1.0f);
    lua_pushboolean(L, true);
    return 1;
}

// entity:ik_state() -> {enabled, weight, solver, target = vector (world), reached = bool} or nil.
// `reached` compares the end joint with the target after the latest animation update.
int entity_ik_state(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto* c = s.world().get<animation::IkConstraintComponent>(e);
    if (!c) {
        lua_pushnil(L);
        return 1;
    }
    math::Vec3 target = c->target_position;
    if (c->target != Uuid{}) {
        if (const Entity t = s.find(c->target); t != Entity{}) target = s.world_matrix(t).transform_point({});
    }
    const math::Vec3 end = s.world_matrix(e).transform_point({});
    static constexpr const char* kSolvers[] = {"two_bone", "chain", "look_at"};
    lua_createtable(L, 0, 5);
    lua_pushboolean(L, c->enabled);
    lua_setfield(L, -2, "enabled");
    lua_pushnumber(L, c->weight);
    lua_setfield(L, -2, "weight");
    lua_pushstring(L, kSolvers[static_cast<int>(c->solver) % 3]);
    lua_setfield(L, -2, "solver");
    push_vec3(L, target);
    lua_setfield(L, -2, "target");
    lua_pushboolean(L, c->solver != animation::IkSolver::LookAt && math::length(end - target) <= std::max(0.01f, c->tolerance));
    lua_setfield(L, -2, "reached");
    return 1;
}

// entity:anim_controller() -> {valid, controller, error, state, previous_state, normalized_time,
// blend, states = {...}, parameters = {name = value}, types = {name = "float"|...},
// weights = {{clip, weight, missing}}}
int entity_anim_controller(lua_State* L) {
    const AssetLoadPause pause{L, "anim_controller"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    animation::ControllerStatus st;
    if (auto* sys = animation::system_of(s)) st = sys->controller_status(s, e);
    else if (const auto* a = s.world().get<animation::AnimatorComponent>(e)) st.controller = a->controller;
    lua_createtable(L, 0, 11);
    lua_pushboolean(L, st.valid);
    lua_setfield(L, -2, "valid");
    lua_pushlstring(L, st.controller.data(), st.controller.size());
    lua_setfield(L, -2, "controller");
    lua_pushlstring(L, st.error.data(), st.error.size());
    lua_setfield(L, -2, "error");
    lua_pushlstring(L, st.state.data(), st.state.size());
    lua_setfield(L, -2, "state");
    lua_pushlstring(L, st.previous_state.data(), st.previous_state.size());
    lua_setfield(L, -2, "previous_state");
    lua_pushnumber(L, st.normalized_time);
    lua_setfield(L, -2, "normalized_time");
    lua_pushnumber(L, st.blend);
    lua_setfield(L, -2, "blend");
    lua_createtable(L, static_cast<int>(st.states.size()), 0);
    for (std::size_t i = 0; i < st.states.size(); ++i) {
        lua_pushlstring(L, st.states[i].data(), st.states[i].size());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    lua_setfield(L, -2, "states");
    lua_createtable(L, 0, static_cast<int>(st.parameters.size()));
    for (const auto& p : st.parameters) {
        push_param_value(L, p.type, p.value);
        lua_setfield(L, -2, p.name.c_str());
    }
    lua_setfield(L, -2, "parameters");
    lua_createtable(L, 0, static_cast<int>(st.parameters.size()));
    for (const auto& p : st.parameters) {
        const std::string_view tn = animation::param_type_name(p.type);
        lua_pushlstring(L, tn.data(), tn.size());
        lua_setfield(L, -2, p.name.c_str());
    }
    lua_setfield(L, -2, "types");
    lua_createtable(L, static_cast<int>(st.weights.size()), 0);
    for (std::size_t i = 0; i < st.weights.size(); ++i) {
        const auto& w = st.weights[i];
        lua_createtable(L, 0, 3);
        lua_pushlstring(L, w.clip.data(), w.clip.size());
        lua_setfield(L, -2, "clip");
        lua_pushnumber(L, w.weight);
        lua_setfield(L, -2, "weight");
        lua_pushboolean(L, w.missing);
        lua_setfield(L, -2, "missing");
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    lua_setfield(L, -2, "weights");
    lua_createtable(L, static_cast<int>(st.layers.size()), 0);
    for (std::size_t i = 0; i < st.layers.size(); ++i) {
        const auto& l = st.layers[i];
        lua_createtable(L, 0, 8);
        lua_pushlstring(L, l.name.data(), l.name.size());
        lua_setfield(L, -2, "name");
        const std::string_view bn = animation::layer_blend_name(l.blend);
        lua_pushlstring(L, bn.data(), bn.size());
        lua_setfield(L, -2, "blend");
        lua_pushnumber(L, l.weight);
        lua_setfield(L, -2, "weight");
        lua_pushnumber(L, l.effective_weight);
        lua_setfield(L, -2, "effective_weight");
        lua_pushlstring(L, l.state.data(), l.state.size());
        lua_setfield(L, -2, "state");
        lua_pushlstring(L, l.previous_state.data(), l.previous_state.size());
        lua_setfield(L, -2, "previous_state");
        lua_pushnumber(L, l.normalized_time);
        lua_setfield(L, -2, "normalized_time");
        lua_pushnumber(L, l.blend_progress);
        lua_setfield(L, -2, "blend_progress");
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    lua_setfield(L, -2, "layers");
    return 1;
}

// entity:set_anim_layer_weight(layer, weight) -> bool (weight clamped to 0..1)
int entity_set_anim_layer_weight(lua_State* L) {
    const AssetLoadPause pause{L, "set_anim_layer_weight"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    const auto w = static_cast<float>(luaL_checknumber(L, 3));
    auto* sys = animation::system_of(s);
    lua_pushboolean(L, sys != nullptr && sys->set_layer_weight(s, e, name, w));
    return 1;
}

// entity:anim_layer_weight(layer) -> number | nil
int entity_anim_layer_weight(lua_State* L) {
    const AssetLoadPause pause{L, "anim_layer_weight"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* name = luaL_checkstring(L, 2);
    auto* sys = animation::system_of(s);
    const std::optional<float> w = sys ? sys->layer_weight(s, e, name) : std::nullopt;
    if (w) lua_pushnumber(L, *w);
    else lua_pushnil(L);
    return 1;
}

// entity:morph_targets() -> {names...} in target order (empty without targets / before the model resolves)
int entity_morph_targets(lua_State* L) {
    const AssetLoadPause pause{L, "morph_targets"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* sys = animation::system_of(s);
    const std::vector<std::string> names = sys ? sys->morph_targets(s, e) : std::vector<std::string>{};
    lua_createtable(L, static_cast<int>(names.size()), 0);
    for (std::size_t i = 0; i < names.size(); ++i) {
        lua_pushlstring(L, names[i].data(), names[i].size());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

// entity:set_morph_weight(target, weight) -> bool; target is a name or a 1-based index
int entity_set_morph_weight(lua_State* L) {
    const AssetLoadPause pause{L, "set_morph_weight"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto w = static_cast<float>(luaL_checknumber(L, 3));
    auto* sys = animation::system_of(s);
    bool ok = false;
    if (sys && lua_type(L, 2) == LUA_TNUMBER) {
        const lua_Integer i = luaL_checkinteger(L, 2);
        ok = i >= 1 && sys->set_morph_weight(s, e, static_cast<std::size_t>(i - 1), w);
    } else if (sys) {
        ok = sys->set_morph_weight(s, e, std::string_view{luaL_checkstring(L, 2)}, w);
    }
    lua_pushboolean(L, ok);
    return 1;
}

// entity:morph_weight(target) -> number | nil; target is a name or a 1-based index
int entity_morph_weight(lua_State* L) {
    const AssetLoadPause pause{L, "morph_weight"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* sys = animation::system_of(s);
    std::optional<float> w;
    if (sys && lua_type(L, 2) == LUA_TNUMBER) {
        const lua_Integer i = luaL_checkinteger(L, 2);
        if (i >= 1) w = sys->morph_weight(s, e, static_cast<std::size_t>(i - 1));
    } else if (sys) {
        w = sys->morph_weight(s, e, std::string_view{luaL_checkstring(L, 2)});
    }
    if (w) lua_pushnumber(L, *w);
    else lua_pushnil(L);
    return 1;
}

// entity:speak(text [, duration | opts]) -> bool: lip-syncs a typed line on the character (ADR-0349).
// A number fits the line into that many seconds (to match a voice clip). A table (ADR-0395):
//   { voice = "audio/line.ogg" | true, play = true, volume = 1, bus = "Voice", duration = 0 }
// `voice` aligns the mouth to the recording's loudness (decoded once per path); `true` uses the
// entity's own AudioSource clip. `play` (default true) starts the clip: the AudioSource when
// voice = true, otherwise a one-shot at the entity. Empty text lip-syncs from the recording alone.
// Without an audio engine, or if the clip cannot be read, the line still lip-syncs from its text.
int entity_speak(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::size_t n = 0;
    const char* text = luaL_checklstring(L, 2, &n);
    float duration = 0.0f;
    std::string clip;
    bool from_source = false, play = true;
    audio::OneShot shot;
    shot.bus = audio::Bus::Voice;
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "voice");
        if (lua_isboolean(L, -1)) from_source = lua_toboolean(L, -1) != 0;
        else if (!lua_isnil(L, -1)) clip = luaL_checkstring(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 3, "play");
        if (!lua_isnil(L, -1)) play = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        lua_getfield(L, 3, "duration");
        if (!lua_isnil(L, -1)) duration = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 3, "volume");
        if (!lua_isnil(L, -1)) shot.volume = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 3, "bus");
        if (!lua_isnil(L, -1)) {
            const char* bus = luaL_checkstring(L, -1);
            const auto b = audio::parse_bus(bus);
            if (!b) luaL_error(L, "unknown audio bus '%s' (Master, Music, Sfx, Ui, Ambient, Voice)", bus);
            shot.bus = *b;
        }
        lua_pop(L, 1);
    } else if (!lua_isnoneornil(L, 3)) {
        duration = static_cast<float>(luaL_checknumber(L, 3));
    }
    if (from_source) {
        if (const auto* src = s.world().get<audio::AudioSourceComponent>(e)) clip = src->clip;
        else luaL_error(L, "entity:speak voice = true needs an AudioSource on the entity");
    }
    const animation::VoiceEnvelope* voice = clip.empty() ? nullptr : lip_sync_voice(host_of(L), e, clip);
    const bool ok = animation::speak(s, e, std::string_view{text, n}, voice, duration);
    if (ok && play && !clip.empty()) {
        if (auto* a = audio::engine_of(s)) {
            if (from_source) {
                (void)a->play(s, e);
            } else {
                if (const auto* w = s.world().get<scene::WorldTransform>(e)) shot.position = w->matrix[3].xyz();
                else if (const auto* t = s.world().get<scene::Transform>(e)) shot.position = t->position;
                (void)a->play_one_shot(clip, shot);
            }
        }
    }
    lua_pushboolean(L, ok);
    return 1;
}

// entity:stop_speaking(): the mouth eases back to the animated face.
int entity_stop_speaking(lua_State* L) {
    auto& s = scene_of(L);
    animation::stop_speaking(s, check_live(L, 1, s));
    return 0;
}

// entity:is_speaking() -> bool
int entity_is_speaking(lua_State* L) {
    auto& s = scene_of(L);
    lua_pushboolean(L, animation::lipsync_status(s, check_live(L, 1, s)).playing);
    return 1;
}

// entity:speech() -> {playing, time, duration, viseme, phonemes, voiced} | nil without a LipSync
// (voiced: the line follows a recording, ADR-0395)
int entity_speech(lua_State* L) {
    auto& s = scene_of(L);
    const animation::LipSyncStatus st = animation::lipsync_status(s, check_live(L, 1, s));
    if (!st.valid) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 6);
    lua_pushboolean(L, st.has_voice);
    lua_setfield(L, -2, "voiced");
    lua_pushboolean(L, st.playing);
    lua_setfield(L, -2, "playing");
    lua_pushnumber(L, st.time);
    lua_setfield(L, -2, "time");
    lua_pushnumber(L, st.duration);
    lua_setfield(L, -2, "duration");
    const std::string_view v = animation::viseme_name(st.viseme);
    lua_pushlstring(L, v.data(), v.size());
    lua_setfield(L, -2, "viseme");
    lua_pushlstring(L, st.phonemes.data(), st.phonemes.size());
    lua_setfield(L, -2, "phonemes");
    return 1;
}

// The entity holding a character's Eyes: itself or an Animator a few levels below. With
// `add`, a character with an Animator but no Eyes gets them.
static scene::Entity eyes_entity(scene::Scene& s, scene::Entity e, bool add) {
    std::vector<scene::Entity> layer{e};
    scene::Entity animator;
    for (int depth = 0; depth < 5 && !layer.empty(); ++depth) {
        std::vector<scene::Entity> next;
        for (const scene::Entity x : layer) {
            if (s.world().has<animation::EyesComponent>(x)) return x;
            if (animator.is_null() && s.world().has<animation::AnimatorComponent>(x)) animator = x;
            for (const scene::Entity c : s.children(x)) next.push_back(c);
        }
        layer = std::move(next);
    }
    if (add && !animator.is_null()) {
        s.world().add<animation::EyesComponent>(animator);
        return animator;
    }
    return {};
}

// entity:set_gaze(target | nil) -> bool: the character's eyes (and head) turn to `target`;
// nil goes back to its attend_tag and idle glances (ADR-0362).
int entity_set_gaze(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    Uuid target;
    if (!lua_isnoneornil(L, 2)) {
        const Entity t = check_entity(L, 2);
        if (!s.world().alive(t)) luaL_error(L, "set_gaze: target entity is not alive");
        target = s.uuid(t);
    }
    const Entity eyes = eyes_entity(s, e, true);
    lua_pushboolean(L, !eyes.is_null() && animation::look_at(s, eyes, target));
    return 1;
}

// entity:blink() -> bool: blinks now.
int entity_blink(lua_State* L) {
    auto& s = scene_of(L);
    const Entity eyes = eyes_entity(s, check_live(L, 1, s), true);
    lua_pushboolean(L, !eyes.is_null() && animation::blink_now(s, eyes));
    return 1;
}

// entity:gaze() -> {point, yaw, pitch, blink, saccade, blinks, averted} | nil without Eyes
int entity_gaze(lua_State* L) {
    auto& s = scene_of(L);
    const Entity eyes = eyes_entity(s, check_live(L, 1, s), false);
    const animation::EyesStatus st = eyes.is_null() ? animation::EyesStatus{} : animation::eyes_status(s, eyes);
    if (!st.active) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 7);
    push_vec3(L, st.gaze);
    lua_setfield(L, -2, "point");
    lua_pushnumber(L, st.yaw);
    lua_setfield(L, -2, "yaw");
    lua_pushnumber(L, st.pitch);
    lua_setfield(L, -2, "pitch");
    lua_pushnumber(L, st.blink);
    lua_setfield(L, -2, "blink");
    lua_pushboolean(L, st.saccade);
    lua_setfield(L, -2, "saccade");
    lua_pushinteger(L, static_cast<int>(st.blinks));
    lua_setfield(L, -2, "blinks");
    lua_pushboolean(L, st.averted);
    lua_setfield(L, -2, "averted");
    return 1;
}

// The entity holding a character's Expression (as eyes_entity; `add` gives an Animator one).
static scene::Entity expression_entity(scene::Scene& s, scene::Entity e, bool add) {
    std::vector<scene::Entity> layer{e};
    scene::Entity animator;
    for (int depth = 0; depth < 5 && !layer.empty(); ++depth) {
        std::vector<scene::Entity> next;
        for (const scene::Entity x : layer) {
            if (s.world().has<animation::ExpressionComponent>(x)) return x;
            if (animator.is_null() && s.world().has<animation::AnimatorComponent>(x)) animator = x;
            for (const scene::Entity c : s.children(x)) next.push_back(c);
        }
        layer = std::move(next);
    }
    if (add && !animator.is_null()) {
        s.world().add<animation::ExpressionComponent>(animator);
        return animator;
    }
    return {};
}

// entity:set_emotion(name | mix [, intensity]) -> bool: "happy", "sad 0.5", "happy 0.6, surprised
// 0.3" (ADR-0364). Unknown names are an error so typos surface.
int entity_set_emotion(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string_view text = luaL_checkstring(L, 2);
    const float intensity = lua_isnoneornil(L, 3) ? -1.0f : static_cast<float>(luaL_checknumber(L, 3));
    if (!text.empty() && animation::parse_emotion(text).empty())
        luaL_error(L, "set_emotion: unknown emotion '%s'", std::string(text).c_str());
    const Entity x = expression_entity(s, e, true);
    lua_pushboolean(L, !x.is_null() && animation::set_emotion(s, x, text, intensity));
    return 1;
}

// entity:emotion() -> {emotion, dominant, settle, reaction} | nil without Expression
int entity_emotion(lua_State* L) {
    auto& s = scene_of(L);
    const Entity x = expression_entity(s, check_live(L, 1, s), false);
    if (x.is_null()) {
        lua_pushnil(L);
        return 1;
    }
    const animation::ExpressionStatus st = animation::expression_status(s, x);
    lua_createtable(L, 0, 4);
    lua_pushstring(L, st.emotion.c_str());
    lua_setfield(L, -2, "emotion");
    lua_pushstring(L, st.dominant.c_str());
    lua_setfield(L, -2, "dominant");
    lua_pushnumber(L, st.settle);
    lua_setfield(L, -2, "settle");
    lua_pushstring(L, st.reaction.c_str());
    lua_setfield(L, -2, "reaction");
    return 1;
}

// entity:react(name [, intensity [, duration]]) -> bool: nod, shake, brow_flash, think, hesitate,
// wince, laugh, gasp, listen over the current emotion.
int entity_react(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string_view name = luaL_checkstring(L, 2);
    const float intensity = static_cast<float>(luaL_optnumber(L, 3, 1.0));
    const float duration = static_cast<float>(luaL_optnumber(L, 4, 0.0));
    const Entity x = expression_entity(s, e, true);
    lua_pushboolean(L, !x.is_null() && animation::react(s, x, name, intensity, duration));
    return 1;
}

// The character a face performance plays on: the entity itself or the nearest Animator below it
// (as expression_entity), else the entity (ADR-1193).
static scene::Entity face_performance_entity(scene::Scene& s, scene::Entity e) {
    std::vector<scene::Entity> layer{e};
    for (int depth = 0; depth < 5 && !layer.empty(); ++depth) {
        std::vector<scene::Entity> next;
        for (const scene::Entity x : layer) {
            if (s.world().has<animation::FacePerformanceComponent>(x) || s.world().has<animation::AnimatorComponent>(x)) return x;
            for (const scene::Entity c : s.children(x)) next.push_back(c);
        }
        layer = std::move(next);
    }
    return e;
}

// entity:set_face_weights({eyeBlinkLeft = 1, jawOpen = 0.4, ...}) -> bool: one frame of captured
// face weights (ARKit names) for the FacePerformance layer (ADR-1165, ADR-1193). Adds the component.
int entity_set_face_weights(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    luaL_checktype(L, 2, LUA_TTABLE);
    std::vector<std::string> names;
    std::vector<float> weights;
    lua_pushnil(L);
    while (lua_next(L, 2) != 0) {
        if (lua_type(L, -2) == LUA_TSTRING && lua_isnumber(L, -1)) {
            names.emplace_back(lua_tostring(L, -2));
            weights.push_back(static_cast<float>(lua_tonumber(L, -1)));
        }
        lua_pop(L, 1);
    }
    std::vector<std::string_view> views(names.begin(), names.end());
    lua_pushboolean(L, animation::set_face_performance(s, face_performance_entity(s, e), views, weights));
    return 1;
}

// entity:face_performance() -> {active, age, frames, meshes, targets, fade} | nil without one.
int entity_face_performance(lua_State* L) {
    auto& s = scene_of(L);
    const Entity x = face_performance_entity(s, check_live(L, 1, s));
    if (!s.world().has<animation::FacePerformanceComponent>(x)) {
        lua_pushnil(L);
        return 1;
    }
    const animation::FacePerformanceStatus st = animation::face_performance_status(s, x);
    lua_createtable(L, 0, 6);
    lua_pushboolean(L, st.active);
    lua_setfield(L, -2, "active");
    lua_pushnumber(L, st.age);
    lua_setfield(L, -2, "age");
    lua_pushnumber(L, static_cast<double>(st.frames));
    lua_setfield(L, -2, "frames");
    lua_pushinteger(L, static_cast<int>(st.meshes));
    lua_setfield(L, -2, "meshes");
    lua_pushinteger(L, static_cast<int>(st.targets));
    lua_setfield(L, -2, "targets");
    lua_pushnumber(L, st.fade);
    lua_setfield(L, -2, "fade");
    return 1;
}

// entity:animation_clips() -> {names...} (empty until the model resolves)
int entity_animation_clips(lua_State* L) {
    const AssetLoadPause pause{L, "animation_clips"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::vector<std::string> names;
    if (auto* sys = animation::system_of(s)) names = sys->clips(s, e);
    lua_createtable(L, static_cast<int>(names.size()), 0);
    for (std::size_t i = 0; i < names.size(); ++i) {
        lua_pushstring(L, names[i].c_str());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}


// entity:motion_matching() -> {active, error, clip, time, cost, speed, rate, database_frames,
// switches}? (ADR-1360). nil when the entity has no MotionMatching component.
int entity_motion_matching(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (!s.world().has<animation::MotionMatchingComponent>(e)) {
        lua_pushnil(L);
        return 1;
    }
    animation::MotionMatchingStatus st;
    if (auto* sys = animation::system_of(s)) st = sys->motion_matching_status(s, e);
    lua_createtable(L, 0, 9);
    lua_pushboolean(L, st.active);
    lua_setfield(L, -2, "active");
    lua_pushstring(L, st.error.c_str());
    lua_setfield(L, -2, "error");
    lua_pushstring(L, st.clip.c_str());
    lua_setfield(L, -2, "clip");
    lua_pushnumber(L, st.time);
    lua_setfield(L, -2, "time");
    lua_pushnumber(L, st.cost);
    lua_setfield(L, -2, "cost");
    lua_pushnumber(L, st.speed);
    lua_setfield(L, -2, "speed");
    lua_pushnumber(L, st.rate);
    lua_setfield(L, -2, "rate");
    lua_pushnumber(L, static_cast<double>(st.database_frames));
    lua_setfield(L, -2, "database_frames");
    lua_pushnumber(L, static_cast<double>(st.switches));
    lua_setfield(L, -2, "switches");
    return 1;
}

// entity:play_sprite(clip, restart?) -> bool. Plays a clip of the entity's SpriteAnimator sheet.
int entity_play_sprite(lua_State* L) {
    const AssetLoadPause pause{L, "play_sprite"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string clip = luaL_checkstring(L, 2);
    const bool restart = lua_isnoneornil(L, 3) ? true : lua_toboolean(L, 3) != 0;
    if (auto* sys = animation::system_of(s)) {
        lua_pushboolean(L, sys->play_sprite(s, e, clip, restart));
        return 1;
    }
    auto* a = s.world().get<animation::SpriteAnimatorComponent>(e);
    if (a) {
        if (a->clip != clip || restart) a->time = 0;
        a->clip = clip;
        a->playing = true;
    }
    lua_pushboolean(L, a != nullptr);
    return 1;
}


// entity:sprite_animation() -> {valid, clip, frame, clip_frame, time, duration, playing, looping, finished}
int entity_sprite_animation(lua_State* L) {
    const AssetLoadPause pause{L, "sprite_animation"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    animation::SpriteAnimatorStatus st;
    if (auto* sys = animation::system_of(s)) st = sys->sprite_status(s, e);
    else if (const auto* a = s.world().get<animation::SpriteAnimatorComponent>(e)) {
        st.clip = a->clip;
        st.time = a->time;
        st.playing = a->playing;
    }
    lua_createtable(L, 0, 9);
    lua_pushboolean(L, st.valid);
    lua_setfield(L, -2, "valid");
    lua_pushstring(L, st.clip.c_str());
    lua_setfield(L, -2, "clip");
    lua_pushnumber(L, st.frame);
    lua_setfield(L, -2, "frame");
    lua_pushnumber(L, st.clip_frame);
    lua_setfield(L, -2, "clip_frame");
    lua_pushnumber(L, st.time);
    lua_setfield(L, -2, "time");
    lua_pushnumber(L, st.duration);
    lua_setfield(L, -2, "duration");
    lua_pushboolean(L, st.playing);
    lua_setfield(L, -2, "playing");
    lua_pushboolean(L, st.looping);
    lua_setfield(L, -2, "looping");
    lua_pushboolean(L, st.finished);
    lua_setfield(L, -2, "finished");
    return 1;
}


// entity:sprite_clips() -> {names...} (empty until the sheet resolves)
int entity_sprite_clips(lua_State* L) {
    const AssetLoadPause pause{L, "sprite_clips"};
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::vector<std::string> names;
    if (auto* sys = animation::system_of(s)) names = sys->sprite_clips(s, e);
    lua_createtable(L, static_cast<int>(names.size()), 0);
    for (std::size_t i = 0; i < names.size(); ++i) {
        lua_pushstring(L, names[i].c_str());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}


// entity:emit_particles(count) -> bool. Queues `count` particles on the entity's
// ParticleEmitter for the next update (works while the emitter is not emitting: bursts on demand).
int entity_emit_particles(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const double n = luaL_checknumber(L, 2);
    const auto count = std::isnan(n) ? 0u : static_cast<std::uint32_t>(std::clamp(n, 0.0, 65536.0)); // NaN: ADR-1399
    lua_pushboolean(L, particles::emit(s, e, count));
    return 1;
}


// entity:set_emitting(on) -> bool. Starts/stops continuous emission (live particles finish).
int entity_set_emitting(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* c = s.world().get<particles::ParticleEmitterComponent>(e);
    if (c) c->emitting = lua_toboolean(L, 2) != 0;
    lua_pushboolean(L, c != nullptr);
    return 1;
}


// entity:reset_particles() -> bool. Kills live particles and restarts the emitter cycle.
int entity_reset_particles(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    lua_pushboolean(L, particles::reset(s, e));
    return 1;
}


// entity:particles() -> {valid, emitting, alive, emitted, time, finished}
int entity_particles(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const particles::EmitterStatus st = particles::status(s, e);
    const auto* c = s.world().get<particles::ParticleEmitterComponent>(e);
    lua_createtable(L, 0, 6);
    lua_pushboolean(L, st.valid);
    lua_setfield(L, -2, "valid");
    lua_pushboolean(L, c && c->emitting);
    lua_setfield(L, -2, "emitting");
    lua_pushnumber(L, st.alive);
    lua_setfield(L, -2, "alive");
    lua_pushnumber(L, static_cast<double>(st.emitted));
    lua_setfield(L, -2, "emitted");
    lua_pushnumber(L, st.time);
    lua_setfield(L, -2, "time");
    lua_pushboolean(L, st.finished);
    lua_setfield(L, -2, "finished");
    return 1;
}

} // namespace gamut::script::detail
