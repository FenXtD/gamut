// SPDX-License-Identifier: Apache-2.0
#include "gamut/player/procedural_graphs.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/terrain/terrain.hpp"

#include <string>
#include <utility>

namespace gamut::player {

procgen::ProceduralGraphSettings game_procedural_graph_settings(const fs::Path& assets_dir, assets::AssetDatabase* db) {
    procgen::ProceduralGraphSettings s;
    s.loader = procgen::procedural_graph_directory_loader(assets_dir);
    s.surface_revision = [](scene::Scene& target) { return terrain::surface_revision(target); };
    // ProceduralGraph components place their points on the scene's terrain (ADR-2501).
    s.surface = [](scene::Scene& target) -> graph::SurfaceSampler {
        if (target.world().count<terrain::TerrainComponent>() == 0) return {}; // no terrain: points keep their height
        return [&target](float x, float z, graph::SurfaceHit& hit) {
            const auto sample = terrain::sample_at(target, x, z);
            if (!sample) return false;
            hit.height = sample->height;
            hit.normal = sample->normal;
            hit.layers = sample->layer_weights; // Set Attribute layer source (ADR-2705)
            hit.has_layers = true;
            return true;
        };
    };
    if (!db) return s;
    s.resolve = [db](std::string_view asset_path) {
        const assets::AssetRecord* rec = db->find_path(asset_path);
        return rec ? rec->uuid : Uuid{};
    };
    s.prefabs = [db](const Uuid& asset) -> Result<scene::Prefab> {
        const assets::AssetRecord* rec = db->find(asset);
        if (!rec || rec->kind != assets::AssetKind::Prefab)
            return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
        return scene::load_prefab_file(db->source_path(*rec));
    };
    // Mesh Surface nodes scatter over any static MeshRenderer's CPU geometry (ADR-2519).
    s.mesh_data = game_procedural_mesh_data(db);
    return s;
}

bool load_procedural_mesh(scene::Scene& scene, scene::Entity entity, assets::AssetDatabase* db,
                          graph::ProceduralMesh& local) {
    if (!db) return false;
    auto mesh = runtime::static_mesh_data(scene, entity, db);
    if (!mesh) return false;
    local.positions.clear();
    local.positions.reserve(mesh->vertices.size());
    for (const render::Vertex3D& v : mesh->vertices)
        local.positions.push_back(v.position);
    local.indices = std::move(mesh->indices);
    return true;
}

procgen::MeshDataSource game_procedural_mesh_data(assets::AssetDatabase* db) {
    if (!db) return {};
    return [db](scene::Scene& target, scene::Entity e, graph::ProceduralMesh& local) {
        return load_procedural_mesh(target, e, db, local);
    };
}

} // namespace gamut::player
