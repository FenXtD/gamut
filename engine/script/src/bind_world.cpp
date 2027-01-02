// SPDX-License-Identifier: Apache-2.0
// Script bindings: terrain.*, procgen.*, nav.*, ai.*, sequencer.* and the matching entity methods.
#include "script_internal.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/procgen/pcg.hpp"
#include <cctype>
#include <memory>
#include <optional>

namespace gamut::script::detail {


// ---- terrain (terrain.*; read-only queries over resolved Terrain entities) ----
std::optional<Entity> opt_terrain_entity(lua_State* L, int idx, scene::Scene& s) {
    if (lua_isnoneornil(L, idx)) return std::nullopt;
    const Entity e = check_live(L, idx, s);
    if (!s.world().has<terrain::TerrainComponent>(e)) luaL_error(L, "entity has no Terrain component");
    return e;
}

// terrain.height(x, z, entity?) -> world height or nil outside every (or the given) terrain.
int terrain_height(lua_State* L) {
    auto& s = scene_of(L);
    const auto x = static_cast<float>(luaL_checknumber(L, 1)), z = static_cast<float>(luaL_checknumber(L, 2));
    const auto e = opt_terrain_entity(L, 3, s);
    const auto h = e ? terrain::height_at(s, *e, x, z) : terrain::height_at(s, x, z);
    if (h) lua_pushnumber(L, *h);
    else lua_pushnil(L);
    return 1;
}

// terrain.sample(x, z, entity?) -> {entity, height, normal, weights = {w0, w1, w2, w3},
// layers = {w0, ..., w15}} or nil. Weights are fractions of all 16 paint layers (ADR-1286).
int terrain_sample(lua_State* L) {
    auto& s = scene_of(L);
    const auto x = static_cast<float>(luaL_checknumber(L, 1)), z = static_cast<float>(luaL_checknumber(L, 2));
    const auto e = opt_terrain_entity(L, 3, s);
    const auto r = e ? terrain::sample_at(s, *e, x, z) : terrain::sample_at(s, x, z);
    if (!r) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 5);
    push_entity(L, r->entity);
    lua_setfield(L, -2, "entity");
    lua_pushnumber(L, r->height);
    lua_setfield(L, -2, "height");
    push_vec3(L, r->normal);
    lua_setfield(L, -2, "normal");
    lua_createtable(L, 4, 0);
    for (int i = 0; i < 4; ++i) {
        lua_pushnumber(L, r->weights[i]);
        lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "weights");
    lua_createtable(L, static_cast<int>(terrain::kMaxLayers), 0);
    for (std::uint32_t i = 0; i < terrain::kMaxLayers; ++i) {
        lua_pushnumber(L, r->layer_weights[i]);
        lua_rawseti(L, -2, static_cast<int>(i) + 1);
    }
    lua_setfield(L, -2, "layers");
    return 1;
}

// ---- procgen (procgen.*; ADR-2503) ----
constexpr std::size_t kMaxScriptProceduralPoints = 100000;

// procgen.evaluate(path, {seed = 0, project = true, limit = 100000}?) -> {{position, normal, up,
// yaw, scale, density, seed, asset}}. Runs a .vpcg graph over the scene's terrain; errors when the
// graph does not load or evaluate, or makes more than `limit` points. Without an active scene,
// without a terrain in it or with project = false, Project to Surface keeps the points' heights.
// Spline nodes read the scene's Spline entities by name; Mesh Surface nodes its MeshRenderers
// through HostOptions::procedural_mesh_data (ADR-2701).
int procgen_evaluate(lua_State* L) {
    auto& h = host_of(L);
    scene::Scene* const s = h.scene; // none (e.g. eval without a scene): points keep their height
    const std::string path = luaL_checkstring(L, 1);
    if (!lua_isnoneornil(L, 2)) luaL_checktype(L, 2, LUA_TTABLE);
    graph::ProceduralContext ctx;
    bool project = true;
    double limit = static_cast<double>(kMaxScriptProceduralPoints);
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "seed");
        if (!lua_isnil(L, -1)) {
            const double v = luaL_checknumber(L, -1);
            if (!(v >= 0.0) || !(v <= 4294967295.0)) luaL_error(L, "procgen.evaluate: seed must be 0..4294967295");
            ctx.seed = static_cast<std::uint32_t>(v);
        }
        lua_pop(L, 1);
        lua_getfield(L, 2, "project");
        if (!lua_isnil(L, -1)) project = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        lua_getfield(L, 2, "limit");
        if (!lua_isnil(L, -1)) limit = luaL_checknumber(L, -1);
        lua_pop(L, 1);
        if (!(limit >= 0.0) || limit > static_cast<double>(kMaxScriptProceduralPoints))
            luaL_error(L, "procgen.evaluate: limit must be 0..%d", static_cast<int>(kMaxScriptProceduralPoints));
    }
    std::string error;
    graph::ProceduralResult result;
    {
        auto file = fs::resolve_under(h.options.assets_root, path);
        auto text = file ? fs::read_text(*file, 16u << 20) : Result<std::string>(std::move(file).error());
        auto parsed = text ? graph::parse_graph(*text) : Result<graph::ScriptGraph>(std::move(text).error());
        if (!parsed) error = std::format("procgen.evaluate: '{}': {}", path, parsed.error().message);
        else {
            parsed->domain = graph::GraphDomain::Procedural;
            if (project && s && s->world().count<terrain::TerrainComponent>() > 0)
                ctx.surface = [s](float x, float z, graph::SurfaceHit& hit) {
                    const auto sample = terrain::sample_at(*s, x, z);
                    if (!sample) return false;
                    hit.height = sample->height;
                    hit.normal = sample->normal;
                    hit.layers = sample->layer_weights; // Set Attribute layer source (ADR-2705)
                    hit.has_layers = true;
                    return true;
                };
            if (s) ctx.splines = procgen::scene_spline_lookup(*s); // Spline nodes (ADR-2505)
            if (s) ctx.volumes = procgen::scene_volume_lookup(*s); // Volume nodes (ADR-2681)
            if (s && h.options.procedural_mesh_data)               // Mesh Surface nodes (ADR-2519, ADR-2701)
                ctx.meshes = procgen::scene_mesh_lookup(*s, h.options.procedural_mesh_data);
            result = graph::evaluate_procedural_graph(*parsed, ctx);
            if (!result.ok()) error = std::format("procgen.evaluate: '{}': {}", path, result.error_text());
            else if (static_cast<double>(result.points.size()) > limit)
                error = std::format("procgen.evaluate: '{}' made {} points, over the limit of {}", path, result.points.size(),
                                    static_cast<std::size_t>(limit));
        }
    }
    if (!error.empty()) luaL_error(L, "%s", error.c_str());
    lua_createtable(L, static_cast<int>(result.points.size()), 0);
    int i = 0;
    for (const graph::ProceduralPoint& p : result.points) {
        lua_createtable(L, 0, 8);
        push_vec3(L, p.position);
        lua_setfield(L, -2, "position");
        push_vec3(L, p.normal);
        lua_setfield(L, -2, "normal");
        push_vec3(L, p.up);
        lua_setfield(L, -2, "up");
        lua_pushnumber(L, p.yaw);
        lua_setfield(L, -2, "yaw");
        lua_pushnumber(L, p.scale);
        lua_setfield(L, -2, "scale");
        lua_pushnumber(L, p.density);
        lua_setfield(L, -2, "density");
        lua_pushnumber(L, static_cast<double>(p.seed));
        lua_setfield(L, -2, "seed");
        const std::string_view asset = result.asset_of(p);
        lua_pushlstring(L, asset.data(), asset.size());
        lua_setfield(L, -2, "asset");
        // Named attributes (ADR-2510): {name = value}, empty when the graph sets none.
        lua_createtable(L, 0, static_cast<int>(result.attributes.size()));
        for (std::size_t a = 0; a < result.attributes.size() && a < graph::kMaxPointAttributes; ++a) {
            lua_pushnumber(L, p.attributes[a]);
            lua_setfield(L, -2, result.attributes[a].c_str());
        }
        lua_setfield(L, -2, "attributes");
        lua_rawseti(L, -2, ++i);
    }
    return 1;
}

// procgen.point(entity) -> {index, seed, density, attributes} or nil (ADR-2690): what a
// ProceduralGraph spawned `entity` for, nil for any other entity.
int procgen_point(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_entity(L, 1);
    const auto* pd = s.world().alive(e) ? s.world().get<procgen::ProceduralPointComponent>(e) : nullptr;
    if (!pd) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 4);
    lua_pushnumber(L, static_cast<double>(pd->index));
    lua_setfield(L, -2, "index");
    lua_pushnumber(L, static_cast<double>(pd->seed));
    lua_setfield(L, -2, "seed");
    lua_pushnumber(L, pd->density);
    lua_setfield(L, -2, "density");
    const std::size_t n = pd->names ? std::min(pd->names->size(), pd->attributes.size()) : 0;
    lua_createtable(L, 0, static_cast<int>(n));
    for (std::size_t a = 0; a < n; ++a) {
        lua_pushnumber(L, pd->attributes[a]);
        lua_setfield(L, -2, (*pd->names)[a].c_str());
    }
    lua_setfield(L, -2, "attributes");
    return 1;
}

// terrain.raycast(origin, direction, max_distance = 1000) -> {entity, point, normal, distance} or nil.
// Exact against the heightfields; needs no physics world.
int terrain_raycast(lua_State* L) {
    auto& s = scene_of(L);
    const math::Vec3 o = check_vec3(L, 1), d = check_vec3(L, 2);
    const auto max = static_cast<float>(luaL_optnumber(L, 3, 1000.0));
    if (!(max >= 0.0f) || !std::isfinite(max)) luaL_error(L, "terrain.raycast: max_distance must be finite and >= 0");
    const auto hit = terrain::raycast(s, o, d, std::min(max, 1e6f));
    if (!hit) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 4);
    push_entity(L, hit->entity);
    lua_setfield(L, -2, "entity");
    push_vec3(L, hit->point);
    lua_setfield(L, -2, "point");
    push_vec3(L, hit->normal);
    lua_setfield(L, -2, "normal");
    lua_pushnumber(L, hit->distance);
    lua_setfield(L, -2, "distance");
    return 1;
}


// ---- terrain edits (ADR-0406) ----
namespace {
float opt_field_number(lua_State* L, int t, const char* name, float fallback) {
    lua_getfield(L, t, name);
    float v = fallback;
    if (!lua_isnil(L, -1)) {
        v = static_cast<float>(luaL_checknumber(L, -1));
        if (!std::isfinite(v)) luaL_error(L, "terrain.brush: %s must be finite", name);
    }
    lua_pop(L, 1);
    return v;
}
} // namespace

// terrain.brush(x, z, { mode = "raise"|"lower"|"smooth"|"flatten"|"paint"|"plant"|"clear"|"hole"|"fill"|"noise"|"erode"|
//     "terrace"|"stamp", radius = 4, strength = 1, falloff = 0.5, amount = 1, depth = m, height = m, layer = 0..3, scale = 8 (noise
//     bump size, m), step = 2 (terrace step, m), seed = 1, channel = 0..8 (plant/clear: foliage density channel,
//     ADR-0955), shape = "mountain"|"hill"|"crater"|"mesa"|"volcano"|"dune" and rotation = degrees (stamp, ADR-0971;
//     height = metres at its peak), entity = e })
// -> number of changed samples. Sculpts or paints the terrain under world (x, z) (or `entity`'s)
// on a private copy (the asset and the Studio's level never change). `depth` (raise/lower) is
// metres at the centre and replaces `amount`; `height` (flatten) is the world height to level to.
int terrain_brush(lua_State* L) {
    auto& s = scene_of(L);
    const auto x = static_cast<float>(luaL_checknumber(L, 1)), z = static_cast<float>(luaL_checknumber(L, 2));
    if (!std::isfinite(x) || !std::isfinite(z)) luaL_error(L, "terrain.brush: x and z must be finite");
    if (!lua_isnoneornil(L, 3)) luaL_checktype(L, 3, LUA_TTABLE);
    const bool opts = lua_istable(L, 3);
    terrain::Brush b;
    b.radius = 4.0f;
    b.strength = 1.0f;
    float amount = 1.0f;
    std::optional<float> depth, height;
    std::optional<Entity> target;
    if (opts) {
        lua_getfield(L, 3, "mode");
        if (!lua_isnil(L, -1)) {
            const std::string_view m = luaL_checkstring(L, -1);
            if (m == "raise") b.mode = terrain::BrushMode::Raise;
            else if (m == "lower") b.mode = terrain::BrushMode::Lower;
            else if (m == "smooth") b.mode = terrain::BrushMode::Smooth;
            else if (m == "flatten") b.mode = terrain::BrushMode::Flatten;
            else if (m == "paint") b.mode = terrain::BrushMode::Paint;
            else if (m == "plant") b.mode = terrain::BrushMode::Plant;
            else if (m == "clear") b.mode = terrain::BrushMode::Clear;
            else if (m == "hole") b.mode = terrain::BrushMode::Hole;
            else if (m == "fill") b.mode = terrain::BrushMode::Fill;
            else if (m == "noise") b.mode = terrain::BrushMode::Noise;
            else if (m == "erode") b.mode = terrain::BrushMode::Erode;
            else if (m == "terrace") b.mode = terrain::BrushMode::Terrace;
            else if (m == "stamp") b.mode = terrain::BrushMode::Stamp;
            else luaL_error(L, "terrain.brush: unknown mode '%s' (raise, lower, smooth, flatten, paint, plant, clear, hole, fill, noise, erode, terrace, stamp)", lua_tostring(L, -1));
        }
        lua_pop(L, 1);
        b.radius = opt_field_number(L, 3, "radius", b.radius);
        b.strength = std::clamp(opt_field_number(L, 3, "strength", b.strength), 0.0f, 1.0f);
        b.falloff = std::clamp(opt_field_number(L, 3, "falloff", b.falloff), 0.0f, 1.0f);
        amount = opt_field_number(L, 3, "amount", amount);
        const float layer = opt_field_number(L, 3, "layer", 0.0f);
        if (!(layer >= 0.0f && layer < static_cast<float>(terrain::kMaxLayers))) // NaN too (ADR-1399)
            luaL_error(L, "terrain.brush: layer must be 0..%d", static_cast<int>(terrain::kMaxLayers) - 1);
        b.layer = static_cast<std::uint32_t>(layer);
        const float channel = opt_field_number(L, 3, "channel", 0.0f);
        if (!(channel >= 0.0f && channel <= static_cast<float>(terrain::kFoliageChannels)) || channel != std::floor(channel))
            luaL_error(L, "terrain.brush: channel must be an integer 0..%d", static_cast<int>(terrain::kFoliageChannels));
        b.channel = static_cast<std::uint32_t>(channel);
        b.scale = opt_field_number(L, 3, "scale", b.scale);
        b.step = opt_field_number(L, 3, "step", b.step);
        // Read as a double and clamped to uint32: through a float, seeds past 2^24 collapsed onto their
        // neighbours and seeds past 2^32 were an undefined cast (ADR-1429).
        lua_getfield(L, 3, "seed");
        if (!lua_isnil(L, -1)) {
            const double seed = luaL_checknumber(L, -1);
            if (!std::isfinite(seed)) luaL_error(L, "terrain.brush: seed must be finite");
            b.seed = seed >= 4294967295.0 ? 0xffffffffu : seed > 0.0 ? static_cast<std::uint32_t>(seed) : 0u;
        }
        lua_pop(L, 1);
        if (!(b.scale > 0.0f) || !std::isfinite(b.scale)) luaL_error(L, "terrain.brush: scale must be > 0");
        if (!(b.step > 0.0f) || !std::isfinite(b.step)) luaL_error(L, "terrain.brush: step must be > 0");
        lua_getfield(L, 3, "depth");
        if (!lua_isnil(L, -1)) depth = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 3, "height");
        if (!lua_isnil(L, -1)) height = static_cast<float>(luaL_checknumber(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, 3, "entity");
        if (!lua_isnil(L, -1)) target = opt_terrain_entity(L, -1, s);
        lua_pop(L, 1);
        if (b.mode == terrain::BrushMode::Stamp) { // ADR-0971
            lua_getfield(L, 3, "shape");
            const std::string_view shape = lua_isnil(L, -1) ? std::string_view("mountain") : std::string_view(luaL_checkstring(L, -1));
            std::optional<terrain::StampPreset> preset;
            for (std::uint32_t i = 0; i < terrain::kStampPresetCount; ++i) {
                std::string name(terrain::stamp_preset_name(static_cast<terrain::StampPreset>(i)));
                for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (name == shape) preset = static_cast<terrain::StampPreset>(i);
            }
            if (!preset) luaL_error(L, "terrain.brush: unknown stamp shape '%s' (mountain, hill, crater, mesa, volcano, dune)", lua_tostring(L, -1));
            lua_pop(L, 1);
            b.stamp = std::make_shared<const terrain::StampShape>(terrain::make_stamp(*preset, b.seed));
            b.rotation = opt_field_number(L, 3, "rotation", 0.0f);
            if (height) b.stamp_height = *height; // metres added at the stamp's peak (negative digs)
            if (!std::isfinite(b.stamp_height) || !std::isfinite(b.rotation)) luaL_error(L, "terrain.brush: stamp height and rotation must be finite");
            height.reset();
            amount = 1.0f;
        }
    }
    if (!(b.radius > 0.0f)) luaL_error(L, "terrain.brush: radius must be > 0");
    if (b.mode == terrain::BrushMode::Flatten && !height) luaL_error(L, "terrain.brush: flatten needs height (world metres)");
    if (depth) {
        if (!std::isfinite(*depth) || *depth < 0.0f) luaL_error(L, "terrain.brush: depth must be finite and >= 0");
        // apply_brush moves the centre by strength * amount * radius / 2 metres.
        amount = b.strength > 0.0f ? *depth / (b.strength * b.radius * 0.5f) : 0.0f;
    }
    if (!target) {
        // The first terrain whose area covers (x, z): over a hole there is no ground to sample,
        // but Fill must still find it (ADR-0411).
        s.world().each<terrain::TerrainComponent, terrain::TerrainRuntime, scene::WorldTransform>(
            [&](Entity t, terrain::TerrainComponent&, terrain::TerrainRuntime& rt, scene::WorldTransform& wt) {
                if (target || !rt.data) return;
                const math::Vec3 l = math::inverse(terrain::rigid_matrix(wt.matrix)).transform_point({x, 0.0f, z});
                if (std::abs(l.x) <= rt.built_size.x * 0.5f && std::abs(l.z) <= rt.built_size.z * 0.5f) target = t;
            });
        if (!target) {
            lua_pushinteger(L, 0);
            return 1;
        }
    }
    const auto changed = terrain::deform(s, *target, b, x, z, amount, height);
    lua_pushinteger(L, static_cast<int>(std::min<std::size_t>(changed.count(), 0x7FFFFFFF)));
    return 1;
}

// terrain.reset(entity?) -> boolean: drops the run-time edits of one terrain (or of every
// terrain) so it shows its saved shape again.
int terrain_reset(lua_State* L) {
    auto& s = scene_of(L);
    bool any = false;
    if (const auto e = opt_terrain_entity(L, 1, s)) {
        any = terrain::reset_edits(s, *e);
    } else {
        std::vector<Entity> list;
        s.world().each<terrain::TerrainComponent>([&](Entity t, terrain::TerrainComponent&) { list.push_back(t); });
        for (const Entity t : list) any = terrain::reset_edits(s, t) || any;
    }
    lua_pushboolean(L, any);
    return 1;
}

// The terrain a paint-detail call works on: the given entity, or the only resolved terrain.
std::optional<Entity> detail_terrain(lua_State* L, int idx, scene::Scene& s, const char* fn) {
    if (auto e = opt_terrain_entity(L, idx, s)) return e;
    std::optional<Entity> found;
    int n = 0;
    s.world().each<terrain::TerrainComponent, terrain::TerrainRuntime>([&](Entity t, terrain::TerrainComponent&, terrain::TerrainRuntime& rt) {
        if (!rt.data) return;
        ++n;
        found = t;
    });
    if (n > 1) luaL_error(L, "%s: several terrains are loaded; pass the terrain entity", fn);
    return found;
}

// terrain.paint_detail(entity?) -> 1, 2 or 4 (paint samples per height cell, ADR-1289), or nil
// while the terrain is not loaded.
int terrain_paint_detail(lua_State* L) {
    auto& s = scene_of(L);
    const auto e = detail_terrain(L, 1, s, "terrain.paint_detail");
    const auto* rt = e ? s.world().get<terrain::TerrainRuntime>(*e) : nullptr;
    if (!rt || !rt->data) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, static_cast<int>(rt->data->splat_scale));
    return 1;
}

// terrain.set_paint_detail(scale, entity?) -> boolean: resamples the paint of a run-time copy
// to 1, 2 or 4 samples per height cell (like the Studio's "Paint detail"). False while the
// terrain is not loaded; terrain.reset() goes back to the saved detail.
int terrain_set_paint_detail(lua_State* L) {
    auto& s = scene_of(L);
    const lua_Integer scale = luaL_checkinteger(L, 1);
    if (scale != 1 && scale != 2 && scale != 4) luaL_error(L, "terrain.set_paint_detail: scale must be 1, 2 or 4");
    const auto e = detail_terrain(L, 2, s, "terrain.set_paint_detail");
    const auto* rt = e ? s.world().get<terrain::TerrainRuntime>(*e) : nullptr;
    if (!rt || !rt->data) {
        lua_pushboolean(L, false);
        return 1;
    }
    if (rt->data->splat_scale == static_cast<std::uint32_t>(scale)) {
        lua_pushboolean(L, true);
        return 1;
    }
    if (!terrain::valid_splat_scale(rt->data->resolution, static_cast<std::uint32_t>(scale)))
        luaL_error(L, "terrain.set_paint_detail: %dx is too fine for a %u-sample terrain", static_cast<int>(scale),
                   static_cast<unsigned>(rt->data->resolution));
    terrain::Heightfield* hf = terrain::editable_data(s, *e);
    if (!hf) {
        lua_pushboolean(L, false);
        return 1;
    }
    if (auto st = terrain::set_splat_scale(*hf, static_cast<std::uint32_t>(scale)); !st)
        luaL_error(L, "terrain.set_paint_detail: %s", st.error().message.c_str());
    lua_pushboolean(L, true);
    return 1;
}

// ---- navigation (nav.* and entity navigation methods) ----
navigation::NavigationSystem* nav_of(lua_State* L) {
    auto& s = scene_of(L);
    navigation::NavigationSystem* n = navigation::navigation_of(s);
    if (n && (!n->valid() || n->building())) {
        // large levels bake in the background; a smaller build is not charged to the script budget
        const AssetLoadPause pause{L, "nav"};
        (void)n->ensure_built_async(s);
    }
    return n;
}

// The navmesh of the agent type named by the optional string at `idx` (ADR-2699): the default one
// for nil or a type no NavMeshSurface names.
const navigation::NavigationSystem* nav_for(lua_State* L, int idx) {
    navigation::NavigationSystem* n = nav_of(L);
    if (lua_isnoneornil(L, idx)) return n;
    const std::string_view type = luaL_checkstring(L, idx);
    if (!n) return nullptr;
    navigation::NavigationSystem* t = &n->for_agent_type(type);
    if (!type.empty() && (t == n || !t->valid() || t->building())) {
        // a surface added since the last build, or that type's navmesh is not ready yet
        auto& s = scene_of(L);
        const AssetLoadPause pause{L, "nav"};
        (void)n->ensure_built_async(s);
        t = &n->for_agent_type(type);
    }
    return t;
}

// nav.agent_types() -> {string}: agent types with their own navmesh (sorted; the default not included)
int nav_agent_types(lua_State* L) {
    const auto* n = nav_of(L);
    const std::vector<std::string> types = n ? n->agent_types() : std::vector<std::string>{};
    lua_createtable(L, static_cast<int>(types.size()), 0);
    for (std::size_t i = 0; i < types.size(); ++i) {
        lua_pushlstring(L, types[i].data(), types[i].size());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

int nav_available(lua_State* L) {
    const auto* n = nav_of(L);
    lua_pushboolean(L, n && n->valid());
    return 1;
}

// nav.find_path(from, to, agent_type?) -> {vector...}, partial  (nil when either end is off the navmesh)
int nav_find_path(lua_State* L) {
    const math::Vec3 from = check_vec3(L, 1), to = check_vec3(L, 2);
    const auto* n = nav_for(L, 3);
    std::vector<math::Vec3> path;
    bool partial = false;
    if (!n || !n->find_path(from, to, path, &partial)) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, static_cast<int>(path.size()), 0);
    for (std::size_t i = 0; i < path.size(); ++i) {
        push_vec3(L, path[i]);
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    lua_pushboolean(L, partial);
    return 2;
}

// nav.find_path_2d(from, to) -> {vector...}, partial on the top-down 2D grid (x and y; z = 0).
// nil when `from` is buried in an obstacle with no free cell nearby.
int nav_find_path_2d(lua_State* L) {
    const math::Vec3 from = check_vec3(L, 1), to = check_vec3(L, 2);
    auto& s = scene_of(L);
    auto* n = navigation::navigation_of(s);
    std::vector<math::Vec2> path;
    bool partial = false;
    if (n) (void)n->nav2d().ensure_built(s);
    if (!n || !n->nav2d().find_path({from.x, from.y}, {to.x, to.y}, path, &partial)) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, static_cast<int>(path.size()), 0);
    for (std::size_t i = 0; i < path.size(); ++i) {
        push_vec3(L, {path[i].x, path[i].y, 0});
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    lua_pushboolean(L, partial);
    return 2;
}

// nav.nearest(point, extent?, agent_type?) -> vector or nil
int nav_nearest(lua_State* L) {
    const math::Vec3 p = check_vec3(L, 1);
    const math::Vec3 extent = lua_isnoneornil(L, 2) ? math::Vec3{2, 4, 2} : check_vec3(L, 2);
    const auto* n = nav_for(L, 3);
    const auto r = n ? n->nearest(p, extent) : std::nullopt;
    if (r) push_vec3(L, *r);
    else lua_pushnil(L);
    return 1;
}

// nav.raycast(from, to, agent_type?) -> hit, point, normal (straight walk along the surface)
int nav_raycast(lua_State* L) {
    const math::Vec3 from = check_vec3(L, 1), to = check_vec3(L, 2);
    const auto* n = nav_for(L, 3);
    if (!n) {
        lua_pushboolean(L, true);
        push_vec3(L, from);
        push_vec3(L, {});
        return 3;
    }
    const navigation::RaycastResult r = n->raycast(from, to);
    lua_pushboolean(L, r.hit);
    push_vec3(L, r.point);
    push_vec3(L, r.normal);
    return 3;
}

// nav.random_point(seed?, agent_type?) -> vector or nil
int nav_random_point(lua_State* L) {
    const auto* n = nav_for(L, 2);
    static std::uint32_t counter = 0x9e3779b9u; // successive calls without a seed give different points
    counter = counter * 1664525u + 1013904223u;
    // Seeds past 2^31 were an undefined cast and all gave one point on x86 (ADR-1432).
    const auto seed = lua_isnoneornil(L, 1) ? counter : check_bits32(L, 1);
    const auto r = n ? n->random_point(seed) : std::nullopt;
    if (r) push_vec3(L, *r);
    else lua_pushnil(L);
    return 1;
}

// nav.rebuild() -> bool
int nav_rebuild(lua_State* L) {
    auto& s = scene_of(L);
    auto* n = navigation::navigation_of(s);
    if (!n) {
        lua_pushboolean(L, false);
        return 1;
    }
    // Scenes with 2D agents also get their grid rebuilt; the result is the navmesh's or the grid's.
    bool has_2d = false;
    s.world().each<navigation::NavAgent2DComponent>([&](Entity, navigation::NavAgent2DComponent&) { has_2d = true; });
    const bool grid_ok = has_2d && n->nav2d().build(s).ok();
    const bool mesh_ok = n->build(s).ok() && n->valid();
    lua_pushboolean(L, mesh_ok || grid_ok);
    return 1;
}

// entity:set_destination(point) -> bool
int entity_set_destination(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const math::Vec3 p = check_vec3(L, 2);
    auto* n = navigation::navigation_of(s);
    if (n && n->nav2d().is_agent(s, e)) lua_pushboolean(L, n->nav2d().set_destination(s, e, {p.x, p.y}));
    else lua_pushboolean(L, n && n->set_destination(s, e, p));
    return 1;
}

int entity_stop(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (auto* n = navigation::navigation_of(s)) {
        if (n->nav2d().is_agent(s, e)) n->nav2d().stop(s, e);
        else n->stop(s, e);
    }
    return 0;
}

// entity:nav_state() -> {active, has_destination, reached, partial, destination, velocity, remaining_distance, on_link, link_tag, link_progress, link_waiting}
// ---- AI: blackboards, perception, noises -----------------------------------------------------

void push_ai_value(lua_State* L, const ai::Value& v) {
    if (const bool* b = std::get_if<bool>(&v)) lua_pushboolean(L, *b);
    else if (const double* d = std::get_if<double>(&v)) lua_pushnumber(L, *d);
    else if (const math::Vec3* p = std::get_if<math::Vec3>(&v)) push_vec3(L, *p);
    else if (const Entity* e = std::get_if<Entity>(&v)) push_entity(L, *e);
    else if (const std::string* str = std::get_if<std::string>(&v)) lua_pushlstring(L, str->data(), str->size());
    else lua_pushnil(L);
}


ai::Value check_ai_value(lua_State* L, int idx) {
    switch (lua_type(L, idx)) {
    case LUA_TNIL:
    case LUA_TNONE: return {};
    case LUA_TBOOLEAN: return lua_toboolean(L, idx) != 0;
    case LUA_TNUMBER: return lua_tonumber(L, idx);
    case LUA_TVECTOR: return check_vec3(L, idx);
    case LUA_TSTRING: {
        std::size_t len = 0;
        const char* str = lua_tolstring(L, idx, &len);
        return std::string(str, len);
    }
    default:
        if (lua_touserdatatagged(L, idx, kEntityTag)) return opt_entity(L, idx);
        luaL_error(L, "blackboard values must be nil, boolean, number, string, vector or Entity"); // does not return
    }
}


ai::Blackboard& check_blackboard(lua_State* L, scene::Scene& s, Entity e) {
    auto* a = ai::ai_of(s);
    if (!a) luaL_error(L, "AI is not running in this scene");
    ai::Blackboard* bb = a->blackboard(s, e);
    if (!bb) luaL_error(L, "entity was destroyed");
    return *bb;
}


// entity:bb_get(key) -> value (nil when unset or when AI is not running)
int entity_bb_get(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* key = luaL_checkstring(L, 2);
    auto* a = ai::ai_of(s);
    const ai::Blackboard* bb = a ? a->blackboard(s, e) : nullptr;
    const ai::Value* v = bb ? bb->find(key) : nullptr;
    if (v) push_ai_value(L, *v);
    else lua_pushnil(L);
    return 1;
}


// entity:bb_set(key, value): nil erases the key.
int entity_bb_set(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const char* key = luaL_checkstring(L, 2);
    ai::Value v = check_ai_value(L, 3);
    ai::Blackboard& bb = check_blackboard(L, s, e);
    if (std::holds_alternative<std::monostate>(v)) bb.erase(key);
    else bb.set(key, std::move(v));
    return 0;
}


// entity:blackboard() -> {key = value} snapshot ({} when AI is not running)
int entity_blackboard(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = ai::ai_of(s);
    const ai::Blackboard* bb = a ? a->blackboard(s, e) : nullptr;
    lua_newtable(L);
    if (!bb) return 1;
    for (const auto& [k, v] : bb->entries()) {
        push_ai_value(L, v);
        lua_setfield(L, -2, k.c_str());
    }
    return 1;
}


// entity:perception() -> {target, visible, last_position, since_seen, seen = {...}, heard,
// noise_position, since_heard} or nil when the entity has no PerceptionComponent state yet.
int entity_perception(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = ai::ai_of(s);
    const ai::PerceptionState* p = a ? a->perception(s, e) : nullptr;
    if (!p) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 8);
    push_entity(L, s.world().alive(p->target) ? p->target : Entity{});
    lua_setfield(L, -2, "target");
    lua_pushboolean(L, p->visible);
    lua_setfield(L, -2, "visible");
    push_vec3(L, p->last_position);
    lua_setfield(L, -2, "last_position");
    lua_pushnumber(L, p->since_seen);
    lua_setfield(L, -2, "since_seen");
    lua_createtable(L, static_cast<int>(p->seen.size()), 0);
    int i = 1;
    for (Entity t : p->seen) {
        if (!s.world().alive(t)) continue;
        push_entity(L, t);
        lua_rawseti(L, -2, i++);
    }
    lua_setfield(L, -2, "seen");
    lua_pushboolean(L, p->heard);
    lua_setfield(L, -2, "heard");
    push_vec3(L, p->noise_position);
    lua_setfield(L, -2, "noise_position");
    lua_pushnumber(L, p->since_heard);
    lua_setfield(L, -2, "since_heard");
    return 1;
}


// ai.available() -> whether behaviour trees and perception run in this scene
int ai_available(lua_State* L) {
    lua_pushboolean(L, ai::ai_of(scene_of(L)) != nullptr);
    return 1;
}


// ai.report_noise(position, loudness = 0, source = nil)
int ai_report_noise(lua_State* L) {
    auto& s = scene_of(L);
    const math::Vec3 p = check_vec3(L, 1);
    const auto loud = static_cast<float>(luaL_optnumber(L, 2, 0.0));
    const Entity src = opt_entity(L, 3);
    if (auto* a = ai::ai_of(s)) a->report_noise(p, loud, src);
    return 0;
}


// ---- smart objects (ADR-2683) ----

namespace {
void push_claim(lua_State* L, const ai::SmartObjectClaim& c) {
    lua_createtable(L, 0, 3);
    push_entity(L, c.object);
    lua_setfield(L, -2, "object");
    lua_pushnumber(L, c.slot);
    lua_setfield(L, -2, "slot");
    push_vec3(L, c.position);
    lua_setfield(L, -2, "position");
}
} // namespace

// ai.reserve_object(entity, activity, radius = 0) -> position, object, slot | nil, reason.
// Reserves the nearest free SmartObject slot offering `activity` (0 radius: any distance).
int ai_reserve_object(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const std::string_view activity = luaL_checkstring(L, 2);
    const auto radius = static_cast<float>(luaL_optnumber(L, 3, 0.0));
    auto* a = ai::ai_of(s);
    if (!a) {
        lua_pushnil(L);
        lua_pushstring(L, "AI is not running in this scene");
        return 2;
    }
    const auto c = a->reserve_smart_object(s, e, activity, radius);
    if (!c) {
        lua_pushnil(L);
        lua_pushstring(L, "no free slot");
        return 2;
    }
    push_vec3(L, c->position);
    push_entity(L, c->object);
    lua_pushnumber(L, c->slot);
    return 3;
}

// ai.reserve_slot(entity, object, slot) -> boolean. Reserves one slot (0-based) of an object.
int ai_reserve_slot(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const Entity o = check_live(L, 2, s);
    const double slot = luaL_checknumber(L, 3);
    auto* a = ai::ai_of(s);
    const bool ok = a && slot >= 0 && slot < static_cast<double>(ai::kMaxSmartObjectSlots) &&
                    a->reserve_smart_object_slot(s, e, o, static_cast<std::uint32_t>(slot));
    lua_pushboolean(L, ok);
    return 1;
}

// ai.release_object(entity) -> boolean: frees the entity's slot (false when it held none).
int ai_release_object(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = ai::ai_of(s);
    lua_pushboolean(L, a && a->release_smart_object(s, e));
    return 1;
}

// ai.reservation(entity) -> {object, slot, position} | nil
int ai_reservation(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* a = ai::ai_of(s);
    const auto c = a ? a->smart_object_reservation(s, e) : std::nullopt;
    if (!c) {
        lua_pushnil(L);
        return 1;
    }
    push_claim(L, *c);
    return 1;
}

// ai.object_slots(object) -> {{position, state, user?, cooldown}, ...} (empty without SmartObject)
int ai_object_slots(lua_State* L) {
    auto& s = scene_of(L);
    const Entity o = check_live(L, 1, s);
    auto* a = ai::ai_of(s);
    const auto slots = a ? a->smart_object_slots(s, o) : std::vector<ai::SmartObjectSlot>{};
    lua_createtable(L, static_cast<int>(slots.size()), 0);
    for (std::size_t i = 0; i < slots.size(); ++i) {
        lua_createtable(L, 0, 4);
        push_vec3(L, slots[i].position);
        lua_setfield(L, -2, "position");
        lua_pushstring(L, std::string(ai::slot_state_name(slots[i].state)).c_str());
        lua_setfield(L, -2, "state");
        if (!slots[i].user.is_null()) {
            push_entity(L, slots[i].user);
            lua_setfield(L, -2, "user");
        }
        lua_pushnumber(L, slots[i].cooldown_left);
        lua_setfield(L, -2, "cooldown");
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}


// ai.query(entity, spec) -> point, score | nil, reason. Runs an environment query (ADR-0460) for
// the entity now. `spec` is the `query` node's fields as a table; `around` and each test's `from`
// may be "self", a blackboard key, a vector or an entity.
int ai_query(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    luaL_checktype(L, 2, LUA_TTABLE);
    auto* a = ai::ai_of(s);
    if (!a) {
        lua_pushnil(L);
        lua_pushstring(L, "AI is not running in this scene");
        return 2;
    }
    json::Value spec = to_json(L, 2);
    if (!spec.is_object()) luaL_error(L, "ai.query: the query must be a table of fields");
    // Literal positions and entities become private keys the query resolves first.
    std::vector<math::Vec3> literals;
    const auto literal = [&](int table, const char* field, json::Value& target) {
        lua_getfield(L, table, field);
        std::optional<math::Vec3> p;
        if (lua_isvector(L, -1)) p = check_vec3(L, -1);
        else if (const Entity t = opt_entity(L, -1); !t.is_null()) {
            if (!s.world().alive(t)) luaL_error(L, "ai.query: \"%s\" entity was destroyed", field);
            p = s.world_matrix(t).transform_point({});
        }
        lua_pop(L, 1);
        if (!p) return;
        target.set(field, std::format("$literal{}", literals.size()));
        literals.push_back(*p);
    };
    literal(2, "around", spec);
    lua_getfield(L, 2, "tests");
    json::Array* tests_ptr = nullptr;
    for (auto& [k, v] : spec.as_object())
        if (k == "tests") {
            if (v.is_object() && v.as_object().empty()) v = json::Value::array(); // {} is an empty list
            if (v.is_array()) tests_ptr = &v.as_array();
        }
    if (lua_istable(L, -1) && tests_ptr) {
        json::Array& tests = *tests_ptr;
        for (int i = 0; i < static_cast<int>(tests.size()); ++i) {
            lua_rawgeti(L, -1, i + 1);
            if (lua_istable(L, -1) && tests[static_cast<std::size_t>(i)].is_object())
                literal(lua_gettop(L), "from", tests[static_cast<std::size_t>(i)]);
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    auto q = ai::query_from_json(spec, "ai.query");
    if (!q) luaL_error(L, "%s", q.error().message.c_str());
    const ai::QueryResult r = a->query(s, e, *q, [&literals](std::string_view key) -> std::optional<math::Vec3> {
        if (!key.starts_with("$literal")) return std::nullopt;
        std::size_t i = 0;
        for (char c : key.substr(8)) i = i * 10 + static_cast<std::size_t>(c - '0');
        return i < literals.size() ? std::optional<math::Vec3>(literals[i]) : std::nullopt;
    });
    if (r.items.empty()) {
        lua_pushnil(L);
        lua_pushstring(L, r.error.empty() ? "no point passed the tests" : r.error.c_str());
        return 2;
    }
    push_vec3(L, r.items.front().position);
    lua_pushnumber(L, r.items.front().score);
    return 2;
}


// ---- sequencer ----------------------------------------------------------------------------------

// entity:play_sequence(path = nil) -> bool: (re)starts the entity's SequencePlayer (adding one
// when missing); `path` replaces its sequence asset.
int entity_play_sequence(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    std::size_t n = 0;
    const char* path = luaL_optlstring(L, 2, "", &n);
    auto* q = sequencer::sequencer_of(s);
    lua_pushboolean(L, q && q->play(s, e, std::string_view(path, n)));
    return 1;
}


// entity:stop_sequence(): stops and rewinds (camera cuts are undone).
int entity_stop_sequence(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (auto* q = sequencer::sequencer_of(s)) q->stop(s, e);
    return 0;
}


// entity:pause_sequence(paused = true)
int entity_pause_sequence(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const bool paused = lua_isnoneornil(L, 2) ? true : lua_toboolean(L, 2) != 0;
    if (auto* q = sequencer::sequencer_of(s)) q->pause(s, e, paused);
    return 0;
}


// entity:seek_sequence(time) -> bool: moves the playhead without firing events or audio.
int entity_seek_sequence(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    const auto t = static_cast<float>(luaL_checknumber(L, 2));
    auto* q = sequencer::sequencer_of(s);
    lua_pushboolean(L, q && q->seek(s, e, t));
    return 1;
}


// entity:sequence_state() -> {valid, sequence, error, time, duration, playing, paused, finished,
// loops, camera} or nil without a sequencer.
int entity_sequence_state(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* q = sequencer::sequencer_of(s);
    if (!q) {
        lua_pushnil(L);
        return 1;
    }
    const sequencer::PlaybackState st = q->state(s, e);
    lua_createtable(L, 0, 10);
    lua_pushboolean(L, st.valid);
    lua_setfield(L, -2, "valid");
    lua_pushlstring(L, st.sequence.data(), st.sequence.size());
    lua_setfield(L, -2, "sequence");
    lua_pushlstring(L, st.error.data(), st.error.size());
    lua_setfield(L, -2, "error");
    lua_pushnumber(L, st.time);
    lua_setfield(L, -2, "time");
    lua_pushnumber(L, st.duration);
    lua_setfield(L, -2, "duration");
    lua_pushboolean(L, st.playing);
    lua_setfield(L, -2, "playing");
    lua_pushboolean(L, st.paused);
    lua_setfield(L, -2, "paused");
    lua_pushboolean(L, st.finished);
    lua_setfield(L, -2, "finished");
    lua_pushinteger(L, static_cast<int>(st.loops));
    lua_setfield(L, -2, "loops");
    lua_pushlstring(L, st.camera.data(), st.camera.size());
    lua_setfield(L, -2, "camera");
    return 1;
}


// sequencer.available() -> whether timelines play in this scene
int sequencer_available(lua_State* L) {
    lua_pushboolean(L, sequencer::sequencer_of(scene_of(L)) != nullptr);
    return 1;
}


int entity_nav_state(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* n = navigation::navigation_of(s);
    navigation::AgentState st = n ? n->agent_state(e) : navigation::AgentState{};
    if (n && n->nav2d().is_agent(s, e)) {
        const navigation::Agent2DState a = n->nav2d().agent_state(e);
        st = {};
        st.active = a.active;
        st.has_destination = a.has_destination;
        st.reached = a.reached;
        st.partial = a.partial;
        st.destination = {a.destination.x, a.destination.y, 0};
        st.velocity = {a.velocity.x, a.velocity.y, 0};
        st.remaining_distance = a.remaining_distance;
    }
    lua_createtable(L, 0, 7);
    lua_pushboolean(L, st.active);
    lua_setfield(L, -2, "active");
    lua_pushboolean(L, st.has_destination);
    lua_setfield(L, -2, "has_destination");
    lua_pushboolean(L, st.reached);
    lua_setfield(L, -2, "reached");
    lua_pushboolean(L, st.partial);
    lua_setfield(L, -2, "partial");
    push_vec3(L, st.destination);
    lua_setfield(L, -2, "destination");
    push_vec3(L, st.velocity);
    lua_setfield(L, -2, "velocity");
    lua_pushnumber(L, st.remaining_distance);
    lua_setfield(L, -2, "remaining_distance");
    lua_pushboolean(L, st.on_link);
    lua_setfield(L, -2, "on_link");
    if (st.on_link) { // ADR-1240: which kind of crossing, and how far across
        lua_pushlstring(L, st.link_tag.data(), st.link_tag.size());
        lua_setfield(L, -2, "link_tag");
        lua_pushnumber(L, st.link_progress);
        lua_setfield(L, -2, "link_progress");
    }
    lua_pushboolean(L, st.link_waiting); // ADR-1457: queued at a full link
    lua_setfield(L, -2, "link_waiting");
    return 1;
}

// ---- world (world.*; read-only view of the bound world streamer, ADR-0472) ----
namespace {
world::WorldStreamer* streamer(lua_State* L) { return world::streamer_of(scene_of(L)); }

// A cell argument: its name or uuid text. Errors on an unknown cell when a world is bound.
const world::CellDesc* check_cell(lua_State* L, int idx, world::WorldStreamer& w) {
    std::size_t n = 0;
    const char* key = luaL_checklstring(L, idx, &n);
    const world::CellDesc* d = w.find_cell(std::string_view(key, n));
    if (!d) luaL_error(L, "world: no cell named '%s'", key);
    return d;
}

void push_cell_name_id(lua_State* L, const world::CellDesc& d) {
    lua_pushlstring(L, d.name.data(), d.name.size());
    const std::string id = d.id.to_string();
    lua_pushlstring(L, id.data(), id.size());
}
} // namespace

// world.available() -> true when the running scene streams a world.
int world_available(lua_State* L) {
    lua_pushboolean(L, streamer(L) != nullptr);
    return 1;
}

// world.name() -> the world's name, or nil.
int world_name(lua_State* L) {
    auto* w = streamer(L);
    if (!w) lua_pushnil(L);
    else lua_pushlstring(L, w->world().name.data(), w->world().name.size());
    return 1;
}

// world.cells() -> {{name, id, state, entities, min, max, layers, pinned}, ...} in world order ({} without a world).
int world_cells(lua_State* L) {
    auto* w = streamer(L);
    if (!w) {
        lua_createtable(L, 0, 0);
        return 1;
    }
    const auto& cells = w->world().cells;
    lua_createtable(L, static_cast<int>(cells.size()), 0);
    int i = 0;
    for (const world::CellDesc& d : cells) {
        lua_createtable(L, 0, 6);
        lua_pushlstring(L, d.name.data(), d.name.size());
        lua_setfield(L, -2, "name");
        const std::string id = d.id.to_string();
        lua_pushlstring(L, id.data(), id.size());
        lua_setfield(L, -2, "id");
        const std::string_view st = world::cell_state_name(w->state(d.id));
        lua_pushlstring(L, st.data(), st.size());
        lua_setfield(L, -2, "state");
        lua_pushinteger(L, static_cast<int>(w->cell_entities(d.id)));
        lua_setfield(L, -2, "entities");
        push_vec3(L, d.bounds.min);
        lua_setfield(L, -2, "min");
        push_vec3(L, d.bounds.max);
        lua_setfield(L, -2, "max");
        lua_createtable(L, static_cast<int>(d.layers.size()), 0);
        for (std::size_t j = 0; j < d.layers.size(); ++j) {
            lua_pushlstring(L, d.layers[j].data(), d.layers[j].size());
            lua_rawseti(L, -2, static_cast<int>(j + 1));
        }
        lua_setfield(L, -2, "layers");
        lua_pushboolean(L, w->pinned(d.id));
        lua_setfield(L, -2, "pinned");
        lua_rawseti(L, -2, ++i);
    }
    return 1;
}

// world.state(cell) -> "unloaded" | "loading" | "waiting" | "active" | "failed", and the error
// message for a failed cell. nil without a world.
int world_state(lua_State* L) {
    auto* w = streamer(L);
    if (!w) {
        luaL_checkstring(L, 1);
        lua_pushnil(L);
        return 1;
    }
    const world::CellDesc* d = check_cell(L, 1, *w);
    const std::string_view st = world::cell_state_name(w->state(d->id));
    lua_pushlstring(L, st.data(), st.size());
    if (const Error* e = w->error(d->id)) {
        lua_pushlstring(L, e->message.data(), e->message.size());
        return 2;
    }
    return 1;
}

// world.is_loaded(cell) -> true when the cell's entities are in the scene.
int world_is_loaded(lua_State* L) {
    auto* w = streamer(L);
    if (!w) {
        luaL_checkstring(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, w->state(check_cell(L, 1, *w)->id) == world::CellState::Active);
    return 1;
}

// world.cell_at(position) -> name, id of the first cell whose bounds contain it in X and Z, or nil.
int world_cell_at(lua_State* L) {
    const math::Vec3 p = check_vec3(L, 1);
    auto* w = streamer(L);
    const world::CellDesc* d = w ? w->cell_at(p) : nullptr;
    if (!d) {
        lua_pushnil(L);
        return 1;
    }
    push_cell_name_id(L, *d);
    return 2;
}

// world.cell_of(entity) -> name, id of the cell that created the entity, or nil (persistent
// entities and entities spawned by scripts belong to no cell).
int world_cell_of(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    auto* w = streamer(L);
    const auto* m = s.world().get<world::CellMember>(e);
    const world::CellDesc* d = nullptr;
    if (w && m)
        for (const world::CellDesc& c : w->world().cells)
            if (c.id == m->cell) d = &c;
    if (!d) {
        lua_pushnil(L);
        return 1;
    }
    push_cell_name_id(L, *d);
    return 2;
}

// world.stats() -> {active, loading, waiting, failed, entities, loads, unloads, pressure} or nil.
int world_stats(lua_State* L) {
    auto* w = streamer(L);
    if (!w) {
        lua_pushnil(L);
        return 1;
    }
    const world::StreamerStats st = w->stats();
    lua_createtable(L, 0, 8);
    auto num = [&](const char* k, double v) {
        lua_pushnumber(L, v);
        lua_setfield(L, -2, k);
    };
    num("active", st.active);
    num("loading", st.loading);
    num("waiting", st.waiting);
    num("failed", st.failed);
    num("entities", st.active_entities);
    num("loads", static_cast<double>(st.loads));
    num("unloads", static_cast<double>(st.unloads));
    num("pressure", st.pressure);
    return 1;
}

// ---- world control (ADR-0713): pins and data layers. Changes apply at the next streamer update. ----

// world.pin(cell) / world.unpin(cell) -> true when a world is bound (errors on an unknown cell).
static int world_set_pin(lua_State* L, bool on) {
    auto* w = streamer(L);
    if (!w) {
        luaL_checkstring(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, w->pin(check_cell(L, 1, *w)->id, on));
    return 1;
}
int world_pin(lua_State* L) { return world_set_pin(L, true); }
int world_unpin(lua_State* L) { return world_set_pin(L, false); }

// world.is_pinned(cell) -> boolean.
int world_is_pinned(lua_State* L) {
    auto* w = streamer(L);
    if (!w) {
        luaL_checkstring(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, w->pinned(check_cell(L, 1, *w)->id));
    return 1;
}

// world.set_layer(name, enabled) -> true when a world is bound (errors on an undeclared layer).
int world_set_layer(lua_State* L) {
    std::size_t n = 0;
    const char* name = luaL_checklstring(L, 1, &n);
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    auto* w = streamer(L);
    if (!w) {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (!w->set_layer(std::string_view(name, n), lua_toboolean(L, 2) != 0)) luaL_error(L, "world: no layer named '%s'", name);
    lua_pushboolean(L, 1);
    return 1;
}

// world.layer(name) -> enabled, or nil for an undeclared layer or without a world.
int world_layer(lua_State* L) {
    std::size_t n = 0;
    const char* name = luaL_checklstring(L, 1, &n);
    auto* w = streamer(L);
    const std::optional<bool> on = w ? w->layer_enabled(std::string_view(name, n)) : std::nullopt;
    if (!on) lua_pushnil(L);
    else lua_pushboolean(L, *on);
    return 1;
}

// world.layers() -> {{name, enabled}, ...} in declaration order ({} without a world).
int world_layers(lua_State* L) {
    auto* w = streamer(L);
    const std::size_t count = w ? w->world().layers.size() : 0;
    lua_createtable(L, static_cast<int>(count), 0);
    for (std::size_t i = 0; i < count; ++i) {
        const world::DataLayerDesc& l = w->world().layers[i];
        lua_createtable(L, 0, 2);
        lua_pushlstring(L, l.name.data(), l.name.size());
        lua_setfield(L, -2, "name");
        lua_pushboolean(L, w->layer_enabled(l.name).value_or(false));
        lua_setfield(L, -2, "enabled");
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

// ---- traffic (traffic.*; read-only queries over the scene's lane graph, ADR-0473) ----
namespace {
// The graph's frame: positions scripts pass and get are world space; the graph may live in the
// local space of its TrafficNetwork entity.
math::Mat4 traffic_to_world(scene::Scene& s) {
    const auto* tw = s.world().resource<traffic::TrafficWorld>();
    if (!tw || tw->frame.is_null() || !s.world().alive(tw->frame)) return math::Mat4::identity();
    return s.world_matrix(tw->frame);
}
math::Vec3 transform_point(const math::Mat4& m, const math::Vec3& p) { return m.transform_point(p); }
const char* light_name(traffic::Light l) {
    switch (l) {
    case traffic::Light::Green: return "green";
    case traffic::Light::Amber: return "amber";
    case traffic::Light::Red: return "red";
    }
    return "green";
}
} // namespace

// traffic.available() -> true when the scene has a lane graph.
int traffic_available(lua_State* L) {
    const auto* g = traffic::traffic_graph(scene_of(L));
    lua_pushboolean(L, g && !g->lanes.empty());
    return 1;
}

// traffic.stats() -> {agents, updated, stopped, waiting_at_light, routed, arrivals,
// congested_lanes, mean_speed} for the last traffic update, or nil without traffic.
int traffic_stats(lua_State* L) {
    const traffic::TrafficStats* st = traffic::traffic_graph(scene_of(L)) ? traffic::traffic_stats(scene_of(L)) : nullptr;
    if (!st) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 8);
    auto num = [&](const char* k, double v) {
        lua_pushnumber(L, v);
        lua_setfield(L, -2, k);
    };
    num("agents", st->agents);
    num("updated", st->updated);
    num("stopped", st->stopped);
    num("waiting_at_light", st->waiting_at_light);
    num("routed", st->routed);
    num("arrivals", st->arrivals);
    num("parked", st->parked);
    num("congested_lanes", st->congested_lanes);
    num("mean_speed", st->mean_speed);
    return 1;
}

// traffic.nearest_road(position) -> {lane, distance, point, direction, speed_limit, light,
// travel_time} for the lane nearest the world position, or nil without traffic.
int traffic_nearest_road(lua_State* L) {
    auto& s = scene_of(L);
    const math::Vec3 p = check_vec3(L, 1);
    const traffic::LaneGraph* g = traffic::traffic_graph(s);
    if (!g || g->lanes.empty()) {
        lua_pushnil(L);
        return 1;
    }
    const math::Mat4 to_world = traffic_to_world(s);
    const math::Vec3 local = transform_point(math::inverse(to_world), p);
    float dist = 0;
    const std::uint32_t lane = g->nearest_lane(local, &dist);
    if (lane >= g->lanes.size()) {
        lua_pushnil(L);
        return 1;
    }
    math::Vec3 tangent{};
    const math::Vec3 at = g->point_at(lane, dist, &tangent);
    const auto* tw = s.world().resource<traffic::TrafficWorld>();
    lua_createtable(L, 0, 7);
    lua_pushinteger(L, static_cast<int>(lane));
    lua_setfield(L, -2, "lane");
    lua_pushnumber(L, dist);
    lua_setfield(L, -2, "distance");
    push_vec3(L, transform_point(to_world, at));
    lua_setfield(L, -2, "point");
    const math::Vec3 wt = transform_point(to_world, at + tangent) - transform_point(to_world, at);
    push_vec3(L, math::length(wt) > 1e-6f ? wt / math::length(wt) : wt);
    lua_setfield(L, -2, "direction");
    lua_pushnumber(L, g->lanes[lane].speed_limit);
    lua_setfield(L, -2, "speed_limit");
    lua_pushstring(L, light_name(g->light(lane, tw ? tw->time : 0.0, tw ? &tw->signal_state : nullptr)));
    lua_setfield(L, -2, "light");
    lua_pushnumber(L, traffic::lane_travel_time(s, lane));
    lua_setfield(L, -2, "travel_time");
    return 1;
}

// traffic.route_time(from, to) -> estimated seconds to drive from the road nearest `from` to the
// road nearest `to` (speed limits, expected red-light waits, current congestion), or nil when
// there is no traffic or no way there.
int traffic_route_time(lua_State* L) {
    auto& s = scene_of(L);
    const math::Vec3 a = check_vec3(L, 1), b = check_vec3(L, 2);
    const traffic::LaneGraph* g = traffic::traffic_graph(s);
    if (!g || g->lanes.empty()) {
        lua_pushnil(L);
        return 1;
    }
    const math::Mat4 inv = math::inverse(traffic_to_world(s));
    const std::uint32_t la = g->nearest_lane(transform_point(inv, a)), lb = g->nearest_lane(transform_point(inv, b));
    const float t = la < g->lanes.size() && lb < g->lanes.size() ? traffic::route_time(s, la, lb) : INFINITY;
    if (!std::isfinite(t)) lua_pushnil(L);
    else lua_pushnumber(L, t);
    return 1;
}

// traffic.signals() -> {{node, position, phases, green, amber, all_red, cycle}} for every
// signalled intersection (ADR-1436), positions in world space; nil without traffic.
int traffic_signals(lua_State* L) {
    auto& s = scene_of(L);
    const traffic::LaneGraph* g = traffic::traffic_graph(s);
    if (!g || g->lanes.empty()) {
        lua_pushnil(L);
        return 1;
    }
    const math::Mat4 to_world = traffic_to_world(s);
    lua_createtable(L, static_cast<int>(g->signals.size()), 0);
    int i = 0;
    for (const traffic::Signal& sg : g->signals) {
        // The intersection's position: the end of any driving lane that stops at it.
        math::Vec3 at{};
        for (const traffic::Lane& l : g->lanes)
            if (!l.connector && l.node == sg.node && !l.points.empty()) {
                at = l.points.back();
                break;
            }
        lua_createtable(L, 0, 10);
        lua_pushinteger(L, static_cast<int>(sg.node));
        lua_setfield(L, -2, "node");
        push_vec3(L, transform_point(to_world, at));
        lua_setfield(L, -2, "position");
        lua_pushinteger(L, static_cast<int>(sg.phases));
        lua_setfield(L, -2, "phases");
        lua_pushnumber(L, sg.green);
        lua_setfield(L, -2, "green");
        lua_pushnumber(L, sg.amber);
        lua_setfield(L, -2, "amber");
        lua_pushnumber(L, sg.all_red);
        lua_setfield(L, -2, "all_red");
        lua_pushnumber(L, sg.cycle());
        lua_setfield(L, -2, "cycle");
        lua_pushstring(L, sg.protected_turns() ? (sg.permissive ? "protected_permissive" : "protected") // ADR-1703
                          : sg.permissive        ? "permissive" // ADR-1704
                                                 : "split");
        lua_setfield(L, -2, "plan");
        lua_pushnumber(L, sg.turn_green);
        lua_setfield(L, -2, "turn_green");
        lua_pushboolean(L, sg.actuated); // ADR-1706
        lua_setfield(L, -2, "actuated");
        lua_rawseti(L, -2, ++i);
    }
    return 1;
}

// traffic.set_signal_timing(green, amber?, all_red?, node?, turn_green?) -> number of signals
// retimed (ADR-1436). nil amber, all_red or turn_green (ADR-1703) keeps each signal's value; no
// node retimes every signal.
int traffic_set_signal_timing(lua_State* L) {
    auto& s = scene_of(L);
    const auto finite = [&](int idx, const char* what) {
        const double v = luaL_checknumber(L, idx);
        if (!std::isfinite(v)) luaL_argerror(L, idx, what);
        return static_cast<float>(v);
    };
    const float green = finite(1, "green must be a finite number of seconds");
    const float amber = lua_isnoneornil(L, 2) ? NAN : finite(2, "amber must be a finite number of seconds");
    const float all_red = lua_isnoneornil(L, 3) ? NAN : finite(3, "all_red must be a finite number of seconds");
    const std::uint32_t node =
        lua_isnoneornil(L, 4) ? traffic::kNone : static_cast<std::uint32_t>(check_whole(L, 4, 0, 4294967294.0));
    const float turn_green = lua_isnoneornil(L, 5) ? NAN : finite(5, "turn_green must be a finite number of seconds");
    lua_pushinteger(L, static_cast<int>(traffic::set_signal_timing(s, node, green, amber, all_red, turn_green)));
    return 1;
}

// traffic.spawn(count, {seed, template}?) -> {Entity}: more cars on the network (ADR-1436),
// spread evenly over the driving lanes like the network's own. They become children of the
// network's entity; with `template`, each car gets a copy of that entity (meshes, scripts) as
// its child. At most 10000 per call; empty without traffic.
int traffic_spawn(lua_State* L) {
    auto& s = scene_of(L);
    const auto count = static_cast<std::uint32_t>(check_whole(L, 1, 0, 10000));
    std::uint32_t seed = 1;
    Entity templ{};
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_getfield(L, 2, "seed");
        if (!lua_isnil(L, -1)) seed = check_bits32(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "template");
        if (!lua_isnil(L, -1)) templ = check_live(L, -1, s);
        lua_pop(L, 1);
    }
    const auto* tw = s.world().resource<traffic::TrafficWorld>();
    const Entity frame = tw && !tw->frame.is_null() && s.world().alive(tw->frame) ? tw->frame : Entity{};
    const std::vector<Entity> cars = traffic::spawn_traffic(s, count, seed, frame);
    lua_createtable(L, static_cast<int>(cars.size()), 0);
    int i = 0;
    for (const Entity car : cars) {
        if (!templ.is_null()) s.set_parent(s.duplicate(templ), car);
        push_entity(L, car);
        lua_rawseti(L, -2, ++i);
    }
    return 1;
}

} // namespace gamut::script::detail
