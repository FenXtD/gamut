// SPDX-License-Identifier: Apache-2.0
// Project validation (`gamut check`, the editor's Problems panel). Moved from tools/cli so the
// messages, order and counts stay exactly what `gamut check` has always printed.
#include "gamut/groom/component.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/player/validate.hpp"
#include "gamut/plugin/plugin.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/retarget.hpp"
#include "gamut/animation/sprite.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/cvar.hpp"
#include "gamut/gameplay/curve.hpp"
#include "gamut/gameplay/data_table.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/gameui/style.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/project/project.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/analysis.hpp"
#include "gamut/script/api.hpp"
#include "gamut/script/script.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/world/world.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <optional>
#include <set>
#include <tuple>

namespace gamut::player {

std::string_view to_string(Severity s) noexcept { return s == Severity::Error ? "error" : "warning"; }

std::string_view to_string(Category c) noexcept {
    switch (c) {
        case Category::Project: return "project";
        case Category::Script: return "script";
        case Category::Material: return "material";
        case Category::Shader: return "shader";
        case Category::SpriteSheet: return "sprite sheet";
        case Category::Tileset: return "tile set";
        case Category::Terrain: return "terrain";
        case Category::BehaviorTree: return "behaviour tree";
        case Category::Sequence: return "sequence";
        case Category::AnimController: return "animation controller";
        case Category::Prefab: return "prefab";
        case Category::Scene: return "scene";
        case Category::Entity: return "entity";
        case Category::Localization: return "localization";
        case Category::Dialogue: return "dialogue";
        case Category::DataTable: return "data table";
        case Category::Curve: return "curve";
        case Category::Groom: return "groom";
        case Category::ProceduralGraph:
            return "procedural graph";
        }
    return "unknown";
}

std::string Diagnostic::line() const { return std::string(to_string(severity)) + ": " + message; }

std::size_t ValidationReport::errors() const noexcept {
    return static_cast<std::size_t>(std::count_if(diagnostics.begin(), diagnostics.end(),
                                                  [](const Diagnostic& d) { return d.severity == Severity::Error; }));
}

std::size_t ValidationReport::warnings() const noexcept { return diagnostics.size() - errors(); }

std::string ValidationReport::summary() const {
    return "checked " + std::to_string(scenes) + " scenes, " + std::to_string(prefabs) + " prefabs, " +
           std::to_string(materials) + " materials, " + std::to_string(shaders) + " shaders, " +
           std::to_string(sprite_sheets) + " sprite sheets, " + std::to_string(tilesets) + " tile sets, " +
           std::to_string(controllers) + " animation controllers and " + std::to_string(scripts) +
           " scripts: " + std::to_string(errors()) + " problems";
}

namespace {

std::string entity_name(const scene::Scene& s, scene::Entity e) {
    const auto* n = s.world().get<scene::Name>(e);
    return n ? n->value : std::string("<unnamed>");
}

// Prefixes `path: ` unless the message already starts with the path (loader errors usually do).
std::string with_path(const std::string& path, const std::string& message) {
    return message.starts_with(path) ? message : path + ": " + message;
}

struct Sink {
    ValidationReport& report;
    Diagnostic& add(Severity s, Category c, std::string path, std::string message, std::string fix = {}) {
        Diagnostic d;
        d.severity = s;
        d.category = c;
        d.path = std::move(path);
        d.message = std::move(message);
        d.suggested_fix = std::move(fix);
        report.diagnostics.push_back(std::move(d));
        return report.diagnostics.back();
    }
    Diagnostic& error(Category c, std::string path, std::string message, std::string fix = {}) {
        return add(Severity::Error, c, std::move(path), std::move(message), std::move(fix));
    }
};

} // namespace

Result<ValidationReport> validate_project(const project::Project& proj) {
    project::register_components();
    ValidationReport report;
    Sink sink{report};
    const fs::Path assets = proj.root() / "assets";
    const std::vector<std::string> project_scenes = proj.scenes(); // targets of scene.load
    for (const auto& msg : proj.settings().input.validate(
             [](std::string_view k) { return platform::key_from_name(k) != platform::Key::Unknown; }))
        sink.error(Category::Project, std::string(project::kProjectFileName), std::string(project::kProjectFileName) + ": " + msg,
                   "Fix the input action in Project Settings or gamut.project; key names are listed in docs/USER_GUIDE.md.");
    if (const Status api = script::check_api_requirement(proj.settings().script_api); !api)
        sink.error(Category::Project, std::string(project::kProjectFileName),
                   std::string(project::kProjectFileName) + ": " + api.error().message,
                   "Open the project with a Gamut build that provides this script API, or port the scripts and "
                   "update \"script_api\" (docs/SCRIPT_API.md).");

    // Localization keys used by scripts and UiText (ADR-0301), checked against the tables at the end.
    struct KeyUse {
        std::string path;
        std::string key;
        std::string entity_name; // UiText and TextRender only
        Uuid entity_uuid;
        bool dialogue{false}; // a screenplay `#id=` (ADR-0415): the written line shows when missing
        // UiText and TextRender (ADR-1574): the placeholders the text fills itself, checked against
        // the message; nullopt for scripts and dialogue, which pass their own values.
        std::optional<std::set<std::string>> fills;
    };
    std::vector<KeyUse> key_uses;

    std::vector<std::string> prefab_files;
    std::set<Uuid> prefab_uuids;
    std::error_code ec;
    std::optional<std::set<std::string>> deprecation_api; // flattened script API, built on first use
    for (auto it = std::filesystem::recursive_directory_iterator(assets, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        // Non-throwing checks: atomic saves create and rename hidden `.x.tmp` files while we walk.
        std::error_code fe;
        if (!it->is_regular_file(fe) || fe) continue;
        const std::string rel = it->path().lexically_relative(assets).generic_string();
        if (it->path().extension() == scene::kPrefabExtension) {
            prefab_files.push_back(rel);
            // The UUID only (resolving nested prefabs here would hide a file that has a cycle).
            if (auto text = fs::read_text(it->path().string() + ".meta", 1u << 20))
                if (auto doc = json::parse(*text); doc && (*doc)["uuid"].is_string())
                    if (Uuid u; Uuid::parse((*doc)["uuid"].as_string(), u)) prefab_uuids.insert(u);
            continue;
        }
        if (it->path().extension() != ".luau" && it->path().extension() != ".vgraph") continue;
        ++report.scripts;
        auto raw = fs::read_text(it->path());
        auto text = raw ? script::luau_source(rel, std::move(*raw)) : Result<std::string>(std::move(raw).error());
        if (!text) {
            sink.error(Category::Script, rel, rel + ": " + text.error().message, "Open the script and fix the reported error.");
        } else if (auto st = script::check_syntax(*text, rel); !st) {
            sink.error(Category::Script, rel, st.error().message, "Fix the syntax error at the reported line.");
        } else {
            for (std::string& key : script::localization_references(*text)) key_uses.push_back({rel, std::move(key), {}, {}});
            // Deprecated API uses (ADR-1192), the same warnings the Script Editor shows (ADR-1187).
            if (!script::api_deprecations().empty()) {
                if (!deprecation_api) {
                    deprecation_api.emplace();
                    if (auto live = script::describe_api())
                        if (auto syms = script::api_symbols(*live)) *deprecation_api = std::move(*syms);
                }
                for (const script::ScriptDiagnostic& d : script::analyze_script(*text, *deprecation_api).diagnostics)
                    if (d.deprecated)
                        sink.add(Severity::Warning, Category::Script, rel,
                                 rel + ":" + std::to_string(d.line) + ":" + std::to_string(d.column) + ": " + d.message,
                                 "Port the call to the replacement before the next major script API version removes it.");
            }
            for (const std::string& target : script::scene_references(*text))
                if (std::find(project_scenes.begin(), project_scenes.end(), target) == project_scenes.end())
                    sink.error(Category::Script, rel,
                               rel + ": scene.load(\"" + target + "\") names a scene that does not exist",
                               "Create the scene under scenes/ or correct the name passed to scene.load.");
        }
    }

    // Materials: each must parse and reference existing textures (resolved through the database).
    auto db = assets::AssetDatabase::open(proj.root());
    if (!db) return std::move(db).error();
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Material) continue;
        ++report.materials;
        auto m = (*db)->resolve_material(r.uuid); // also checks the parent chain
        if (!m) {
            sink.error(Category::Material, r.path, m.error().message, "Fix the material file or its parent material.").asset = r.uuid;
            continue;
        }
        const auto refs = m->all_textures();
        for (std::size_t i = 0; i < refs.size(); ++i) {
            if (refs[i]->is_nil()) continue;
            const assets::AssetRecord* t = (*db)->find(*refs[i]);
            if (!t || t->kind != assets::AssetKind::Texture)
                sink.error(Category::Material, r.path,
                           r.path + ": " + assets::kMaterialAllTextureNames[i] + " texture " + refs[i]->to_string() +
                               " does not exist",
                           "Assign an existing texture in the Material Editor or clear the slot.")
                    .asset = *refs[i];
        }
        if (!m->shader.is_nil()) {
            const assets::AssetRecord* sh = (*db)->find(m->shader);
            if (!sh || sh->kind != assets::AssetKind::Shader)
                sink.error(Category::Material, r.path,
                           r.path + ": surface shader " + m->shader.to_string() + " does not exist",
                           "Assign an existing surface shader or clear the material's shader.")
                    .asset = m->shader;
        }
    }
    // Surface shaders: each must compile; errors name the file and line.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Shader) continue;
        ++report.shaders;
        const std::string path = r.path;
        auto code = runtime::load_surface_shader_code(**db, r.uuid);
        if (!code)
            sink.error(Category::Shader, path, with_path(path, code.error().message), "Fix the shader source or graph.").asset = r.uuid;
        else if (auto c = runtime::compile_surface_shader(*code, path, false); !c)
            sink.error(Category::Shader, path, c.error().message, "Fix the compile error at the reported line.").asset = r.uuid;
    }
    // Sprite sheets and tile sets: each must parse and point at an existing texture.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::SpriteSheet) continue;
        ++report.sprite_sheets;
        if (auto sheet = (*db)->load_sprite_sheet(r.uuid); !sheet)
            sink.error(Category::SpriteSheet, r.path, sheet.error().message, "Fix the sprite sheet or point it at an existing texture.")
                .asset = r.uuid;
    }
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Tileset) continue;
        ++report.tilesets;
        if (auto ts = (*db)->load_tileset(r.uuid); !ts)
            sink.error(Category::Tileset, r.path, ts.error().message, "Fix the tile set or point it at an existing texture.").asset =
                r.uuid;
    }
    // Terrains: each heightfield must load.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Terrain) continue;
        if (auto t = (*db)->load_terrain(r.uuid); !t)
            sink.error(Category::Terrain, r.path, t.error().message, "Restore the .vterrain file from version control or recreate it.")
                .asset = r.uuid;
    }
    // Behaviour trees: each must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::BehaviorTree) continue;
        auto text = fs::read_text((*db)->source_path(r));
        auto t = text ? ai::BehaviorTree::parse(*text, r.path) : Result<std::shared_ptr<const ai::BehaviorTree>>(std::move(text).error());
        if (!t)
            sink.error(Category::BehaviorTree, r.path, r.path + ": " + t.error().message, "Fix the behaviour tree at the reported node.")
                .asset = r.uuid;
    }
    // Sequences: each must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Sequence) continue;
        auto text = fs::read_text((*db)->source_path(r));
        auto q = text ? sequencer::Sequence::parse(*text, r.path)
                      : Result<std::shared_ptr<const sequencer::Sequence>>(std::move(text).error());
        if (!q)
            sink.error(Category::Sequence, r.path, r.path + ": " + q.error().message, "Fix the sequence in the Sequencer panel or file.")
                .asset = r.uuid;
    }
    // Animation controllers: each must parse (states, clips, parameters and transitions).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::AnimController) continue;
        ++report.controllers;
        auto text = fs::read_text((*db)->source_path(r));
        auto c = text ? animation::Controller::parse(*text, r.path)
                      : Result<std::shared_ptr<const animation::Controller>>(std::move(text).error());
        if (!c)
            sink.error(Category::AnimController, r.path, r.path + ": " + c.error().message,
                       "Fix the controller's states, parameters or transitions.")
                .asset = r.uuid;
    }

    // Data tables (ADR-1153): each must parse, and asset cells must name assets that exist.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::DataTable) continue;
        auto text = fs::read_text((*db)->source_path(r));
        auto t = text ? gameplay::parse_data_table(*text, r.path) : Result<gameplay::DataTable>(std::move(text).error());
        if (!t) {
            sink.error(Category::DataTable, r.path, t.error().message, "Fix the cell or header the message names (see the Data Tables section of the user guide).").asset = r.uuid;
            continue;
        }
        for (std::size_t c = 1; c < t->columns.size(); ++c) {
            if (t->columns[c].type != gameplay::DataType::Asset) continue;
            for (std::size_t row = 0; row < t->rows.size(); ++row) {
                const std::string& path = t->rows[row].cells[c];
                if (path.empty() || (*db)->find_path(path)) continue;
                sink.error(Category::DataTable, r.path,
                           std::format("{}: row '{}' {}: asset '{}' does not exist", r.path, t->rows[row].key(), t->columns[c].name, path),
                           "Fix the path (relative to assets/) or import the asset.")
                    .asset = r.uuid;
            }
        }
    }

    // Curve assets (ADR-1158): each must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Curve) continue;
        auto text = fs::read_text((*db)->source_path(r));
        auto c = text ? gameplay::parse_curve(*text, r.path) : Result<gameplay::Curve>(std::move(text).error());
        if (!c) sink.error(Category::Curve, r.path, c.error().message, "Fix the key or channel the message names, or reopen the curve in the Curve Editor and save it.").asset = r.uuid;
    }

    // Strand grooms (ADR-1929): each must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Groom) continue;
        auto text = fs::read_text((*db)->source_path(r));
        auto g = text ? groom::parse_groom(*text) : Result<groom::Groom>(std::move(text).error());
        if (!g) sink.error(Category::Groom, r.path, r.path + ": " + g.error().message, "Write the groom again (for example with gamut mimic --groom).").asset = r.uuid;
    }

    // Procedural graphs (ADR-2686): each must parse and have no errors (what the Graph Editor lists).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::ProceduralGraph) continue;
        auto text = fs::read_text((*db)->source_path(r));
        auto g = text ? graph::parse_graph(*text) : Result<graph::ScriptGraph>(std::move(text).error());
        if (!g) {
            sink.error(Category::ProceduralGraph, r.path, r.path + ": " + g.error().message,
                       "Fix the file, or open it in the Graph Editor and save it again.")
                .asset = r.uuid;
            continue;
        }
        g->domain = graph::GraphDomain::Procedural;
        for (const graph::GraphDiagnostic& d : graph::validate_procedural_graph(*g))
            if (d.severity == graph::GraphDiagnostic::Severity::Error)
                sink.error(Category::ProceduralGraph, r.path, std::format("{}: {}", r.path, d.message),
                           "Open the graph in the Graph Editor; the node is marked there.")
                    .asset = r.uuid;
    }

    // Dialogue screenplays: each must compile; unreachable sections are warnings.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Dialogue) continue;
        auto text = fs::read_text((*db)->source_path(r));
        std::vector<gameplay::DialogueDiagnostic> notes;
        auto d = text ? gameplay::parse_dialogue(*text, &notes) : Result<gameplay::Dialogue>(std::move(text).error());
        if (!d) {
            sink.error(Category::Dialogue, r.path, r.path + ": " + d.error().message, "Fix the screenplay (see docs/DIALOGUE.md).").asset = r.uuid;
            continue;
        }
        for (const auto& n : notes)
            sink.add(Severity::Warning, Category::Dialogue, r.path, std::format("{}: line {}: {}", r.path, n.line, n.message),
                     n.message.find("#id=") != std::string::npos ? "Give each different line its own #id."
                                                                 : "Jump to the section with -> name, or remove it.")
                .asset = r.uuid;
        // `#id=key` lines must exist in the string tables (reported with the other keys below)
        for (gameplay::DialogueString& str : gameplay::dialogue_strings(*d)) key_uses.push_back({r.path, std::move(str.id), {}, {}, true});
    }

    const animation::SetProvider anim_sets = assets::animation_provider(**db);
    const animation::ControllerLoader anim_loader = animation::directory_loader(assets);
    // Loading a script runs its top level; the variables it declares stay here (ADR-1707).
    cvar::Registry script_cvars;
    script::HostOptions so;
    so.assets_root = assets;
    so.input_map = proj.settings().input;
    so.cvars = &script_cvars;
    auto host = script::ScriptHost::create(so);
    if (!host) return std::move(host).error();

    // Unknown components (warning), scripts that do not load and links to missing assets/prefabs.
    const auto check_entities = [&](const std::string& rel, scene::Scene& scene) {
        const auto entity = [&](Severity s, scene::Entity e, std::string message, std::string fix, Uuid asset = {}) {
            Diagnostic& d = sink.add(s, Category::Entity, rel, std::move(message), std::move(fix));
            d.entity_name = entity_name(scene, e);
            d.entity_uuid = scene.uuid(e);
            d.asset = asset;
        };
        const auto who = [&](scene::Entity e) { return rel + ": entity '" + entity_name(scene, e) + "'"; };
        scene.world().each<scene::UnknownComponents>([&](scene::Entity e, scene::UnknownComponents& u) {
            for (const auto& [name, value] : u.components) {
                entity(Severity::Warning, e, who(e) + " has unknown component '" + name + "'",
                       "Enable the module or plugin that defines it, or remove the component; it is kept as saved.");
                (void)value;
            }
        });
        scene.world().each<script::ScriptComponent>([&](scene::Entity e, script::ScriptComponent& c) {
            if (c.script.empty()) return;
            if (auto d = (*host)->describe(c.script); !d)
                entity(Severity::Error, e, who(e) + ": " + d.error().message, "Fix the script or assign an existing one.");
        });
        scene.world().each<scene::MeshRendererComponent>([&](scene::Entity e, scene::MeshRendererComponent& c) {
            if (c.material_asset.is_nil()) return;
            const assets::AssetRecord* m = (*db)->find(c.material_asset);
            if (!m || m->kind != assets::AssetKind::Material)
                entity(Severity::Error, e, who(e) + " uses missing material " + c.material_asset.to_string(),
                       "Assign an existing material in the Inspector.", c.material_asset);
        });
        scene.world().each<scene::LightComponent>([&](scene::Entity e, scene::LightComponent& c) {
            if (c.cookie.is_nil()) return;
            const assets::AssetRecord* t = (*db)->find(c.cookie);
            if (!t || t->kind != assets::AssetKind::Texture)
                entity(Severity::Error, e, who(e) + " uses missing light cookie texture " + c.cookie.to_string(),
                       "Assign an existing texture as the light's Cookie in the Inspector, or clear it.", c.cookie);
            if (c.type == scene::LightComponent::Type::Area)
                entity(Severity::Warning, e, who(e) + " has a cookie but is an area light; area lights draw no cookies",
                       "Make the light a Spot, Point or Directional light, or clear its Cookie.", c.cookie);
        });
        // Convex/mesh colliders need geometry: a model mesh that exists, or a mesh on the entity.
        scene.world().each<physics::ColliderComponent>([&](scene::Entity e, physics::ColliderComponent& c) {
            if (c.shape != physics::ColliderComponent::Shape::Convex && c.shape != physics::ColliderComponent::Shape::Mesh) return;
            if (scene.world().has<physics::CharacterControllerComponent>(e)) return;
            const char* kind = c.shape == physics::ColliderComponent::Shape::Mesh ? "mesh" : "convex";
            const auto* rb = scene.world().get<physics::RigidBodyComponent>(e);
            if (c.shape == physics::ColliderComponent::Shape::Mesh && rb && rb->type == physics::BodyType::Dynamic)
                entity(Severity::Warning, e, who(e) + " is a dynamic body with a mesh collider; it simulates the convex decomposition",
                       "Use shape 'convex' (with 'decompose' for concave shapes) for dynamic bodies, or make the body static or kinematic.");
            Uuid model = c.mesh_asset;
            std::uint32_t index = c.mesh_index;
            if (model.is_nil()) {
                const auto* mr = scene.world().get<scene::MeshRendererComponent>(e);
                if (scene.world().has<scene::ProceduralMeshComponent>(e)) return; // runtime-only, built by scripts
                if (!mr || (mr->mesh_asset.is_nil() && mr->primitive.empty())) {
                    entity(Severity::Error, e, who(e) + " has a " + kind + " collider without geometry",
                           "Set the collider's mesh_asset, or add a MeshRenderer with a model or primitive.");
                    return;
                }
                if (mr->mesh_asset.is_nil()) {
                    if (!assets::primitive_collision_mesh(mr->primitive))
                        entity(Severity::Error, e, who(e) + ": " + kind + " collider uses unknown primitive '" + mr->primitive + "'",
                               "Use cube, sphere, plane or cylinder, or set the collider's mesh_asset.");
                    return;
                }
                model = mr->mesh_asset;
                index = mr->mesh_index;
            }
            const assets::AssetRecord* m = (*db)->find(model);
            if (!m || m->kind != assets::AssetKind::Model) {
                entity(Severity::Error, e, who(e) + ": " + kind + " collider uses missing model " + model.to_string(),
                       "Assign an existing model to the collider's mesh_asset.", model);
                return;
            }
            if (auto cooked = (*db)->load_model_skeleton(model); cooked && index >= cooked->meshes.size())
                entity(Severity::Error, e,
                       who(e) + ": " + kind + " collider uses mesh " + std::to_string(index) + " of a model with " +
                           std::to_string(cooked->meshes.size()) + " meshes",
                       "Lower mesh_index to an existing mesh.", model);
        });
        // A joint is only created between bodies: its own entity and the connected one (when set)
        // need a collider, and one of them must be dynamic. Otherwise the joint silently does
        // nothing at run time (a door hinged to an empty marker never swings).
        const auto joint_bodies = [&](scene::Entity e, const Uuid& connected, bool two_d) {
            const auto has_body = [&](scene::Entity x) {
                return two_d ? scene.world().has<physics::Collider2DComponent>(x)
                             : scene.world().has<physics::ColliderComponent>(x) &&
                                   !scene.world().has<physics::CharacterControllerComponent>(x);
            };
            const auto dynamic = [&](scene::Entity x) {
                if (two_d) {
                    const auto* rb = scene.world().get<physics::RigidBody2DComponent>(x);
                    return rb && rb->type == physics::BodyType::Dynamic;
                }
                const auto* rb = scene.world().get<physics::RigidBodyComponent>(x);
                return rb && rb->type == physics::BodyType::Dynamic;
            };
            const char* jname = two_d ? "Joint2D" : "Joint";
            const char* cname = two_d ? "Collider2D" : "Collider";
            if (!has_body(e)) {
                entity(Severity::Error, e, who(e) + " has a " + jname + " but no " + cname + ", so the joint is never created",
                       std::string("Add a ") + cname + " and a dynamic RigidBody" + (two_d ? "2D" : "") + " to the jointed entity.");
                return;
            }
            scene::Entity other;
            if (!connected.is_nil()) {
                other = scene.find(connected);
                if (other.is_null()) {
                    entity(Severity::Error, e, who(e) + ": " + jname + ".connected names an entity that does not exist",
                           "Pick an entity in this scene, or clear connected to attach to the world.");
                    return;
                }
                if (!has_body(other)) {
                    entity(Severity::Error, e, who(e) + ": " + jname + " is connected to '" + entity_name(scene, other) + "', which has no " +
                                                   cname + ", so the joint is never created",
                           std::string("Clear connected to attach to the world, or give the connected entity a ") + cname + ".");
                    return;
                }
            }
            if (!dynamic(e) && (other.is_null() || !dynamic(other)))
                entity(Severity::Warning, e, who(e) + ": neither body of its " + jname + " is dynamic, so the joint is never created",
                       "Make one of the two bodies dynamic.");
        };
        scene.world().each<physics::JointComponent>(
            [&](scene::Entity e, physics::JointComponent& j) { joint_bodies(e, j.connected, false); });
        // What a keyed text fills (ADR-1574): its params, and the numbers its mode puts in.
        const auto fills = [](gameui::TextCount mode, std::string_view params) {
            std::set<std::string> out;
            for (auto& [name, value] : gameui::parse_text_params(params)) out.insert(name);
            if (mode == gameui::TextCount::Cardinal || mode == gameui::TextCount::Ordinal) out.insert("count");
            if (mode == gameui::TextCount::Range) out.insert({"start", "end"});
            return out;
        };
        scene.world().each<gameui::UiTextComponent>([&](scene::Entity e, gameui::UiTextComponent& t) {
            if (!t.key.empty())
                key_uses.push_back({rel, t.key, entity_name(scene, e), scene.uuid(e), false, fills(t.plural, t.params)});
        });
        // UI style sheets (ADR-2513) must load; what their parser skips is a warning.
        scene.world().each<gameui::UiCanvasComponent>([&](scene::Entity e, gameui::UiCanvasComponent& c) {
            if (c.style_sheet.empty()) return;
            auto clean = fs::sanitize_relative(c.style_sheet);
            if (!clean) {
                entity(Severity::Error, e, who(e) + ": style sheet '" + c.style_sheet + "': " + clean.error().message,
                       "Name a .vstyle file under assets/ in UiCanvas.style_sheet.");
                return;
            }
            auto text = fs::read_text(assets / *clean, 1u << 20);
            if (!text) {
                entity(Severity::Error, e, who(e) + ": style sheet " + *clean + ": " + text.error().message,
                       "Create the .vstyle file or clear UiCanvas.style_sheet.");
                return;
            }
            for (const gameui::StyleDiagnostic& d : gameui::parse_style_sheet(*text).diagnostics)
                entity(Severity::Warning, e, std::format("{}: {}:{}: {}", who(e), *clean, d.line, d.message),
                       "Fix the rule at that line; it is skipped until then.");
        });
        scene.world().each<gameplay::TextRenderComponent>([&](scene::Entity e, gameplay::TextRenderComponent& t) {
            if (!t.key.empty())
                key_uses.push_back({rel, t.key, entity_name(scene, e), scene.uuid(e), false,
                                    fills(static_cast<gameui::TextCount>(t.plural), t.params)});
        });
        scene.world().each<physics::Joint2DComponent>(
            [&](scene::Entity e, physics::Joint2DComponent& j) { joint_bodies(e, j.connected, true); });
        // Polygon and chain Collider2D outlines must be buildable.
        scene.world().each<physics::Collider2DComponent>([&](scene::Entity e, physics::Collider2DComponent& c) {
            using S = physics::Collider2DComponent::Shape;
            if ((c.shape != S::Polygon && c.shape != S::Chain) || scene.world().has<physics::CharacterController2DComponent>(e)) return;
            const auto* rb = scene.world().get<physics::RigidBody2DComponent>(e);
            const bool filled = c.shape == S::Polygon || c.is_trigger || (rb && rb->type == physics::BodyType::Dynamic);
            if (filled) {
                if (auto pieces = physics::decompose_polygon(c.points); !pieces)
                    entity(Severity::Error, e, who(e) + ": Collider2D " + pieces.error().message,
                           "Fix the outline: at least 3 points in order around the shape, edges must not cross.");
                else if (c.shape == S::Chain)
                    entity(Severity::Warning, e, who(e) + ": chain Collider2D on a " + (c.is_trigger ? "trigger" : "dynamic body") +
                                                     " is filled as a polygon",
                           "Use shape 'polygon', or make the body static or kinematic.");
                return;
            }
            if (c.points.size() < (c.loop ? 3u : 2u) || physics::self_intersects(c.points, c.loop))
                entity(Severity::Error, e,
                       who(e) + ": Collider2D chain needs at least " + (c.loop ? "3" : "2") + " points whose segments do not cross",
                       "Add points or reorder them.");
        });
        // Animator controllers must load; clips they name should exist in the Animator's model.
        scene.world().each<animation::AnimatorComponent>([&](scene::Entity e, animation::AnimatorComponent& c) {
            std::shared_ptr<const animation::AnimationSet> retargeted;
            if (!c.clip_source.is_nil() && c.clip_source != c.model) {
                const assets::AssetRecord* m = (*db)->find(c.clip_source);
                if (!m || m->kind != assets::AssetKind::Model) {
                    entity(Severity::Error, e, who(e) + " retargets clips from missing model " + c.clip_source.to_string(),
                           "Assign an existing model to the Animator's clip_source, or clear it.", c.clip_source);
                } else if (const auto src = anim_sets(c.clip_source), tgt = c.model.is_nil() ? nullptr : anim_sets(c.model);
                           src && tgt) {
                    retargeted = animation::retarget_set(*src, *tgt, {.bone_map = animation::parse_bone_map(c.bone_map)});
                    if (!retargeted)
                        entity(Severity::Warning, e,
                               who(e) + ": no bone of clip_source " + c.clip_source.to_string() + " matches the model's bones",
                               "Use a clip source whose skeleton has the same bone names.", c.clip_source);
                }
            }
            if (c.controller.empty()) return;
            auto text = anim_loader(c.controller);
            auto ctrl = text ? animation::Controller::parse(*text, c.controller)
                             : Result<std::shared_ptr<const animation::Controller>>(std::move(text).error());
            if (!ctrl) {
                entity(Severity::Error, e, who(e) + ": controller " + c.controller + ": " + ctrl.error().message,
                       "Fix the controller or assign an existing one in the Animator.");
                return;
            }
            const auto set = retargeted ? retargeted : c.model.is_nil() ? nullptr : anim_sets(c.model);
            if (!set) return;
            for (const std::string& clip : (*ctrl)->clip_names())
                if (set->find_clip(clip) < 0)
                    entity(Severity::Warning, e,
                           who(e) + ": controller " + c.controller + " uses clip '" + clip + "' that its model lacks",
                           "Rename the clip in the controller or import a model that has it.", c.model);
            const auto& states = (*ctrl)->states;
            const std::string& root = (*ctrl)->root_node;
            if (!root.empty() && std::any_of(states.begin(), states.end(), [](const auto& st) { return st.root_motion; }) &&
                std::none_of(set->nodes.begin(), set->nodes.end(), [&](const auto& n) { return n.name == root; }))
                entity(Severity::Warning, e,
                       who(e) + ": controller " + c.controller + " takes root motion from node '" + root +
                           "' that its model lacks",
                       "Set the controller's root_node to a node of the model, or turn root motion off.", c.model);
        });
        scene.world().each<animation::SpriteAnimatorComponent>([&](scene::Entity e, animation::SpriteAnimatorComponent& c) {
            if (c.sheet.is_nil()) return;
            const assets::AssetRecord* s = (*db)->find(c.sheet);
            if (!s || s->kind != assets::AssetKind::SpriteSheet)
                entity(Severity::Error, e, who(e) + " uses missing sprite sheet " + c.sheet.to_string(),
                       "Assign an existing sprite sheet in the Inspector.", c.sheet);
        });
        scene.world().each<tilemap::TilemapComponent>([&](scene::Entity e, tilemap::TilemapComponent& c) {
            if (c.tileset.is_nil()) return;
            const assets::AssetRecord* t = (*db)->find(c.tileset);
            if (!t || t->kind != assets::AssetKind::Tileset)
                entity(Severity::Error, e, who(e) + " uses missing tile set " + c.tileset.to_string(),
                       "Assign an existing tile set in the Inspector.", c.tileset);
        });
        scene.world().each<terrain::TerrainComponent>([&](scene::Entity e, terrain::TerrainComponent& c) {
            const assets::AssetRecord* t = c.data.is_nil() ? nullptr : (*db)->find(c.data);
            if (!t || t->kind != assets::AssetKind::Terrain)
                entity(Severity::Error, e, who(e) + " uses missing terrain data " + c.data.to_string(),
                       "Assign existing .vterrain data or recreate the terrain.", c.data);
        });
        scene.world().each<ai::BehaviorTreeComponent>([&](scene::Entity e, ai::BehaviorTreeComponent& c) {
            const assets::AssetRecord* t = (*db)->find_path(c.tree);
            if (!t || t->kind != assets::AssetKind::BehaviorTree)
                entity(Severity::Error, e, who(e) + " uses missing behaviour tree '" + c.tree + "'",
                       "Assign an existing .vbt behaviour tree in the Inspector.");
        });
        scene.world().each<sequencer::SequencePlayerComponent>([&](scene::Entity e, sequencer::SequencePlayerComponent& c) {
            if (c.sequence.empty()) return; // assigned at runtime (Luau play_sequence)
            const assets::AssetRecord* t = (*db)->find_path(c.sequence);
            if (!t || t->kind != assets::AssetKind::Sequence)
                entity(Severity::Error, e, who(e) + " uses missing sequence '" + c.sequence + "'",
                       "Assign an existing .vseq sequence or clear the field.");
        });
        scene.world().each<scene::PrefabInstance>([&](scene::Entity e, scene::PrefabInstance& pi) {
            if (!prefab_uuids.contains(pi.prefab))
                entity(Severity::Warning, e,
                       who(e) + " is an instance of a prefab that no longer exists (" + pi.prefab.to_string() +
                           "); it keeps its saved content",
                       "Unpack the instance or restore the prefab file.", pi.prefab);
        });
    };
    const scene::PrefabLoader prefab_loader = script::meta_prefab_loader(assets);
    for (const auto& rel : prefab_files) {
        ++report.prefabs;
        auto src = script::read_prefab(assets, rel, prefab_loader);
        if (!src) {
            // A reference cycle between prefabs (ADR-0270) is reported with its own advice.
            const bool cycle = src.error().message.find("prefab reference cycle") != std::string::npos;
            sink.error(Category::Prefab, rel, src.error().message,
                       cycle ? "Unpack or delete the nested instance that refers back to this prefab." : "Fix or restore the prefab file.");
            continue;
        }
        if (src->prefab.has_links()) {
            // Nested prefabs and variant bases that no longer exist: the saved content is used.
            scene::PrefabResolveReport links;
            if (auto raw = scene::load_prefab_file(assets / rel))
                (void)scene::resolve_prefab(*raw, prefab_loader, src->asset, &links);
            for (const Uuid& missing : links.missing)
                sink.error(Category::Prefab, rel,
                           std::format("{}: uses prefab {} that no longer exists (as a nested instance or variant base); "
                                       "its saved content is used",
                                       rel, missing.to_string()),
                           "Restore the missing prefab file, or unpack the nested instance.")
                    .asset = src->asset;
        }
        scene::Scene scene;
        if (auto e = scene::instantiate(scene, src->prefab, src->asset); !e) {
            sink.error(Category::Prefab, rel, rel + ": " + e.error().message, "Fix or restore the prefab file.").asset = src->asset;
            continue;
        }
        check_entities(rel, scene);
    }
    std::vector<std::string> scenes = proj.scenes();
    std::set<std::string> checked_worlds;
    for (std::size_t scene_index = 0; scene_index < scenes.size(); ++scene_index) {
        const std::string rel = scenes[scene_index]; // copy: streamed worlds append their cells
        ++report.scenes;
        auto path = proj.resolve(rel);
        scene::Scene scene;
        if (!path) {
            sink.error(Category::Scene, rel, rel + ": " + path.error().message, "Move the scene under the project's scenes/ folder.");
            continue;
        }
        if (auto st = scene.load_file(*path); !st) {
            sink.error(Category::Scene, rel, rel + ": " + st.error().message, "Fix or restore the scene file from version control.");
            continue;
        }
        check_entities(rel, scene);
        // Streamed worlds (ADR-0090): the descriptor must parse and every cell is checked as a scene.
        scene.world().each<world::WorldStreamingComponent>([&](const world::WorldStreamingComponent& c) {
            if (c.world.empty() || !checked_worlds.insert(c.world).second) return;
            auto wpath = proj.resolve(c.world);
            if (!wpath) {
                sink.error(Category::Scene, rel, std::format("{}: world '{}': {}", rel, c.world, wpath.error().message),
                           "Point the WorldStreaming component at a .vworld file inside the project.");
                return;
            }
            auto desc = world::load_world_file(*wpath);
            if (!desc) {
                sink.error(Category::Scene, c.world, c.world + ": " + desc.error().message,
                           "Re-run `gamut world` or fix the world descriptor.");
                return;
            }
            for (const world::CellDesc& cell : desc->cells)
                for (const std::string* sc : {&cell.scene, &cell.hlod}) // HLOD proxies ship too (ADR-2452)
                    if (!sc->empty() && std::find(scenes.begin(), scenes.end(), *sc) == scenes.end()) scenes.push_back(*sc);
        });
    }
    // Localization (ADR-0301): string tables must parse, every key a scene or script uses must be in
    // the default locale's table (else the fallback text or the key itself shows), and every other
    // locale should translate everything the default locale has. Projects without tables are skipped.
    {
        const auto loc = gameui::Localization::load(assets, proj.settings().default_locale);
        for (const std::string& msg : loc->errors())
            sink.error(Category::Localization, "localization", msg, "Fix the string table; the format is in docs/USER_GUIDE.md (Localization).");
        const std::vector<std::string> locales = loc->locales();
        const std::string base = loc->table(loc->fallback_locale()) ? loc->fallback_locale() : (locales.empty() ? std::string() : locales.front());
        if (const gameui::StringTable* def = base.empty() ? nullptr : loc->table(base)) {
            const std::string def_file = "localization/" + base + ".vstrings";
            std::set<std::pair<std::string, std::string>> reported;
            // A keyed text whose message names a placeholder the text never fills shows it as typed
            // (ADR-1574). Every form of the message counts (plain, plural, range and select forms).
            const std::vector<std::string> def_keys = def->keys();
            std::set<std::tuple<std::string, Uuid, std::string>> unfilled_reported;
            for (const KeyUse& u : key_uses) {
                if (!u.fills || !def->has_message(u.key)) continue;
                std::set<std::string> named;
                const std::string prefix = u.key + ".";
                for (const std::string& k : def_keys)
                    if (k == u.key || k.starts_with(prefix))
                        if (const std::string* text = def->find(k))
                            for (std::string& n : gameui::text_placeholders(*text)) named.insert(std::move(n));
                std::string list;
                for (const std::string& n : named)
                    if (!u.fills->contains(n)) list += (list.empty() ? "{" : ", {") + n + "}";
                if (list.empty() || !unfilled_reported.insert({u.path, u.entity_uuid, u.key}).second) continue;
                Diagnostic& d = sink.add(Severity::Warning, Category::Entity, u.path,
                                         std::format("{}: entity '{}' shows localization key '{}', whose text uses {} that the entity does not "
                                                     "fill, so players see it as typed",
                                                     u.path, u.entity_name, u.key, list),
                                         "Set the text's params (name=value; other=value), or the plural mode for {count} and the range "
                                         "mode for {start} and {end}; a script can fill them with entity:set_text_params.");
                d.entity_name = u.entity_name;
                d.entity_uuid = u.entity_uuid;
            }
            for (const KeyUse& u : key_uses) {
                if (def->has_message(u.key) || !reported.insert({u.path, u.key}).second) continue;
                std::string message =
                    u.dialogue ? std::format("{}: dialogue #id '{}' is not in {}, so the line is shown as written", u.path, u.key, def_file)
                    : u.entity_name.empty()
                        ? std::format("{}: localization key '{}' is not in {}, so the key itself is shown", u.path, u.key, def_file)
                        : std::format("{}: entity '{}' uses localization key '{}', which is not in {}, so its fallback text is shown",
                                      u.path, u.entity_name, u.key, def_file);
                Diagnostic& d = sink.add(Severity::Warning, u.entity_name.empty() ? Category::Localization : Category::Entity, u.path,
                                         std::move(message), std::format("Add \"{}\" to {} or correct the key.", u.key, def_file));
                d.entity_name = u.entity_name;
                d.entity_uuid = u.entity_uuid;
            }
            const std::vector<std::string> wanted = def->message_keys();
            for (const std::string& locale : locales) {
                if (locale == base) continue;
                const gameui::StringTable* t = loc->table(locale);
                // Placeholders (ADR-1174): a translation without the source's {name} loses that
                // value, and one the source does not have is shown to players as typed.
                if (const auto bad = gameui::placeholder_mismatches(*def, *t); !bad.empty()) {
                    auto names = [](const std::vector<std::string>& v) {
                        std::string s;
                        for (const std::string& n : v) s += (s.empty() ? "{" : ", {") + n + "}";
                        return s;
                    };
                    std::string list;
                    for (std::size_t i = 0; i < bad.size() && i < 5; ++i) {
                        list += (i ? "; " : "") + bad[i].key;
                        if (!bad[i].missing.empty()) list += " lacks " + names(bad[i].missing);
                        if (!bad[i].extra.empty()) list += std::string(bad[i].missing.empty() ? "" : " and") + " adds " + names(bad[i].extra);
                    }
                    if (bad.size() > 5) list += std::format("; and {} more", bad.size() - 5);
                    const std::string file = "localization/" + locale + ".vstrings";
                    sink.add(Severity::Warning, Category::Localization, file,
                             std::format("{}: {} {} different placeholders from {} ({})", file, bad.size(),
                                         bad.size() == 1 ? "translation has" : "translations have", def_file, list),
                             "Use the same {name} placeholders as the source text; an unknown one is shown to players as typed, "
                             "and write {{ and }} for literal braces.");
                }
                std::vector<std::string> missing;
                for (const std::string& k : wanted)
                    if (!t->has_message(k)) missing.push_back(k);
                if (missing.empty()) continue;
                std::string list;
                for (std::size_t i = 0; i < missing.size() && i < 5; ++i) list += (i ? ", " : "") + missing[i];
                if (missing.size() > 5) list += std::format(" and {} more", missing.size() - 5);
                const std::string file = "localization/" + locale + ".vstrings";
                sink.add(Severity::Warning, Category::Localization, file,
                         std::format("{}: {} of {} keys in {} are not translated ({}); {} text is shown for them", file,
                                     missing.size(), wanted.size(), def_file, list, base),
                         std::format("Translate the missing keys in {}.", file));
            }
            // Unused keys (ADR-1169): in the default table but not mentioned by any scene, prefab,
            // script, graph, dialogue or other text asset, as a quoted string, a quoted prefix such as
            // "item." or a screenplay #id. A key built entirely at run time cannot be seen.
            std::vector<std::string> texts;
            static constexpr std::string_view kSkip[] = {".vstrings", ".po", ".pot", ".xlf", ".xliff", ".csv", ".meta"};
            static constexpr std::string_view kBinary[] = {".png", ".jpg", ".jpeg", ".ktx2", ".wav", ".ogg", ".mp3", ".flac", ".glb",
                                                           ".fbx", ".obj", ".bin", ".ttf", ".otf", ".vpak", ".hdr", ".exr", ".webp"};
            std::error_code wec;
            for (auto it = std::filesystem::recursive_directory_iterator(assets, std::filesystem::directory_options::skip_permission_denied, wec);
                 !wec && it != std::filesystem::recursive_directory_iterator(); it.increment(wec)) {
                if (!it->is_regular_file(wec)) continue;
                std::string ext = it->path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (std::find(std::begin(kSkip), std::end(kSkip), ext) != std::end(kSkip) ||
                    std::find(std::begin(kBinary), std::end(kBinary), ext) != std::end(kBinary))
                    continue;
                if (auto text = fs::read_text(it->path(), 8u * 1024u * 1024u)) texts.push_back(std::move(*text));
            }
            const std::vector<std::string_view> views(texts.begin(), texts.end());
            std::vector<std::string> named;
            for (const KeyUse& u : key_uses) named.push_back(u.key);
            const std::vector<std::string> unused = gameui::unused_message_keys(wanted, views, named);
            if (!unused.empty()) {
                std::string list;
                for (std::size_t i = 0; i < unused.size() && i < 5; ++i) list += (i ? ", " : "") + unused[i];
                if (unused.size() > 5) list += std::format(" and {} more", unused.size() - 5);
                sink.add(Severity::Warning, Category::Localization, def_file,
                         std::format("{}: {} of {} keys are not used by any scene, script or dialogue ({})", def_file,
                                     unused.size(), wanted.size(), list),
                         "Remove the keys you no longer need. Keys a script builds at run time are not seen: write the "
                         "prefix as its own string (\"item.\" .. id) so the check finds them.");
            }
        }
    }
    // Native plugins (ADR-0078): manifests, dependencies, API versions and built libraries.
    {
        const fs::Path plugins_dir = proj.root() / "plugins";
        auto rel_of = [&](const fs::Path& p) { return std::filesystem::relative(p, proj.root(), ec).generic_string(); };
        std::vector<plugin::DiscoveryIssue> issues;
        const auto manifests = plugin::discover(plugins_dir, &issues);
        for (const auto& i : issues)
            sink.error(Category::Project, rel_of(i.path), rel_of(i.path) + ": " + i.message,
                       "Fix the plugin manifest; the format is described in docs/PLUGINS.md.");
        const auto resolved = plugin::resolve(manifests);
        for (const auto& m : manifests) {
            const std::string rel = rel_of(m.manifest_path);
            if (auto it = resolved.rejected.find(m.name); it != resolved.rejected.end()) {
                sink.error(Category::Project, rel, std::format("{}: plugin '{}' cannot load: {}", rel, m.name, it->second),
                           "Add or update the dependency, or raise the plugin's \"api\" to the engine's plugin API.");
                continue;
            }
            if (!m.enabled) continue;
            const auto lib = m.libraries.find(std::string(plugin::platform_key()));
            if (lib == m.libraries.end())
                sink.add(Severity::Warning, Category::Project, rel,
                         std::format("{}: plugin '{}' has no library for {}", rel, m.name, plugin::platform_key()),
                         "Build the plugin for this platform and list it under \"libraries\".");
            else if (!std::filesystem::is_regular_file(m.dir / lib->second, ec))
                sink.add(Severity::Warning, Category::Project, rel,
                         std::format("{}: plugin '{}' library {} is not built", rel, m.name, lib->second),
                         "Build the plugin library (see docs/PLUGINS.md).");
        }
    }
    return report;
}

Result<ValidationReport> validate_project(const fs::Path& project_path) {
    project::register_components();
    auto proj = project::Project::open(project_path);
    if (!proj) return std::move(proj).error();
    return validate_project(*proj);
}

} // namespace gamut::player
