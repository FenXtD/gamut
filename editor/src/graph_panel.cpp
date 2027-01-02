// SPDX-License-Identifier: Apache-2.0
// Visual script graphs in the editor (ADR-0059): creating .vgraph assets and the Graph Editor
// window, a node canvas (pan, drag nodes, drag pins to link, right-click palette) with a side panel
// for variables, the selected node's literals and the graph's diagnostics.
//
// Graph files are project assets, not scene data: their edits have their own undo history (JSON
// snapshots of the graph) and are written to disk by Save, which hot-reloads every ScriptHost that
// runs the graph. The edit API is public so tests drive it without a window.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/graph/material_graph.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/graph/particle_graph.hpp"
#include "gamut/graph/sound_graph.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/terrain/terrain.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <unordered_map>
#include <cfloat>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <set>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;
using graph::GraphDiagnostic;
using graph::NodeKind;
using graph::PinType;

namespace {

constexpr float kNodeWidth = 190.0f;
constexpr float kTitleHeight = 22.0f;
constexpr float kRowHeight = 20.0f;
constexpr float kPinRadius = 5.0f;
constexpr std::size_t kMaxGraphUndo = 200;

ImU32 pin_color(PinType t) {
    switch (t) {
    case PinType::Exec: return IM_COL32(235, 235, 235, 255);
    case PinType::Number: return IM_COL32(120, 200, 120, 255);
    case PinType::Bool: return IM_COL32(220, 80, 80, 255);
    case PinType::String: return IM_COL32(230, 120, 220, 255);
    case PinType::Vector: return IM_COL32(240, 200, 70, 255);
    case PinType::Entity: return IM_COL32(80, 170, 240, 255);
    case PinType::Vec2: return IM_COL32(110, 215, 215, 255);
    case PinType::Vec4: return IM_COL32(225, 140, 245, 255);
    case PinType::Points: return IM_COL32(120, 230, 150, 255);
    case PinType::Any: break;
    }
    return IM_COL32(160, 160, 160, 255);
}

ImU32 category_color(std::string_view category) {
    if (category == "Events") return IM_COL32(150, 40, 40, 255);
    if (category == "Flow") return IM_COL32(90, 90, 100, 255);
    if (category == "Variables") return IM_COL32(40, 110, 70, 255);
    if (category == "Math" || category == "Vector") return IM_COL32(50, 100, 60, 255);
    if (category == "Logic") return IM_COL32(110, 40, 40, 255);
    if (category == "Input") return IM_COL32(120, 80, 30, 255);
    if (category == "Physics") return IM_COL32(40, 80, 130, 255);
    if (category == "Output") return IM_COL32(150, 40, 40, 255);
    if (category == "Constant" || category == "UV") return IM_COL32(110, 80, 30, 255);
    if (category == "Texture" || category == "Effects") return IM_COL32(100, 50, 120, 255);
    return IM_COL32(45, 75, 125, 255);
}

// The default literal of a variable or pin of type `t`.
json::Value type_default(PinType t) {
    switch (t) {
    case PinType::Number: return json::Value(0.0);
    case PinType::Bool: return json::Value(false);
    case PinType::String: return json::Value(std::string());
    case PinType::Vector: return json::Value(json::Array{json::Value(0.0), json::Value(0.0), json::Value(0.0)});
    case PinType::Vec2: return json::Value(json::Array{json::Value(0.0), json::Value(0.0)});
    case PinType::Vec4: return json::Value(json::Array{json::Value(1.0), json::Value(1.0), json::Value(1.0), json::Value(1.0)});
    default: break;
    }
    return {};
}

std::string short_literal(const json::Value& v) {
    if (v.is_number()) return std::format("{:g}", v.as_number());
    if (v.is_bool()) return v.as_bool() ? "true" : "false";
    if (v.is_string() && v.as_string().starts_with("=")) return v.as_string().substr(1); // material graph default expression
    if (v.is_string()) {
        std::string s = v.as_string();
        if (s.size() > 14) s = s.substr(0, 12) + "..";
        return "\"" + s + "\"";
    }
    if (v.is_array() && v.size() == 2) return std::format("({:g}, {:g})", v[0].as_number(), v[1].as_number());
    if (v.is_array() && v.size() == 3)
        return std::format("({:g}, {:g}, {:g})", v[0].as_number(), v[1].as_number(), v[2].as_number());
    if (v.is_array() && v.size() == 4)
        return std::format("({:g}, {:g}, {:g}, {:g})", v[0].as_number(), v[1].as_number(), v[2].as_number(), v[3].as_number());
    return {};
}

bool pin_linked_in(const graph::ScriptGraph& g, std::uint32_t node, std::string_view pin) {
    return std::ranges::any_of(g.links, [&](const graph::GraphLink& l) { return l.to_node == node && l.to_pin == pin; });
}

std::string node_title(const graph::GraphNode& n) {
    const graph::NodeDesc* d = graph::find_node_desc(n.type);
    std::string title = d ? d->title : n.type;
    if (d && (d->kind == NodeKind::GetVariable || d->kind == NodeKind::SetVariable)) {
        const std::string var = n.config["variable"].as_string_or("");
        title = (d->kind == NodeKind::GetVariable ? "Get " : "Set ") + (var.empty() ? std::string("?") : var);
    }
    if (d && (d->kind == NodeKind::FunctionEntry || d->kind == NodeKind::FunctionReturn || d->kind == NodeKind::FunctionCall)) {
        const std::string fn = n.config["function"].as_string_or("");
        const char* prefix = d->kind == NodeKind::FunctionEntry ? "" : d->kind == NodeKind::FunctionReturn ? "Return " : "Call ";
        title = prefix + (fn.empty() ? std::string("?") : fn);
    }
    if (n.type == "math.expression") {
        // The formula is the title, like Unreal's Math Expression node; long ones are shortened.
        std::string f(graph::math_expression_text(n));
        if (f.size() > 32) f = f.substr(0, 30) + "...";
        return f.empty() ? title : f;
    }
    if (d && d->kind == NodeKind::CustomEvent) {
        const std::string ev = n.config["event"].as_string_or("");
        if (!d->method.empty()) return title; // a ready-made event node keeps its own title
        title = "On " + (ev.empty() ? std::string("?") : ev);
    }
    return title;
}

bool edit_floats(const char* label, int n, json::Value& v, bool color) {
    float f[4] = {0, 0, 0, 1};
    if (v.is_array())
        for (std::size_t i = 0; i < static_cast<std::size_t>(n) && i < v.size(); ++i) f[i] = v[i].as_float(0.0f);
    constexpr ImGuiColorEditFlags kHdr = ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR;
    bool changed = false;
    if (color && n == 3) changed = ImGui::ColorEdit3(label, f, kHdr);
    else if (color && n == 4) changed = ImGui::ColorEdit4(label, f, kHdr);
    else if (n == 2) changed = ImGui::DragFloat2(label, f, 0.05f);
    else if (n == 3) changed = ImGui::DragFloat3(label, f, 0.05f);
    else changed = ImGui::DragFloat4(label, f, 0.05f);
    if (!changed) return false;
    json::Array a;
    for (int i = 0; i < n; ++i) a.emplace_back(static_cast<double>(f[i]));
    v = json::Value(std::move(a));
    return true;
}

// Literal editor for an unlinked input or a variable default. Returns true when `v` changed.
bool edit_literal(const char* label, PinType type, json::Value& v) {
    if (type != PinType::String && type != PinType::Any && v.is_string() && v.as_string().starts_with("=")) {
        // A material graph input whose default is an expression (e.g. the mesh UVs).
        ImGui::TextDisabled("%s: %s", label, v.as_string().c_str() + 1);
        ImGui::SameLine();
        if (ImGui::SmallButton("Set")) {
            v = type_default(type);
            if (type == PinType::Number) v = json::Value(0.5);
            return true;
        }
        ImGui::SetItemTooltip("Replace with a constant value");
        return false;
    }
    const bool color = std::string_view(label).find("color") != std::string_view::npos ||
                       std::string_view(label).find("emissive") != std::string_view::npos;
    switch (type) {
    case PinType::Vec2: return edit_floats(label, 2, v, false);
    case PinType::Vec4: return edit_floats(label, 4, v, color);
    case PinType::Number: {
        float f = v.as_float(0.0f);
        if (ImGui::DragFloat(label, &f, 0.05f)) {
            v = json::Value(static_cast<double>(f));
            return true;
        }
        return false;
    }
    case PinType::Bool: {
        bool b = v.as_bool(false);
        if (ImGui::Checkbox(label, &b)) {
            v = json::Value(b);
            return true;
        }
        return false;
    }
    case PinType::Vector: {
        if (color) return edit_floats(label, 3, v, true);
        float f[3] = {0, 0, 0};
        if (v.is_array())
            for (std::size_t i = 0; i < 3 && i < v.size(); ++i) f[i] = v[i].as_float(0.0f);
        if (ImGui::DragFloat3(label, f, 0.05f)) {
            v = json::Value(json::Array{json::Value(static_cast<double>(f[0])), json::Value(static_cast<double>(f[1])),
                                        json::Value(static_cast<double>(f[2]))});
            return true;
        }
        return false;
    }
    case PinType::String: {
        std::string s = v.as_string_or("");
        if (ImGui::InputText(label, &s)) {
            v = json::Value(s);
            return true;
        }
        return false;
    }
    case PinType::Points: return false; // procedural point sets are only ever linked (ADR-2501)
    case PinType::Any: {
        // Numbers stay numbers, anything else is text.
        std::string s = v.is_number() ? std::format("{:g}", v.as_number()) : v.as_string_or(short_literal(v));
        if (ImGui::InputText(label, &s)) {
            char* end = nullptr;
            const double num = std::strtod(s.c_str(), &end);
            v = (!s.empty() && end && *end == '\0') ? json::Value(num) : json::Value(s);
            return true;
        }
        return false;
    }
    case PinType::Entity:
    case PinType::Exec: break;
    }
    ImGui::TextDisabled("%s: link a value", label);
    return false;
}

constexpr PinType kVariableTypes[] = {PinType::Number, PinType::Bool, PinType::String, PinType::Vector, PinType::Entity,
                                      PinType::Any};

// On Start -> Log, the graph a new visual script begins with.
graph::ScriptGraph starter_graph() {
    graph::ScriptGraph g;
    const auto start = g.add_node("event.start", 0, 0);
    const auto log = g.add_node("debug.log", 260, 0);
    g.node(log)->inputs.set("message", json::Value("Hello from a visual script"));
    (void)g.connect(start, "out", log, "in");
    return g;
}

} // namespace

// ---- assets ---------------------------------------------------------------------------------------

Result<Uuid> Editor::create_graph(std::string_view relative_path) {
    return create_graph_file(relative_path, graph::GraphDomain::Script);
}

Result<Uuid> Editor::create_material_graph(std::string_view relative_path) {
    return create_graph_file(relative_path, graph::GraphDomain::Material);
}

Result<Uuid> Editor::create_procedural_graph(std::string_view relative_path) {
    return create_graph_file(relative_path, graph::GraphDomain::Procedural);
}

Result<Uuid> Editor::create_particle_graph(std::string_view relative_path) {
    return create_graph_file(relative_path, graph::GraphDomain::Particle);
}

Result<Uuid> Editor::create_sound_graph(std::string_view relative_path) {
    return create_graph_file(relative_path, graph::GraphDomain::Sound);
}

Status Editor::preview_sound_graph() {
    if (graph_.domain != graph::GraphDomain::Sound || graph_path_.empty())
        return make_error(ErrorCode::InvalidArgument, "no sound graph is open");
    if (graph_dirty_) GAMUT_TRY_STATUS(save_graph());
    audio::AudioEngine* a = audio();
    if (!a) return make_error(ErrorCode::Unsupported, "audio is not available");
    (void)a->reload_clip(graph_path_); // synthesise the saved graph again
    return a->play_one_shot(graph_path_, {.bus = audio::Bus::Ui});
}

Result<Uuid> Editor::create_graph_file(std::string_view relative_path, graph::GraphDomain domain) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const bool material = domain == graph::GraphDomain::Material;
    const bool procedural = domain == graph::GraphDomain::Procedural;
    const bool particle = domain == graph::GraphDomain::Particle;
    const bool sound = domain == graph::GraphDomain::Sound;
    const std::string ext = material     ? std::string(graph::kMaterialGraphExtension)
                            : procedural ? std::string(graph::kProceduralGraphExtension)
                            : particle   ? std::string(graph::kParticleGraphExtension)
                            : sound      ? std::string(graph::kSoundGraphExtension)
                                         : std::string(".vgraph");
    const std::string stem = material     ? "shaders/MaterialGraph"
                             : procedural ? "world/ProceduralGraph"
                             : particle   ? "fx/ParticleGraph"
                             : sound      ? "audio/SoundGraph"
                                          : "scripts/Graph";
    std::string rel(relative_path);
    if (rel.empty()) {
        rel = stem + ext;
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("{}_{}{}", stem, i, ext);
    } else if (!rel.ends_with(ext)) {
        rel += ext;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    const graph::ScriptGraph starter = material     ? graph::starter_material_graph()
                                       : procedural ? graph::starter_procedural_graph()
                                       : particle   ? graph::starter_particle_graph()
                                       : sound      ? graph::starter_sound_graph()
                                                    : starter_graph();
    GAMUT_TRY_STATUS(fs::write_text_atomic(db_->assets_dir() / *clean, graph::serialize_graph(starter)));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "graph was written but not registered: " + *clean);
    notify((material     ? "Created material graph "
            : procedural ? "Created procedural graph "
            : particle   ? "Created particle graph "
            : sound      ? "Created sound graph "
                         : "Created visual script ") +
           *clean);
    return rec->uuid;
}

Status Editor::open_graph_editor(const Uuid& asset) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = db_->find(asset);
    if (!rec || !(rec->path.ends_with(".vgraph") || rec->path.ends_with(graph::kMaterialGraphExtension) ||
                  rec->path.ends_with(graph::kProceduralGraphExtension) || rec->path.ends_with(graph::kParticleGraphExtension) ||
                  rec->path.ends_with(graph::kSoundGraphExtension)))
        return make_error(ErrorCode::NotFound, "graph asset " + asset.to_string() + " not found");
    auto text = fs::read_text(db_->source_path(*rec));
    if (!text) return std::move(text).error();
    auto g = graph::parse_graph(*text);
    if (!g) return make_error(g.error().code, rec->path + ": " + g.error().message);
    // The extension decides what the graph compiles to.
    g->domain = rec->path.ends_with(graph::kMaterialGraphExtension)     ? graph::GraphDomain::Material
                : rec->path.ends_with(graph::kProceduralGraphExtension) ? graph::GraphDomain::Procedural
                : rec->path.ends_with(graph::kParticleGraphExtension)   ? graph::GraphDomain::Particle
                : rec->path.ends_with(graph::kSoundGraphExtension)      ? graph::GraphDomain::Sound
                                                                        : graph::GraphDomain::Script;
    graph_ = std::move(*g);
    graph_asset_ = asset;
    graph_show_code_ = false;
    graph_path_ = rec->path;
    graph_disk_hash_ = fnv1a64(std::string_view(*text));
    graph_undo_.clear();
    graph_redo_.clear();
    graph_edit_key_.clear();
    graph_dirty_ = false;
    graph_set_primary(0);
    graph_zoom_ = 1.0f;
    graph_frame_pending_ = 4; // fit the graph over the first frames, while docking settles the canvas size
    graph_link_drag_.reset();
    graph_palette_link_.reset();
    graph_node_drag_ = false;
    graph_diags_ = graph::validate_graph(graph_);
    graph_heat_.clear();
    graph_hits_seen_.clear();
    graph_error_.reset();
    graph_live_ = false;
    // Frame the graph: its top-left node near the canvas corner.
    if (!graph_.nodes.empty()) {
        float min_x = graph_.nodes.front().x, min_y = graph_.nodes.front().y;
        for (const auto& n : graph_.nodes) {
            min_x = std::min(min_x, n.x);
            min_y = std::min(min_y, n.y);
        }
        graph_scroll_ = {40.0f - min_x, 40.0f - min_y};
    }
    show_graph_editor_ = true;
    return {};
}

Status Editor::save_graph() {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = graph_asset_.is_nil() ? nullptr : db_->find(graph_asset_);
    if (!rec) return make_error(ErrorCode::NotFound, "no graph open");
    const std::string path = rec->path; // records move when the hot reloader refreshes the database
    const std::string text = graph::serialize_graph(graph_);
    GAMUT_TRY_STATUS(fs::write_text_atomic(db_->source_path(*rec), text));
    graph_disk_hash_ = fnv1a64(std::string_view(text));
    graph_dirty_ = false;
    std::size_t errors = 0;
    for (const auto& d : graph_diags_) errors += d.severity == GraphDiagnostic::Severity::Error;
    if (graph_.domain == graph::GraphDomain::Material) {
        // The asset hot reloader recompiles the shader for the viewport; report GLSL errors now.
        if (!errors) {
            const auto compiled = graph::compile_material_graph(graph_, path);
            if (auto c = runtime::compile_surface_shader(compiled.source, path, false); !c) {
                notify("Saved " + path + ", but the shader does not compile: " + c.error().message, true);
                return {};
            }
        }
        (void)check_asset_changes();
    } else if (graph_.domain == graph::GraphDomain::Procedural) {
        // ProceduralGraph components using it rebuild their points with the saved graph (ADR-2501).
        if (procedural_graphs_) procedural_graphs_->reload();
    } else if (graph_.domain == graph::GraphDomain::Particle) {
        // Emitters using it pick up the saved graph on their next update (ADR-2511).
        if (play_particles_) play_particles_->reload_graphs();
        if (effect_preview_system_) effect_preview_system_->reload_graphs();
    } else if (graph_.domain == graph::GraphDomain::Sound) {
        // Sources playing it restart with the newly synthesised sound (ADR-2512).
        if (audio_) (void)audio_->reload_clip(path);
    } else {
        // The inspector's property discovery and a running play session pick up the new module.
        if (edit_scripts_) (void)edit_scripts_->reload_changed();
        if (play_scripts_) {
            (void)play_scripts_->reload_changed();
            sync_graph_breakpoints(path, graph_); // node lines move when the graph changes
        }
    }
    if (errors) notify(std::format("Saved {} ({} error{})", path, errors, errors == 1 ? "" : "s"), true);
    else notify("Saved " + path);
    return {};
}

Result<std::uint32_t> Editor::generate_procedural_graph(std::uint32_t seed) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (graph_asset_.is_nil() || graph_.domain != graph::GraphDomain::Procedural)
        return make_error(ErrorCode::InvalidArgument, "the Graph Editor has no procedural graph open");
    scene::Scene& s = active_scene();
    graph::ProceduralContext ctx;
    ctx.seed = seed;
    const procgen::ProceduralGraphSettings settings = procedural_graph_settings();
    ctx.surface = settings.surface(s);                    // the terrain; none: points keep their height
    ctx.splines = procgen::scene_spline_lookup(s);        // Spline nodes name Spline entities (ADR-2505)
    ctx.meshes = procgen::scene_mesh_lookup(s, settings.mesh_data); // Mesh Surface nodes (ADR-2519, ADR-2682)
    ctx.volumes = procgen::scene_volume_lookup(s);        // Volume nodes name Procedural Volume entities (ADR-2681)
    const graph::ProceduralResult result = graph::evaluate_procedural_graph(graph_, ctx);
    if (!result.ok()) return make_error(ErrorCode::InvalidArgument, result.error_text());
    clear_procedural_preview();
    const scene::Entity root = s.create("Procedural: " + graph_path_);
    s.world().add<scene::TransientComponent>(root);
    procedural_preview_ = s.uuid(root);
    procgen::PcgSpawnOptions options;
    options.resolve = [this](std::string_view path) {
        const assets::AssetRecord* rec = db_->find_path(path);
        return rec ? rec->uuid : Uuid{};
    };
    options.prefabs = prefab_loader();
    const procgen::PcgSpawnStats stats = procgen::spawn_procedural_points(s, root, result, options);
    if (stats.unresolved)
        notify(std::format("{} point{} had an asset that was not found or did not load", stats.unresolved,
                           stats.unresolved == 1 ? "" : "s"),
               true);
    return stats.spawned;
}

void Editor::clear_procedural_preview() {
    if (procedural_preview_.is_nil()) return;
    scene::Scene& s = active_scene();
    if (const scene::Entity e = s.find(procedural_preview_); !e.is_null()) s.destroy(e);
    procedural_preview_ = {};
}

void Editor::sync_graph_from_disk() {
    if (graph_asset_.is_nil() || graph_dirty_ || !db_) return;
    const assets::AssetRecord* rec = db_->find(graph_asset_);
    if (!rec) return;
    auto text = fs::read_text(db_->source_path(*rec));
    if (!text || fnv1a64(std::string_view(*text)) == graph_disk_hash_) return;
    auto g = graph::parse_graph(*text);
    if (!g) return; // keep the last good graph while the file is being written or is broken
    g->domain = graph_.domain;
    graph_begin_edit();
    graph_ = std::move(*g);
    graph_disk_hash_ = fnv1a64(std::string_view(*text));
    graph_diags_ = graph::validate_graph(graph_);
    graph_dirty_ = false;
}

bool Editor::assign_graph_to(Entity e) {
    if (e.is_null() || graph_path_.empty()) return false;
    auto before = capture(active_scene(), {active_scene().uuid(e)});
    auto& w = active_scene().world();
    if (!w.has<script::ScriptComponent>(e)) w.add<script::ScriptComponent>(e);
    w.get<script::ScriptComponent>(e)->script = graph_path_;
    record_edit("Assign visual script", std::move(before));
    return true;
}

// ---- debugging ----------------------------------------------------------------------------------

void Editor::update_graph_debug(float dt) {
    for (auto& [id, heat] : graph_heat_) heat = std::max(0.0f, heat - dt * 1.5f);
    if (!play_scripts_ || graph_path_.empty()) {
        graph_live_ = false;
        return;
    }
    if (!graph_live_) { // a new play session: counts start over
        graph_live_ = true;
        graph_hits_seen_.clear();
        graph_heat_.clear();
    }
    auto hits = play_scripts_->graph_node_hits(graph_path_);
    for (const auto& [id, runs] : hits) {
        const auto it = graph_hits_seen_.find(id);
        if (it == graph_hits_seen_.end() || it->second != runs) graph_heat_[id] = 1.0f;
    }
    graph_hits_seen_ = std::move(hits);
    graph_error_ = play_scripts_->last_graph_error(graph_path_);
}

float Editor::graph_node_heat(std::uint32_t node) const {
    const auto it = graph_heat_.find(node);
    return it == graph_heat_.end() ? 0.0f : it->second;
}

std::uint64_t Editor::graph_node_runs(std::uint32_t node) const {
    const auto it = graph_hits_seen_.find(node);
    return it == graph_hits_seen_.end() ? 0 : it->second;
}

// ---- edits ----------------------------------------------------------------------------------------

void Editor::graph_begin_edit(std::string_view coalesce_key) {
    if (!coalesce_key.empty() && coalesce_key == graph_edit_key_) return;
    graph_edit_key_ = std::string(coalesce_key);
    graph_undo_.push_back(graph::serialize_graph(graph_));
    if (graph_undo_.size() > kMaxGraphUndo) graph_undo_.erase(graph_undo_.begin());
    graph_redo_.clear();
}

void Editor::graph_end_edit() {
    graph_dirty_ = true;
    graph_diags_ = graph::validate_graph(graph_);
}

std::uint32_t Editor::graph_add_node(std::string_view type, float x, float y) {
    if (graph_asset_.is_nil() || !graph::find_node_desc(type, graph_.domain)) return 0;
    graph_begin_edit();
    const std::uint32_t id = graph_.add_node(std::string(type), x, y);
    graph_end_edit();
    graph_set_primary(id);
    return id;
}

bool Editor::graph_remove_node(std::uint32_t id) {
    if (!graph_.node(id)) return false;
    graph_begin_edit();
    graph_.remove_node(id);
    graph_end_edit();
    graph_prune_selection();
    return true;
}

bool Editor::graph_move_node(std::uint32_t id, float x, float y) {
    if (!graph_.node(id)) return false;
    graph_begin_edit();
    graph_.node(id)->x = x;
    graph_.node(id)->y = y;
    graph_end_edit();
    return true;
}

bool Editor::graph_connect(std::uint32_t from, std::string_view from_pin, std::uint32_t to, std::string_view to_pin) {
    if (from == to) return false;
    graph::ScriptGraph trial = graph_;
    if (!trial.connect(from, from_pin, to, to_pin)) return false;
    graph_begin_edit();
    graph_ = std::move(trial);
    graph_end_edit();
    return true;
}

bool Editor::graph_disconnect(std::uint32_t node, std::string_view input_pin) {
    if (!pin_linked_in(graph_, node, input_pin)) return false;
    graph_begin_edit();
    graph_.disconnect_input(node, input_pin);
    graph_end_edit();
    return true;
}

bool Editor::graph_set_literal(std::uint32_t node, std::string_view input_pin, json::Value value) {
    graph::GraphNode* n = graph_.node(node);
    if (!n) return false;
    const auto pins = graph_.input_pins(*n);
    const auto it = std::ranges::find_if(pins, [&](const graph::PinDesc& p) { return p.name == input_pin; });
    if (it == pins.end() || it->type == PinType::Exec) return false;
    graph_begin_edit(std::format("literal:{}:{}", node, input_pin));
    graph_.node(node)->inputs.set(input_pin, std::move(value));
    graph_end_edit();
    return true;
}

bool Editor::graph_set_config(std::uint32_t node, std::string_view key, json::Value value) {
    if (!graph_.node(node)) return false;
    graph_begin_edit(std::format("config:{}:{}", node, key));
    graph_.node(node)->config.set(key, std::move(value));
    graph_prune_dangling_links(node); // fewer Sequence outputs or Switch cases drop their links
    graph_end_edit();
    return true;
}

bool Editor::graph_add_variable(graph::GraphVariable variable) {
    if (graph_asset_.is_nil() || variable.name.empty() || graph_.variable(variable.name)) return false;
    if (graph_.domain != graph::GraphDomain::Script) return false; // material graphs use Parameter nodes
    if (variable.default_value.is_null()) variable.default_value = type_default(variable.type);
    graph_begin_edit();
    graph_.variables.push_back(std::move(variable));
    graph_end_edit();
    return true;
}

bool Editor::graph_update_variable(std::string_view name, graph::GraphVariable variable) {
    const auto it = std::ranges::find_if(graph_.variables, [&](const graph::GraphVariable& v) { return v.name == name; });
    if (it == graph_.variables.end() || variable.name.empty()) return false;
    if (variable.name != name && graph_.variable(variable.name)) return false;
    const auto index = static_cast<std::size_t>(it - graph_.variables.begin());
    graph_begin_edit(std::format("variable:{}", index));
    const std::string old_name(name);
    if (variable.name != old_name)
        for (auto& n : graph_.nodes)
            if (n.config["variable"].as_string_or("") == old_name) n.config.set("variable", json::Value(variable.name));
    graph_.variables[index] = std::move(variable);
    graph_end_edit();
    return true;
}

bool Editor::graph_remove_variable(std::string_view name) {
    const auto it = std::ranges::find_if(graph_.variables, [&](const graph::GraphVariable& v) { return v.name == name; });
    if (it == graph_.variables.end()) return false;
    graph_begin_edit();
    graph_.variables.erase(it);
    graph_end_edit();
    return true;
}

bool Editor::graph_undo() {
    if (graph_undo_.empty()) return false;
    auto prev = graph::parse_graph(graph_undo_.back());
    if (!prev) return false;
    graph_redo_.push_back(graph::serialize_graph(graph_));
    graph_undo_.pop_back();
    prev->domain = graph_.domain;
    graph_ = std::move(*prev);
    graph_edit_key_.clear();
    graph_end_edit();
    graph_prune_selection();
    return true;
}

bool Editor::graph_redo() {
    if (graph_redo_.empty()) return false;
    auto next = graph::parse_graph(graph_redo_.back());
    if (!next) return false;
    graph_undo_.push_back(graph::serialize_graph(graph_));
    graph_redo_.pop_back();
    next->domain = graph_.domain;
    graph_ = std::move(*next);
    graph_edit_key_.clear();
    graph_end_edit();
    graph_prune_selection();
    return true;
}

// ---- functions, comment frames, breakpoints (ADR-0269) -----------------------------------------

namespace {

bool valid_identifier(std::string_view s) {
    if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
    return std::ranges::all_of(s, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

bool function_node(const graph::GraphNode& n) {
    const graph::NodeDesc* d = graph::find_node_desc(n.type);
    return d && (d->kind == NodeKind::FunctionEntry || d->kind == NodeKind::FunctionReturn || d->kind == NodeKind::FunctionCall);
}

} // namespace

bool Editor::graph_add_function(std::string_view name, float x, float y) {
    if (graph_asset_.is_nil() || graph_.domain != graph::GraphDomain::Script) return false;
    if (!valid_identifier(name) || graph_.function(name)) return false;
    graph_begin_edit();
    graph_.functions.push_back({std::string(name), {}, {}, {}});
    const std::uint32_t entry = graph_.add_node("function.entry", x, y);
    graph_.node(entry)->config.set("function", json::Value(std::string(name)));
    graph_end_edit();
    graph_set_primary(entry);
    return true;
}

bool Editor::graph_update_function(std::string_view name, graph::GraphFunction function) {
    const auto it = std::ranges::find_if(graph_.functions, [&](const graph::GraphFunction& f) { return f.name == name; });
    if (it == graph_.functions.end() || !valid_identifier(function.name)) return false;
    if (function.name != name && graph_.function(function.name)) return false;
    const auto index = static_cast<std::size_t>(it - graph_.functions.begin());
    graph_begin_edit(std::format("function:{}", index));
    const std::string old_name(name);
    if (function.name != old_name)
        for (auto& n : graph_.nodes)
            if (function_node(n) && n.config["function"].as_string_or("") == old_name) n.config.set("function", json::Value(function.name));
    // A local renamed in place (same position) keeps its Get/Set nodes.
    const auto& old_locals = graph_.functions[index].locals;
    for (std::size_t k = 0; k < old_locals.size() && k < function.locals.size(); ++k) {
        const std::string& from = old_locals[k].name;
        const std::string& to = function.locals[k].name;
        if (from == to || graph_.variable(from)) continue;
        for (auto& n : graph_.nodes) {
            const graph::NodeDesc* d = graph::find_node_desc(n.type);
            if (d && (d->kind == NodeKind::GetVariable || d->kind == NodeKind::SetVariable) && n.config["variable"].as_string_or("") == from)
                n.config.set("variable", json::Value(to));
        }
    }
    // Links to pins that no longer exist would point nowhere: drop them.
    graph_.functions[index] = std::move(function);
    std::erase_if(graph_.links, [&](const graph::GraphLink& l) {
        const graph::GraphNode* a = graph_.node(l.from_node);
        const graph::GraphNode* b = graph_.node(l.to_node);
        if (!a || !b) return true;
        const auto outs = graph_.output_pins(*a);
        const auto ins = graph_.input_pins(*b);
        return std::ranges::none_of(outs, [&](const graph::PinDesc& p) { return p.name == l.from_pin; }) ||
               std::ranges::none_of(ins, [&](const graph::PinDesc& p) { return p.name == l.to_pin; });
    });
    graph_end_edit();
    return true;
}

bool Editor::graph_remove_function(std::string_view name) {
    const auto it = std::ranges::find_if(graph_.functions, [&](const graph::GraphFunction& f) { return f.name == name; });
    if (it == graph_.functions.end()) return false;
    graph_begin_edit();
    graph_.functions.erase(it);
    graph_end_edit();
    return true;
}

std::uint32_t Editor::graph_add_comment(std::string text, float x, float y, float width, float height) {
    if (graph_asset_.is_nil() || width < 40.0f || height < 30.0f) return 0;
    graph_begin_edit();
    const std::uint32_t id = graph_.add_comment(std::move(text), x, y, width, height);
    graph_end_edit();
    graph_comment_selected_ = id;
    return id;
}

std::uint32_t Editor::graph_add_comment_around(const std::vector<std::uint32_t>& nodes, std::string text) {
    float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    bool any = false;
    for (const std::uint32_t id : nodes) {
        const graph::GraphNode* n = graph_.node(id);
        if (!n) continue;
        const std::size_t rows = std::max<std::size_t>(1, std::max(graph_.input_pins(*n).size(), graph_.output_pins(*n).size()));
        const float w = kNodeWidth, h = kTitleHeight + kRowHeight * static_cast<float>(rows) + 6.0f;
        if (!any) {
            min_x = n->x, min_y = n->y, max_x = n->x + w, max_y = n->y + h;
            any = true;
        } else {
            min_x = std::min(min_x, n->x), min_y = std::min(min_y, n->y);
            max_x = std::max(max_x, n->x + w), max_y = std::max(max_y, n->y + h);
        }
    }
    if (!any) return 0;
    constexpr float kMargin = 24.0f, kHeader = 28.0f;
    return graph_add_comment(std::move(text), min_x - kMargin, min_y - kMargin - kHeader, max_x - min_x + 2 * kMargin,
                             max_y - min_y + 2 * kMargin + kHeader);
}

bool Editor::graph_update_comment(std::uint32_t id, const graph::GraphComment& comment) {
    graph::GraphComment* c = graph_.comment(id);
    if (!c || comment.width < 40.0f || comment.height < 30.0f) return false;
    graph_begin_edit(std::format("frame:{}", id));
    c = graph_.comment(id);
    const std::uint32_t keep = c->id;
    *c = comment;
    c->id = keep;
    graph_end_edit();
    return true;
}

bool Editor::graph_remove_comment(std::uint32_t id) {
    if (!graph_.comment(id)) return false;
    graph_begin_edit();
    graph_.remove_comment(id);
    graph_end_edit();
    if (graph_comment_selected_ == id) graph_comment_selected_ = 0;
    return true;
}

bool Editor::graph_toggle_breakpoint(std::uint32_t node) {
    graph::GraphNode* n = graph_.node(node);
    if (!n || graph_.domain != graph::GraphDomain::Script) return false;
    graph_begin_edit();
    n = graph_.node(node);
    n->breakpoint = !n->breakpoint;
    const bool set = n->breakpoint;
    graph_end_edit();
    sync_graph_breakpoints(graph_path_, graph_);
    return set;
}

void Editor::sync_graph_breakpoints(const std::string& path, const graph::ScriptGraph& g) {
    if (!play_scripts_ || path.empty()) return;
    // Compile exactly as the play session does (it traces graphs), so the lines match.
    graph::GraphCompileOptions opt;
    opt.source_name = path;
    opt.trace = true;
    const graph::CompiledGraph compiled = graph::compile_graph(g, opt);
    std::vector<script::SourceBreakpoint> list;
    if (const auto it = breakpoints_.find(path); it != breakpoints_.end()) list = it->second;
    if (compiled.ok())
        for (const std::uint32_t line : compiled.breakpoint_lines(g)) list.push_back({.line = static_cast<int>(line)});
    (void)play_scripts_->set_breakpoints(path, std::move(list));
}

void Editor::sync_all_graph_breakpoints() {
    if (!play_scripts_ || !db_) return;
    for (const auto& rec : db_->records()) {
        if (!rec.path.ends_with(".vgraph")) continue;
        // The open graph uses its in-memory state; others are read only when they set one.
        if (rec.path == graph_path_ && graph_.domain == graph::GraphDomain::Script) {
            sync_graph_breakpoints(rec.path, graph_);
            continue;
        }
        auto text = fs::read_text(db_->source_path(rec));
        if (!text || text->find("\"breakpoint\"") == std::string::npos) continue;
        if (auto g = graph::parse_graph(*text)) sync_graph_breakpoints(rec.path, *g);
    }
}

std::uint32_t Editor::graph_paused_node() const {
    if (!debug_stop_ || graph_path_.empty()) return 0;
    const auto& frames = debug_stop_->frames();
    const auto it = std::ranges::find_if(frames, [&](const script::DebugFrame& f) { return f.source == graph_path_; });
    if (it == frames.end()) return 0;
    graph::GraphCompileOptions opt;
    opt.source_name = graph_path_;
    opt.trace = true;
    const graph::CompiledGraph compiled = graph::compile_graph(graph_, opt);
    return compiled.node_at_line(static_cast<std::uint32_t>(std::max(it->line, 0)));
}

std::vector<Editor::GraphWatch> Editor::graph_watches() const {
    std::vector<GraphWatch> out;
    if (!debug_stop_ || graph_path_.empty()) return out;
    const auto& frames = debug_stop_->frames();
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (frames[i].source != graph_path_) continue;
        for (const auto& v : debug_stop_->locals(i)) {
            GraphWatch w;
            if (graph::pin_of_local(v.name, w.node, w.pin) && graph_.node(w.node)) {
                w.value = v.value;
                w.type = v.type;
                out.push_back(std::move(w));
            } else if (v.name.starts_with("l_") && v.name.size() > 2) { // a function-local variable
                out.push_back({0, v.name.substr(2) + " (local)", v.value, v.type});
            }
        }
        // Graph variables live on the script instance (exposed ones under their own name).
        for (const auto& var : graph_.variables) {
            const std::string field = var.exposed ? var.name : "_v_" + var.name;
            if (auto r = debug_stop_->evaluate("self." + field, i)) out.push_back({0, var.name, r->value, r->type});
        }
        break; // the innermost frame of this graph
    }
    return out;
}

// ---- canvas editing: selection, clipboard, layout tools (ADR-0360) -------------------------------

namespace {

bool is_knot(std::string_view type) { return type == "flow.reroute" || type == "value.reroute"; }

constexpr float kKnotSize = 20.0f;

// A node's box in graph space (the same geometry the canvas draws).
struct NodeBox {
    float w{kNodeWidth}, h{0.0f};
};

NodeBox node_box(const graph::ScriptGraph& g, const graph::GraphNode& n) {
    if (is_knot(n.type)) return {kKnotSize, kKnotSize};
    const std::size_t rows = std::max<std::size_t>(1, std::max(g.input_pins(n).size(), g.output_pins(n).size()));
    return {kNodeWidth, kTitleHeight + kRowHeight * static_cast<float>(rows) + 6.0f};
}

// Graph-space offset of a pin's centre from the node's top-left corner.
math::Vec2 pin_offset(const graph::ScriptGraph& g, const graph::GraphNode& n, std::string_view pin, bool output) {
    if (is_knot(n.type)) return {output ? kKnotSize : 0.0f, kKnotSize * 0.5f};
    const auto pins = output ? g.output_pins(n) : g.input_pins(n);
    std::size_t row = 0;
    while (row < pins.size() && pins[row].name != pin) ++row;
    return {output ? kNodeWidth : 0.0f, kTitleHeight + kRowHeight * (static_cast<float>(row) + 0.5f) + 3.0f};
}

constexpr std::string_view kClipboardKey = "gamut_graph_clipboard";

} // namespace

void Editor::graph_set_primary(std::uint32_t node) {
    graph_selected_ = graph_.node(node) ? node : 0;
    graph_selection_.clear();
    if (graph_selected_) graph_selection_.push_back(graph_selected_);
}

void Editor::graph_prune_selection() {
    std::erase_if(graph_selection_, [&](std::uint32_t id) { return !graph_.node(id); });
    if (graph_selected_ && !graph_.node(graph_selected_)) graph_selected_ = graph_selection_.empty() ? 0 : graph_selection_.front();
    if (graph_selected_ && std::ranges::find(graph_selection_, graph_selected_) == graph_selection_.end())
        graph_selection_.insert(graph_selection_.begin(), graph_selected_);
}

void Editor::graph_prune_dangling_links(std::uint32_t node) {
    const graph::GraphNode* n = graph_.node(node);
    if (!n) return;
    const auto ins = graph_.input_pins(*n);
    const auto outs = graph_.output_pins(*n);
    const auto has = [](const std::vector<graph::PinDesc>& pins, std::string_view name) {
        return std::ranges::any_of(pins, [&](const graph::PinDesc& p) { return p.name == name; });
    };
    std::erase_if(graph_.links, [&](const graph::GraphLink& l) {
        return (l.from_node == node && !has(outs, l.from_pin)) || (l.to_node == node && !has(ins, l.to_pin));
    });
}

void Editor::graph_select(std::vector<std::uint32_t> nodes) {
    std::vector<std::uint32_t> unique;
    for (const std::uint32_t id : nodes)
        if (graph_.node(id) && std::ranges::find(unique, id) == unique.end()) unique.push_back(id);
    graph_selection_ = std::move(unique);
    graph_selected_ = graph_selection_.empty() ? 0 : graph_selection_.front();
    if (!graph_selection_.empty()) graph_comment_selected_ = 0;
}

void Editor::graph_select_all() {
    std::vector<std::uint32_t> ids;
    ids.reserve(graph_.nodes.size());
    for (const auto& n : graph_.nodes) ids.push_back(n.id);
    if (graph_selected_) std::iter_swap(ids.begin(), std::ranges::find(ids, graph_selected_)); // keep the primary node
    graph_select(std::move(ids));
}

std::vector<std::uint32_t> Editor::graph_nodes_in_rect(float x0, float y0, float x1, float y1) const {
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    std::vector<std::uint32_t> out;
    for (const auto& n : graph_.nodes) {
        const NodeBox b = node_box(graph_, n);
        if (n.x <= x1 && n.x + b.w >= x0 && n.y <= y1 && n.y + b.h >= y0) out.push_back(n.id);
    }
    return out;
}

std::string Editor::graph_copy_selection() const {
    if (graph_selection_.empty()) return {};
    graph::ScriptGraph clip;
    clip.domain = graph_.domain;
    std::set<std::uint32_t> picked(graph_selection_.begin(), graph_selection_.end());
    for (const auto& n : graph_.nodes) {
        if (!picked.contains(n.id)) continue;
        graph::GraphNode copy = n;
        copy.breakpoint = false;
        clip.nodes.push_back(std::move(copy));
        const std::string var = n.config["variable"].as_string_or("");
        if (const graph::GraphVariable* v = graph_.variable(var); v && !clip.variable(var)) clip.variables.push_back(*v);
    }
    for (const auto& l : graph_.links)
        if (picked.contains(l.from_node) && picked.contains(l.to_node)) clip.links.push_back(l);
    clip.next_id = graph_.next_id;
    json::Value doc = graph::graph_to_json(clip);
    doc.set(kClipboardKey, json::Value(1));
    return json::stringify(doc, false);
}

std::vector<std::uint32_t> Editor::graph_paste(std::string_view text, float x, float y) {
    if (graph_asset_.is_nil() || text.empty()) return {};
    auto doc = json::parse(text);
    if (!doc || !doc->is_object() || !(*doc)[kClipboardKey].is_number()) return {};
    auto clip = graph::graph_from_json(*doc);
    if (!clip || clip->nodes.empty() || clip->domain != graph_.domain) return {};
    float min_x = clip->nodes.front().x, min_y = clip->nodes.front().y;
    for (const auto& n : clip->nodes) {
        if (!graph::find_node_desc(n.type, graph_.domain)) return {}; // not a node of this library
        min_x = std::min(min_x, n.x);
        min_y = std::min(min_y, n.y);
    }
    graph_begin_edit();
    for (const auto& v : clip->variables)
        if (!graph_.variable(v.name)) graph_.variables.push_back(v);
    std::map<std::uint32_t, std::uint32_t> remap;
    std::vector<std::uint32_t> added;
    for (const auto& n : clip->nodes) {
        const std::uint32_t id = graph_.add_node(n.type, std::round((n.x - min_x + x) / 8.0f) * 8.0f, std::round((n.y - min_y + y) / 8.0f) * 8.0f);
        graph::GraphNode* dst = graph_.node(id);
        dst->inputs = n.inputs;
        dst->config = n.config;
        dst->comment = n.comment;
        remap[n.id] = id;
        added.push_back(id);
    }
    for (const auto& l : clip->links) {
        const auto a = remap.find(l.from_node), b = remap.find(l.to_node);
        if (a != remap.end() && b != remap.end()) (void)graph_.connect(a->second, l.from_pin, b->second, l.to_pin);
    }
    graph_end_edit();
    graph_select(added);
    return added;
}

std::vector<std::uint32_t> Editor::graph_duplicate_selection() {
    if (graph_selection_.empty()) return {};
    float min_x = 1e30f, min_y = 1e30f;
    for (const std::uint32_t id : graph_selection_)
        if (const auto* n = graph_.node(id)) min_x = std::min(min_x, n->x), min_y = std::min(min_y, n->y);
    return graph_paste(graph_copy_selection(), min_x + 32.0f, min_y + 32.0f);
}

bool Editor::graph_delete_selection() {
    if (graph_selection_.empty()) return false;
    graph_begin_edit();
    for (const std::uint32_t id : graph_selection_) graph_.remove_node(id);
    graph_end_edit();
    graph_set_primary(0);
    return true;
}

bool Editor::graph_align_selection(GraphAlign align) {
    std::vector<graph::GraphNode*> nodes;
    for (const std::uint32_t id : graph_selection_)
        if (graph::GraphNode* n = graph_.node(id)) nodes.push_back(n);
    if (nodes.size() < 2) return false;
    float lo_x = 1e30f, lo_y = 1e30f, hi_x = -1e30f, hi_y = -1e30f;
    for (const auto* n : nodes) {
        const NodeBox b = node_box(graph_, *n);
        lo_x = std::min(lo_x, n->x), lo_y = std::min(lo_y, n->y);
        hi_x = std::max(hi_x, n->x + b.w), hi_y = std::max(hi_y, n->y + b.h);
    }
    graph_begin_edit();
    for (auto* n : nodes) {
        const NodeBox b = node_box(graph_, *n);
        switch (align) {
        case GraphAlign::Left: n->x = lo_x; break;
        case GraphAlign::Right: n->x = hi_x - b.w; break;
        case GraphAlign::Top: n->y = lo_y; break;
        case GraphAlign::Bottom: n->y = hi_y - b.h; break;
        case GraphAlign::CenterX: n->x = std::round(((lo_x + hi_x) * 0.5f - b.w * 0.5f) / 8.0f) * 8.0f; break;
        case GraphAlign::CenterY: n->y = std::round(((lo_y + hi_y) * 0.5f - b.h * 0.5f) / 8.0f) * 8.0f; break;
        }
    }
    graph_end_edit();
    return true;
}

bool Editor::graph_distribute_selection(bool horizontal) {
    std::vector<graph::GraphNode*> nodes;
    for (const std::uint32_t id : graph_selection_)
        if (graph::GraphNode* n = graph_.node(id)) nodes.push_back(n);
    if (nodes.size() < 3) return false;
    std::ranges::sort(nodes, [&](const auto* a, const auto* b) { return horizontal ? a->x < b->x : a->y < b->y; });
    float total = 0.0f;
    for (const auto* n : nodes) total += horizontal ? node_box(graph_, *n).w : node_box(graph_, *n).h;
    const graph::GraphNode* last = nodes.back();
    const float span = horizontal ? last->x + node_box(graph_, *last).w - nodes.front()->x : last->y + node_box(graph_, *last).h - nodes.front()->y;
    const float gap = (span - total) / static_cast<float>(nodes.size() - 1);
    graph_begin_edit();
    float at = horizontal ? nodes.front()->x : nodes.front()->y;
    for (auto* n : nodes) {
        (horizontal ? n->x : n->y) = std::round(at);
        at += (horizontal ? node_box(graph_, *n).w : node_box(graph_, *n).h) + gap;
    }
    graph_end_edit();
    return true;
}

bool Editor::graph_straighten_selection() {
    bool moved = false;
    std::string before = graph::serialize_graph(graph_);
    for (const std::uint32_t id : graph_selection_) {
        graph::GraphNode* n = graph_.node(id);
        if (!n) continue;
        // Prefer the exec link (the main flow), then the first data link.
        const graph::GraphLink* best = nullptr;
        for (const auto& l : graph_.links) {
            if (l.to_node != id) continue;
            const graph::GraphNode* src = graph_.node(l.from_node);
            if (!src) continue;
            const auto ins = graph_.input_pins(*n);
            const bool exec = std::ranges::any_of(ins, [&](const graph::PinDesc& p) { return p.name == l.to_pin && p.type == PinType::Exec; });
            if (!best || exec) best = &l;
            if (exec) break;
        }
        if (!best) continue;
        const graph::GraphNode* src = graph_.node(best->from_node);
        const float want = src->y + pin_offset(graph_, *src, best->from_pin, true).y - pin_offset(graph_, *n, best->to_pin, false).y;
        if (std::abs(want - n->y) > 0.01f) {
            n->y = want;
            moved = true;
        }
    }
    if (!moved) return false;
    graph_undo_.push_back(std::move(before));
    if (graph_undo_.size() > kMaxGraphUndo) graph_undo_.erase(graph_undo_.begin());
    graph_redo_.clear();
    graph_edit_key_.clear();
    graph_end_edit();
    return true;
}

std::uint32_t Editor::graph_insert_reroute(const graph::GraphLink& link, float x, float y) {
    if (graph_.domain != graph::GraphDomain::Script) return 0; // material graphs have no knots
    if (std::ranges::find(graph_.links, link) == graph_.links.end()) return 0;
    const graph::GraphNode* src = graph_.node(link.from_node);
    if (!src) return 0;
    bool exec = false;
    for (const auto& p : graph_.output_pins(*src))
        if (p.name == link.from_pin) exec = p.type == PinType::Exec;
    graph_begin_edit();
    const std::uint32_t knot = graph_.add_node(exec ? "flow.reroute" : "value.reroute", std::round((x - kKnotSize * 0.5f) / 8.0f) * 8.0f,
                                               std::round((y - kKnotSize * 0.5f) / 8.0f) * 8.0f);
    std::erase(graph_.links, link);
    const char* in = exec ? "in" : "value";
    const char* out = exec ? "out" : "value";
    graph_.links.push_back({link.from_node, link.from_pin, knot, in});
    graph_.links.push_back({knot, out, link.to_node, link.to_pin});
    graph_end_edit();
    graph_set_primary(knot);
    return knot;
}

bool Editor::graph_break_pin_links(std::uint32_t node, std::string_view pin, bool output) {
    const auto touches = [&](const graph::GraphLink& l) {
        return output ? (l.from_node == node && l.from_pin == pin) : (l.to_node == node && l.to_pin == pin);
    };
    if (std::ranges::none_of(graph_.links, touches)) return false;
    graph_begin_edit();
    std::erase_if(graph_.links, touches);
    graph_end_edit();
    return true;
}

std::uint32_t Editor::graph_add_variable_node(std::string_view variable, bool set, float x, float y) {
    if (!graph_.variable_or_local(variable)) return 0;
    graph_begin_edit();
    const std::uint32_t id = graph_.add_node(set ? "variable.set" : "variable.get", std::round(x / 8.0f) * 8.0f, std::round(y / 8.0f) * 8.0f);
    if (id) graph_.node(id)->config.set("variable", json::Value(std::string(variable)));
    graph_end_edit();
    if (id) graph_set_primary(id);
    return id;
}

std::uint32_t Editor::graph_promote_to_variable(std::uint32_t node, std::string_view pin, bool output) {
    if (graph_.domain != graph::GraphDomain::Script) return 0;
    const graph::GraphNode* n = graph_.node(node);
    if (!n) return 0;
    const auto pins = output ? graph_.output_pins(*n) : graph_.input_pins(*n);
    const auto it = std::ranges::find(pins, pin, &graph::PinDesc::name);
    if (it == pins.end() || it->type == PinType::Exec) return 0;
    // The variable takes the pin's type (Any becomes Number) and, for inputs, its current value.
    graph::GraphVariable v;
    v.type = it->type == PinType::Any ? PinType::Number : it->type;
    v.default_value = type_default(v.type);
    if (!output) {
        const json::Value& lit = n->inputs[std::string(pin)];
        v.default_value = lit.is_null() ? (it->default_value.is_null() ? type_default(v.type) : it->default_value) : lit;
    }
    std::string base;
    for (char c : pin)
        base += std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '_';
    static const std::set<std::string_view> reserved = {"and", "break", "do", "else", "elseif", "end", "false", "for", "function", "if", "in",
                                                        "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while",
                                                        "continue", "type", "export", "entity", "self"};
    if (base.empty() || !std::isalpha(static_cast<unsigned char>(base[0])) || reserved.contains(base) || base.starts_with("on_"))
        base = "my_" + base;
    if (base.size() > 48) base.resize(48);
    v.name = base;
    for (int i = 2; graph_.variable_or_local(v.name); ++i) {
        v.name = std::format("{}{}", base, i);
        if (i > 999) return 0;
    }
    v.exposed = true;
    const float nx = n->x, ny = n->y;
    graph_begin_edit();
    graph_.variables.push_back(v);
    const std::uint32_t id = graph_.add_node(output ? "variable.set" : "variable.get", output ? nx + 280.0f : nx - 200.0f, ny);
    graph_.node(id)->config.set("variable", json::Value(v.name));
    const bool linked = output ? graph_.connect(node, pin, id, "value") : graph_.connect(id, "value", node, pin);
    if (!linked) {
        // Variable get/set pins may use another name; take the first data pin that fits.
        const graph::GraphNode* vn = graph_.node(id);
        for (const auto& p : output ? graph_.input_pins(*vn) : graph_.output_pins(*vn))
            if (p.type != PinType::Exec && (output ? graph_.connect(node, pin, id, p.name) : graph_.connect(id, p.name, node, pin)))
                break;
    }
    graph_end_edit();
    graph_set_primary(id);
    return id;
}

std::uint32_t Editor::graph_collapse_to_function(std::string_view name, std::string* why) {
    const auto refuse = [&](std::string reason) -> std::uint32_t {
        if (why) *why = std::move(reason);
        return 0;
    };
    if (graph_.domain != graph::GraphDomain::Script) return refuse("only visual scripts have functions");
    std::set<std::uint32_t> sel;
    for (const std::uint32_t id : graph_selection_)
        if (graph_.node(id)) sel.insert(id);
    if (sel.empty()) return refuse("select the nodes to turn into a function first");
    std::string fname(name);
    if (fname.empty()) {
        fname = "new_function";
        for (int i = 2; graph_.function(fname); ++i) fname = std::format("new_function{}", i);
    }
    if (!valid_identifier(fname) || graph_.function(fname)) return refuse(std::format("'{}' is not a free function name", fname));
    bool has_exec = false;
    for (const std::uint32_t id : sel) {
        const graph::GraphNode& n = *graph_.node(id);
        const graph::NodeDesc* d = graph::find_node_desc(n.type);
        if (!d) return refuse("the selection has an unknown node");
        switch (d->kind) {
        case NodeKind::Event:
        case NodeKind::CustomEvent: return refuse(std::format("'{}' is an event; events cannot move into a function", d->title));
        case NodeKind::FunctionEntry:
        case NodeKind::FunctionReturn: return refuse("the selection already belongs to a function's start or end");
        case NodeKind::Delay: return refuse("Delay cannot run inside a function (it finishes later)");
        default: break;
        }
        if (d->kind == NodeKind::GetVariable || d->kind == NodeKind::SetVariable)
            for (const auto& f : graph_.functions)
                if (f.local(n.config["variable"].as_string_or(""))) return refuse("the selection uses a function's local variable");
        for (const auto& pin : graph_.input_pins(n)) has_exec |= pin.type == PinType::Exec;
        for (const auto& pin : graph_.output_pins(n)) has_exec |= pin.type == PinType::Exec;
    }
    if (!has_exec) return refuse("select at least one node with white exec pins; for a formula, use a Math Expression node");

    const auto pin_type = [&](std::uint32_t node, std::string_view pin, bool output) {
        const graph::GraphNode* n = graph_.node(node);
        for (const auto& p : output ? graph_.output_pins(*n) : graph_.input_pins(*n))
            if (p.name == pin) return p.type;
        return PinType::Any;
    };
    // Classify the links that cross the selection's edge.
    std::optional<std::pair<std::uint32_t, std::string>> exec_entry, exec_exit;
    std::vector<graph::GraphLink> exec_in, exec_out;     // outside -> inside, inside -> outside
    std::vector<std::pair<std::uint32_t, std::string>> data_sources; // outside outputs used inside
    std::vector<std::pair<std::uint32_t, std::string>> data_results; // inside outputs used outside
    for (const auto& l : graph_.links) {
        const bool from_in = sel.contains(l.from_node), to_in = sel.contains(l.to_node);
        if (from_in == to_in) continue;
        const bool exec = pin_type(l.from_node, l.from_pin, true) == PinType::Exec;
        if (exec && to_in) {
            const std::pair<std::uint32_t, std::string> t{l.to_node, l.to_pin};
            if (exec_entry && *exec_entry != t) return refuse("the selection is entered at more than one place; a function has one start");
            exec_entry = t;
            exec_in.push_back(l);
        } else if (exec) {
            const std::pair<std::uint32_t, std::string> t{l.to_node, l.to_pin};
            if (exec_exit && *exec_exit != t) return refuse("the selection continues to more than one place; a function has one end");
            exec_exit = t;
            exec_out.push_back(l);
        } else if (to_in) {
            const std::pair<std::uint32_t, std::string> src{l.from_node, l.from_pin};
            if (std::ranges::find(data_sources, src) == data_sources.end()) data_sources.push_back(src);
        } else {
            const std::pair<std::uint32_t, std::string> src{l.from_node, l.from_pin};
            if (std::ranges::find(data_results, src) == data_results.end()) data_results.push_back(src);
        }
    }
    if (!data_results.empty() && exec_out.empty())
        return refuse("values leave the selection but its flow does not continue anywhere; link where it continues first");

    // Parameter names come from the pins, made unique.
    std::set<std::string> used;
    const auto param_name = [&](std::string base) {
        std::string clean;
        for (char c : base) clean += std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '_';
        if (clean.empty() || !std::isalpha(static_cast<unsigned char>(clean[0]))) clean = "value_" + clean;
        if (clean == "in" || clean == "out" || clean == "self" || clean == "end") clean += "_value";
        std::string out = clean;
        for (int i = 2; used.contains(out); ++i) out = std::format("{}{}", clean, i);
        used.insert(out);
        return out;
    };
    graph::GraphFunction fn;
    fn.name = fname;
    fn.description = "Collapsed from nodes";
    std::vector<std::string> in_names, out_names;
    for (const auto& [node, pin] : data_sources) {
        PinType t = pin_type(node, pin, true);
        if (t == PinType::Any) t = PinType::Number;
        in_names.push_back(param_name(pin));
        fn.inputs.push_back({in_names.back(), t, type_default(t)});
    }
    for (const auto& [node, pin] : data_results) {
        PinType t = pin_type(node, pin, true);
        if (t == PinType::Any) t = PinType::Number;
        out_names.push_back(param_name(pin));
        fn.outputs.push_back({out_names.back(), t, {}});
    }

    // Bounds of the selection, and of everything else, to move the body below the graph.
    float lo_x = 1e30f, lo_y = 1e30f, hi_x = -1e30f, hi_y = -1e30f, rest_hi_y = -1e30f;
    for (const auto& n : graph_.nodes) {
        const NodeBox b = node_box(graph_, n);
        if (sel.contains(n.id)) {
            lo_x = std::min(lo_x, n.x), lo_y = std::min(lo_y, n.y), hi_x = std::max(hi_x, n.x + b.w), hi_y = std::max(hi_y, n.y + b.h);
        } else {
            rest_hi_y = std::max(rest_hi_y, n.y + b.h);
        }
    }
    for (const auto& c : graph_.comments) rest_hi_y = std::max(rest_hi_y, c.y + c.height);
    const float body_y = std::round((std::max(rest_hi_y, hi_y) + 200.0f) / 8.0f) * 8.0f;
    const float dy = body_y - lo_y;

    graph_begin_edit();
    graph_.functions.push_back(fn);
    for (auto& n : graph_.nodes)
        if (sel.contains(n.id)) n.y += dy;
    const std::uint32_t entry = graph_.add_node("function.entry", std::round((lo_x - 260.0f) / 8.0f) * 8.0f, body_y);
    const std::uint32_t ret = graph_.add_node("function.return", std::round((hi_x + 80.0f) / 8.0f) * 8.0f, body_y);
    const std::uint32_t call = graph_.add_node("function.call", std::round(lo_x / 8.0f) * 8.0f, std::round(lo_y / 8.0f) * 8.0f);
    for (const std::uint32_t id : {entry, ret, call}) graph_.node(id)->config.set("function", json::Value(fname));
    // Rewire: crossing links now go through the Call outside and Entry/Return inside.
    std::vector<graph::GraphLink> keep, add;
    for (const auto& l : graph_.links) {
        const bool from_in = sel.contains(l.from_node), to_in = sel.contains(l.to_node);
        if (from_in == to_in) {
            keep.push_back(l);
            continue;
        }
        const bool exec = pin_type(l.from_node, l.from_pin, true) == PinType::Exec;
        if (exec && to_in) {
            add.push_back({l.from_node, l.from_pin, call, "in"});
        } else if (exec) {
            add.push_back({l.from_node, l.from_pin, ret, "in"});
            add.push_back({call, "out", l.to_node, l.to_pin});
        } else if (to_in) {
            const auto k = static_cast<std::size_t>(std::ranges::find(data_sources, std::pair{l.from_node, l.from_pin}) - data_sources.begin());
            add.push_back({l.from_node, l.from_pin, call, in_names[k]});
            add.push_back({entry, in_names[k], l.to_node, l.to_pin});
        } else {
            const auto k = static_cast<std::size_t>(std::ranges::find(data_results, std::pair{l.from_node, l.from_pin}) - data_results.begin());
            add.push_back({l.from_node, l.from_pin, ret, out_names[k]});
            add.push_back({call, out_names[k], l.to_node, l.to_pin});
        }
    }
    if (exec_entry) add.push_back({entry, "out", exec_entry->first, exec_entry->second});
    graph_.links = std::move(keep);
    for (const auto& l : add)
        if (std::ranges::find(graph_.links, l) == graph_.links.end()) graph_.links.push_back(l);
    // A frame titled after the function keeps its body together on the canvas.
    std::vector<std::uint32_t> body(sel.begin(), sel.end());
    body.push_back(entry);
    body.push_back(ret);
    {
        float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
        for (const std::uint32_t id : body) {
            const graph::GraphNode& n = *graph_.node(id);
            const NodeBox b = node_box(graph_, n);
            bx0 = std::min(bx0, n.x), by0 = std::min(by0, n.y), bx1 = std::max(bx1, n.x + b.w), by1 = std::max(by1, n.y + b.h);
        }
        graph::GraphComment c;
        c.id = 1;
        for (const auto& other : graph_.comments) c.id = std::max(c.id, other.id + 1);
        c.text = "Function " + fname;
        c.x = bx0 - 24.0f, c.y = by0 - 48.0f, c.width = bx1 - bx0 + 48.0f, c.height = by1 - by0 + 72.0f;
        c.color[0] = 0.35f, c.color[1] = 0.3f, c.color[2] = 0.55f;
        graph_.comments.push_back(c);
    }
    graph_end_edit();
    graph_set_primary(call);
    if (why) why->clear();
    return call;
}

void Editor::set_graph_zoom(float zoom) noexcept { graph_zoom_ = std::clamp(zoom, 0.2f, 2.5f); }

void Editor::graph_frame(bool all) {
    float lo_x = 1e30f, lo_y = 1e30f, hi_x = -1e30f, hi_y = -1e30f;
    const auto add = [&](const graph::GraphNode& n) {
        const NodeBox b = node_box(graph_, n);
        lo_x = std::min(lo_x, n.x), lo_y = std::min(lo_y, n.y);
        hi_x = std::max(hi_x, n.x + b.w), hi_y = std::max(hi_y, n.y + b.h);
    };
    if (!all && !graph_selection_.empty()) {
        for (const std::uint32_t id : graph_selection_)
            if (const auto* n = graph_.node(id)) add(*n);
    } else {
        for (const auto& n : graph_.nodes) add(n);
        for (const auto& c : graph_.comments) {
            lo_x = std::min(lo_x, c.x), lo_y = std::min(lo_y, c.y);
            hi_x = std::max(hi_x, c.x + c.width), hi_y = std::max(hi_y, c.y + c.height);
        }
    }
    if (lo_x > hi_x) return;
    constexpr float kMargin = 48.0f;
    const float w = std::max(hi_x - lo_x, 1.0f), h = std::max(hi_y - lo_y, 1.0f);
    const float zoom = std::min({(graph_canvas_size_.x - kMargin * 2) / w, (graph_canvas_size_.y - kMargin * 2) / h, 1.0f});
    set_graph_zoom(zoom);
    graph_scroll_ = {graph_canvas_size_.x * 0.5f - (lo_x + w * 0.5f) * graph_zoom_, graph_canvas_size_.y * 0.5f - (lo_y + h * 0.5f) * graph_zoom_};
}

void Editor::graph_focus_node(std::uint32_t node) {
    const graph::GraphNode* n = graph_.node(node);
    if (!n) return;
    graph_set_primary(node);
    const NodeBox b = node_box(graph_, *n);
    graph_scroll_ = {graph_canvas_size_.x * 0.5f - (n->x + b.w * 0.5f) * graph_zoom_, graph_canvas_size_.y * 0.5f - (n->y + b.h * 0.5f) * graph_zoom_};
}

std::vector<Editor::GraphFindHit> Editor::graph_find(std::string_view query) const {
    std::vector<GraphFindHit> hits;
    const auto lower = [](std::string_view in) {
        std::string out(in);
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    };
    std::string q = lower(query);
    while (!q.empty() && q.back() == ' ') q.pop_back();
    while (!q.empty() && q.front() == ' ') q.erase(q.begin());
    if (q.empty()) return hits;
    const auto has = [&](std::string_view field) { return lower(field).find(q) != std::string::npos; };
    const auto value_text = [](const json::Value& v) -> std::string {
        if (v.is_string()) return v.as_string();
        if (v.is_number()) return std::format("{:g}", v.as_number());
        if (v.is_bool()) return v.as_bool() ? "true" : "false";
        return short_literal(v);
    };
    struct Ordered {
        float y, x;
        GraphFindHit hit;
    };
    std::vector<Ordered> found;
    for (const graph::GraphNode& n : graph_.nodes) {
        const std::string title = node_title(n);
        std::string match;
        if (has(title)) match = title;
        else if (has(n.type)) match = n.type;
        else if (!n.comment.empty() && has(n.comment)) match = "comment: " + n.comment;
        if (match.empty() && n.config.is_object())
            for (const auto& [key, v] : n.config.as_object())
                if (const std::string t = value_text(v); !t.empty() && has(t)) {
                    match = key + " = " + t;
                    break;
                }
        if (match.empty() && n.inputs.is_object())
            for (const auto& [pin, v] : n.inputs.as_object())
                if (const std::string t = value_text(v); !t.empty() && has(t)) {
                    match = pin + " = " + (v.is_string() ? "\"" + t + "\"" : t);
                    break;
                }
        if (match.empty()) continue;
        found.push_back({n.y, n.x, GraphFindHit{n.id, 0, title, std::move(match)}});
    }
    for (const graph::GraphComment& c : graph_.comments)
        if (has(c.text)) found.push_back({c.y, c.x, GraphFindHit{0, c.id, c.text, "comment frame"}});
    std::ranges::stable_sort(found, [](const Ordered& a, const Ordered& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
    hits.reserve(found.size());
    for (auto& f : found) hits.push_back(std::move(f.hit));
    return hits;
}

void Editor::graph_focus_hit(const GraphFindHit& hit) {
    if (hit.node) {
        graph_focus_node(hit.node);
        return;
    }
    for (const graph::GraphComment& c : graph_.comments)
        if (c.id == hit.comment) {
            graph_set_primary(0);
            graph_comment_selected_ = c.id;
            graph_scroll_ = {graph_canvas_size_.x * 0.5f - (c.x + c.width * 0.5f) * graph_zoom_,
                             graph_canvas_size_.y * 0.5f - (c.y + c.height * 0.5f) * graph_zoom_};
            return;
        }
}

std::vector<const graph::NodeDesc*> Editor::graph_search_nodes(std::string_view query) const {
    const auto lower = [](std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    std::vector<std::string> words;
    {
        const std::string q = lower(std::string(query));
        std::size_t i = 0;
        while (i < q.size()) {
            while (i < q.size() && std::isspace(static_cast<unsigned char>(q[i]))) ++i;
            std::size_t j = i;
            while (j < q.size() && !std::isspace(static_cast<unsigned char>(q[j]))) ++j;
            if (j > i) words.push_back(q.substr(i, j - i));
            i = j;
        }
    }
    std::vector<std::pair<int, const graph::NodeDesc*>> scored;
    int order = 0;
    for (const auto& d : graph::node_library(graph_.domain)) {
        ++order;
        const std::string title = lower(d.title), hay = title + " " + lower(d.type) + " " + lower(d.category) + " " + lower(d.tooltip);
        int score = 0;
        bool all = true;
        for (const auto& w : words) {
            if (hay.find(w) == std::string::npos) {
                all = false;
                break;
            }
            if (title.starts_with(w)) score += 0;
            else if (title.find(" " + w) != std::string::npos) score += 1;
            else if (title.find(w) != std::string::npos) score += 2;
            else score += 4;
        }
        if (!all) continue;
        if (!words.empty() && title == lower(std::string(query))) score = -1; // exact title first
        scored.emplace_back(score * 10000 + order, &d);
    }
    std::ranges::sort(scored, {}, &std::pair<int, const graph::NodeDesc*>::first);
    std::vector<const graph::NodeDesc*> out;
    out.reserve(scored.size());
    for (const auto& [score, d] : scored) out.push_back(d);
    return out;
}

// ---- window ---------------------------------------------------------------------------------------

void Editor::draw_graph_editor() {
    graph_focused_ = false;
    if (!show_graph_editor_) return;
    ImGui::SetNextWindowSize(ImVec2(1000, 600), ImGuiCond_FirstUseEver);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    const std::string title = std::format("Graph Editor{}###GraphEditor", graph_dirty_ ? " *" : "");
    if (!ImGui::Begin(title.c_str(), &show_graph_editor_)) {
        ImGui::End();
        return;
    }
    graph_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (graph_asset_.is_nil() || !db_ || !db_->find(graph_asset_)) {
        // Studio 3: list the graphs the project already has instead of a bare prompt.
        std::vector<kit::StartItem> items;
        std::vector<Uuid> ids;
        if (db_)
            for (const auto& r : db_->records()) {
                const bool vs = r.kind == assets::AssetKind::Script && r.path.ends_with(".vgraph");
                const bool mg = r.kind == assets::AssetKind::Shader && r.path.ends_with(".vmatgraph");
                const bool pg = r.path.ends_with(graph::kProceduralGraphExtension);
                const bool fx = r.path.ends_with(graph::kParticleGraphExtension);
                const bool sg = r.path.ends_with(graph::kSoundGraphExtension);
                if (!vs && !mg && !pg && !fx && !sg) continue;
                const auto slash = r.path.find_last_of('/');
                items.push_back({vs || pg || fx || sg ? kit::Icon::Graph : kit::Icon::Material,
                                 slash == std::string::npos ? r.path : r.path.substr(slash + 1),
                                 vs   ? "Visual script"
                                 : pg ? "Procedural graph"
                                 : fx ? "Particle graph"
                                 : sg ? "Sound graph"
                                      : "Material graph"});
                ids.push_back(r.uuid);
            }
        (void)kit::empty_state(kit::Icon::Graph, ids.empty() ? "No graphs in this project yet" : "Open a graph",
                               "Visual scripts give objects logic without code; material graphs build surfaces. "
                               "Both can also be opened by double-clicking them in Assets.");
        if (const int i = kit::start_list("In this project", items); i >= 0)
            if (auto st = open_graph_editor(ids[static_cast<std::size_t>(i)]); !st.ok()) notify(st.error().message, true);
        ImGui::Dummy(ImVec2(0, ui::tokens::kSpace3));
        {
            const float bw = ImGui::CalcTextSize("New Visual Script").x + ImGui::CalcTextSize("New Material Graph").x +
                             ImGui::GetStyle().FramePadding.x * 4.0f + ImGui::GetStyle().ItemSpacing.x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - bw) * 0.5f));
        }
        if (ImGui::Button("New Visual Script") && db_) {
            if (auto id = create_graph(); !id) notify("cannot create visual script: " + id.error().message, true);
            else if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
        }
        ImGui::SameLine();
        if (ImGui::Button("New Material Graph") && db_) {
            if (auto id = create_material_graph(); !id) notify("cannot create material graph: " + id.error().message, true);
            else if (auto st = open_graph_editor(*id); !st.ok()) notify(st.error().message, true);
        }
        ImGui::End();
        return;
    }

    // Toolbar.
    ImGui::TextUnformatted(graph_path_.c_str());
    ImGui::SameLine();
    if (ImGui::Button("Save")) {
        if (auto st = save_graph(); !st.ok()) notify(st.error().message, true);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(graph_undo_.empty());
    if (ImGui::Button("Undo")) (void)graph_undo();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(graph_redo_.empty());
    if (ImGui::Button("Redo")) (void)graph_redo();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Frame")) graph_frame(graph_selection_.empty());
    ImGui::SetItemTooltip("Fit the selection in view (F), or the whole graph (Home)");
    ImGui::SameLine();
    ImGui::Checkbox("Map", &graph_show_minimap_);
    ImGui::SetItemTooltip("Show the minimap; click or drag in it to move around the graph");
    ImGui::SameLine();
    if (ImGui::SmallButton("?")) ImGui::OpenPopup("##graph_keys");
    ImGui::SetItemTooltip("Mouse and keyboard reference");
    if (ImGui::BeginPopup("##graph_keys")) {
        ImGui::SeparatorText("Graph Editor");
        static constexpr std::pair<const char*, const char*> kKeys[] = {
            {"Right-click, Tab or Space", "search and add a node at the cursor"},
            {"Drag from a pin to empty space", "add a node that is already connected"},
            {"Left-drag on empty space", "box-select (Shift/Ctrl add)"},
            {"Ctrl+click", "add or remove a node from the selection"},
            {"Mouse wheel / Ctrl+0", "zoom about the cursor / reset zoom"},
            {"Right or middle drag", "pan"},
            {"F / Home", "frame the selection / the whole graph"},
            {"Ctrl+F, then Enter or F3", "find nodes, values and comments; jump to each match"},
            {"Ctrl+C, X, V, D", "copy, cut, paste, duplicate (also between graphs)"},
            {"Delete", "delete the selection"},
            {"Alt+click a pin or wire", "break its links"},
            {"Ctrl+drag an input", "move its link to another pin"},
            {"Double-click a wire", "add a reroute knot"},
            {"Q", "straighten connections"},
            {"Shift+W/A/S/D", "align top, left, bottom, right"},
            {"C", "comment frame around the selection"},
            {"F9", "toggle a breakpoint"},
            {"Ctrl+S, Ctrl+Z, Ctrl+Y", "save, undo, redo"},
        };
        if (ImGui::BeginTable("##keys", 2, ImGuiTableFlags_RowBg)) {
            for (const auto& [key, what] : kKeys) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(key);
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", what);
            }
            ImGui::EndTable();
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    {
        // Find in graph (Ctrl+F): Enter / F3 jumps to the next match, Shift+Enter / Shift+F3 back.
        const auto hits = graph_find(graph_find_query_);
        if (graph_find_focus_) {
            ImGui::SetKeyboardFocusHere();
            graph_find_focus_ = false;
        }
        ImGui::SetNextItemWidth(150);
        const bool enter = ImGui::InputTextWithHint("##graph_find", "Find (Ctrl+F)", &graph_find_query_, ImGuiInputTextFlags_EnterReturnsTrue);
        const bool find_active = ImGui::IsItemActive();
        if (ImGui::IsItemEdited()) graph_find_index_ = -1;
        ImGui::SetItemTooltip("Find nodes, values and comments by name. Enter or F3: next, Shift+Enter or Shift+F3: previous");
        int step = 0;
        if (enter) {
            step = ImGui::GetIO().KeyShift ? -1 : 1;
            graph_find_focus_ = true; // keep typing / pressing Enter
        }
        if (graph_focused_ && ImGui::IsKeyPressed(ImGuiKey_F3, false)) step = ImGui::GetIO().KeyShift ? -1 : 1;
        if (step && !hits.empty()) {
            const int count = static_cast<int>(hits.size());
            graph_find_index_ = graph_find_index_ < 0 ? (step > 0 ? 0 : count - 1) : ((graph_find_index_ + step) % count + count) % count;
            graph_focus_hit(hits[static_cast<std::size_t>(graph_find_index_)]);
        }
        if (!graph_find_query_.empty()) {
            ImGui::SameLine();
            if (hits.empty()) ImGui::TextColored(ui::tokens::kWarning, "no matches");
            else {
                const int cur = graph_find_index_ >= 0 && graph_find_index_ < static_cast<int>(hits.size()) ? graph_find_index_ + 1 : 0;
                if (ImGui::SmallButton(std::format("{}/{}##graph_find_list", cur, hits.size()).c_str())) ImGui::OpenPopup("##graph_find_hits");
                ImGui::SetItemTooltip("List every match");
            }
            if (find_active && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) graph_find_query_.clear();
        }
        if (ImGui::BeginPopup("##graph_find_hits")) {
            for (std::size_t i = 0; i < hits.size() && i < 200; ++i) {
                const auto& hit = hits[i];
                const std::string label = std::format("{}##hit{}", hit.title.empty() ? "(comment)" : hit.title, i);
                if (ImGui::Selectable(label.c_str(), static_cast<int>(i) == graph_find_index_)) {
                    graph_find_index_ = static_cast<int>(i);
                    graph_focus_hit(hit);
                }
                if (hit.text != hit.title) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", hit.text.c_str());
                }
            }
            ImGui::EndPopup();
        }
    }
    ImGui::SameLine();
    if (graph_.domain == graph::GraphDomain::Material) {
        ImGui::BeginDisabled(!show_material_editor_ || material_editing_.is_nil());
        if (ImGui::Button("Use in Material")) (void)set_editing_material_shader(graph_asset_);
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Makes this graph the surface shader of the material open in the Material Editor");
        ImGui::SameLine();
        ImGui::Checkbox("GLSL", &graph_show_code_);
        ImGui::SetItemTooltip("Show the surface shader this graph compiles to");
    } else if (graph_.domain == graph::GraphDomain::Procedural) {
        if (ImGui::Button("Generate")) {
            if (auto n = generate_procedural_graph(); !n) notify("cannot generate: " + n.error().message, true);
            else notify(std::format("Generated {} point{} from {}", *n, *n == 1 ? "" : "s", graph_path_));
        }
        ImGui::SetItemTooltip("Places this graph's points in the open scene, on its terrain, under a generated entity "
                              "that is not saved (generating again replaces it)");
        ImGui::SameLine();
        ImGui::BeginDisabled(procedural_preview_.is_nil());
        if (ImGui::Button("Clear")) clear_procedural_preview();
        ImGui::EndDisabled();
    } else if (graph_.domain == graph::GraphDomain::Particle) {
        ImGui::TextDisabled("Particle graph");
        ImGui::SetItemTooltip("Set a particle emitter's Update Graph to this file's path to run it on every particle");
    } else if (graph_.domain == graph::GraphDomain::Sound) {
        if (ImGui::Button("Play")) {
            if (auto st = preview_sound_graph(); !st) notify("cannot play: " + st.error().message, true);
        }
        ImGui::SetItemTooltip("Saves the graph, synthesises it and plays it once on the UI bus. Use the file as any "
                              "AudioSource clip or one-shot.");
    } else {
        ImGui::BeginDisabled(selected().is_null());
        if (ImGui::Button("Use on Selected")) (void)assign_graph_to(selected());
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    std::size_t errors = 0, warnings = 0;
    for (const auto& d : graph_diags_) (d.severity == GraphDiagnostic::Severity::Error ? errors : warnings)++;
    if (errors) ImGui::TextColored(ui::tokens::kDanger, "%zu error%s", errors, errors == 1 ? "" : "s");
    else ImGui::TextColored(ui::tokens::kSuccess, "Compiles");
    if (warnings) {
        ImGui::SameLine();
        ImGui::TextColored(ui::tokens::kWarning, "%zu warning%s", warnings, warnings == 1 ? "" : "s");
    }
    if (graph_live_) {
        ImGui::SameLine();
        ImGui::TextColored(ui::tokens::kWarning, "Live");
        ImGui::SetItemTooltip("Playing: nodes light up as they run");
    }
    if (graph_error_) {
        ImGui::PushStyleColor(ImGuiCol_Text, ui::tokens::kDanger);
        ImGui::PushTextWrapPos(0);
        const std::string label = graph_error_->node ? std::format("Runtime error in node #{}: {}", graph_error_->node, graph_error_->message)
                                                     : "Runtime error: " + graph_error_->message;
        if (ImGui::Selectable(label.c_str()) && graph_error_->node) {
            graph_focus_node(graph_error_->node);
        }
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }

    ImGui::BeginChild("##graph_side", ImVec2(260, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
    draw_graph_side_panel();
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##graph_canvas", ImVec2(0, 0), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoMove);
    draw_graph_canvas();
    ImGui::EndChild();

    // Graph shortcuts (the scene's are suppressed while this window has focus).
    if (graph_focused_ && !ImGui::GetIO().WantTextInput) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_S)) {
            if (auto st = save_graph(); !st.ok()) notify(st.error().message, true);
        }
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z)) (void)graph_undo();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z))
            (void)graph_redo();
        if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) {
            if (!graph_selection_.empty()) (void)graph_delete_selection();
            else if (graph_comment_selected_) (void)graph_remove_comment(graph_comment_selected_);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_F9, false) && graph_selected_) (void)graph_toggle_breakpoint(graph_selected_);
        // Blueprint-style canvas keys (ADR-0360).
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_A)) graph_select_all();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) graph_find_focus_ = true;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C) && !graph_selection_.empty())
            ImGui::SetClipboardText(graph_copy_selection().c_str());
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_X) && !graph_selection_.empty()) {
            ImGui::SetClipboardText(graph_copy_selection().c_str());
            (void)graph_delete_selection();
        }
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V)) {
            // Paste at the mouse when it is over the canvas, else beside the view's top-left.
            const ImVec2 m = ImGui::GetIO().MousePos;
            float x = (m.x - graph_canvas_origin_.x - graph_scroll_.x) / graph_zoom_, y = (m.y - graph_canvas_origin_.y - graph_scroll_.y) / graph_zoom_;
            if (m.x < graph_canvas_origin_.x || m.y < graph_canvas_origin_.y || m.x > graph_canvas_origin_.x + graph_canvas_size_.x ||
                m.y > graph_canvas_origin_.y + graph_canvas_size_.y)
                x = (60.0f - graph_scroll_.x) / graph_zoom_, y = (60.0f - graph_scroll_.y) / graph_zoom_;
            if (const char* clip = ImGui::GetClipboardText()) (void)graph_paste(clip, x, y);
        }
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_D)) (void)graph_duplicate_selection();
        if (ImGui::IsKeyChordPressed(ImGuiKey_F)) graph_frame(false);
        if (ImGui::IsKeyChordPressed(ImGuiKey_Home)) graph_frame(true);
        if (ImGui::IsKeyChordPressed(ImGuiKey_Q)) (void)graph_straighten_selection();
        if (ImGui::IsKeyChordPressed(ImGuiKey_C) && !graph_selection_.empty()) (void)graph_add_comment_around(graph_selection_);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_A)) (void)graph_align_selection(GraphAlign::Left);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_D)) (void)graph_align_selection(GraphAlign::Right);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_W)) (void)graph_align_selection(GraphAlign::Top);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_S)) (void)graph_align_selection(GraphAlign::Bottom);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_0)) set_graph_zoom(1.0f);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Equal)) set_graph_zoom(graph_zoom_ * 1.25f);
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Minus)) set_graph_zoom(graph_zoom_ / 1.25f);
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) graph_set_primary(0);
    }
    ImGui::End();
}

void Editor::draw_graph_side_panel() {
    // Procedural graphs, like material graphs, have no variables, functions or debugger.
    const bool procedural = graph_.domain == graph::GraphDomain::Procedural;
    if (procedural) {
        ImGui::SeparatorText("Procedural Graph");
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("Right-click the canvas to add nodes. Sources make points, filters keep or drop them, and the "
                            "Output node's points are spawned by Generate: each as its Set Asset prefab, mesh or "
                            "primitive (a cube without one).");
        ImGui::PopTextWrapPos();
        return;
    }
    if (graph_.domain == graph::GraphDomain::Sound) {
        ImGui::SeparatorText("Sound Graph");
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("Right-click the canvas to add nodes. Oscillators, noise, envelopes, filters and effects are "
                            "signals evaluated for every sample; link them into the Output node's left (and right, for "
                            "stereo). Duration and seed are typed on the Output node. Play previews it.");
        ImGui::PopTextWrapPos();
        return;
    }
    if (graph_.domain == graph::GraphDomain::Particle) {
        ImGui::SeparatorText("Particle Graph");
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("Right-click the canvas to add nodes. The graph runs on every particle of the emitters whose "
                            "Update Graph names this file, each step: link Particle and Emitter inputs through math to the "
                            "Update node's acceleration, velocity, size, color and kill.");
        ImGui::PopTextWrapPos();
        return;
    }
    const bool material = graph_.domain == graph::GraphDomain::Material;
    if (material && graph_show_code_) {
        ImGui::SeparatorText("Generated GLSL");
        const auto compiled = graph::compile_material_graph(graph_, graph_path_);
        std::string code = compiled.ok() ? compiled.source : "// fix the graph's errors first\n";
        ImGui::InputTextMultiline("##glsl", &code, ImVec2(-1, 220), ImGuiInputTextFlags_ReadOnly);
    }
    if (material) {
        ImGui::SeparatorText("Material Graph");
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("Right-click the canvas to add nodes. Linked Surface Output inputs (or ones given a value) "
                            "replace the material's values. Parameter nodes read the material's shader parameters.");
        ImGui::PopTextWrapPos();
    }
    // Variables.
    if (!material) ImGui::SeparatorText("Variables");
    if (!material) {
        std::optional<std::string> remove;
        for (std::size_t i = 0; i < graph_.variables.size(); ++i) {
            const graph::GraphVariable var = graph_.variables[i];
            ImGui::PushID(static_cast<int>(i));
            graph::GraphVariable next = var;
            bool edited = false;
            ImGui::Button("::");
            if (ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload("GAMUT_GRAPH_VAR", var.name.data(), var.name.size());
                ImGui::Text("%s  (drop: Get, Ctrl: Get, Alt: Set)", var.name.c_str());
                ImGui::EndDragDropSource();
            }
            ImGui::SetItemTooltip("Drag onto the canvas to add Get or Set %s", var.name.c_str());
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110);
            if (ImGui::InputText("##name", &next.name)) edited = true;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::CalcTextSize("number").x + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f);
            const std::string type_name(graph::pin_type_name(var.type));
            if (ImGui::BeginCombo("##type", type_name.c_str())) {
                for (PinType t : kVariableTypes) {
                    const std::string n(graph::pin_type_name(t));
                    if (ImGui::Selectable(n.c_str(), t == var.type) && t != var.type) {
                        next.type = t;
                        next.default_value = type_default(t);
                        edited = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) remove = var.name;
            if (ImGui::Checkbox("Exposed", &next.exposed)) edited = true;
            ImGui::SetItemTooltip("Exposed variables are editable per entity in the Inspector");
            ImGui::SameLine();
            if (ImGui::SmallButton("Get")) {
                if (const auto id = graph_add_node("variable.get", (60.0f - graph_scroll_.x) / graph_zoom_, (60.0f - graph_scroll_.y) / graph_zoom_))
                    (void)graph_set_config(id, "variable", json::Value(var.name));
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Set")) {
                if (const auto id = graph_add_node("variable.set", (60.0f - graph_scroll_.x) / graph_zoom_, (60.0f - graph_scroll_.y) / graph_zoom_))
                    (void)graph_set_config(id, "variable", json::Value(var.name));
            }
            if (var.type != PinType::Entity && var.type != PinType::Any) {
                ImGui::SetNextItemWidth(-1);
                if (edit_literal("##default", var.type, next.default_value)) edited = true;
            }
            if (edited && !(next.name != var.name && graph_.variable(next.name))) (void)graph_update_variable(var.name, next);
            ImGui::Separator();
            ImGui::PopID();
        }
        if (remove) (void)graph_remove_variable(*remove);
        if (ImGui::Button("+ Variable")) {
            std::string name = "value";
            for (int i = 2; graph_.variable(name); ++i) name = std::format("value{}", i);
            (void)graph_add_variable({name, PinType::Number, json::Value(0.0), true});
        }
    }

    // Functions (ADR-0269): reusable sub-graphs called with Call nodes.
    if (!material) {
        ImGui::SeparatorText("Functions");
        std::optional<std::string> remove;
        for (std::size_t i = 0; i < graph_.functions.size(); ++i) {
            const graph::GraphFunction fn = graph_.functions[i];
            ImGui::PushID(std::format("fn{}", i).c_str());
            graph::GraphFunction next = fn;
            bool edited = false;
            ImGui::SetNextItemWidth(120);
            if (ImGui::InputText("##fname", &next.name)) edited = true;
            ImGui::SameLine();
            if (ImGui::SmallButton("Call")) {
                if (const auto id = graph_add_node("function.call", (60.0f - graph_scroll_.x) / graph_zoom_, (60.0f - graph_scroll_.y) / graph_zoom_))
                    (void)graph_set_config(id, "function", json::Value(fn.name));
            }
            ImGui::SetItemTooltip("Adds a node that runs this function");
            ImGui::SameLine();
            if (ImGui::SmallButton("Return")) {
                if (const auto id = graph_add_node("function.return", -graph_scroll_.x + 300, -graph_scroll_.y + 60))
                    (void)graph_set_config(id, "function", json::Value(fn.name));
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) remove = fn.name;
            // Parameters: name and type of each input and output.
            const auto edit_params = [&](const char* label, std::vector<graph::GraphParam>& params, bool inputs) {
                ImGui::TextDisabled("%s", label);
                std::optional<std::size_t> drop;
                for (std::size_t k = 0; k < params.size(); ++k) {
                    ImGui::PushID(static_cast<int>(k) + (inputs ? 0 : 1000));
                    ImGui::SetNextItemWidth(100);
                    if (ImGui::InputText("##pname", &params[k].name)) edited = true;
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::CalcTextSize("number").x + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f);
                    const std::string tn(graph::pin_type_name(params[k].type));
                    if (ImGui::BeginCombo("##ptype", tn.c_str())) {
                        for (PinType t : kVariableTypes) {
                            const std::string label_t(graph::pin_type_name(t));
                            if (ImGui::Selectable(label_t.c_str(), t == params[k].type) && t != params[k].type) {
                                params[k].type = t;
                                params[k].default_value = type_default(t);
                                edited = true;
                            }
                        }
                        ImGui::EndCombo();
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("x")) drop = k;
                    ImGui::PopID();
                }
                if (drop) {
                    params.erase(params.begin() + static_cast<std::ptrdiff_t>(*drop));
                    edited = true;
                }
                if (ImGui::SmallButton(inputs ? "+ Input" : "+ Output")) {
                    std::string pname = inputs ? "arg" : "result";
                    for (int k = 2; std::ranges::any_of(params, [&](const graph::GraphParam& p) { return p.name == pname; }); ++k)
                        pname = std::format("{}{}", inputs ? "arg" : "result", k);
                    params.push_back({pname, PinType::Number, json::Value(0.0)});
                    edited = true;
                }
            };
            ImGui::Indent();
            edit_params("Inputs", next.inputs, true);
            edit_params("Outputs", next.outputs, false);
            // Locals: fresh on every call; Get/Set Variable nodes inside the function use them.
            ImGui::TextDisabled("Local variables");
            std::optional<std::size_t> drop_local;
            for (std::size_t k = 0; k < next.locals.size(); ++k) {
                ImGui::PushID(static_cast<int>(k) + 2000);
                graph::GraphVariable& lv = next.locals[k];
                ImGui::SetNextItemWidth(100);
                if (ImGui::InputText("##lname", &lv.name)) edited = true;
                ImGui::SameLine();
                ImGui::SetNextItemWidth(ImGui::CalcTextSize("number").x + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f);
                const std::string tn(graph::pin_type_name(lv.type));
                if (ImGui::BeginCombo("##ltype", tn.c_str())) {
                    for (PinType t : kVariableTypes) {
                        const std::string label_t(graph::pin_type_name(t));
                        if (ImGui::Selectable(label_t.c_str(), t == lv.type) && t != lv.type) {
                            lv.type = t;
                            lv.default_value = type_default(t);
                            edited = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) drop_local = k;
                if (lv.type != PinType::Entity && lv.type != PinType::Any) {
                    ImGui::SetNextItemWidth(-1);
                    if (edit_literal("##ldefault", lv.type, lv.default_value)) edited = true;
                }
                ImGui::PopID();
            }
            if (drop_local) {
                next.locals.erase(next.locals.begin() + static_cast<std::ptrdiff_t>(*drop_local));
                edited = true;
            }
            if (ImGui::SmallButton("+ Local")) {
                std::string lname = "temp";
                for (int k = 2; std::ranges::any_of(next.locals, [&](const graph::GraphVariable& v) { return v.name == lname; }); ++k)
                    lname = std::format("temp{}", k);
                next.locals.push_back({lname, PinType::Number, json::Value(0.0), false});
                edited = true;
            }
            if (!next.locals.empty()) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Get##local")) {
                    if (const auto nid = graph_add_node("variable.get", (60.0f - graph_scroll_.x) / graph_zoom_, (60.0f - graph_scroll_.y) / graph_zoom_))
                        (void)graph_set_config(nid, "variable", json::Value(next.locals.back().name));
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Set##local")) {
                    if (const auto nid = graph_add_node("variable.set", (60.0f - graph_scroll_.x) / graph_zoom_, (60.0f - graph_scroll_.y) / graph_zoom_))
                        (void)graph_set_config(nid, "variable", json::Value(next.locals.back().name));
                }
            }
            ImGui::Unindent();
            if (edited && !(next.name != fn.name && graph_.function(next.name))) (void)graph_update_function(fn.name, next);
            ImGui::Separator();
            ImGui::PopID();
        }
        if (remove) (void)graph_remove_function(*remove);
        if (ImGui::Button("+ Function")) {
            std::string name = "my_function";
            for (int i = 2; graph_.function(name); ++i) name = std::format("my_function{}", i);
            (void)graph_add_function(name, -graph_scroll_.x + 60, -graph_scroll_.y + 260);
        }
    }

    // Comment frame being edited.
    if (graph::GraphComment* c = graph_comment_selected_ ? graph_.comment(graph_comment_selected_) : nullptr) {
        ImGui::SeparatorText("Comment");
        graph::GraphComment next = *c;
        bool edited = ImGui::InputTextMultiline("##frame_text", &next.text, ImVec2(-1, 60));
        edited |= ImGui::ColorEdit3("Color", next.color, ImGuiColorEditFlags_NoInputs);
        if (edited) (void)graph_update_comment(next.id, next);
        if (ImGui::Button("Delete Comment")) (void)graph_remove_comment(next.id);
    }

    // Paused in this graph: values of the pins in scope.
    if (!material && debug_stop_) {
        if (const std::uint32_t paused = graph_paused_node()) {
            ImGui::SeparatorText("Paused");
            ImGui::TextColored(ui::tokens::kWarning, "Stopped before node #%u", paused);
            ImGui::TextDisabled("Continue (F5) or step (F10) in the Script Debugger.");
            for (const auto& w : graph_watches()) {
                const std::string who = w.node ? std::format("#{} {}", w.node, w.pin) : w.pin;
                ImGui::Text("%s = %s", who.c_str(), w.value.c_str());
            }
        }
    }

    // Selected node.
    if (graph::GraphNode* n = graph_selected_ ? graph_.node(graph_selected_) : nullptr) {
        ImGui::SeparatorText("Node");
        const graph::NodeDesc* d = graph::find_node_desc(n->type);
        ImGui::Text("%s  #%u", node_title(*n).c_str(), n->id);
        ImGui::TextDisabled("%s", n->type.c_str());
        if (d && !d->tooltip.empty()) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextDisabled("%s", d->tooltip.c_str());
            ImGui::PopTextWrapPos();
        }
        const std::uint32_t id = n->id;
        if (d && (d->kind == NodeKind::GetVariable || d->kind == NodeKind::SetVariable)) {
            const std::string cur = n->config["variable"].as_string_or("");
            if (ImGui::BeginCombo("Variable", cur.empty() ? "(none)" : cur.c_str())) {
                for (const auto& v : graph_.variables)
                    if (ImGui::Selectable(v.name.c_str(), v.name == cur)) (void)graph_set_config(id, "variable", json::Value(v.name));
                for (const auto& f : graph_.functions)
                    for (const auto& v : f.locals) {
                        if (graph_.variable(v.name)) continue; // shadowed name: listed once above
                        const std::string label = std::format("{}  (local, {})", v.name, f.name);
                        if (ImGui::Selectable(label.c_str(), v.name == cur)) (void)graph_set_config(id, "variable", json::Value(v.name));
                    }
                ImGui::EndCombo();
            }
        }
        if (d && (d->kind == NodeKind::FunctionEntry || d->kind == NodeKind::FunctionReturn || d->kind == NodeKind::FunctionCall)) {
            const std::string cur = n->config["function"].as_string_or("");
            if (ImGui::BeginCombo("Function", cur.empty() ? "(none)" : cur.c_str())) {
                for (const auto& f : graph_.functions)
                    if (ImGui::Selectable(f.name.c_str(), f.name == cur)) (void)graph_set_config(id, "function", json::Value(f.name));
                ImGui::EndCombo();
            }
        }
        if (d && d->kind == NodeKind::CustomEvent && d->method.empty()) {
            std::string ev = n->config["event"].as_string_or("");
            if (ImGui::InputTextWithHint("Event", "event name", &ev)) (void)graph_set_config(id, "event", json::Value(ev));
            ImGui::SetItemTooltip("Runs when Send Event (or events.emit) sends this name to the entity");
        }
        if (n->type == "math.expression") {
            std::string formula(graph::math_expression_text(*n));
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputTextWithHint("##formula", "a * 2 + sin(b)", &formula)) (void)graph_set_config(id, "expression", json::Value(formula));
            ImGui::SetItemTooltip("Each name becomes an input pin. + - * / %% ^, brackets, pi, tau, e and abs, sign, floor, ceil, round, "
                                  "frac, sqrt, exp, log, pow, sin, cos, tan, asin, acos, atan, atan2, min, max, clamp, lerp, saturate, "
                                  "deg, rad");
            n = graph_.node(id);
            if (const auto m = graph::parse_math_expression(graph::math_expression_text(*n)); !m.ok())
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", m.error.c_str());
        }
        if (d && d->kind == NodeKind::Sequence) {
            int outputs = static_cast<int>(graph_.output_pins(*n).size());
            if (ImGui::SliderInt("Outputs", &outputs, 2, graph::kMaxSequenceOutputs)) (void)graph_set_config(id, "outputs", json::Value(outputs));
            ImGui::SetItemTooltip("How many paths the Sequence runs, top to bottom");
        }
        if (d && d->kind == NodeKind::Switch) {
            const bool text_cases = n->type == "flow.switch_string";
            json::Value cases = n->config["cases"].is_array() ? n->config["cases"] : json::Value(json::Array{});
            ImGui::SeparatorText("Cases");
            bool changed = false;
            std::optional<std::size_t> remove;
            for (std::size_t i = 0; i < cases.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                ImGui::SetNextItemWidth(-30);
                if (text_cases) {
                    std::string v(cases[i].as_string_or(""));
                    if (ImGui::InputText("##case", &v)) {
                        cases.as_array()[i] = json::Value(v);
                        changed = true;
                    }
                } else {
                    double v = cases[i].as_number();
                    if (ImGui::InputDouble("##case", &v, 1.0, 10.0, "%.6g")) {
                        cases.as_array()[i] = json::Value(v);
                        changed = true;
                    }
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) remove = i;
                ImGui::PopID();
            }
            if (remove) {
                cases.as_array().erase(cases.as_array().begin() + static_cast<std::ptrdiff_t>(*remove));
                changed = true;
            }
            if (cases.size() < graph::kMaxSwitchCases && ImGui::Button("+ Add Case")) {
                // Next free number, or "case N" text.
                if (text_cases) cases.as_array().push_back(json::Value(std::format("case {}", cases.size() + 1)));
                else {
                    double next = 0;
                    for (std::size_t i = 0; i < cases.size(); ++i) next = std::max(next, cases[i].as_number() + 1);
                    cases.as_array().push_back(json::Value(next));
                }
                changed = true;
            }
            if (changed) (void)graph_set_config(id, "cases", std::move(cases));
            n = graph_.node(id);
        }
        if (!material) {
            bool bp = n->breakpoint;
            if (ImGui::Checkbox("Breakpoint (F9)", &bp)) (void)graph_toggle_breakpoint(id);
        }
        for (const auto& pin : graph_.input_pins(*graph_.node(id))) {
            if (pin.type == PinType::Exec || pin_linked_in(graph_, id, pin.name)) continue;
            const json::Value* lit = graph_.node(id)->inputs.find(pin.name);
            json::Value v = lit ? *lit : pin.default_value;
            ImGui::PushID(pin.name.c_str());
            if (edit_literal(pin.name.c_str(), pin.type, v)) (void)graph_set_literal(id, pin.name, std::move(v));
            ImGui::PopID();
        }
        std::string comment = graph_.node(id)->comment;
        if (ImGui::InputTextWithHint("Comment", "notes", &comment)) {
            graph_begin_edit(std::format("comment:{}", id));
            graph_.node(id)->comment = comment;
            graph_end_edit();
        }
        if (ImGui::Button("Delete Node")) (void)graph_remove_node(id);
    }

    // Diagnostics.
    if (!graph_diags_.empty()) {
        ImGui::SeparatorText("Problems");
        for (std::size_t i = 0; i < graph_diags_.size(); ++i) {
            const GraphDiagnostic& d = graph_diags_[i];
            const ImVec4 col = d.severity == GraphDiagnostic::Severity::Error ? ui::tokens::kDanger : ui::tokens::kWarning;
            ImGui::PushID(static_cast<int>(i));
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            const std::string where = d.node ? std::format("#{} ", d.node) : std::string();
            ImGui::PushTextWrapPos(0);
            if (ImGui::Selectable((where + d.message).c_str(), d.node && d.node == graph_selected_) && d.node) {
                graph_focus_node(d.node);
            }
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
    }
}

void Editor::draw_graph_canvas() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImVec2 size = ImGui::GetContentRegionAvail();
    size.x = std::max(size.x, 50.0f);
    size.y = std::max(size.y, 50.0f);
    graph_canvas_size_ = {size.x, size.y};
    graph_canvas_origin_ = {p0.x, p0.y};
    if (graph_frame_pending_ > 0) {
        // A graph opens showing all of it (never above 100 %). Very large graphs stay readable at
        // 50 % with their top-left corner in view instead of shrinking to dots.
        --graph_frame_pending_;
        graph_frame(true);
        if (graph_zoom_ < 0.5f && !graph_.nodes.empty()) {
            float lo_x = 1e30f, lo_y = 1e30f;
            for (const auto& n : graph_.nodes) lo_x = std::min(lo_x, n.x), lo_y = std::min(lo_y, n.y);
            set_graph_zoom(0.5f);
            graph_scroll_ = {48.0f - lo_x * graph_zoom_, 48.0f - lo_y * graph_zoom_};
        }
    }
    const ImVec2 p1(p0.x + size.x, p0.y + size.y);
    ImGui::InvisibleButton("##canvas", size,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 mouse = io.MousePos;
    // A variable dragged from the side panel: Ctrl drops a Get, Alt a Set, otherwise a menu asks.
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("GAMUT_GRAPH_VAR")) {
            const std::string name(static_cast<const char*>(pl->Data), static_cast<std::size_t>(pl->DataSize));
            const float gx = (mouse.x - p0.x - graph_scroll_.x) / graph_zoom_, gy = (mouse.y - p0.y - graph_scroll_.y) / graph_zoom_;
            if (io.KeyCtrl) (void)graph_add_variable_node(name, false, gx, gy);
            else if (io.KeyAlt) (void)graph_add_variable_node(name, true, gx, gy);
            else {
                graph_drop_variable_ = name;
                graph_palette_pos_ = {gx, gy};
                ImGui::OpenPopup("##graph_drop_var");
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (ImGui::BeginPopup("##graph_drop_var")) {
        if (ImGui::MenuItem(std::format("Get {}", graph_drop_variable_).c_str()))
            (void)graph_add_variable_node(graph_drop_variable_, false, graph_palette_pos_.x, graph_palette_pos_.y);
        if (ImGui::MenuItem(std::format("Set {}", graph_drop_variable_).c_str()))
            (void)graph_add_variable_node(graph_drop_variable_, true, graph_palette_pos_.x, graph_palette_pos_.y);
        ImGui::EndPopup();
    }

    // Zoom about the cursor with the mouse wheel (Ctrl+wheel too, as in Blueprints).
    if (hovered && io.MouseWheel != 0.0f) {
        const float old_zoom = graph_zoom_;
        set_graph_zoom(graph_zoom_ * std::pow(1.15f, io.MouseWheel));
        const float k = graph_zoom_ / old_zoom;
        graph_scroll_.x = (mouse.x - p0.x) - ((mouse.x - p0.x) - graph_scroll_.x) * k;
        graph_scroll_.y = (mouse.y - p0.y) - ((mouse.y - p0.y) - graph_scroll_.y) * k;
    }
    const float Z = graph_zoom_;
    const ImVec2 origin(p0.x + graph_scroll_.x, p0.y + graph_scroll_.y);
    const auto to_screen = [&](float x, float y) { return ImVec2(origin.x + x * Z, origin.y + y * Z); };
    const auto to_graph = [&](ImVec2 s) { return math::Vec2{(s.x - origin.x) / Z, (s.y - origin.y) / Z}; };
    ImFont* font = ImGui::GetFont();
    const float font_size = ImGui::GetFontSize() * Z;
    const bool show_labels = Z >= 0.45f; // level of detail: far out, nodes show titles only
    const bool show_titles = Z >= 0.3f;
    const auto text_w = [&](const std::string& t) { return font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, t.c_str()).x; };
    const auto text = [&](ImVec2 at, ImU32 col, const std::string& t) { dl->AddText(font, font_size, at, col, t.c_str()); };
    const auto fit = [&](std::string label, float max_w) {
        if (text_w(label) <= max_w) return label;
        while (label.size() > 3 && text_w(label + "..") > max_w) label.pop_back();
        return label + "..";
    };

    dl->PushClipRect(p0, p1, true);
    dl->AddRectFilled(p0, p1, IM_COL32(28, 29, 33, 255));
    const float grid = 32.0f * Z;
    if (grid >= 8.0f) {
        int i = 0;
        const float start_x = std::fmod(graph_scroll_.x, grid * 4.0f) - grid * 4.0f;
        for (float x = start_x; x < size.x; x += grid, ++i)
            dl->AddLine(ImVec2(p0.x + x, p0.y), ImVec2(p0.x + x, p1.y), i % 4 == 0 ? IM_COL32(52, 53, 60, 255) : IM_COL32(40, 41, 47, 255));
        i = 0;
        const float start_y = std::fmod(graph_scroll_.y, grid * 4.0f) - grid * 4.0f;
        for (float y = start_y; y < size.y; y += grid, ++i)
            dl->AddLine(ImVec2(p0.x, p0.y + y), ImVec2(p1.x, p0.y + y), i % 4 == 0 ? IM_COL32(52, 53, 60, 255) : IM_COL32(40, 41, 47, 255));
    }
    const auto visible = [&](ImVec2 a, ImVec2 b) { return b.x >= p0.x && a.x <= p1.x && b.y >= p0.y && a.y <= p1.y; };

    // Comment frames, behind everything else.
    const float kFrameHeader = 26.0f * Z, kFrameGrip = 12.0f * Z;
    for (const auto& c : graph_.comments) {
        const ImVec2 a = to_screen(c.x, c.y), b = to_screen(c.x + c.width, c.y + c.height);
        if (!visible(a, b)) continue;
        const auto ch = [&](int i, float scale) { return static_cast<int>(std::clamp(c.color[i] * scale, 0.0f, 1.0f) * 255.0f); };
        dl->AddRectFilled(a, b, IM_COL32(ch(0, 1.0f), ch(1, 1.0f), ch(2, 1.0f), 70), 6.0f * Z);
        dl->AddRectFilled(a, ImVec2(b.x, a.y + kFrameHeader), IM_COL32(ch(0, 1.0f), ch(1, 1.0f), ch(2, 1.0f), 200), 6.0f * Z, ImDrawFlags_RoundTop);
        dl->AddRect(a, b, c.id == graph_comment_selected_ ? IM_COL32(255, 255, 255, 220) : IM_COL32(ch(0, 1.3f), ch(1, 1.3f), ch(2, 1.3f), 200),
                    6.0f * Z, c.id == graph_comment_selected_ ? 2.0f : 1.0f);
        // Far out the title grows so frames stay readable as a map of the graph.
        const float title_size = std::max(font_size, std::min(ImGui::GetFontSize() * 1.6f, 18.0f));
        std::string first = c.text.substr(0, c.text.find('\n'));
        while (first.size() > 3 && font->CalcTextSizeA(title_size, FLT_MAX, 0.0f, first.c_str()).x > (b.x - a.x) - 16) first = first.substr(0, first.size() - 3) + "..";
        dl->AddText(font, title_size, ImVec2(a.x + 8 * Z, a.y + 5 * Z), IM_COL32(245, 245, 245, 255), first.c_str());
        dl->AddTriangleFilled(ImVec2(b.x - kFrameGrip, b.y - 2), ImVec2(b.x - 2, b.y - kFrameGrip), ImVec2(b.x - 2, b.y - 2), IM_COL32(220, 220, 225, 140));
    }

    // Layout: node rectangles and pin positions in screen space.
    struct PinPos {
        std::string name;
        std::string label;
        PinType type;
        ImVec2 pos;
        json::Value def;
    };
    struct Layout {
        std::uint32_t id;
        ImVec2 min, max;
        bool knot{false};
        std::vector<PinPos> ins, outs;
    };
    std::vector<Layout> layouts;
    layouts.reserve(graph_.nodes.size());
    std::unordered_map<std::uint32_t, std::size_t> layout_of;
    layout_of.reserve(graph_.nodes.size());
    for (const auto& n : graph_.nodes) {
        Layout l{n.id, {}, {}, is_knot(n.type), {}, {}};
        const auto ins = graph_.input_pins(n);
        const auto outs = graph_.output_pins(n);
        const NodeBox box = node_box(graph_, n);
        l.min = to_screen(n.x, n.y);
        l.max = to_screen(n.x + box.w, n.y + box.h);
        for (const auto& p : ins) {
            const math::Vec2 off = pin_offset(graph_, n, p.name, false);
            l.ins.push_back({p.name, p.label, p.type, to_screen(n.x + off.x, n.y + off.y), p.default_value});
        }
        for (const auto& p : outs) {
            const math::Vec2 off = pin_offset(graph_, n, p.name, true);
            l.outs.push_back({p.name, p.label, p.type, to_screen(n.x + off.x, n.y + off.y), {}});
        }
        layout_of.emplace(n.id, layouts.size());
        layouts.push_back(std::move(l));
    }
    const auto find_layout = [&](std::uint32_t id) -> const Layout* {
        const auto it = layout_of.find(id);
        return it == layout_of.end() ? nullptr : &layouts[it->second];
    };
    const auto find_pin = [](const std::vector<PinPos>& pins, std::string_view name) -> const PinPos* {
        for (const auto& p : pins)
            if (p.name == name) return &p;
        return nullptr;
    };
    // Linked pins, computed once per frame instead of scanning every link for every pin.
    std::set<std::pair<std::uint32_t, std::string_view>> linked_in, linked_out;
    for (const auto& l : graph_.links) {
        linked_in.emplace(l.to_node, l.to_pin);
        linked_out.emplace(l.from_node, l.from_pin);
    }
    const auto bezier_points = [&](ImVec2 a, ImVec2 b) {
        const float dx = std::max(40.0f * Z, std::abs(b.x - a.x) * 0.5f);
        return std::array<ImVec2, 4>{a, ImVec2(a.x + dx, a.y), ImVec2(b.x - dx, b.y), b};
    };
    const auto bezier = [&](ImVec2 a, ImVec2 b, ImU32 col, float thickness) {
        const auto c = bezier_points(a, b);
        dl->AddBezierCubic(c[0], c[1], c[2], c[3], col, thickness * std::max(Z, 0.5f));
    };
    const auto near_bezier = [&](ImVec2 a, ImVec2 b, ImVec2 m, float tolerance) {
        const auto c = bezier_points(a, b);
        ImVec2 prev = a;
        for (int i = 1; i <= 24; ++i) {
            const float t = static_cast<float>(i) / 24.0f, u = 1.0f - t;
            const ImVec2 q(u * u * u * c[0].x + 3 * u * u * t * c[1].x + 3 * u * t * t * c[2].x + t * t * t * c[3].x,
                           u * u * u * c[0].y + 3 * u * u * t * c[1].y + 3 * u * t * t * c[2].y + t * t * t * c[3].y);
            const float vx = q.x - prev.x, vy = q.y - prev.y, len2 = vx * vx + vy * vy;
            const float s = len2 > 0 ? std::clamp(((m.x - prev.x) * vx + (m.y - prev.y) * vy) / len2, 0.0f, 1.0f) : 0.0f;
            if (std::hypot(prev.x + vx * s - m.x, prev.y + vy * s - m.y) <= tolerance) return true;
            prev = q;
        }
        return false;
    };
    const std::set<std::uint32_t> selected(graph_selection_.begin(), graph_selection_.end());

    // Nodes and pins under the mouse (computed before drawing so wires can highlight).
    struct Hit {
        std::uint32_t node{0};
        const PinPos* pin{nullptr};
        bool output{false};
    } hit;
    for (const auto& l : layouts) {
        const float r = (kPinRadius + 4.0f) * std::max(Z, 0.6f);
        for (const auto& p : l.ins)
            if (std::hypot(mouse.x - p.pos.x, mouse.y - p.pos.y) <= r) hit = {l.id, &p, false};
        for (const auto& p : l.outs)
            if (std::hypot(mouse.x - p.pos.x, mouse.y - p.pos.y) <= r) hit = {l.id, &p, true};
        if (!hit.pin && mouse.x >= l.min.x && mouse.x <= l.max.x && mouse.y >= l.min.y && mouse.y <= l.max.y) hit.node = l.id;
    }

    // Links.
    std::optional<graph::GraphLink> hovered_link;
    for (const auto& link : graph_.links) {
        const Layout* a = find_layout(link.from_node);
        const Layout* b = find_layout(link.to_node);
        const PinPos* pa = a ? find_pin(a->outs, link.from_pin) : nullptr;
        const PinPos* pb = b ? find_pin(b->ins, link.to_pin) : nullptr;
        if (!pa || !pb) continue;
        const float pad = std::max(40.0f * Z, std::abs(pb->pos.x - pa->pos.x) * 0.5f);
        if (!visible(ImVec2(std::min(pa->pos.x, pb->pos.x) - pad, std::min(pa->pos.y, pb->pos.y)),
                     ImVec2(std::max(pa->pos.x, pb->pos.x) + pad, std::max(pa->pos.y, pb->pos.y))))
            continue;
        const bool is_hovered = hovered && !hovered_link && !hit.pin && !hit.node && !graph_link_drag_ && !graph_node_drag_ &&
                                near_bezier(pa->pos, pb->pos, mouse, 5.0f);
        if (is_hovered) hovered_link = link;
        const bool touches_selection = selected.contains(link.from_node) || selected.contains(link.to_node);
        const float w = (pa->type == PinType::Exec ? 3.0f : 2.0f) + (is_hovered ? 2.0f : 0.0f) + (touches_selection ? 0.5f : 0.0f);
        bezier(pa->pos, pb->pos, is_hovered ? IM_COL32(255, 255, 255, 255) : pin_color(pa->type), w);
        // Exec links between nodes that just ran glow with the flow of execution.
        if (pa->type == PinType::Exec) {
            const float heat = std::min(graph_node_heat(link.from_node), graph_node_heat(link.to_node));
            if (heat > 0.01f) bezier(pa->pos, pb->pos, IM_COL32(255, 170, 40, static_cast<int>(heat * 230)), 4.0f);
        }
    }

    // Diagnostics per node (worst severity).
    std::map<std::uint32_t, GraphDiagnostic::Severity> node_problem;
    for (const auto& d : graph_diags_) {
        if (!d.node) continue;
        auto [it, inserted] = node_problem.emplace(d.node, d.severity);
        if (!inserted && d.severity == GraphDiagnostic::Severity::Error) it->second = d.severity;
    }

    // Stopped in this graph: the paused node and the values its locals hold.
    const std::uint32_t paused_node = debug_stop_ ? graph_paused_node() : 0;
    std::map<std::pair<std::uint32_t, std::string>, std::string> watch_values;
    if (paused_node)
        for (auto& w : graph_watches())
            if (w.node) watch_values[{w.node, w.pin}] = std::move(w.value);

    // Nodes.
    const float pin_r = kPinRadius * std::max(Z, 0.5f);
    for (const auto& l : layouts) {
        if (!visible(ImVec2(l.min.x - 20, l.min.y - 20), ImVec2(l.max.x + 200 * Z, l.max.y + 20))) continue;
        const graph::GraphNode* n = graph_.node(l.id);
        const graph::NodeDesc* d = graph::find_node_desc(n->type);
        const bool is_selected = selected.contains(l.id);
        if (l.knot) {
            const ImVec2 c((l.min.x + l.max.x) * 0.5f, (l.min.y + l.max.y) * 0.5f);
            const PinType t = l.outs.empty() ? PinType::Any : l.outs.front().type;
            dl->AddCircleFilled(c, 6.0f * std::max(Z, 0.6f), pin_color(t));
            if (is_selected) dl->AddCircle(c, 9.0f * std::max(Z, 0.6f), IM_COL32(255, 255, 255, 255), 0, 2.0f);
            if (const auto it = node_problem.find(l.id); it != node_problem.end())
                dl->AddCircle(c, 9.0f * std::max(Z, 0.6f), IM_COL32(240, 70, 60, 255), 0, 2.0f);
            continue;
        }
        const float rounding = 6.0f * Z, title_h = kTitleHeight * Z;
        if (const float heat = graph_node_heat(l.id); heat > 0.01f)
            dl->AddRect(ImVec2(l.min.x - 3, l.min.y - 3), ImVec2(l.max.x + 3, l.max.y + 3), IM_COL32(255, 170, 40, static_cast<int>(heat * 255)),
                        rounding + 2, 3.0f);
        dl->AddRectFilled(ImVec2(l.min.x + 3, l.min.y + 4), ImVec2(l.max.x + 3, l.max.y + 4), IM_COL32(0, 0, 0, 70), rounding); // shadow
        dl->AddRectFilled(l.min, l.max, IM_COL32(48, 50, 56, 240), rounding);
        dl->AddRectFilled(l.min, ImVec2(l.max.x, l.min.y + title_h), d ? category_color(d->category) : IM_COL32(120, 30, 30, 255), rounding,
                          ImDrawFlags_RoundTop);
        if (show_titles) text(ImVec2(l.min.x + 8 * Z, l.min.y + 4 * Z), IM_COL32(245, 245, 245, 255), fit(node_title(*n), l.max.x - l.min.x - 24 * Z));
        ImU32 border = IM_COL32(20, 20, 24, 255);
        float border_w = 1.0f;
        if (const auto it = node_problem.find(l.id); it != node_problem.end()) {
            border = it->second == GraphDiagnostic::Severity::Error ? IM_COL32(240, 70, 60, 255) : IM_COL32(240, 190, 60, 255);
            border_w = 2.0f;
        }
        if (is_selected) {
            border = l.id == graph_selected_ ? IM_COL32(255, 255, 255, 255) : IM_COL32(200, 215, 255, 230);
            border_w = 2.0f;
        }
        if (graph_error_ && graph_error_->node == l.id) {
            border = IM_COL32(255, 60, 50, 255);
            border_w = 3.0f;
        }
        if (l.id == paused_node) {
            border = IM_COL32(255, 215, 60, 255);
            border_w = 3.0f;
        }
        dl->AddRect(l.min, l.max, border, rounding, border_w);
        if (n->breakpoint) {
            const ImVec2 dot(l.max.x - 11 * Z, l.min.y + title_h * 0.5f);
            dl->AddCircleFilled(dot, 5.5f * Z, IM_COL32(225, 45, 45, 255));
            dl->AddCircle(dot, 5.5f * Z, IM_COL32(20, 20, 24, 255), 0, 1.0f);
        }
        if (!n->comment.empty() && show_labels) // a note bubble above the node, as in Blueprints
            text(ImVec2(l.min.x + 4 * Z, l.min.y - font_size - 4 * Z), IM_COL32(200, 200, 170, 220), fit(n->comment, (l.max.x - l.min.x) * 1.5f));
        if (l.id == paused_node) // the arrow of a source debugger's current line
            dl->AddTriangleFilled(ImVec2(l.min.x - 14, l.min.y + 4), ImVec2(l.min.x - 14, l.min.y + 18), ImVec2(l.min.x - 4, l.min.y + 11),
                                  IM_COL32(255, 215, 60, 255));
        const float node_w = l.max.x - l.min.x;
        for (std::size_t row = 0; row < l.ins.size(); ++row) {
            const PinPos& p = l.ins[row];
            const bool linked = linked_in.contains({l.id, p.name});
            if (p.type == PinType::Exec) { // exec pins are arrows, data pins circles
                const ImVec2 c = p.pos;
                const float r = pin_r * 1.1f;
                const ImVec2 a(c.x - r, c.y - r), b(c.x - r, c.y + r), e(c.x + r, c.y);
                if (linked) dl->AddTriangleFilled(a, b, e, pin_color(p.type));
                else dl->AddTriangle(a, b, e, pin_color(p.type), 1.5f);
            } else if (linked) dl->AddCircleFilled(p.pos, pin_r, pin_color(p.type));
            else dl->AddCircle(p.pos, pin_r, pin_color(p.type), 0, 1.5f);
            if (!show_labels) continue;
            std::string label = p.label.empty() ? p.name : p.label;
            if (!linked && p.type != PinType::Exec) {
                const json::Value* lit = n->inputs.find(p.name);
                const std::string literal_text = short_literal(lit ? *lit : p.def);
                if (!literal_text.empty()) label += " " + literal_text;
            }
            // Colour literals show a swatch; labels sharing a row with an output stay in their half.
            const json::Value* lit = linked ? nullptr : n->inputs.find(p.name);
            const json::Value& value = lit ? *lit : p.def;
            float swatch = 0.0f;
            if (!linked && (p.type == PinType::Vec4 || p.type == PinType::Vector) && value.is_array() &&
                (p.name.find("color") != std::string::npos || p.name == "emissive")) {
                label = p.name;
                swatch = 14.0f * Z;
            }
            float max_w = node_w - 24.0f * Z - swatch;
            if (row < l.outs.size()) max_w = node_w * 0.5f - 14.0f * Z - swatch;
            label = fit(label, max_w);
            text(ImVec2(p.pos.x + 9 * Z, p.pos.y - font_size * 0.5f), IM_COL32(210, 210, 215, 255), label);
            if (swatch > 0.0f) {
                const float x = p.pos.x + 13 * Z + text_w(label);
                const auto c = [&](std::size_t i) {
                    return static_cast<int>(std::clamp(i < value.size() ? value[i].as_float(0.0f) : 1.0f, 0.0f, 1.0f) * 255.0f);
                };
                dl->AddRectFilled(ImVec2(x, p.pos.y - 5 * Z), ImVec2(x + 12 * Z, p.pos.y + 5 * Z), IM_COL32(c(0), c(1), c(2), 255), 2.0f);
                dl->AddRect(ImVec2(x, p.pos.y - 5 * Z), ImVec2(x + 12 * Z, p.pos.y + 5 * Z), IM_COL32(20, 20, 24, 255), 2.0f);
            }
        }
        for (const auto& p : l.outs) {
            const bool linked = linked_out.contains({l.id, p.name});
            if (p.type == PinType::Exec) {
                const ImVec2 c = p.pos;
                const float r = pin_r * 1.1f;
                const ImVec2 a(c.x - r, c.y - r), b(c.x - r, c.y + r), e(c.x + r, c.y);
                if (linked) dl->AddTriangleFilled(a, b, e, pin_color(p.type));
                else dl->AddTriangle(a, b, e, pin_color(p.type), 1.5f);
            } else if (linked) dl->AddCircleFilled(p.pos, pin_r, pin_color(p.type));
            else dl->AddCircle(p.pos, pin_r, pin_color(p.type), 0, 1.5f);
            if (show_labels) {
                const std::string label = fit(p.label.empty() ? p.name : p.label, node_w * 0.5f - 14.0f * Z);
                text(ImVec2(p.pos.x - 9 * Z - text_w(label), p.pos.y - font_size * 0.5f), IM_COL32(210, 210, 215, 255), label);
            }
            if (const auto w = watch_values.find({l.id, p.name}); w != watch_values.end()) {
                std::string value = w->second;
                if (value.size() > 24) value = value.substr(0, 22) + "..";
                const ImVec2 ws = ImGui::CalcTextSize(value.c_str());
                const ImVec2 at(p.pos.x + 10, p.pos.y - 8);
                dl->AddRectFilled(ImVec2(at.x - 3, at.y - 1), ImVec2(at.x + ws.x + 3, at.y + ws.y + 1), IM_COL32(30, 30, 20, 230), 3.0f);
                dl->AddText(at, IM_COL32(255, 215, 60, 255), value.c_str());
            }
        }
    }

    // Comment frames under the mouse (nodes and pins win). The topmost (last) frame is hit first.
    std::uint32_t frame_hit = 0;
    bool frame_header = false, frame_grip = false;
    if (!hit.pin && !hit.node && !hovered_link)
        for (auto it = graph_.comments.rbegin(); it != graph_.comments.rend(); ++it) {
            const ImVec2 a = to_screen(it->x, it->y), b = to_screen(it->x + it->width, it->y + it->height);
            if (mouse.x < a.x || mouse.x > b.x || mouse.y < a.y || mouse.y > b.y) continue;
            frame_hit = it->id;
            frame_header = mouse.y <= a.y + kFrameHeader;
            frame_grip = mouse.x >= b.x - kFrameGrip - 4 && mouse.y >= b.y - kFrameGrip - 4;
            break;
        }

    // Link being dragged; the pin it would land on lights up when compatible.
    if (graph_link_drag_) {
        const Layout* l = find_layout(graph_link_drag_->node);
        const PinPos* p = l ? find_pin(graph_link_drag_->output ? l->outs : l->ins, graph_link_drag_->pin) : nullptr;
        if (p) {
            if (graph_link_drag_->output) bezier(p->pos, mouse, pin_color(p->type), 2.0f);
            else bezier(mouse, p->pos, pin_color(p->type), 2.0f);
            if (hit.pin && hit.output != graph_link_drag_->output) {
                const bool ok = graph_link_drag_->output ? graph::pin_types_compatible(p->type, hit.pin->type, graph_.domain)
                                                         : graph::pin_types_compatible(hit.pin->type, p->type, graph_.domain);
                dl->AddCircle(hit.pin->pos, pin_r + 4, ok ? IM_COL32(120, 230, 120, 255) : IM_COL32(240, 70, 60, 255), 0, 2.0f);
                ImGui::SetTooltip("%s", ok ? "Connect" : std::format("Cannot connect {} to {}", graph::pin_type_name(p->type),
                                                                     graph::pin_type_name(hit.pin->type)).c_str());
            }
        }
    }

    // Marquee selection rectangle.
    if (graph_box_start_) {
        const ImVec2 a = to_screen(graph_box_start_->x, graph_box_start_->y);
        dl->AddRectFilled(ImVec2(std::min(a.x, mouse.x), std::min(a.y, mouse.y)), ImVec2(std::max(a.x, mouse.x), std::max(a.y, mouse.y)),
                          IM_COL32(120, 160, 255, 40));
        dl->AddRect(ImVec2(std::min(a.x, mouse.x), std::min(a.y, mouse.y)), ImVec2(std::max(a.x, mouse.x), std::max(a.y, mouse.y)),
                    IM_COL32(150, 180, 255, 200));
    }

    // Minimap: the whole graph in the bottom-right corner; click or drag in it to move the view.
    bool in_minimap = false;
    float mm_lo_x = 1e30f, mm_lo_y = 1e30f, mm_hi_x = -1e30f, mm_hi_y = -1e30f;
    for (const auto& n : graph_.nodes) {
        const NodeBox b = node_box(graph_, n);
        mm_lo_x = std::min(mm_lo_x, n.x), mm_lo_y = std::min(mm_lo_y, n.y);
        mm_hi_x = std::max(mm_hi_x, n.x + b.w), mm_hi_y = std::max(mm_hi_y, n.y + b.h);
    }
    const math::Vec2 view0 = to_graph(p0), view1 = to_graph(p1);
    // The minimap only appears when part of the graph is off screen, and scales with the canvas,
    // so it never covers nodes on a small canvas where everything is already visible.
    const bool all_visible = mm_lo_x >= view0.x && mm_lo_y >= view0.y && mm_hi_x <= view1.x && mm_hi_y <= view1.y;
    if (graph_show_minimap_ && !graph_.nodes.empty() && !all_visible && size.x > 420 && size.y > 280) {
        float lo_x = std::min(mm_lo_x, view0.x), lo_y = std::min(mm_lo_y, view0.y);
        float hi_x = std::max(mm_hi_x, view1.x), hi_y = std::max(mm_hi_y, view1.y);
        const float mm_w = std::clamp(size.x * 0.2f, 120.0f, 240.0f);
        const ImVec2 mm_size(mm_w, mm_w * 0.62f);
        const ImVec2 m0(p1.x - mm_size.x - 10, p1.y - mm_size.y - 10), m1(p1.x - 10, p1.y - 10);
        const float k = std::min(mm_size.x / std::max(hi_x - lo_x, 1.0f), mm_size.y / std::max(hi_y - lo_y, 1.0f));
        const auto mm = [&](float x, float y) { return ImVec2(m0.x + (x - lo_x) * k, m0.y + (y - lo_y) * k); };
        dl->AddRectFilled(m0, m1, IM_COL32(18, 19, 22, 220), 4.0f);
        for (const auto& c : graph_.comments)
            dl->AddRectFilled(mm(c.x, c.y), mm(c.x + c.width, c.y + c.height),
                              IM_COL32(static_cast<int>(c.color[0] * 255), static_cast<int>(c.color[1] * 255), static_cast<int>(c.color[2] * 255), 90));
        for (const auto& n : graph_.nodes) {
            const NodeBox b = node_box(graph_, n);
            const graph::NodeDesc* d = graph::find_node_desc(n.type);
            dl->AddRectFilled(mm(n.x, n.y), mm(n.x + b.w, n.y + b.h), selected.contains(n.id) ? IM_COL32(255, 255, 255, 255)
                                                                                              : (d ? category_color(d->category) : IM_COL32(150, 40, 40, 255)));
        }
        dl->AddRect(mm(view0.x, view0.y), mm(view1.x, view1.y), IM_COL32(255, 255, 255, 180));
        dl->AddRect(m0, m1, IM_COL32(70, 72, 80, 255), 4.0f);
        in_minimap = mouse.x >= m0.x && mouse.x <= m1.x && mouse.y >= m0.y && mouse.y <= m1.y;
        if (hovered && in_minimap && ImGui::IsMouseDown(ImGuiMouseButton_Left) && !graph_node_drag_ && !graph_link_drag_ && !graph_box_start_ &&
            !graph_comment_drag_ && !graph_comment_resize_) {
            const float gx = lo_x + (mouse.x - m0.x) / k, gy = lo_y + (mouse.y - m0.y) / k;
            graph_scroll_ = {size.x * 0.5f - gx * Z, size.y * 0.5f - gy * Z};
        }
    }
    // Zoom readout.
    if (std::abs(Z - 1.0f) > 0.01f) {
        const std::string zoom_text = std::format("{:.0f}%", Z * 100.0f);
        dl->AddText(ImVec2(p0.x + 8, p1.y - ImGui::GetFontSize() - 6), IM_COL32(160, 160, 170, 200), zoom_text.c_str());
    }
    dl->PopClipRect();

    // Tooltip: node description and its problems.
    if (hovered && !graph_link_drag_ && !graph_node_drag_ && !graph_box_start_ && hit.node && !hit.pin) {
        const graph::GraphNode* n = graph_.node(hit.node);
        const graph::NodeDesc* d = graph::find_node_desc(n->type);
        std::string tip = d ? d->tooltip : "unknown node type " + n->type;
        if (!n->comment.empty()) tip += "\n" + n->comment;
        if (graph_live_ || graph_node_runs(hit.node)) tip += std::format("\nRuns: {}", graph_node_runs(hit.node));
        if (graph_error_ && graph_error_->node == hit.node) tip += "\nRuntime error: " + graph_error_->message;
        for (const auto& diag : graph_diags_)
            if (diag.node == hit.node) tip += "\n- " + diag.message;
        if (!tip.empty()) ImGui::SetTooltip("%s", tip.c_str());
    } else if (hovered && hit.pin && !graph_link_drag_) {
        ImGui::SetTooltip("%s : %s\nDrag to connect. Alt+click breaks its links%s", hit.pin->name.c_str(),
                          std::string(graph::pin_type_name(hit.pin->type)).c_str(),
                          hit.output ? "" : ", Ctrl+drag moves its link");
    } else if (hovered && hovered_link && !graph_box_start_) {
        ImGui::SetTooltip("Double-click: add a reroute knot\nAlt+click: delete this link");
    }

    // Interaction.
    const bool ctrl = io.KeyCtrl, shift = io.KeyShift, alt = io.KeyAlt;
    if (hovered && !in_minimap && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hovered_link && !hit.node && !hit.pin) {
        const math::Vec2 g = to_graph(mouse);
        (void)graph_insert_reroute(*hovered_link, g.x, g.y);
    } else if (hovered && !in_minimap && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        if (hit.pin && alt) {
            (void)graph_break_pin_links(hit.node, hit.pin->name, hit.output);
        } else if (hit.pin && ctrl && !hit.output && linked_in.contains({hit.node, hit.pin->name})) {
            // Pick the link up from this input and carry it to another one.
            for (const auto& l : graph_.links)
                if (l.to_node == hit.node && l.to_pin == hit.pin->name) {
                    graph_link_drag_ = GraphPinDrag{l.from_node, l.from_pin, true};
                    break;
                }
            (void)graph_disconnect(hit.node, hit.pin->name);
        } else if (hit.pin) {
            graph_link_drag_ = GraphPinDrag{hit.node, hit.pin->name, hit.output};
        } else if (hit.node) {
            graph_comment_selected_ = 0;
            if (ctrl || shift) {
                if (selected.contains(hit.node) && ctrl) { // Ctrl toggles, Shift adds
                    std::vector<std::uint32_t> next = graph_selection_;
                    std::erase(next, hit.node);
                    graph_select(std::move(next));
                } else {
                    std::vector<std::uint32_t> next = graph_selection_;
                    next.insert(next.begin(), hit.node);
                    graph_select(std::move(next));
                }
            } else if (!selected.contains(hit.node)) {
                graph_set_primary(hit.node);
            } else {
                std::vector<std::uint32_t> next = graph_selection_; // keep the group, make this one primary
                std::erase(next, hit.node);
                next.insert(next.begin(), hit.node);
                graph_select(std::move(next));
            }
            if (std::ranges::find(graph_selection_, hit.node) != graph_selection_.end()) {
                graph_begin_edit();
                graph_node_drag_ = true;
                graph_node_moved_ = false;
            }
        } else if (hovered_link && alt) {
            graph_begin_edit();
            std::erase(graph_.links, *hovered_link);
            graph_end_edit();
        } else if (frame_hit && (frame_grip || frame_header)) {
            graph_set_primary(0);
            graph_comment_selected_ = frame_hit;
            graph_begin_edit();
            graph_comment_moved_ = false;
            graph_comment_drag_nodes_.clear();
            if (frame_grip) {
                graph_comment_resize_ = frame_hit;
            } else if (const graph::GraphComment* c = graph_.comment(frame_hit)) {
                graph_comment_drag_ = frame_hit;
                // Nodes fully inside the frame move with it.
                for (const auto& n : graph_.nodes) {
                    const NodeBox b = node_box(graph_, n);
                    if (n.x >= c->x && n.y >= c->y && n.x + b.w <= c->x + c->width && n.y + b.h <= c->y + c->height)
                        graph_comment_drag_nodes_.push_back(n.id);
                }
            }
        } else {
            // Empty canvas (or a frame's body): start a marquee. Ctrl/Shift add to the selection.
            if (frame_hit) graph_comment_selected_ = frame_hit;
            else graph_comment_selected_ = 0;
            graph_box_start_ = to_graph(mouse);
            graph_box_additive_ = ctrl || shift;
            graph_box_base_ = graph_box_additive_ ? graph_selection_ : std::vector<std::uint32_t>{};
            if (!graph_box_additive_) graph_set_primary(0);
        }
    }
    if (graph_box_start_ && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const math::Vec2 g = to_graph(mouse);
        std::vector<std::uint32_t> next = graph_box_base_;
        for (const std::uint32_t id : graph_nodes_in_rect(graph_box_start_->x, graph_box_start_->y, g.x, g.y)) next.push_back(id);
        const std::uint32_t comment = graph_comment_selected_;
        graph_select(std::move(next));
        if (graph_selection_.empty()) graph_comment_selected_ = comment;
    }
    if ((graph_comment_drag_ || graph_comment_resize_) && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
        if (graph::GraphComment* c = graph_.comment(graph_comment_drag_ ? *graph_comment_drag_ : *graph_comment_resize_)) {
            const float dx = io.MouseDelta.x / Z, dy = io.MouseDelta.y / Z;
            if (graph_comment_drag_) {
                c->x += dx;
                c->y += dy;
                for (const std::uint32_t id : graph_comment_drag_nodes_)
                    if (graph::GraphNode* n = graph_.node(id)) n->x += dx, n->y += dy;
            } else {
                c->width = std::max(80.0f, c->width + dx);
                c->height = std::max(60.0f, c->height + dy);
            }
            graph_comment_moved_ = true;
        }
    }
    if ((graph_comment_drag_ || graph_comment_resize_) && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        if (graph_comment_moved_) {
            if (graph::GraphComment* c = graph_.comment(graph_comment_drag_ ? *graph_comment_drag_ : *graph_comment_resize_)) {
                const float ox = c->x, oy = c->y;
                c->x = std::round(c->x / 8.0f) * 8.0f, c->y = std::round(c->y / 8.0f) * 8.0f;
                c->width = std::round(c->width / 8.0f) * 8.0f, c->height = std::round(c->height / 8.0f) * 8.0f;
                for (const std::uint32_t id : graph_comment_drag_nodes_) // keep the contents where the frame put them
                    if (graph::GraphNode* n = graph_.node(id)) n->x += c->x - ox, n->y += c->y - oy;
            }
            graph_end_edit();
        } else if (!graph_undo_.empty()) {
            graph_undo_.pop_back();
        }
        graph_edit_key_.clear();
        graph_comment_drag_.reset();
        graph_comment_resize_.reset();
        graph_comment_drag_nodes_.clear();
    }
    if (graph_node_drag_ && ImGui::IsMouseDown(ImGuiMouseButton_Left) && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
        for (const std::uint32_t id : graph_selection_)
            if (graph::GraphNode* n = graph_.node(id)) {
                n->x += io.MouseDelta.x / Z;
                n->y += io.MouseDelta.y / Z;
                graph_node_moved_ = true;
            }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        graph_box_start_.reset();
        if (graph_node_drag_) {
            graph_node_drag_ = false;
            if (graph_node_moved_) {
                // Snap the dragged node to the grid's quarter cells and move the rest of the group
                // by the same amount, so their layout is kept.
                if (const graph::GraphNode* primary = graph_.node(graph_selected_)) {
                    const float sx = std::round(primary->x / 8.0f) * 8.0f - primary->x, sy = std::round(primary->y / 8.0f) * 8.0f - primary->y;
                    for (const std::uint32_t id : graph_selection_)
                        if (graph::GraphNode* n = graph_.node(id)) n->x += sx, n->y += sy;
                }
                graph_end_edit();
            } else if (!graph_undo_.empty()) {
                graph_undo_.pop_back(); // a click without a move is not an edit
            }
            graph_edit_key_.clear();
        }
        if (graph_link_drag_) {
            const GraphPinDrag from = *graph_link_drag_;
            graph_link_drag_.reset();
            if (hit.pin && hit.output != from.output) {
                if (from.output) (void)graph_connect(from.node, from.pin, hit.node, hit.pin->name);
                else (void)graph_connect(hit.node, hit.pin->name, from.node, from.pin);
            } else if (!hit.pin && !hit.node && hovered) {
                // Dropped on empty canvas: pick a node to link to.
                graph_palette_link_ = from;
                const math::Vec2 g = to_graph(mouse);
                graph_palette_pos_ = g;
                graph_palette_search_.clear();
                graph_palette_index_ = 0;
                ImGui::OpenPopup("##graph_palette");
            }
        }
    }
    // Pan with the right or middle mouse button.
    if (ImGui::IsItemActive() && (ImGui::IsMouseDragging(ImGuiMouseButton_Right, 2.0f) || ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 2.0f))) {
        graph_scroll_.x += io.MouseDelta.x;
        graph_scroll_.y += io.MouseDelta.y;
    }
    const auto open_palette = [&] {
        graph_palette_link_.reset();
        graph_palette_pos_ = to_graph(mouse);
        graph_palette_search_.clear();
        graph_palette_index_ = 0;
        ImGui::OpenPopup("##graph_palette");
    };
    if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
        const ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Right, 0.0f);
        if (std::abs(drag.x) + std::abs(drag.y) < 4.0f) {
            if (hit.pin) {
                graph_menu_pin_node_ = hit.node;
                graph_menu_pin_ = hit.pin->name;
                graph_menu_pin_output_ = hit.output;
                ImGui::OpenPopup("##graph_pin_menu");
            } else if (hit.node) {
                if (!selected.contains(hit.node)) graph_set_primary(hit.node);
                ImGui::OpenPopup("##graph_node_menu");
            } else if (hovered_link) {
                graph_menu_link_ = *hovered_link;
                graph_palette_pos_ = to_graph(mouse);
                ImGui::OpenPopup("##graph_link_menu");
            } else if (frame_hit && frame_header) {
                graph_comment_selected_ = frame_hit;
                ImGui::OpenPopup("##graph_frame_menu");
            } else {
                open_palette();
            }
        }
    }
    // Tab or Space over the canvas opens the node search at the cursor (Unity/Blender habit).
    if (hovered && !io.WantTextInput && (ImGui::IsKeyPressed(ImGuiKey_Tab, false) || ImGui::IsKeyPressed(ImGuiKey_Space, false))) open_palette();

    if (ImGui::BeginPopup("##graph_node_menu")) {
        const std::size_t count = graph_selection_.size();
        if (count > 1) ImGui::TextDisabled("%zu nodes", count);
        if (ImGui::MenuItem("Copy", "Ctrl+C")) ImGui::SetClipboardText(graph_copy_selection().c_str());
        if (ImGui::MenuItem("Cut", "Ctrl+X")) {
            ImGui::SetClipboardText(graph_copy_selection().c_str());
            (void)graph_delete_selection();
        }
        if (ImGui::MenuItem("Duplicate", "Ctrl+D")) (void)graph_duplicate_selection();
        if (ImGui::MenuItem(count > 1 ? "Delete Nodes" : "Delete", "Del")) (void)graph_delete_selection();
        ImGui::Separator();
        if (graph_.domain == graph::GraphDomain::Script && count == 1 && ImGui::MenuItem("Toggle Breakpoint", "F9"))
            (void)graph_toggle_breakpoint(graph_selected_);
        if (ImGui::MenuItem("Add Comment Around", "C")) (void)graph_add_comment_around(graph_selection_);
        if (graph_.domain == graph::GraphDomain::Script && ImGui::MenuItem("Collapse to Function")) {
            std::string why;
            if (const auto call = graph_collapse_to_function({}, &why)) {
                notify(std::format("Made function {}; rename it in the side panel", graph_.node(call)->config["function"].as_string_or("")));
            } else {
                notify("Cannot collapse to a function: " + why, true);
            }
        }
        ImGui::SetItemTooltip("Move the selected nodes into a new function and call it from here (one undo step)");
        if (ImGui::MenuItem("Straighten Connections", "Q")) (void)graph_straighten_selection();
        if (ImGui::BeginMenu("Align", count > 1)) {
            if (ImGui::MenuItem("Left", "Shift+A")) (void)graph_align_selection(GraphAlign::Left);
            if (ImGui::MenuItem("Right", "Shift+D")) (void)graph_align_selection(GraphAlign::Right);
            if (ImGui::MenuItem("Top", "Shift+W")) (void)graph_align_selection(GraphAlign::Top);
            if (ImGui::MenuItem("Bottom", "Shift+S")) (void)graph_align_selection(GraphAlign::Bottom);
            if (ImGui::MenuItem("Center Horizontally")) (void)graph_align_selection(GraphAlign::CenterX);
            if (ImGui::MenuItem("Center Vertically")) (void)graph_align_selection(GraphAlign::CenterY);
            ImGui::Separator();
            if (ImGui::MenuItem("Distribute Horizontally", nullptr, false, count > 2)) (void)graph_distribute_selection(true);
            if (ImGui::MenuItem("Distribute Vertically", nullptr, false, count > 2)) (void)graph_distribute_selection(false);
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Disconnect All")) {
            const std::set<std::uint32_t> ids(graph_selection_.begin(), graph_selection_.end());
            graph_begin_edit();
            std::erase_if(graph_.links, [&](const graph::GraphLink& l) { return ids.contains(l.from_node) || ids.contains(l.to_node); });
            graph_end_edit();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##graph_link_menu")) {
        if (graph_.domain == graph::GraphDomain::Script && ImGui::MenuItem("Add Reroute Knot"))
            (void)graph_insert_reroute(graph_menu_link_, graph_palette_pos_.x, graph_palette_pos_.y);
        if (ImGui::MenuItem("Delete Link")) {
            graph_begin_edit();
            std::erase(graph_.links, graph_menu_link_);
            graph_end_edit();
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##graph_pin_menu")) {
        ImGui::TextDisabled("%s", graph_menu_pin_.c_str());
        const bool linked = std::ranges::any_of(graph_.links, [&](const graph::GraphLink& l) {
            return graph_menu_pin_output_ ? (l.from_node == graph_menu_pin_node_ && l.from_pin == graph_menu_pin_)
                                          : (l.to_node == graph_menu_pin_node_ && l.to_pin == graph_menu_pin_);
        });
        if (ImGui::MenuItem("Break Links", "Alt+Click", false, linked))
            (void)graph_break_pin_links(graph_menu_pin_node_, graph_menu_pin_, graph_menu_pin_output_);
        if (graph_.domain == graph::GraphDomain::Script && ImGui::MenuItem("Promote to Variable"))
            (void)graph_promote_to_variable(graph_menu_pin_node_, graph_menu_pin_, graph_menu_pin_output_);
        ImGui::SetItemTooltip("Make a graph variable from this pin and wire a Get (inputs) or Set (outputs) node to it");
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##graph_frame_menu")) {
        if (ImGui::MenuItem("Delete Comment")) (void)graph_remove_comment(graph_comment_selected_);
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("##graph_palette")) {
        if (!graph_palette_link_) {
            if (ImGui::MenuItem("Add Comment Here"))
                (void)graph_add_comment("Comment", std::round(graph_palette_pos_.x / 8.0f) * 8.0f, std::round(graph_palette_pos_.y / 8.0f) * 8.0f,
                                        320.0f, 200.0f);
            const char* clip = ImGui::GetClipboardText();
            if (clip && std::string_view(clip).find(kClipboardKey) != std::string_view::npos && ImGui::MenuItem("Paste Here", "Ctrl+V"))
                (void)graph_paste(clip, graph_palette_pos_.x, graph_palette_pos_.y);
            ImGui::Separator();
        }
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(260);
        if (ImGui::InputTextWithHint("##search", "search nodes (Enter adds the highlighted one)", &graph_palette_search_)) graph_palette_index_ = 0;
        // With a pending link, only nodes with a compatible pin are offered.
        PinType link_type = PinType::Any;
        if (graph_palette_link_) {
            if (const graph::GraphNode* src = graph_.node(graph_palette_link_->node)) {
                const auto pins = graph_palette_link_->output ? graph_.output_pins(*src) : graph_.input_pins(*src);
                for (const auto& p : pins)
                    if (p.name == graph_palette_link_->pin) link_type = p.type;
            }
        }
        const auto compatible_pin = [&](const graph::NodeDesc& d) -> std::string {
            if (!graph_palette_link_) return {};
            const auto& pins = graph_palette_link_->output ? d.inputs : d.outputs;
            for (const auto& p : pins) {
                const bool ok = graph_palette_link_->output ? graph::pin_types_compatible(link_type, p.type, graph_.domain)
                                                            : graph::pin_types_compatible(p.type, link_type, graph_.domain);
                if (ok) return p.name;
            }
            return {};
        };
        std::string picked;
        int shown = 0;
        if (!graph_palette_search_.empty()) {
            // Ranked search results; Up/Down move the highlight and Enter picks it.
            std::vector<const graph::NodeDesc*> results;
            for (const graph::NodeDesc* d : graph_search_nodes(graph_palette_search_))
                if (!graph_palette_link_ || !compatible_pin(*d).empty()) results.push_back(d);
            const int count = static_cast<int>(results.size());
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) graph_palette_index_ = std::min(graph_palette_index_ + 1, count - 1);
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) graph_palette_index_ = std::max(graph_palette_index_ - 1, 0);
            graph_palette_index_ = std::clamp(graph_palette_index_, 0, std::max(count - 1, 0));
            if (count && (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)))
                picked = results[static_cast<std::size_t>(graph_palette_index_)]->type;
            ImGui::BeginChild("##palette_results", ImVec2(320, std::min(18, std::max(count, 1)) * ImGui::GetTextLineHeightWithSpacing() + 8));
            for (int i = 0; i < count; ++i) {
                const graph::NodeDesc& d = *results[static_cast<std::size_t>(i)];
                ImGui::PushID(i);
                const bool highlighted = i == graph_palette_index_;
                if (ImGui::Selectable(std::format("{}  ({})", d.title, d.category).c_str(), highlighted)) picked = d.type;
                if (highlighted && (ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_UpArrow))) ImGui::SetScrollHereY();
                if (!d.tooltip.empty()) ImGui::SetItemTooltip("%s", d.tooltip.c_str());
                ImGui::PopID();
            }
            ImGui::EndChild();
            shown = count;
        } else {
            // The library lists nodes roughly by category; group them so each category menu appears once.
            std::vector<std::string> cats;
            for (const auto& d : graph::node_library(graph_.domain))
                if (std::ranges::find(cats, d.category) == cats.end()) cats.push_back(d.category);
            for (const auto& cat : cats) {
                bool open = false, any = false;
                for (const auto& d : graph::node_library(graph_.domain)) {
                    if (d.category != cat || (graph_palette_link_ && compatible_pin(d).empty())) continue;
                    if (!any) {
                        any = true;
                        open = ImGui::BeginMenu(cat.c_str());
                    }
                    ++shown;
                    if (open) {
                        if (ImGui::MenuItem(d.title.c_str())) picked = d.type;
                        if (!d.tooltip.empty()) ImGui::SetItemTooltip("%s", d.tooltip.c_str());
                    }
                }
                if (open) ImGui::EndMenu();
            }
        }
        if (!shown) ImGui::TextDisabled("no matching nodes");
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        if (!picked.empty()) {
            const graph::NodeDesc* d = graph::find_node_desc(picked);
            if (const auto id = graph_add_node(picked, std::round(graph_palette_pos_.x / 8.0f) * 8.0f,
                                               std::round(graph_palette_pos_.y / 8.0f) * 8.0f)) {
                if (graph_palette_link_ && d) {
                    const std::string pin = compatible_pin(*d);
                    if (graph_palette_link_->output) (void)graph_connect(graph_palette_link_->node, graph_palette_link_->pin, id, pin);
                    else (void)graph_connect(id, pin, graph_palette_link_->node, graph_palette_link_->pin);
                }
            }
            graph_palette_link_.reset();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace gamut::editor
