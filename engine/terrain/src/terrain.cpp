// SPDX-License-Identifier: Apache-2.0
// Terrain component, chunk meshes with LODs and skirts, the runtime system and height queries.
#include "gamut/terrain/terrain.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>

namespace gamut::terrain {

using scene::Entity;
using scene::Scene;

// ---- component -----------------------------------------------------------------------------

const Uuid& TerrainComponent::layer_texture(std::uint32_t i) const noexcept {
    switch (i) {
    case 0: return layer0_texture;
    case 1: return layer1_texture;
    case 2: return layer2_texture;
    case 3: return layer3_texture;
    default: return extra_layers[std::min(i, kMaxLayers - 1) - kLayerCount].texture;
    }
}
const math::Color& TerrainComponent::layer_tint(std::uint32_t i) const noexcept {
    switch (i) {
    case 0: return layer0_tint;
    case 1: return layer1_tint;
    case 2: return layer2_tint;
    case 3: return layer3_tint;
    default: return extra_layers[std::min(i, kMaxLayers - 1) - kLayerCount].tint;
    }
}
float TerrainComponent::layer_tiling(std::uint32_t i) const noexcept {
    switch (i) {
    case 0: return layer0_tiling;
    case 1: return layer1_tiling;
    case 2: return layer2_tiling;
    case 3: return layer3_tiling;
    default: return extra_layers[std::min(i, kMaxLayers - 1) - kLayerCount].tiling;
    }
}

const Uuid& TerrainComponent::layer_normal(std::uint32_t i) const noexcept {
    switch (i) {
    case 0: return layer0_normal;
    case 1: return layer1_normal;
    case 2: return layer2_normal;
    case 3: return layer3_normal;
    default: return extra_layers[std::min(i, kMaxLayers - 1) - kLayerCount].normal;
    }
}
bool TerrainComponent::layer_projection(std::uint32_t i) const noexcept {
    switch (i) {
    case 0: return layer0_projection;
    case 1: return layer1_projection;
    case 2: return layer2_projection;
    case 3: return layer3_projection;
    default: return extra_layers[std::min(i, kMaxLayers - 1) - kLayerCount].projection;
    }
}
bool TerrainComponent::layer_hex(std::uint32_t i) const noexcept {
    switch (i) {
    case 0: return layer0_hex;
    case 1: return layer1_hex;
    case 2: return layer2_hex;
    case 3: return layer3_hex;
    default: return extra_layers[std::min(i, kMaxLayers - 1) - kLayerCount].hex;
    }
}

std::array<TerrainLayer, kMaxLayers - kLayerCount> TerrainComponent::default_extra_layers() noexcept {
    // dirt, moss, gravel, mud, dry grass, forest floor, cobbles, clay, ash, ice, basalt, shell sand
    static constexpr float kTints[kMaxLayers - kLayerCount][3] = {
        {0.36f, 0.27f, 0.18f}, {0.25f, 0.35f, 0.15f}, {0.50f, 0.48f, 0.45f}, {0.25f, 0.20f, 0.15f},
        {0.55f, 0.50f, 0.30f}, {0.30f, 0.22f, 0.12f}, {0.45f, 0.43f, 0.42f}, {0.60f, 0.40f, 0.28f},
        {0.20f, 0.20f, 0.21f}, {0.75f, 0.85f, 0.95f}, {0.15f, 0.12f, 0.11f}, {0.85f, 0.78f, 0.65f}};
    std::array<TerrainLayer, kMaxLayers - kLayerCount> out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i].tint = {kTints[i][0], kTints[i][1], kTints[i][2], 1};
    return out;
}

namespace {
// Repeats across the terrain (> 0), minus repeats per metre of a cliff-projected layer (< 0), or
// 0 for an untextured layer.
float layer_frequency(const TerrainComponent& t, std::uint32_t i, bool textured) noexcept {
    if (!textured) return 0.0f;
    const float width = std::isfinite(t.size.x) && t.size.x > 0.0f ? t.size.x : 1.0f;
    const float tiling = std::isfinite(t.layer_tiling(i)) ? std::max(t.layer_tiling(i), 1e-3f) : 1.0f;
    // Projected layers repeat per metre (a world-space projection has no terrain uvs).
    return t.layer_projection(i) ? -tiling / width : tiling;
}
} // namespace

std::array<math::Vec4, 2 * kMaxLayers> terrain_layer_table(const TerrainComponent& t, const std::array<bool, kMaxLayers>& textured,
                                                          const std::array<bool, kMaxLayers>& normal_mapped) noexcept {
    std::array<math::Vec4, 2 * kMaxLayers> out{};
    for (std::uint32_t i = 0; i < kMaxLayers; ++i) {
        const math::Color& tint = t.layer_tint(i);
        out[i] = {tint.r, tint.g, tint.b, layer_frequency(t, i, textured[i])};
        if (textured[i])
            out[kMaxLayers + i] = {normal_mapped[i] ? 1.0f : 0.0f, t.layer_projection(i) ? 1.0f : 0.0f, t.layer_hex(i) ? 1.0f : 0.0f, 0.0f};
    }
    return out;
}

TerrainShading terrain_shading(const TerrainComponent& t, const std::array<bool, kLayerCount>& textured,
                               const std::array<bool, kLayerCount>& normal_mapped) noexcept {
    TerrainShading out;
    for (std::uint32_t i = 0; i < kLayerCount; ++i) {
        const math::Color& tint = t.layer_tint(i);
        const float f = layer_frequency(t, i, textured[i]);
        if (textured[i]) {
            if (normal_mapped[i]) out.bits |= 1u << i;
            if (t.layer_projection(i)) out.bits |= 16u << i;
            if (t.layer_hex(i)) out.bits |= 256u << i;
        }
        out.params[i] = {tint.r, tint.g, tint.b, f};
    }
    return out;
}

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<TerrainComponent> b("Terrain", "3D");
        b.field(&TerrainComponent::data, "data", {.tooltip = "Height and splat data (.vterrain)", .hint = "terrain"})
            .field(&TerrainComponent::size, "size", {.min = 1, .max = 1e5f, .speed = 0.5f,
                                                     .tooltip = "Width (x), height of a full sample (y) and depth (z) in metres"});
        b.field(&TerrainComponent::layer0_texture, "layer0_texture", {.label = "Layer 0 Texture", .hint = "texture"})
            .field(&TerrainComponent::layer0_tint, "layer0_tint", {.label = "Layer 0 Tint"})
            .field(&TerrainComponent::layer0_tiling, "layer0_tiling", {.min = 0.01f, .max = 4096, .speed = 0.5f, .label = "Layer 0 Tiling"})
            .field(&TerrainComponent::layer0_normal, "layer0_normal",
                   {.label = "Layer 0 Normal Map", .tooltip = "Tangent-space normal map tiled like the layer texture", .hint = "texture"})
            .field(&TerrainComponent::layer0_projection, "layer0_projection",
                   {.label = "Layer 0 Cliff Projection", .tooltip = "Project along the world axes so steep slopes do not stretch"})
            .field(&TerrainComponent::layer0_hex, "layer0_hex",
                   {.label = "Layer 0 Hex Tiling", .tooltip = "Hide the repeat grid with randomly turned copies (3 fetches)"})
            .field(&TerrainComponent::layer1_texture, "layer1_texture", {.label = "Layer 1 Texture", .hint = "texture"})
            .field(&TerrainComponent::layer1_tint, "layer1_tint", {.label = "Layer 1 Tint"})
            .field(&TerrainComponent::layer1_tiling, "layer1_tiling", {.min = 0.01f, .max = 4096, .speed = 0.5f, .label = "Layer 1 Tiling"})
            .field(&TerrainComponent::layer1_normal, "layer1_normal",
                   {.label = "Layer 1 Normal Map", .tooltip = "Tangent-space normal map tiled like the layer texture", .hint = "texture"})
            .field(&TerrainComponent::layer1_projection, "layer1_projection",
                   {.label = "Layer 1 Cliff Projection", .tooltip = "Project along the world axes so steep slopes do not stretch"})
            .field(&TerrainComponent::layer1_hex, "layer1_hex",
                   {.label = "Layer 1 Hex Tiling", .tooltip = "Hide the repeat grid with randomly turned copies (3 fetches)"})
            .field(&TerrainComponent::layer2_texture, "layer2_texture", {.label = "Layer 2 Texture", .hint = "texture"})
            .field(&TerrainComponent::layer2_tint, "layer2_tint", {.label = "Layer 2 Tint"})
            .field(&TerrainComponent::layer2_tiling, "layer2_tiling", {.min = 0.01f, .max = 4096, .speed = 0.5f, .label = "Layer 2 Tiling"})
            .field(&TerrainComponent::layer2_normal, "layer2_normal",
                   {.label = "Layer 2 Normal Map", .tooltip = "Tangent-space normal map tiled like the layer texture", .hint = "texture"})
            .field(&TerrainComponent::layer2_projection, "layer2_projection",
                   {.label = "Layer 2 Cliff Projection", .tooltip = "Project along the world axes so steep slopes do not stretch"})
            .field(&TerrainComponent::layer2_hex, "layer2_hex",
                   {.label = "Layer 2 Hex Tiling", .tooltip = "Hide the repeat grid with randomly turned copies (3 fetches)"})
            .field(&TerrainComponent::layer3_texture, "layer3_texture", {.label = "Layer 3 Texture", .hint = "texture"})
            .field(&TerrainComponent::layer3_tint, "layer3_tint", {.label = "Layer 3 Tint"})
            .field(&TerrainComponent::layer3_tiling, "layer3_tiling", {.min = 0.01f, .max = 4096, .speed = 0.5f, .label = "Layer 3 Tiling"})
            .field(&TerrainComponent::layer3_normal, "layer3_normal",
                   {.label = "Layer 3 Normal Map", .tooltip = "Tangent-space normal map tiled like the layer texture", .hint = "texture"})
            .field(&TerrainComponent::layer3_projection, "layer3_projection",
                   {.label = "Layer 3 Cliff Projection", .tooltip = "Project along the world axes so steep slopes do not stretch"})
            .field(&TerrainComponent::layer3_hex, "layer3_hex",
                   {.label = "Layer 3 Hex Tiling", .tooltip = "Hide the repeat grid with randomly turned copies (3 fetches)"});
        // Layers 4..15 (ADR-1286), folded four to a section.
        static constexpr const char* kSections[] = {"Layers 4-7", "Layers 8-11", "Layers 12-15"};
        for (std::uint32_t i = kLayerCount; i < kMaxLayers; ++i) {
            const std::size_t k = i - kLayerCount;
            const char* section = kSections[k / kLayerCount];
            const std::string n = "layer" + std::to_string(i), l = "Layer " + std::to_string(i);
            const auto& L = &TerrainComponent::extra_layers;
            b.array_field(L, k, &TerrainLayer::texture, n + "_texture", {.label = (l + " Texture").c_str(), .hint = "texture", .section = section})
                .array_field(L, k, &TerrainLayer::tint, n + "_tint", {.label = (l + " Tint").c_str(), .section = section})
                .array_field(L, k, &TerrainLayer::tiling, n + "_tiling",
                             {.min = 0.01f, .max = 4096, .speed = 0.5f, .label = (l + " Tiling").c_str(), .section = section})
                .array_field(L, k, &TerrainLayer::normal, n + "_normal",
                             {.label = (l + " Normal Map").c_str(), .tooltip = "Tangent-space normal map tiled like the layer texture",
                              .hint = "texture", .section = section})
                .array_field(L, k, &TerrainLayer::projection, n + "_projection",
                             {.label = (l + " Cliff Projection").c_str(),
                              .tooltip = "Project along the world axes so steep slopes do not stretch", .section = section})
                .array_field(L, k, &TerrainLayer::hex, n + "_hex",
                             {.label = (l + " Hex Tiling").c_str(), .tooltip = "Hide the repeat grid with randomly turned copies (3 fetches)",
                              .section = section});
        }
        b.field(&TerrainComponent::layer_texture_size, "layer_texture_size",
                {.min = 256, .max = 2048, .tooltip = "Side of the texture arrays the layer textures are drawn into (pixels)", .advanced = true})
            .field(&TerrainComponent::projection_sharpness, "projection_sharpness",
                   {.min = 1, .max = 64, .speed = 0.1f, .tooltip = "Blend sharpness between cliff projections"})
            .field(&TerrainComponent::normal_strength, "normal_strength",
                   {.min = 0, .max = 4, .speed = 0.01f, .tooltip = "Scales layer normal maps and the height-map bump"})
            .field(&TerrainComponent::roughness, "roughness", {.min = 0.045f, .max = 1, .speed = 0.01f})
            .field(&TerrainComponent::cast_shadows, "cast_shadows")
            .field(&TerrainComponent::visible, "visible", {.tooltip = "Off: not drawn; the collider stays"})
            .field(&TerrainComponent::collision, "collision", {.tooltip = "Static height-field collider (3D physics)"})
            .field(&TerrainComponent::friction, "friction", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&TerrainComponent::collision_layer, "collision_layer", {.min = 0, .max = 15})
            .field(&TerrainComponent::collision_mask, "collision_mask", {.hint = "physics_layers"});
        const scene::ComponentSchema* fields = &b.commit();
        scene::SerializerRegistry::instance().add<TerrainComponent>(
            "Terrain", [fields](const TerrainComponent& c) { return fields->save(&c); },
            [fields](TerrainComponent& c, const json::Value& v) -> Status { return fields->load(&c, v); });

        scene::Schema<FoliageComponent> f("Foliage", "3D");
        f.field(&FoliageComponent::layer, "layer", {.min = -1, .max = 15, .tooltip = "Splat layer that drives density (-1: everywhere)"})
            .field(&FoliageComponent::min_weight, "min_weight", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&FoliageComponent::density, "density", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "Candidate points per square metre"})
            .field(&FoliageComponent::min_scale, "min_scale", {.min = 0, .max = 100, .speed = 0.01f})
            .field(&FoliageComponent::max_scale, "max_scale", {.min = 0, .max = 100, .speed = 0.01f})
            .field(&FoliageComponent::align_to_normal, "align_to_normal", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&FoliageComponent::random_yaw, "random_yaw")
            .field(&FoliageComponent::max_slope, "max_slope", {.min = 0, .max = 90, .speed = 0.5f, .tooltip = "Degrees"})
            .field(&FoliageComponent::min_height, "min_height", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Normalized terrain height"})
            .field(&FoliageComponent::max_height, "max_height", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&FoliageComponent::offset, "offset", {.min = -100, .max = 100, .speed = 0.01f, .tooltip = "Metres along the instance up (negative sinks)"})
            .field(&FoliageComponent::draw_distance, "draw_distance", {.min = 0, .max = 1e5f, .speed = 1})
            .field(&FoliageComponent::fade_distance, "fade_distance",
                   {.min = 0, .max = 1e5f, .speed = 0.5f, .tooltip = "Metres before the draw distance over which foliage dissolves instead of popping"})
            .field(&FoliageComponent::impostor_distance, "impostor_distance",
                   {.min = 0, .max = 1e5f, .speed = 1,
                    .tooltip = "Metres beyond which instances draw as baked impostor cards (0 = off): far trees cost two triangles"})
            .field(&FoliageComponent::use_density, "use_density", {.tooltip = "Follow the density painted with the Plant and Clear brushes"})
            .field(&FoliageComponent::density_channel, "density_channel",
                   {.min = 0, .max = static_cast<float>(kFoliageChannels),
                    .tooltip = "0: share the terrain's density with every layer; 1-8: this species' own painted density"})
            .field(&FoliageComponent::seed, "seed")
            .field(&FoliageComponent::max_instances, "max_instances", {.min = 1, .max = static_cast<float>(kMaxFoliageInstances)})
            .field(&FoliageComponent::min_distance, "min_distance",
                   {.min = 0, .max = 1, .speed = 0.01f,
                    .tooltip = "Minimum gap between plants as a fraction of the grid spacing (blue noise); higher values thin the layer"})
            .field(&FoliageComponent::clumping, "clumping",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Gathers plants into natural patches with gaps between"})
            .field(&FoliageComponent::clump_size, "clump_size", {.min = 0.1f, .max = 1e4f, .speed = 0.1f, .tooltip = "Metres across one patch"})
            .field(&FoliageComponent::slope_falloff, "slope_falloff",
                   {.min = 0, .max = 90, .speed = 0.5f, .tooltip = "Degrees below Max Slope over which plants thin out (0: hard edge)"})
            .field(&FoliageComponent::height_falloff, "height_falloff",
                   {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "Normalized height inside the range over which plants thin out (0: hard edge)"})
            .field(&FoliageComponent::priority, "priority",
                   {.min = -100, .max = 100, .tooltip = "Layers with a higher priority keep lower ones out of their footprints"})
            .field(&FoliageComponent::footprint, "footprint",
                   {.min = 0, .max = 1000, .speed = 0.05f,
                    .tooltip = "Metres around each plant (times its scale) where lower-priority layers grow nothing (0: none)"});
        const scene::ComponentSchema* ffields = &f.commit();
        scene::SerializerRegistry::instance().add<FoliageComponent>(
            "Foliage", [ffields](const FoliageComponent& c) { return ffields->save(&c); },
            [ffields](FoliageComponent& c, const json::Value& v) -> Status { return ffields->load(&c, v); });
    });
}

// ---- geometry ------------------------------------------------------------------------------

namespace {

// Value of the coarse grid (stride `st`, chunk origin ox/oz) at sample (x, z), interpolated on
// the same triangles the coarse level draws (diagonal from (x0, z0) to (x0+st, z0+st)).
template <typename Get>
float coarse_value(Get&& get, std::int32_t ox, std::int32_t oz, std::int32_t st, std::int32_t x, std::int32_t z) {
    const std::int32_t x0 = ox + ((x - ox) / st) * st, z0 = oz + ((z - oz) / st) * st;
    const std::int32_t x1 = std::min(x0 + st, ox + static_cast<std::int32_t>(kChunkQuads));
    const std::int32_t z1 = std::min(z0 + st, oz + static_cast<std::int32_t>(kChunkQuads));
    if (x0 == x1 || z0 == z1) return get(x, z);
    const float tx = static_cast<float>(x - x0) / static_cast<float>(st), tz = static_cast<float>(z - z0) / static_cast<float>(st);
    const float h00 = get(x0, z0), h10 = get(x1, z0), h01 = get(x0, z1), h11 = get(x1, z1);
    return tx >= tz ? h00 + (h10 - h00) * tx + (h11 - h10) * tz : h00 + (h01 - h00) * tz + (h11 - h01) * tx;
}

void emit_grid(std::vector<std::uint32_t>& out, std::uint32_t st) {
    constexpr std::uint32_t n = kChunkQuads + 1;
    for (std::uint32_t j = 0; j < kChunkQuads; j += st)
        for (std::uint32_t i = 0; i < kChunkQuads; i += st) {
            const std::uint32_t a = j * n + i, b = j * n + i + st, c = (j + st) * n + i + st, d = (j + st) * n + i;
            out.insert(out.end(), {a, c, b, a, d, c}); // counter-clockwise seen from +Y
        }
}

// Skirt quads below the four edges at stride `st`. Edge e's skirt vertex k sits below the grid
// vertex at position k along that edge (0: z min, 1: z max, 2: x min, 3: x max).
void emit_skirts(std::vector<std::uint32_t>& out, std::uint32_t st) {
    constexpr std::uint32_t n = kChunkQuads + 1, base = n * n;
    const auto grid = [](std::uint32_t edge, std::uint32_t k) -> std::uint32_t {
        switch (edge) {
        case 0: return k;
        case 1: return kChunkQuads * n + k;
        case 2: return k * n;
        default: return k * n + kChunkQuads;
        }
    };
    for (std::uint32_t edge = 0; edge < 4; ++edge)
        for (std::uint32_t k = 0; k < kChunkQuads; k += st) {
            const std::uint32_t p0 = grid(edge, k), p1 = grid(edge, k + st);
            const std::uint32_t q0 = base + edge * n + k, q1 = base + edge * n + k + st;
            if (edge == 0 || edge == 3) out.insert(out.end(), {p0, p1, q0, p1, q1, q0}); // faces -z / +x
            else out.insert(out.end(), {p0, q0, p1, p1, q0, q1});                         // faces +z / -x
        }
}

// A coarse level of a chunk with holes (ADR-1294). Each cell of stride st that holds a hole
// sample (in its closed area) is split into four, recursively, down to single quads, so only
// the quads around a hole keep full detail and the hole pass cuts them like level 0. A cell
// with a smaller neighbour walks its boundary through every corner of the neighbouring cells:
// it becomes a fan around its centre sample instead of leaving T-junction cracks. Skirts split
// at the same corners. `holed(x, z, s)`: the s-cell at chunk sample (x, z) touches a hole.
template <typename Holed>
void emit_holed_level(std::vector<std::uint32_t>& out, std::uint32_t st, Holed&& holed) {
    constexpr std::uint32_t n = kChunkQuads + 1, base = n * n;
    struct Cell {
        std::uint32_t i, j, s;
    };
    std::vector<Cell> leaves;
    std::vector<Cell> todo;
    for (std::uint32_t j = 0; j < kChunkQuads; j += st)
        for (std::uint32_t i = 0; i < kChunkQuads; i += st) todo.push_back({i, j, st});
    while (!todo.empty()) {
        const Cell c = todo.back();
        todo.pop_back();
        if (c.s > 1 && holed(c.i, c.j, c.s)) {
            const std::uint32_t h = c.s / 2;
            todo.insert(todo.end(), {{c.i, c.j, h}, {c.i + h, c.j, h}, {c.i, c.j + h, h}, {c.i + h, c.j + h, h}});
        } else {
            leaves.push_back(c);
        }
    }
    std::vector<std::uint8_t> corner(base, 0);
    const auto v = [](std::uint32_t i, std::uint32_t j) { return j * n + i; };
    for (const Cell& c : leaves)
        for (const std::uint32_t k : {v(c.i, c.j), v(c.i + c.s, c.j), v(c.i, c.j + c.s), v(c.i + c.s, c.j + c.s)}) corner[k] = 1;
    std::vector<std::uint32_t> ring;
    for (const Cell& c : leaves) {
        const std::uint32_t i = c.i, j = c.j, sz = c.s;
        const std::uint32_t a = v(i, j), b = v(i + sz, j), cc = v(i + sz, j + sz), d = v(i, j + sz);
        ring.clear();
        // Counter-clockwise seen from +y: -x edge (a..d), +z (d..cc), +x (cc..b), -z (b..a).
        for (std::uint32_t t = 0; t < sz; ++t)
            if (corner[v(i, j + t)]) ring.push_back(v(i, j + t));
        for (std::uint32_t t = 0; t < sz; ++t)
            if (corner[v(i + t, j + sz)]) ring.push_back(v(i + t, j + sz));
        for (std::uint32_t t = 0; t < sz; ++t)
            if (corner[v(i + sz, j + sz - t)]) ring.push_back(v(i + sz, j + sz - t));
        for (std::uint32_t t = 0; t < sz; ++t)
            if (corner[v(i + sz - t, j)]) ring.push_back(v(i + sz - t, j));
        if (ring.size() == 4) {
            out.insert(out.end(), {a, cc, b, a, d, cc});
            continue;
        }
        const std::uint32_t m = v(i + sz / 2, j + sz / 2);
        for (std::size_t k = 0; k < ring.size(); ++k) out.insert(out.end(), {m, ring[k], ring[(k + 1) % ring.size()]});
    }
    // Skirts below each border segment between corners (same winding as emit_skirts).
    for (std::uint32_t edge = 0; edge < 4; ++edge) {
        const auto grid = [&](std::uint32_t k) {
            return edge == 0 ? k : edge == 1 ? kChunkQuads * n + k : edge == 2 ? k * n : k * n + kChunkQuads;
        };
        std::uint32_t k0 = 0;
        for (std::uint32_t k = 1; k <= kChunkQuads; ++k) {
            if (!corner[grid(k)]) continue;
            const std::uint32_t p0 = grid(k0), p1 = grid(k), q0 = base + edge * n + k0, q1 = base + edge * n + k;
            if (edge == 0 || edge == 3) out.insert(out.end(), {p0, p1, q0, p1, q1, q0});
            else out.insert(out.end(), {p0, q0, p1, p1, q0, q1});
            k0 = k;
        }
    }
}

} // namespace

Result<std::shared_ptr<const scene::ProceduralMesh>> build_chunk(const Heightfield& hf, math::Vec3 size, std::uint32_t cx,
                                                                 std::uint32_t cz) {
    const std::uint32_t cps = hf.chunks_per_side();
    if (cx >= cps || cz >= cps) return make_error(ErrorCode::InvalidArgument, "terrain: chunk out of range");
    constexpr std::uint32_t n = kChunkQuads + 1;
    const auto ox = static_cast<std::int32_t>(cx * kChunkQuads), oz = static_cast<std::int32_t>(cz * kChunkQuads);
    const auto last = static_cast<float>(hf.resolution - 1);

    // Error of each coarser level (metres), never decreasing so coarser levels are never picked
    // earlier than finer ones: how far the full surface is from it, or, when the splat map
    // changes inside the coarse triangles (vertex colours interpolate across them), the weight
    // deviation times half the coarse cell size, so painted detail keeps its resolution until
    // the coarse cells are a few pixels on screen.
    const float cell = std::max(size.x, size.z) / last;
    const auto height = [&](std::int32_t x, std::int32_t z) { return hf.height(x, z); };
    const auto weight = [&](std::uint32_t layer) {
        return [&hf, layer](std::int32_t x, std::int32_t z) {
            const auto r = static_cast<std::int32_t>(hf.resolution) - 1;
            const std::uint32_t packed = hf.splat[hf.splat_index_at(static_cast<std::uint32_t>(std::clamp(x, 0, r)),
                                                                    static_cast<std::uint32_t>(std::clamp(z, 0, r)))];
            return static_cast<float>((packed >> (8 * layer)) & 0xFFu) / 255.0f;
        };
    };
    std::vector<float> errors;
    float worst = 0.0f, worst_geometry = 0.0f;
    for (std::uint32_t st = 2; st <= kChunkQuads; st *= 2) {
        const auto sti = static_cast<std::int32_t>(st);
        float e = 0.0f, w = 0.0f;
        for (std::int32_t z = oz; z <= oz + static_cast<std::int32_t>(kChunkQuads); ++z)
            for (std::int32_t x = ox; x <= ox + static_cast<std::int32_t>(kChunkQuads); ++x) {
                e = std::max(e, std::abs(hf.height(x, z) - coarse_value(height, ox, oz, sti, x, z)));
                for (std::uint32_t l = 0; l < kLayerCount; ++l) {
                    const auto get = weight(l);
                    w = std::max(w, std::abs(get(x, z) - coarse_value(get, ox, oz, sti, x, z)));
                }
            }
        worst_geometry = std::max(worst_geometry, e * size.y);
        worst = std::max({worst, e * size.y, w * cell * static_cast<float>(st) * 0.5f});
        errors.push_back(worst);
    }
    const float skirt = std::max({worst_geometry * 1.25f, size.y * 0.002f, 0.05f});

    scene::ProceduralMesh mesh;
    mesh.positions.reserve(n * n + 4 * n);
    mesh.normals.reserve(n * n + 4 * n);
    mesh.uvs.reserve(n * n + 4 * n);
    mesh.colors.reserve(n * n + 4 * n);
    const auto add = [&](std::int32_t sx, std::int32_t sz, float drop) {
        const float u = static_cast<float>(sx) / last, v = static_cast<float>(sz) / last;
        mesh.positions.push_back({(u - 0.5f) * size.x, hf.height(sx, sz) * size.y - drop, (v - 0.5f) * size.z});
        mesh.normals.push_back(sample_normal(hf, size, sx, sz));
        mesh.uvs.push_back({u, v});
        // Splat bytes go straight into the vertex colour; terrain_surface_code() undoes the
        // vertex shader's sRGB decode to get the weights back. A finer splat grid (ADR-1289) gives
        // the vertex its own sample; the texture-array shader reads the full grid instead.
        mesh.colors.push_back(hf.splat[hf.splat_index_at(static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sz))]);
    };
    for (std::uint32_t j = 0; j < n; ++j)
        for (std::uint32_t i = 0; i < n; ++i) add(ox + static_cast<std::int32_t>(i), oz + static_cast<std::int32_t>(j), 0.0f);
    const auto q = static_cast<std::int32_t>(kChunkQuads);
    for (std::uint32_t edge = 0; edge < 4; ++edge)
        for (std::int32_t k = 0; k <= q; ++k) {
            switch (edge) {
            case 0: add(ox + k, oz, skirt); break;
            case 1: add(ox + k, oz + q, skirt); break;
            case 2: add(ox, oz + k, skirt); break;
            default: add(ox + q, oz + k, skirt); break;
            }
        }
    emit_grid(mesh.indices, 1);
    emit_skirts(mesh.indices, 1);
    // Holes (ADR-0411): drop every triangle (and skirt quad) touching a hole sample, the rule
    // the collider uses. Coarser levels of a holed chunk keep full detail only in the coarse
    // cells around the holes (ADR-1294).
    bool holed = false;
    if (hf.has_holes())
        for (std::int32_t z = oz; z <= oz + q && !holed; ++z)
            for (std::int32_t x = ox; x <= ox + q && !holed; ++x) holed = hf.hole(x, z);
    const auto sample_of = [&](std::uint32_t v) {
        if (v >= n * n) { // skirt vertex: below grid vertex k of edge e
            const std::uint32_t e = (v - n * n) / n, k = (v - n * n) % n;
            v = e == 0 ? k : e == 1 ? kChunkQuads * n + k : e == 2 ? k * n : k * n + kChunkQuads;
        }
        return std::pair{ox + static_cast<std::int32_t>(v % n), oz + static_cast<std::int32_t>(v / n)};
    };
    const auto cut_holes = [&](std::vector<std::uint32_t>& indices) {
        std::vector<std::uint32_t> kept;
        kept.reserve(indices.size());
        for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
            bool cut = false;
            for (std::size_t k = 0; k < 3 && !cut; ++k) {
                const auto [sx, sz] = sample_of(indices[t + k]);
                cut = hf.hole(sx, sz);
            }
            if (!cut) kept.insert(kept.end(), indices.begin() + static_cast<std::ptrdiff_t>(t), indices.begin() + static_cast<std::ptrdiff_t>(t + 3));
        }
        indices = std::move(kept);
    };
    if (holed) cut_holes(mesh.indices);
    std::uint32_t level = 0;
    for (std::uint32_t st = 2; st <= kChunkQuads; st *= 2, ++level) {
        scene::ProceduralMesh::Lod lod;
        if (holed) {
            emit_holed_level(lod.indices, st, [&](std::uint32_t i, std::uint32_t j, std::uint32_t cs) {
                const auto x0 = ox + static_cast<std::int32_t>(i), z0 = oz + static_cast<std::int32_t>(j);
                const auto e = static_cast<std::int32_t>(cs);
                for (std::int32_t z = z0; z <= z0 + e; ++z)
                    for (std::int32_t x = x0; x <= x0 + e; ++x)
                        if (hf.hole(x, z)) return true;
                return false;
            });
            cut_holes(lod.indices);
        } else {
            emit_grid(lod.indices, st);
            emit_skirts(lod.indices, st);
        }
        lod.error = errors[level];
        mesh.lods.push_back(std::move(lod));
    }
    return scene::publish_mesh(std::move(mesh));
}

namespace {
// Shared by both variants of the terrain surface (ADR-0123, ADR-1276).
constexpr std::string_view kTerrainSurfaceBody = R"glsl(
// Built-in terrain surface (engine/terrain). Each pixel blends up to four paint layers: the
// variant prefix (terrain_surface_code) supplies terrain_select (which layers and their
// weights), terrain_layer_params (tint rgb and frequency w: > 0 repeats across the whole
// terrain along the mesh uvs, < 0 minus the repeats per metre of a cliff-projected layer,
// ADR-1276, 0 = untextured), terrain_layer_bits (1 normal map, 2 hex tiling) and the albedo
// and normal fetches.
//
// Layer texture alpha is an optional height map (ADR-0123): 1 everywhere (an opaque texture)
// reproduces the plain weighted blend exactly. Lower alpha marks crevices, which
//   - lose the blend against taller neighbours (height-based blending: stones and leaves poke
//     through mud instead of cross-fading),
//   - bend the shading normal (bump from screen-space derivatives of the blended height,
//     Mikkelsen 2010, so no tangents or extra texture fetches are needed),
//   - get a little cavity occlusion and hold moisture (slightly smoother).
// The bump depth is 4 cm times the material normal scale (TerrainComponent normal_strength;
// roughness keeps its meaning as the base roughness).
//
// Layer materials (ADR-1276). Normal maps are tangent space, +x along u, +y along v.
// Cliff-projected layers use world-space triplanar mapping (flat ground keeps the top
// projection, steep slopes take the side projections instead of stretching). Hex-tiled layers use (Heitz and Neyret 2018 / Mikkelsen 2022: three
// randomly rotated and shifted copies of the texture on a triangle grid, blended with
// sharpened, luminance-weighted barycentrics, so no repeat grid shows). material.mapping.y is
// the projection blend sharpness. Normals use cotangent frames from screen derivatives
// (Schüler 2013), so terrains need no tangents and rotated terrains shade correctly.
// Texture-space plane: uv and its screen derivatives, world position derivatives for the frame.
struct TerrainPlane { vec2 uv, dx, dy; };
// Hex tiling of a plane: the three triangle-grid vertices around the pixel, each with its own
// offset and rotation (cos, sin), and the barycentric weights.
struct TerrainHex { vec2 off[3]; vec2 cs[3]; vec3 w; };
vec2 terrain_hash2(vec2 p) {
    vec3 q = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    q += dot(q, q.yzx + 33.33);
    return fract((q.xx + q.yz) * q.zy);
}
vec2 terrain_rotate(vec2 v, vec2 cs) { return vec2(cs.x * v.x - cs.y * v.y, cs.y * v.x + cs.x * v.y); }
TerrainHex terrain_hex(vec2 uv) {
    // Skew the plane onto a grid of equilateral triangles about one texture repeat across.
    vec2 g = uv * 2.0 * 1.7320508;
    vec2 sk = vec2(g.x - 0.57735027 * g.y, 1.15470054 * g.y);
    vec2 base = floor(sk);
    vec2 f = sk - base;
    float fz = 1.0 - f.x - f.y;
    float s = fz < 0.0 ? 1.0 : 0.0;
    float s2 = 2.0 * s - 1.0;
    TerrainHex h;
    h.w = vec3(-fz * s2, s - f.y * s2, s - f.x * s2);
    vec2 v[3] = vec2[3](base + vec2(s, s), base + vec2(s, 1.0 - s), base + vec2(1.0 - s, s));
    for (int k = 0; k < 3; ++k) {
        vec2 r = terrain_hash2(v[k] + 71.0);
        float a = r.x * 6.2831853;
        h.cs[k] = vec2(cos(a), sin(a));
        h.off[k] = r * 7.31 + r.yx * 3.17;
    }
    return h;
}
// The final hex weights from the barycentrics and each copy's albedo luminance: sharpened so
// most of the surface shows one copy (no blurry triple blend), brighter features win the seams.
vec3 terrain_hex_weights(vec3 w, vec3 lum) {
    vec3 x = w * w;
    x = x * x * (0.35 + lum);
    return x / max(x.x + x.y + x.z, 1e-6);
}
// Layer colour (rgb tint-multiplied, a height) and tangent-space normal (xy along the plane's
// uv axes) of one plane, optionally hex-tiled.
void terrain_plane_sample(int layer, TerrainPlane p, vec3 tint, bool hex, bool normal_map,
                          out vec4 color, out vec3 tn) {
    float bias = exp2(lighting.camera_forward.w);
    vec2 dx = p.dx * bias, dy = p.dy * bias;
    tn = vec3(0.0, 0.0, 1.0);
    if (!hex) {
        color = terrain_albedo_fetch(layer, p.uv, dx, dy);
        if (normal_map) tn = terrain_normal_fetch(layer, p.uv, dx, dy);
    } else {
        TerrainHex h = terrain_hex(p.uv);
        vec4 c[3];
        vec3 lum;
        for (int k = 0; k < 3; ++k) {
            vec2 uv = terrain_rotate(p.uv, h.cs[k]) + h.off[k];
            c[k] = terrain_albedo_fetch(layer, uv, terrain_rotate(dx, h.cs[k]), terrain_rotate(dy, h.cs[k]));
            lum[k] = dot(c[k].rgb, vec3(0.2126, 0.7152, 0.0722));
        }
        vec3 w = terrain_hex_weights(h.w, lum);
        color = w.x * c[0] + w.y * c[1] + w.z * c[2];
        if (normal_map) {
            vec3 n = vec3(0.0);
            for (int k = 0; k < 3; ++k) {
                if (w[k] < 0.004) continue;
                vec2 uv = terrain_rotate(p.uv, h.cs[k]) + h.off[k];
                vec3 s = terrain_normal_fetch(layer, uv, terrain_rotate(dx, h.cs[k]), terrain_rotate(dy, h.cs[k]));
                // The copy's texture axes are the plane's turned by the angle: turn the normal back.
                s.xy = terrain_rotate(s.xy, vec2(h.cs[k].x, -h.cs[k].y));
                n += w[k] * s;
            }
            tn = normalize(n);
        }
    }
    color.rgb *= tint;
}
// World normal from a tangent-space one on a plane with uv screen derivatives (duvx, duvy) over
// world position derivatives (dpx, dpy): the cotangent frame (Schüler 2013).
vec3 terrain_perturb(vec3 N, vec3 dpx, vec3 dpy, vec2 duvx, vec2 duvy, vec3 tn, float strength) {
    vec3 dp2perp = cross(dpy, N), dp1perp = cross(N, dpx);
    vec3 T = dp2perp * duvx.x + dp1perp * duvy.x;
    vec3 B = dp2perp * duvx.y + dp1perp * duvy.y;
    float m = max(dot(T, T), dot(B, B));
    if (m < 1e-30) return N;
    // T and B come out scaled by dot(N, cross(dpx, dpy)), whose sign flips when the screen's y
    // runs down (Vulkan, Metal): keep that sign so the frame does not mirror.
    float inv = inversesqrt(m) * (dot(dpx, dp2perp) < 0.0 ? -1.0 : 1.0);
    tn.xy *= strength;
    vec3 n = T * inv * tn.x + B * inv * tn.y + N * tn.z;
    float l = dot(n, n);
    return l > 1e-20 ? n * inversesqrt(l) : N;
}
// One layer: colour (rgb), height (a) and world shading normal.
void terrain_layer(int layer, vec4 p, vec2 mesh_uv, vec2 muv_dx, vec2 muv_dy, vec3 wp, vec3 wp_dx,
                   vec3 wp_dy, vec3 N, uint bits, out vec4 color, out vec3 normal) {
    normal = N;
    if (p.w == 0.0) {
        color = vec4(p.rgb, 1.0);
        return;
    }
    bool has_normal = (bits & 1u) != 0u;
    bool hex = (bits & 2u) != 0u;
    float strength = material.params.z;
    vec3 tn;
    if (p.w > 0.0) {
        TerrainPlane pl = TerrainPlane(mesh_uv * p.w, muv_dx * p.w, muv_dy * p.w);
        terrain_plane_sample(layer, pl, p.rgb, hex, has_normal, color, tn);
        if (has_normal) normal = terrain_perturb(N, wp_dx, wp_dy, pl.dx, pl.dy, tn, strength);
        return;
    }
    // Cliff projection: world-space triplanar. Flat ground keeps only the top plane (u along +x,
    // v along +z, like the mesh uvs); the side planes take over as the ground steepens.
    float f = -p.w;
    // Blend by the interpolated normal, except where it leans far from the triangle's own face:
    // a coarse chunk spreads a cliff-edge normal across one wide quad, and the face normal keeps
    // the projection off that flat ground.
    vec3 Nf = cross(wp_dx, wp_dy);
    float nf = dot(Nf, Nf);
    Nf = nf > 1e-24 ? Nf * inversesqrt(nf) : N;
    if (dot(Nf, N) < 0.0) Nf = -Nf;
    vec3 Nb = normalize(mix(N, Nf, 1.0 - smoothstep(0.9, 0.97, dot(Nf, N))));
    vec3 w = pow(abs(Nb), vec3(max(material.mapping.y, 1.0)));
    w /= max(w.x + w.y + w.z, 1e-5);
    // Planes below 2 % are skipped and the rest renormalised.
    w *= step(vec3(0.02), w);
    w /= max(w.x + w.y + w.z, 1e-5);
    // Side planes run u along the horizontal axis (mirrored on the back faces so the texture is
    // not reversed) and v down the slope.
    float sx = Nb.x < 0.0 ? -1.0 : 1.0, sz = Nb.z < 0.0 ? -1.0 : 1.0;
    vec3 nsum = vec3(0.0);
    color = vec4(0.0);
    vec4 c;
    if (w.y > 0.0) {
        TerrainPlane pl = TerrainPlane(wp.xz * f, wp_dx.xz * f, wp_dy.xz * f);
        terrain_plane_sample(layer, pl, p.rgb, hex, has_normal, c, tn);
        color += w.y * c;
        nsum += w.y * (has_normal ? terrain_perturb(N, wp_dx, wp_dy, pl.dx, pl.dy, tn, strength) : N);
    }
    if (w.x > 0.0) {
        TerrainPlane pl = TerrainPlane(vec2(-wp.z * sx, -wp.y) * f, vec2(-wp_dx.z * sx, -wp_dx.y) * f,
                                       vec2(-wp_dy.z * sx, -wp_dy.y) * f);
        terrain_plane_sample(layer, pl, p.rgb, false, has_normal, c, tn);
        color += w.x * c;
        nsum += w.x * (has_normal ? terrain_perturb(N, wp_dx, wp_dy, pl.dx, pl.dy, tn, strength) : N);
    }
    if (w.z > 0.0) {
        TerrainPlane pl = TerrainPlane(vec2(wp.x * sz, -wp.y) * f, vec2(wp_dx.x * sz, -wp_dx.y) * f,
                                       vec2(wp_dy.x * sz, -wp_dy.y) * f);
        terrain_plane_sample(layer, pl, p.rgb, false, has_normal, c, tn);
        color += w.z * c;
        nsum += w.z * (has_normal ? terrain_perturb(N, wp_dx, wp_dy, pl.dx, pl.dy, tn, strength) : N);
    }
    float l = dot(nsum, nsum);
    normal = l > 1e-20 ? nsum * inversesqrt(l) : N;
}
void surface(SurfaceInput i, inout Surface s) {
    ivec4 id;
    vec4 w;
    terrain_select(i, id, w);
    // gradients are taken here, in uniform control flow, and passed into the branches below
    vec2 dx = dFdx(i.mesh_uv), dy = dFdy(i.mesh_uv);
    vec3 sx = dFdx(i.world_position), sy = dFdy(i.world_position);
    vec3 N = normalize(i.vertex_normal);
    vec4 l0 = vec4(0.0), l1 = vec4(0.0), l2 = vec4(0.0), l3 = vec4(0.0);
    vec3 n0 = N, n1 = N, n2 = N, n3 = N;
    vec3 wp = i.world_position;
    if (w.x > 0.002)
        terrain_layer(id.x, terrain_layer_params(i, id.x), i.mesh_uv, dx, dy, wp, sx, sy, N, terrain_layer_bits(id.x), l0, n0);
    if (w.y > 0.002)
        terrain_layer(id.y, terrain_layer_params(i, id.y), i.mesh_uv, dx, dy, wp, sx, sy, N, terrain_layer_bits(id.y), l1, n1);
    if (w.z > 0.002)
        terrain_layer(id.z, terrain_layer_params(i, id.z), i.mesh_uv, dx, dy, wp, sx, sy, N, terrain_layer_bits(id.z), l2, n2);
    if (w.w > 0.002)
        terrain_layer(id.w, terrain_layer_params(i, id.w), i.mesh_uv, dx, dy, wp, sx, sy, N, terrain_layer_bits(id.w), l3, n3);
    vec4 h = vec4(l0.a, l1.a, l2.a, l3.a);
    // height blend: exp2(k (h - hmax)) is 1 for every layer when the heights are equal
    float hmax = max(max(w.x > 0.002 ? h.x : 0.0, w.y > 0.002 ? h.y : 0.0),
                     max(w.z > 0.002 ? h.z : 0.0, w.w > 0.002 ? h.w : 0.0));
    vec4 hw = w * exp2(12.0 * (h - hmax)) * step(vec4(0.002), w);
    hw /= max(hw.x + hw.y + hw.z + hw.w, 1e-4);
    vec3 c = hw.x * l0.rgb + hw.y * l1.rgb + hw.z * l2.rgb + hw.w * l3.rgb;
    float height = dot(hw, h);
    // Normal-mapped layers blend their shading normals (layers without one give N); the height
    // bump goes on top.
    vec3 nb = hw.x * n0 + hw.y * n1 + hw.z * n2 + hw.w * n3;
    float nl = dot(nb, nb);
    vec3 Nm = nl > 1e-20 ? nb * inversesqrt(nl) : N;
    // bump from the blended height (world metres), surface gradient form
    float amp = 0.04 * material.params.z;
    float hx = dFdx(height) * amp, hy = dFdy(height) * amp;
    vec3 r1 = cross(sy, Nm), r2 = cross(Nm, sx);
    float det = dot(sx, r1);
    vec3 grad = sign(det) * (hx * r1 + hy * r2);
    vec3 bumped = abs(det) * Nm - grad;
    float bl = dot(bumped, bumped);
    s.normal = bl > 1e-20 ? normalize(bumped) : Nm;
    s.base_color = c;
    s.alpha = 1.0;
    s.metallic = 0.0;
    float cavity = 1.0 - height; // 0 on an opaque (legacy) texture
    s.roughness = clamp(material.params.y * (1.0 - 0.25 * cavity), 0.045, 1.0);
    s.emissive = vec3(0.0);
    s.occlusion = 1.0 - 0.6 * cavity * cavity;
}
)glsl";
// OpenGL ES (no texture arrays in surface shaders there): layers 0..3 from the vertex colours,
// textures in the four built-in material slots, layer data in the material (TerrainShading).
constexpr std::string_view kTerrainLegacy = R"glsl(
vec3 terrain_encode_srgb(vec3 c) {
    return mix(c * 12.92, 1.055 * pow(max(c, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c));
}
vec4 terrain_albedo_fetch(int layer, vec2 uv, vec2 dx, vec2 dy) {
    return layer == 0   ? textureGrad(u_base_color, uv, dx, dy)
           : layer == 1 ? textureGrad(u_metal_rough, uv, dx, dy)
           : layer == 2 ? textureGrad(u_normal_map, uv, dx, dy)
                        : textureGrad(u_emissive, uv, dx, dy);
}
vec3 terrain_normal_fetch(int layer, vec2 uv, vec2 dx, vec2 dy) { return vec3(0.0, 0.0, 1.0); }
vec4 terrain_layer_params(SurfaceInput i, int layer) { return i.params[layer]; }
uint terrain_layer_bits(int layer) {
    uint bits = uint(max(material.params.x, 0.0) + 0.5);
    return ((bits >> uint(8 + layer)) & 1u) * 2u;
}
void terrain_select(SurfaceInput i, out ivec4 id, out vec4 w) {
    w = vec4(clamp(terrain_encode_srgb(i.vertex_color.rgb), 0.0, 1.0), i.vertex_color.a);
    w /= max(w.x + w.y + w.z + w.w, 1e-4);
    id = ivec4(0, 1, 2, 3);
}
)glsl";
// Terrain material v2 (ADR-1286): 16 paint layers. Slot 0 holds the splat weights (one RGBA8
// layer per group of four paint layers, a texel per height sample), slots 1 and 2 the layer
// textures and normal maps as texture arrays, slot 3 the layer table (terrain_layer_table).
// Each pixel keeps its four heaviest layers.
constexpr std::string_view kTerrainArrays = R"glsl(
uniform sampler2DArray terrain_weights;
uniform sampler2DArray terrain_albedo;
uniform sampler2DArray terrain_normals : hint_normal;
uniform sampler2D terrain_layers;
vec4 terrain_albedo_fetch(int layer, vec2 uv, vec2 dx, vec2 dy) {
    return textureGrad(terrain_albedo, vec3(uv, float(layer)), dx, dy);
}
vec3 terrain_normal_fetch(int layer, vec2 uv, vec2 dx, vec2 dy) {
    return normalize(textureGrad(terrain_normals, vec3(uv, float(layer)), dx, dy).xyz * 2.0 - 1.0);
}
vec4 terrain_layer_params(SurfaceInput i, int layer) { return texelFetch(terrain_layers, ivec2(layer, 0), 0); }
uint terrain_layer_bits(int layer) {
    vec4 f = texelFetch(terrain_layers, ivec2(layer, 1), 0);
    return (f.x > 0.5 ? 1u : 0u) | (f.z > 0.5 ? 2u : 0u);
}
void terrain_select(SurfaceInput i, out ivec4 id, out vec4 w) {
    ivec3 size = textureSize(terrain_weights, 0);
    vec2 n = vec2(max(size.xy, ivec2(1)));
    // texel centres: sample (x, z) sits at uv (x, z) / (n - 1)
    vec2 uv = (clamp(i.mesh_uv, 0.0, 1.0) * (n - 1.0) + 0.5) / n;
    float lw[16];
    float sum = 0.0;
    for (int g = 0; g < 4; ++g) {
        vec4 t = g < size.z ? textureLod(terrain_weights, vec3(uv, float(g)), 0.0) : vec4(0.0);
        lw[4 * g] = t.x;
        lw[4 * g + 1] = t.y;
        lw[4 * g + 2] = t.z;
        lw[4 * g + 3] = t.w;
        sum += t.x + t.y + t.z + t.w;
    }
    if (sum < 1e-4) lw[0] = 1.0;
    // the four heaviest layers, renormalised
    w = vec4(0.0);
    id = ivec4(0);
    for (int k = 0; k < 4; ++k) {
        int best = 0;
        float bw = -1.0;
        for (int l = 0; l < 16; ++l)
            if (lw[l] > bw) {
                bw = lw[l];
                best = l;
            }
        id[k] = best;
        w[k] = max(bw, 0.0);
        lw[best] = -1.0;
    }
    w /= max(w.x + w.y + w.z + w.w, 1e-4);
}
)glsl";
} // namespace

std::string_view terrain_surface_code() noexcept { return terrain_surface_code(true); }

std::string_view terrain_surface_code(bool texture_arrays) noexcept {
    static const std::string arrays = std::string(kTerrainArrays) + std::string(kTerrainSurfaceBody);
    static const std::string legacy = std::string(kTerrainLegacy) + std::string(kTerrainSurfaceBody);
    return texture_arrays ? std::string_view(arrays) : std::string_view(legacy);
}

// ---- runtime -------------------------------------------------------------------------------

TerrainSystem::TerrainSystem(TerrainProvider provider) : provider_(std::move(provider)) { register_components(); }

void TerrainSystem::add_data(const Uuid& id, std::shared_ptr<Heightfield> data) { added_[id] = std::move(data); }

void TerrainSystem::clear_cache() { cache_.clear(); }

std::shared_ptr<Heightfield> TerrainSystem::data(const Uuid& id) {
    if (id.is_nil()) return nullptr;
    if (const auto it = added_.find(id); it != added_.end()) return it->second;
    if (const auto it = cache_.find(id); it != cache_.end()) return it->second;
    std::shared_ptr<Heightfield> d = provider_ ? provider_(id) : nullptr;
    cache_[id] = d; // misses are cached too until clear_cache()
    return d;
}

namespace {
// Collider sample: metres, or physics' no-collision value on a hole (ADR-0411).
float collision_height(const Heightfield& hf, std::size_t i, float height) noexcept {
    return hf.has_holes() && hf.holes[i] != 0 ? physics::kHeightfieldHole : hf.heights[i] * height;
}
} // namespace

void TerrainSystem::update(Scene& scene) {
    GAMUT_PROFILE_SCOPE("terrain.update");
    stats_.terrains = 0;
    stats_.missing_data = 0;
    stats_.chunks = 0;
    auto& world = scene.world();
    std::vector<Entity> terrains;
    world.each<TerrainComponent>([&](Entity e, TerrainComponent&) { terrains.push_back(e); });
    for (const Entity e : terrains) {
        ++stats_.terrains;
        if (!world.get<TerrainRuntime>(e)) world.add<TerrainRuntime>(e);
        const TerrainComponent comp = *world.get<TerrainComponent>(e); // copy: adding components may move storage
        // Run-time edits (ADR-0406) live in a private copy that wins over the shared data; it is
        // dropped when the component points at different data.
        if (auto* own = world.get<TerrainRuntime>(e); own->local && own->resolved != comp.data) own->local.reset();
        std::shared_ptr<Heightfield> hf = world.get<TerrainRuntime>(e)->local ? world.get<TerrainRuntime>(e)->local
                                                                                : data(comp.data);
        if (hf && (hf->empty() || hf->heights.size() != static_cast<std::size_t>(hf->resolution) * hf->resolution ||
                   !valid_splat_scale(hf->resolution, hf->splat_scale) || hf->splat.size() != hf->splat_count()))
            hf = nullptr;
        const math::Vec3 size{std::max(comp.size.x, 0.01f), std::max(comp.size.y, 0.0f), std::max(comp.size.z, 0.01f)};
        auto* rt = world.get<TerrainRuntime>(e);
        if (!hf) {
            ++stats_.missing_data;
            rt->data.reset();
            rt->built_data = nullptr;
            rt->chunks.clear();
            rt->chunk_built.clear();
            rt->chunks_per_side = 0;
            if (world.get<physics::StaticHeightfieldComponent>(e)) world.remove<physics::StaticHeightfieldComponent>(e);
            continue;
        }
        const std::uint32_t cps = hf->chunks_per_side();
        if (hf->chunk_revisions.size() != static_cast<std::size_t>(cps) * cps) hf->touch_all();
        const bool full = rt->built_data != hf.get() || !(rt->built_size == size) || rt->chunks_per_side != cps;
        if (full) {
            rt->chunks.assign(static_cast<std::size_t>(cps) * cps, nullptr);
            rt->chunk_built.assign(rt->chunks.size(), ~0ull);
            rt->chunks_per_side = cps;
            rt->collision_revision = ~0ull;
        }
        rt->data = hf;
        rt->resolved = comp.data;
        rt->built_data = hf.get();
        rt->built_size = size;
        for (std::size_t c = 0; c < rt->chunks.size(); ++c) {
            if (rt->chunk_built[c] == hf->chunk_revisions[c] && rt->chunks[c]) continue;
            auto mesh = build_chunk(*hf, size, static_cast<std::uint32_t>(c % cps), static_cast<std::uint32_t>(c / cps));
            if (!mesh) {
                GAMUT_LOG_ERROR("terrain", "chunk {}: {}", c, mesh.error().message);
                continue;
            }
            rt->chunks[c] = std::move(*mesh);
            rt->chunk_built[c] = hf->chunk_revisions[c];
            ++stats_.chunk_rebuilds;
        }
        stats_.chunks += static_cast<std::uint32_t>(rt->chunks.size());

        // Collision: rebuild the height field when the data or the settings changed.
        auto* shape = world.get<physics::StaticHeightfieldComponent>(e);
        if (!comp.collision) {
            if (shape) world.remove<physics::StaticHeightfieldComponent>(e);
            world.get<TerrainRuntime>(e)->collision_revision = ~0ull;
            continue;
        }
        const bool settings_same = shape && shape->friction == comp.friction && shape->layer == comp.collision_layer &&
                                   shape->mask == comp.collision_mask;
        if (shape && settings_same && rt->collision_revision == hf->revision) continue;
        // An edit (same data, size and resolution): copy only the samples of the chunks touched
        // since the collider was last brought up to date and hand physics that rectangle.
        if (shape && settings_same && !full && rt->collision_revision != ~0ull && rt->collision_heights &&
            shape->heights == rt->collision_heights && shape->resolution == hf->resolution &&
            hf->chunk_revisions.size() == static_cast<std::size_t>(cps) * cps) {
            physics::HeightfieldRect rect;
            const std::uint32_t last = hf->resolution - 1;
            for (std::uint32_t cz = 0; cz < cps; ++cz)
                for (std::uint32_t cx = 0; cx < cps; ++cx) {
                    if (hf->chunk_revisions[static_cast<std::size_t>(cz) * cps + cx] <= rt->collision_revision) continue;
                    rect.include({cx * kChunkQuads, cz * kChunkQuads, std::min(last, (cx + 1) * kChunkQuads),
                                  std::min(last, (cz + 1) * kChunkQuads)});
                }
            if (rect.empty()) rect = {0, 0, last, last}; // revision moved without a chunk: be safe
            auto& heights = *rt->collision_heights;
            for (std::uint32_t z = rect.z0; z <= rect.z1; ++z)
                for (std::uint32_t x = rect.x0; x <= rect.x1; ++x) heights[hf->index(x, z)] = collision_height(*hf, hf->index(x, z), size.y);
            shape->dirty.include(rect);
            ++shape->height_revision;
            rt->collision_revision = hf->revision;
            ++stats_.collision_updates;
            continue;
        }
        physics::StaticHeightfieldComponent out;
        out.resolution = hf->resolution;
        auto heights = std::make_shared<std::vector<float>>(hf->heights.size());
        for (std::size_t i = 0; i < hf->heights.size(); ++i) (*heights)[i] = collision_height(*hf, i, size.y);
        rt->collision_heights = heights;
        out.heights = std::move(heights);
        out.height_range = {0.0f, size.y}; // normalized heights 0..1 scaled by size.y
        const auto last = static_cast<float>(hf->resolution - 1);
        out.offset = {-size.x * 0.5f, 0.0f, -size.z * 0.5f};
        out.spacing = {size.x / last, size.z / last};
        out.friction = comp.friction;
        out.layer = comp.collision_layer;
        out.mask = comp.collision_mask;
        out.revision = (shape ? shape->revision : 0) + 1;
        const std::uint64_t revision = hf->revision;
        if (shape) *shape = std::move(out);
        else world.add<physics::StaticHeightfieldComponent>(e, std::move(out));
        world.get<TerrainRuntime>(e)->collision_revision = revision;
        ++stats_.collision_rebuilds;
    }
    update_foliage(scene);
}

void add_terrain_systems(gameplay::Simulation& sim, TerrainSystem& system) {
    TerrainSystem* sys = &system;
    sim.add_system("terrain.pre", gameplay::Phase::PreUpdate, [sys](Scene& scene, const gameplay::FrameTime&) { sys->update(scene); });
    sim.add_system("terrain.post", gameplay::Phase::PostUpdate, [sys](Scene& scene, const gameplay::FrameTime&) { sys->update(scene); });
}

std::optional<float> height_at(Scene& scene, Entity entity, float x, float z) {
    auto& world = scene.world();
    const auto* comp = world.get<TerrainComponent>(entity);
    const auto* rt = world.get<TerrainRuntime>(entity);
    const auto* wt = world.get<scene::WorldTransform>(entity);
    if (!comp || !rt || !rt->data || !wt) return std::nullopt;
    // Rigid placement: translation and rotation of the world transform, scale ignored.
    const math::Mat4 m = rigid_matrix(wt->matrix);
    const math::Mat4 inv = math::inverse(m);
    // Cast along the terrain's local up through the world point: intersect the vertical line.
    const math::Vec3 local = inv.transform_point({x, 0.0f, z});
    const math::Vec3 up = (inv * math::Vec4(0, 1, 0, 0)).xyz();
    if (std::abs(up.y) < 1e-4f) return std::nullopt; // terrain rotated onto its side
    // Points on the vertical world line: local + up * t. Solve for the local x/z of the terrain
    // surface iteratively (exact for upright terrains, converges for tilted ones).
    float t = 0.0f;
    std::optional<float> h;
    for (int it = 0; it < 4; ++it) {
        const math::Vec3 p = local + up * t;
        h = local_height(*rt->data, rt->built_size, p.x, p.z);
        if (!h) return std::nullopt;
        t = (*h - local.y) / up.y;
    }
    const math::Vec3 p = local + up * t;
    if (local_hole(*rt->data, rt->built_size, p.x, p.z)) return std::nullopt; // no ground in a hole
    return m.transform_point({p.x, *h, p.z}).y;
}

std::optional<float> height_at(Scene& scene, float x, float z) {
    std::optional<float> out;
    scene.world().each<TerrainComponent>([&](Entity e, TerrainComponent&) {
        if (!out) out = height_at(scene, e, x, z);
    });
    return out;
}

} // namespace gamut::terrain
