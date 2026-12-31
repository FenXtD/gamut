// SPDX-License-Identifier: Apache-2.0
// HLOD proxies for streamed worlds (ADR-2452): each cell's static meshes merged per colour,
// simplified and written as a glTF model plus a proxy scene the streamer shows while the cell is
// not loaded.
#include "gamut/assets/importers.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/world_streaming.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <map>

namespace gamut::runtime {

namespace {

// The mesh made of only the vertices `indices` uses (LOD indices share the full vertex array).
render::MeshData compact(const render::MeshData& mesh, const std::vector<std::uint32_t>& indices) {
    render::MeshData out;
    std::vector<std::uint32_t> remap(mesh.vertices.size(), ~0u);
    out.indices.reserve(indices.size());
    for (const std::uint32_t i : indices) {
        if (remap[i] == ~0u) {
            remap[i] = static_cast<std::uint32_t>(out.vertices.size());
            out.vertices.push_back(mesh.vertices[i]);
        }
        out.indices.push_back(remap[i]);
    }
    return out;
}

// Simplifies `mesh` within `max_error` (relative) and, while it has more than `budget`
// triangles, with larger errors (up to the whole extent).
render::MeshData simplify(render::MeshData mesh, float max_error, std::uint32_t budget) {
    for (float err = std::clamp(max_error, 1e-4f, 1.0f);; err = std::min(err * 2.0f, 1.0f)) {
        render::MeshData m = mesh;
        render::LodSettings ls;
        ls.max_lods = render::kMaxMeshLods - 1;
        ls.ratio = 0.5f;
        ls.max_error = err;
        ls.min_triangles = 12;
        render::generate_lods(m, ls);
        const std::vector<std::uint32_t>& idx = m.lods.empty() ? m.indices : m.lods.back().indices;
        if (idx.size() / 3 <= budget || err >= 1.0f) {
            render::MeshData out = compact(m, idx);
            render::optimize_mesh(out);
            return out;
        }
    }
}

Uuid proxy_uuid(const Uuid& cell, std::uint32_t index) {
    const std::string key = cell.to_string() + "/hlod";
    Uuid u;
    u.hi = (fnv1a64(key) & ~0xF000ull) | 0x4000ull; // version 4 layout, stable per cell and index
    u.lo = (fnv1a64(std::to_string(index), fnv1a64(key, 0x84222325cbf29ce4ull)) & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;
    return u;
}

std::string parent_of(std::string_view rel) {
    const auto slash = rel.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(rel.substr(0, slash));
}

std::string stem_of(std::string_view rel) {
    std::string name(rel.substr(rel.rfind('/') == std::string_view::npos ? 0 : rel.rfind('/') + 1));
    if (const auto dot = name.rfind('.'); dot != std::string::npos) name.resize(dot);
    return name;
}

} // namespace

Result<WorldHlodReport> build_world_hlod(assets::AssetDatabase& db, std::string_view world_rel, const HlodSettings& settings) {
    const fs::Path root = db.project_root();
    auto world_path = fs::resolve_under(root, world_rel);
    if (!world_path) return std::move(world_path).error();
    auto desc = world::load_world_file(*world_path);
    if (!desc) return std::move(desc).error();
    const std::string stem = stem_of(world_rel);
    const std::string model_dir = settings.model_dir.empty() ? "hlod/" + stem : settings.model_dir;
    std::string scene_dir = settings.scene_dir;
    if (scene_dir.empty()) {
        const std::string dir = parent_of(world_rel);
        scene_dir = (dir.empty() ? std::string() : dir + "/") + stem + "_hlod";
    }
    if (!fs::sanitize_relative(model_dir) || !fs::sanitize_relative(scene_dir))
        return make_error(ErrorCode::InvalidArgument, "HLOD output folders must be relative to the project");

    WorldHlodReport report;
    for (world::CellDesc& cell : desc->cells) {
        CellHlodReport cr;
        cr.cell = cell.name;
        cell.hlod.clear();
        auto cell_path = fs::resolve_under(root, cell.scene);
        if (!cell_path) return std::move(cell_path).error();
        scene::Scene sc;
        if (auto st = sc.load_file(*cell_path); !st) return make_error(st.error().code, std::format("cell {}: {}", cell.name, st.error().message));
        sc.update_transforms();
        if (settings.prepare) {
            settings.prepare(sc);
            sc.update_transforms();
        }
        auto prepared = prepare_scene_path_trace(sc, &db);
        if (!prepared) return std::move(prepared).error();
        cr.skipped = static_cast<std::uint32_t>(prepared->warnings.size());
        cr.warnings = prepared->warnings;

        struct Group {
            render::MeshData mesh;
            math::Vec3 colour;
        };
        std::map<std::uint32_t, Group> groups; // by quantised colour: deterministic order
        for (const PreparedLightmapBake::Item& it : prepared->items) {
            const math::Aabb b = it.mesh.bounds().transformed(it.model);
            if (!b.valid() || math::length(b.max - b.min) < settings.min_size || it.transmission > 0.5f) {
                ++cr.skipped;
                continue;
            }
            // Base colour back from the baker's split: albedo is colour x (1 - metal), specular is
            // 0.04 x (1 - metal) + colour x metal.
            math::Vec3 c = it.albedo + it.specular - math::Vec3{0.04f};
            c = {std::clamp(c.x, 0.0f, 1.0f), std::clamp(c.y, 0.0f, 1.0f), std::clamp(c.z, 0.0f, 1.0f)};
            const auto q = [](float v) { return static_cast<std::uint32_t>(std::lround(v * 15.0f)); };
            const std::uint32_t key = q(c.x) << 8 | q(c.y) << 4 | q(c.z);
            Group& g = groups[key];
            if (g.mesh.vertices.empty()) g.colour = c;
            g.mesh.append(it.mesh, it.model);
            cr.triangles_in += static_cast<std::uint32_t>(it.mesh.indices.size() / 3);
            ++cr.objects;
        }
        if (groups.empty()) {
            report.cells.push_back(std::move(cr));
            continue;
        }

        assets::CookedModel model;
        assets::ModelNode node;
        node.name = "hlod";
        const std::uint32_t budget = std::max(settings.max_triangles, 12u);
        for (auto& [key, g] : groups) {
            const std::size_t tris = g.mesh.indices.size() / 3;
            const auto share = static_cast<std::uint32_t>(
                std::max<double>(12.0, static_cast<double>(budget) * static_cast<double>(tris) / std::max<double>(cr.triangles_in, 1.0)));
            assets::ModelMesh mm;
            mm.name = std::format("{}_{}", cell.name, model.meshes.size());
            mm.data = simplify(std::move(g.mesh), settings.max_error, share);
            mm.material = static_cast<std::uint32_t>(model.materials.size());
            cr.triangles_out += static_cast<std::uint32_t>(mm.data.indices.size() / 3);
            assets::ModelMaterial mat;
            mat.name = mm.name;
            mat.base_color = {g.colour.x, g.colour.y, g.colour.z, 1.0f};
            mat.metallic = 0.0f;
            mat.roughness = 0.85f;
            node.meshes.push_back(static_cast<std::uint32_t>(model.meshes.size()));
            model.materials.push_back(std::move(mat));
            model.meshes.push_back(std::move(mm));
        }
        model.nodes.push_back(std::move(node));
        cr.meshes = static_cast<std::uint32_t>(model.meshes.size());

        const std::string asset_rel = model_dir + "/" + cell.name + ".gltf"; // relative to assets/
        const fs::Path model_file = root / "assets" / asset_rel;
        std::error_code ec;
        std::filesystem::create_directories(model_file.parent_path(), ec);
        if (auto st = assets::export_gltf(model, model_file); !st) return std::move(st).error();
        (void)db.refresh();
        const assets::AssetRecord* rec = db.find_path(asset_rel);
        if (!rec) return make_error(ErrorCode::NotFound, "HLOD model was not picked up by the asset database: " + asset_rel);
        const Uuid model_id = rec->uuid;
        if (auto imported = db.import(model_id); !imported) return std::move(imported).error();

        scene::Scene proxy;
        for (std::uint32_t i = 0; i < cr.meshes; ++i) {
            const scene::Entity e = proxy.create(std::format("HLOD {} {}", cell.name, i), scene::kNullEntity, proxy_uuid(cell.id, i));
            auto& mr = proxy.world().add<scene::MeshRendererComponent>(e);
            mr.mesh_asset = model_id;
            mr.mesh_index = i;
            mr.roughness = 0.85f;
            mr.cast_shadows = settings.cast_shadows;
        }
        cr.model = "assets/" + asset_rel;
        cr.scene = scene_dir + "/" + cell.name + ".vscene";
        const fs::Path scene_file = root / cr.scene;
        std::filesystem::create_directories(scene_file.parent_path(), ec);
        if (auto st = proxy.save_file(scene_file); !st) return std::move(st).error();
        cell.hlod = cr.scene;
        ++report.proxies;
        report.cells.push_back(std::move(cr));
    }
    if (auto st = world::save_world_file(*desc, *world_path); !st) return std::move(st).error();
    return report;
}

} // namespace gamut::runtime
