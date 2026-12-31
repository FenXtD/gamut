// SPDX-License-Identifier: Apache-2.0
#include "gamut/player/bake_lighting.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/log.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/project/project.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"
#include "gamut/sequencer/sequencer.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>

namespace gamut::player {

namespace {

// Something on this entity moves it (or plays it) at run time.
bool moves(const ecs::World& w, scene::Entity e) {
    if (const auto* rb = w.get<physics::RigidBodyComponent>(e); rb && rb->type != physics::BodyType::Static) return true;
    return w.has<physics::CharacterControllerComponent>(e) || w.has<navigation::NavAgentComponent>(e) ||
           w.has<animation::AnimatorComponent>(e) || w.has<script::ScriptComponent>(e) || w.has<gameplay::RotatorComponent>(e) ||
           w.has<gameplay::OscillatorComponent>(e) || w.has<script::MovingPlatformComponent>(e) ||
           w.has<sequencer::SequencePlayerComponent>(e);
}

} // namespace

bool is_static_for_lighting(scene::Scene& scene, scene::Entity entity) {
    const ecs::World& w = scene.world();
    // A moving parent (a character's held prop, a vehicle's wheel, a turret's head) moves the child too.
    for (scene::Entity e = entity; !e.is_null(); e = scene.parent(e))
        if (moves(w, e)) return false;
    return true;
}

std::uint32_t mark_static_lighting(scene::Scene& scene) {
    std::vector<scene::Entity> candidates;
    scene.world().each<scene::MeshRendererComponent>([&](ecs::Entity e, scene::MeshRendererComponent& mr) {
        if (!mr.lightmapped && mr.visible) candidates.push_back(e);
    });
    std::uint32_t marked = 0;
    for (scene::Entity e : candidates) {
        if (!is_static_for_lighting(scene, e)) continue;
        scene.world().get<scene::MeshRendererComponent>(e)->lightmapped = true;
        ++marked;
    }
    return marked;
}

Result<BakeLightingReport> bake_project_lighting(const project::Project& project, const BakeLightingOptions& options) {
    BakeLightingReport report;
    report.scene = options.scene.empty() ? project.settings().startup_scene : options.scene;
    auto path = project.resolve(report.scene);
    if (!path) return std::move(path).error();
    scene::Scene s;
    if (auto st = s.load_file(*path); !st) return std::move(st).error();
    auto db = assets::AssetDatabase::open(project.root());
    if (!db) return std::move(db).error();
    const auto imported = (*db)->import_all();
    for (const auto& m : imported.messages) GAMUT_LOG_WARN("bake", "{}", m);
    if (options.mark_static) report.marked = mark_static_lighting(s);
    s.update_transforms();
    const auto t0 = std::chrono::steady_clock::now();
    auto bake = runtime::bake_scene_lightmap(s, db->get(), options.settings, options.jobs);
    if (!bake) return std::move(bake).error();
    report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    report.bake = std::move(*bake);

    // Where the bake goes: `out`, else the Environment's current lightmap, else next to the scene.
    ecs::World& w = s.world();
    gameplay::EnvironmentComponent* env = nullptr;
    w.each<gameplay::EnvironmentComponent>([&](gameplay::EnvironmentComponent& e) {
        if (!env) env = &e;
    });
    report.out = options.out;
    if (report.out.empty()) report.out = env && !env->lightmap.empty() ? env->lightmap : runtime::default_lightmap_path(report.scene);
    if (options.dry_run) return report;
    auto target = project.resolve(report.out);
    if (!target) return std::move(target).error();
    std::error_code ec;
    std::filesystem::create_directories(target->parent_path(), ec);
    if (auto wr = fs::write_atomic(*target, render::encode_lightmap_file(report.bake.file)); !wr) return std::move(wr).error();
    bool rewrite = report.marked > 0;
    if (!env) {
        env = &w.add<gameplay::EnvironmentComponent>(s.create("Environment"));
        report.added_environment = true;
        rewrite = true;
    }
    if (env->lightmap != report.out) {
        env->lightmap = report.out;
        rewrite = true;
    }
    if (rewrite)
        if (auto sv = s.save_file(*path); !sv) return std::move(sv).error();
    report.scene_updated = rewrite;
    return report;
}

Result<PathTraceProjectReport> path_trace_project(const project::Project& project, const PathTraceProjectOptions& options) {
    PathTraceProjectReport report;
    report.scene = options.scene.empty() ? project.settings().startup_scene : options.scene;
    auto path = project.resolve(report.scene);
    if (!path) return std::move(path).error();
    scene::Scene s;
    if (auto st = s.load_file(*path); !st) return std::move(st).error();
    auto db = assets::AssetDatabase::open(project.root());
    if (!db) return std::move(db).error();
    const auto imported = (*db)->import_all();
    for (const auto& m : imported.messages) GAMUT_LOG_WARN("pathtrace", "{}", m);
    s.update_transforms();
    const auto t0 = std::chrono::steady_clock::now();
    auto prepared = runtime::prepare_scene_path_trace(s, db->get());
    if (!prepared) return std::move(prepared).error();
    report.warnings = prepared->warnings;
    bool has_env = false;
    s.world().each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) {
        if (has_env) return;
        has_env = true;
        const float manual = std::isfinite(e.exposure) && e.exposure > 0.0f ? e.exposure : 1.0f;
        const float comp = std::isfinite(e.exposure_compensation) ? std::clamp(e.exposure_compensation, -16.0f, 16.0f) : 0.0f;
        report.exposure = manual * std::exp2(comp);
        if (e.auto_exposure) report.warnings.push_back("the Environment uses auto exposure; the image uses its manual exposure");
    });
    render::PathTraceSettings settings = options.settings;
    if (options.scene_camera)
        if (auto cam = runtime::scene_path_trace_camera(s)) {
            settings.camera = *cam;
            report.used_scene_camera = true;
        }
    const render::LightmapScene ls = runtime::prepared_lightmap_scene(*prepared);
    report.meshes = static_cast<std::uint32_t>(ls.instances.size());
    report.lights = static_cast<std::uint32_t>(ls.lights.size());
    render::ImageF variance;
    if (options.device) {
        auto pt = render::GpuPathTracer::create(*options.device);
        if (!pt) return std::move(pt).error();
        if (auto st = (*pt)->upload(ls, settings); !st) return std::move(st).error();
        // Batches of 16 samples keep each submission short enough for desktop GPU watchdogs.
        for (std::uint32_t done = 0; done < settings.samples;) {
            const std::uint32_t n = std::min(16u, settings.samples - done);
            if (auto st = (*pt)->accumulate(n); !st) return std::move(st).error();
            done += n;
        }
        auto img = (*pt)->image(&variance);
        if (!img) return std::move(img).error();
        report.image = std::move(*img);
        report.stats = (*pt)->stats();
        report.gpu = true;
        if (report.stats.mean_colour_textures > 0)
            report.warnings.push_back(std::to_string(report.stats.mean_colour_textures) +
                                      " texture(s) exceed the GPU tracer's texel budget and are traced as their mean colour");
    } else {
        auto img = render::path_trace_cpu(ls, settings, options.jobs, &report.stats, &variance);
        if (!img) return std::move(img).error();
        report.image = std::move(*img);
    }
    if (options.denoise) {
        auto aovs = render::path_trace_aovs(ls, settings, options.jobs);
        if (!aovs) return std::move(aovs).error();
        auto clean = render::path_trace_denoise(report.image, *aovs, &variance, {}, options.jobs);
        if (!clean) return std::move(clean).error();
        report.image = std::move(*clean);
        report.denoised = true;
    }
    report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return report;
}

Result<bool> bake_template_lighting(const project::Project& project, jobs::JobSystem* jobs) {
    auto path = project.startup_scene_path();
    if (!path) return std::move(path).error();
    scene::Scene s;
    if (auto st = s.load_file(*path); !st) return std::move(st).error();
    bool any = false;
    s.world().each<scene::MeshRendererComponent>([&](scene::MeshRendererComponent& mr) { any = any || (mr.lightmapped && mr.visible); });
    if (!any) return false;
    BakeLightingOptions o;
    o.jobs = jobs;
    auto r = bake_project_lighting(project, o);
    if (!r) return std::move(r).error();
    for (const auto& warning : r->bake.warnings) GAMUT_LOG_WARN("bake", "{}", warning);
    GAMUT_LOG_INFO("bake", "baked template lighting for {} renderers and {} light probes into {} in {:.1f} s", r->bake.receivers,
                    r->bake.stats.probes, r->out, r->seconds);
    return true;
}

} // namespace gamut::player
