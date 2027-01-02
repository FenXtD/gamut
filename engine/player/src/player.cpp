// SPDX-License-Identifier: Apache-2.0
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/style.hpp"
#include "gamut/player/player.hpp"
#include "gamut/plugin/plugin.hpp"
#include "gamut/runtime/hot_reload.hpp"
#include "gamut/runtime/physics_ground_probe.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/core/pack.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/memory.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/audio/mix.hpp"
#include "gamut/player/video.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/procgen/city.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/traffic/traffic.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/embody/embody.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/net/net.hpp"
#include "gamut/net/profile_link.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/player/export.hpp"
#include "gamut/shadercompiler/shader_compiler.hpp"
#include "gamut/player/mobile.hpp"
#include "gamut/player/pacing.hpp"
#include "gamut/player/platform_input.hpp"
#include "gamut/project/project.hpp"
#include "gamut/render/image.hpp"
#include "gamut/render/temporal.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/runtime/world_streaming.hpp"
#include "gamut/script/script.hpp"
#include "gamut/core/cvar.hpp"
#include "gamut/player/dev_console.hpp"
#include "gamut/render/sprite_batch.hpp"
#include "gamut/ui/ui.hpp"
#include "gamut/xr/xr.hpp"

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <thread>

namespace gamut::player {

namespace {
// Keeps an exported game's pack mounted over its folder for the duration of a run.
struct MountGuard {
    fs::Path root;
    ~MountGuard() {
        if (!root.empty()) fs::unmount(root);
    }
};
} // namespace

Result<std::vector<PlayerOptions::ScriptedKey>> parse_scripted_keys(std::string_view spec) {
    std::vector<PlayerOptions::ScriptedKey> out;
    while (!spec.empty()) {
        const std::size_t comma = spec.find(',');
        std::string_view item = spec.substr(0, comma);
        spec = comma == std::string_view::npos ? std::string_view{} : spec.substr(comma + 1);
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        if (item.empty()) continue;
        const std::size_t at = item.find('@');
        const auto bad = [&](const char* why) {
            return make_error(ErrorCode::InvalidArgument, std::string("--keys entry '") + std::string(item) + "': " + why);
        };
        if (at == std::string_view::npos || at == 0) return bad("expected KEY@FRAME or KEY@FROM-TO");
        PlayerOptions::ScriptedKey k;
        k.key = std::string(item.substr(0, at));
        if (platform::key_from_name(k.key) == platform::Key::Unknown) return bad("unknown key name");
        // from_chars, not strtoull: strtoull accepts "-3" (wrapping to 2^64 - 3) and saturates on overflow.
        const std::string_view range = item.substr(at + 1);
        const char* const stop = range.data() + range.size();
        // from_chars takes an explicit end, so the view need not be null terminated.
        // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
        auto [end, ec] = std::from_chars(range.data(), stop, k.from);
        if (ec == std::errc::result_out_of_range) return bad("frame number out of range");
        if (ec != std::errc{}) return bad("missing frame number");
        if (end != stop && *end == '-') {
            const char* second = end + 1;
            const auto [e2, ec2] = std::from_chars(second, stop, k.to);
            if (ec2 == std::errc::result_out_of_range) return bad("frame number out of range");
            if (ec2 != std::errc{} || k.to <= k.from) return bad("the range must end after it starts");
            end = e2;
        } else {
            if (k.from == std::numeric_limits<std::uint64_t>::max()) return bad("frame number out of range");
            k.to = k.from + 1;
        }
        if (end != stop) return bad("unexpected text after the frame number");
        out.push_back(std::move(k));
    }
    return out;
}

Result<PlayerReport> run(const PlayerOptions& o) {
    if (!o.video.empty()) {
        if (!o.max_frames) return make_error(ErrorCode::InvalidArgument, "a video recording needs a frame count (--frames)");
        if (o.video_fps == 0 || o.video_fps > 60 || 60 % o.video_fps != 0)
            return make_error(ErrorCode::InvalidArgument, "video frame rate must divide 60 (60, 30, 20, 15, 12, 10, ...)");
    }
    // Exported games ship game.vpak instead of loose files: mount it over the game folder so the
    // project, scenes, scripts, audio and cooked assets are read from the pack.
    MountGuard mount;
    std::vector<std::string> mounted_layers;
    const fs::Path pack_path = o.project / std::string(kPackFile);
    std::error_code ec;
    const bool packaged = std::filesystem::is_regular_file(pack_path, ec);
    if (packaged) {
        auto po = pack_open_options(o.project, o.pack_key);
        if (!po) return std::move(po).error();
        auto pk = pack::Pack::open(pack_path, *po);
        if (!pk) return std::move(pk).error();
        const std::shared_ptr<pack::Pack> game_pack = std::move(pk).value();
        fs::mount(o.project, game_pack);
        mount.root = o.project;
        // DLC and patch packs beside it (ADR-2451).
        auto layers = mount_game_layers(o.project, std::shared_ptr<const pack::Pack>(game_pack), *po);
        if (!layers) return std::move(layers).error();
        for (const MountedLayer& l : *layers)
            if (!l.skipped) mounted_layers.push_back(std::format("{} {}", l.info.kind == pack::LayerKind::Dlc ? "dlc" : "patch", l.info.name.empty() ? l.file.stem().string() : l.info.name));
    }
    // A baked shader cache next to the pack (ADR-1529) is read before compiling anything.
    struct BakedShaderLayer {
        bool set{false};
        ~BakedShaderLayer() {
            if (set) shadercompiler::set_read_only_cache_directories({});
        }
    } baked_layer;
    if (const fs::Path baked = o.project / std::string(kShaderCacheFolder); std::filesystem::is_directory(baked, ec)) {
        shadercompiler::set_read_only_cache_directories({baked});
        baked_layer.set = true;
    }
    auto proj = project::Project::open(o.project);
    if (!proj) return std::move(proj).error();
    project::register_components();
    // The project's saved mix (gamut.project "audio", ADR-0458), applied at start and after every
    // scene change: AudioEngine::stop_all clears the bus effects between scenes.
    audio::Mix project_mix;
    if (const json::Value* am = proj->settings().extra.find("audio")) {
        auto parsed = audio::mix_from_json(*am);
        if (!parsed) return std::move(parsed).error();
        project_mix = *parsed;
    }
    std::unique_ptr<assets::AssetDatabase> db_ptr;
    if (packaged) {
        auto opened = assets::AssetDatabase::open_packaged(proj->root());
        if (!opened) return std::move(opened).error();
        db_ptr = std::move(opened).value();
    } else {
        auto opened = assets::AssetDatabase::open(proj->root());
        if (!opened) return std::move(opened).error();
        db_ptr = std::move(opened).value();
        const auto imported = db_ptr->import_all();
        for (const auto& m : imported.messages) GAMUT_LOG_WARN("player", "{}", m);
        const std::string preview = o.preview_textures.empty() ? proj->settings().preview_textures : o.preview_textures;
        if (preview != "off") {
            auto shipped = assets::ShippedTextures::create(*db_ptr, preview);
            if (!shipped) return std::move(shipped).error();
            db_ptr->set_shipped_preview(std::move(shipped).value());
            GAMUT_LOG_INFO("player", "textures as shipped for {} (rendering.preview_textures)", preview);
        }
    }
    auto* db = &db_ptr;

    scene::Scene scene;
    const std::string rel = o.scene.empty() ? proj->settings().startup_scene : o.scene;
    auto path = proj->resolve(rel);
    if (!path) return std::move(path).error();
    GAMUT_TRY_STATUS(scene.load_file(*path));

    // A mistyped --quality is reported before any window or GPU device exists: failing after the
    // device is up raced the Vulkan driver's worker threads at exit (a crash instead of the error).
    if (!o.quality.empty() && o.quality != "auto" && !render::parse_quality_tier(o.quality))
        return make_error(ErrorCode::InvalidArgument, "unknown quality tier '" + o.quality + "'");

    auto plat = platform::Platform::create({});
    if (!plat) return std::move(plat).error();
    platform::WindowDesc wd;
    wd.title = proj->settings().name;
    wd.width = o.width > 0 ? o.width : proj->settings().window_width;
    wd.height = o.height > 0 ? o.height : proj->settings().window_height;
    wd.fullscreen = o.fullscreen;
    // The device comes first (ADR-0144 phase 3): without Vulkan/Metal/D3D12 it falls back to
    // OpenGL ES 3.0, whose window must then be created with SDL_WINDOW_OPENGL.
    rhi::DeviceDesc device_desc;
    device_desc.gles_fallback = true;
    if (o.xr) { // ADR-2421: the device comes from the OpenXR runtime; never OpenGL ES
        if (o.xr_space != "local" && o.xr_space != "stage") return make_error(ErrorCode::InvalidArgument, "xr space must be local or stage");
        device_desc.gles_fallback = false;
        device_desc.xr.enable = true;
        device_desc.xr.application_name = proj->settings().name;
    }
    auto created_device = rhi::Device::create(device_desc);
    if (!created_device) return std::move(created_device).error();
    // Owned through pointers: after a device loss they are replaced by new objects (ADR-0157).
    std::unique_ptr<rhi::Device> device = std::move(created_device).value();
    rhi::Device* dev = device.get();
    wd.opengl = dev->capabilities().backend == rhi::Backend::GLES;
    auto window = (*plat)->create_window(wd);
    if (!window) return std::move(window).error();
    apply_project_icon(**window, o.project, proj->settings().window_icon);
    GAMUT_TRY_STATUS(dev->attach_window(**window, proj->settings().vsync ? rhi::PresentMode::VSync : rhi::PresentMode::Immediate));
    auto created_gpu = render::GpuContext::create(*dev);
    if (!created_gpu) return std::move(created_gpu).error();
    std::unique_ptr<render::GpuContext> gpu = std::move(created_gpu).value();
    runtime::GpuAssetCache cache(*gpu, db->get());
    // Software rasterisers (llvmpipe, SwiftShader, WARP) decode BC/ASTC on every sample, about 15x
    // slower than RGBA8 (ADR-0435): decode once at load instead. GAMUT_COMPRESSED_TEXTURES=1
    // keeps the compressed upload (tests of the compressed path).
    {
        render::DeviceProfile sw;
        sw.gpu = dev->capabilities().driver_name;
        if (render::classify_device(sw, render::QualityTier::High).family == render::GpuFamily::Software &&
            std::getenv("GAMUT_COMPRESSED_TEXTURES") == nullptr) {
            cache.set_allow_compressed(false);
            // Decoded RGBA8 is four times the memory of BC7: cap the top level at 1024 px, which
            // software-rendered resolutions never need (ADR-0463). GAMUT_MAX_TEXTURE_SIZE overrides.
            cache.set_max_texture_size(1024);
            GAMUT_LOG_INFO("player", "software GPU: compressed textures are decoded at load, at most 1024 px");
        }
    }
    if (const char* cap = std::getenv("GAMUT_MAX_TEXTURE_SIZE"); cap && *cap)
        cache.set_max_texture_size(static_cast<std::uint32_t>(std::strtoul(cap, nullptr, 10)));
    const bool mobile = platform::Platform::is_mobile();
    const std::string quality_name = !o.quality.empty() ? o.quality
                                     : mobile           ? proj->settings().mobile_quality
                                                        : proj->settings().render_quality;
    // "auto" (ADR-0127): pick the tier from the GPU family and RAM; Medium on unknown phones,
    // High on unknown desktops.
    std::optional<render::QualityTier> tier;
    std::string device_class;
    render::DeviceProfile profile;
    profile.gpu = dev->capabilities().driver_name;
    profile.mobile = mobile;
    profile.ram_mb = platform::Platform::system_ram_mb();
    profile.compute = dev->capabilities().compute;
    profile.cpu_cores = std::thread::hardware_concurrency();
    if (quality_name == "auto") {
        const render::DeviceClass dc = render::classify_device(profile, mobile ? render::QualityTier::Medium : render::QualityTier::High);
        tier = dc.tier;
        device_class = dc.reason;
        GAMUT_LOG_INFO("player", "quality auto -> {} ({})", render::quality_tier_name(dc.tier), dc.reason);
    } else {
        tier = render::parse_quality_tier(quality_name);
    }
    if (!tier) return make_error(ErrorCode::InvalidArgument, "unknown quality tier '" + quality_name + "'");
    // Packed R11G11B10F scene colour (ADR-0050, ADR-0126) halves HDR bandwidth where bandwidth is
    // the limit: phones and the Low/Medium tiers. Fixed for the run (the pipelines are built for it).
    render::SceneRendererOptions renderer_options;
    renderer_options.compact_hdr = o.compact_hdr.value_or(compact_hdr_by_default(*tier, mobile));
    renderer_options.half_precision = o.half_precision.value_or(half_precision_by_default(*tier, mobile));
    renderer_options.reversed_z = o.reversed_z.value_or(false);
    auto created_view = runtime::SceneView::create(*gpu, rhi::Format::RGBA8_UNORM, renderer_options);
    if (!created_view) return std::move(created_view).error();
    std::unique_ptr<runtime::SceneView> view = std::move(created_view).value();
    // OpenXR (ADR-2421): a session and one SceneView per eye, built for the swapchain format, so
    // each eye keeps its own temporal history (TAA, motion vectors).
    std::unique_ptr<xr::Session> xr_session;
    std::vector<std::unique_ptr<runtime::SceneView>> eye_views;
    if (o.xr) {
        xr::SessionDesc xd;
        xd.space = o.xr_space == "stage" ? xr::ReferenceSpace::Stage : xr::ReferenceSpace::Local;
        auto made = xr::Session::create(*dev, xd);
        if (!made) return std::move(made).error();
        xr_session = std::move(made).value();
        for (int e = 0; e < 2; ++e) {
            auto ev = runtime::SceneView::create(*gpu, xr_session->format(), renderer_options);
            if (!ev) return std::move(ev).error();
            eye_views.push_back(std::move(ev).value());
        }
    }
    render::Camera3D xr_mirror;
    bool xr_mirror_valid = false;
    std::array<xr::Controller, 2> xr_hands{};
    int xr_pad = -1; // gamepad slot the controllers fill
    gameplay::XrState xr_script; // world-space headset and hands for the xr library (ADR-2450)
    const char* hdr_format = view->renderer().hdr_format() == rhi::Format::R11G11B10_FLOAT ? "R11G11B10F" : "RGBA16F";
    // The tier preset with the project's and the command line's overrides; also used when a
    // game's options screen switches tier at run time (graphics.set_quality, ADR-0404).
    const render::QualityTier auto_tier = *tier;
    const auto settings_for = [&](render::QualityTier t) {
        render::RenderSettings q = render::RenderSettings::preset(t);
        if (proj->settings().render_scale > 0.0f) q.render_scale = proj->settings().render_scale;
        q.temporal_upscale = proj->settings().temporal_upscale;
        if (o.render_scale) q.render_scale = *o.render_scale;
        if (o.taa) q.taa = *o.taa;
        if (o.taa && !*o.taa) q.taa_below_scale = 0.0f; // --taa off: no switch at low scales either
        if (o.reactive_mask) q.reactive_mask = *o.reactive_mask;
        // ADR-1530: integrated desktop GPUs pay for Low's 4x MSAA in shared bandwidth.
        if (o.msaa_samples) q.msaa_samples = *o.msaa_samples;
        else q.msaa_samples = render::device_msaa_samples(profile, t, q.msaa_samples);
        // ADR-1653: interactive runs build surface pipelines off-thread (no first-use stall).
        q.async_pipelines = o.max_frames == 0 && o.replay.empty() && o.record.empty();
        return q.sanitized();
    };
    render::RenderSettings quality = settings_for(*tier);
    view->renderer().set_settings(quality);
    // Dynamic resolution holds the project's target frame rate in interactive runs (fixed-step,
    // recorded and replayed runs keep a constant scale so captures stay deterministic).
    std::optional<render::DynamicResolution> dynamic_resolution;
    const int target_fps = mobile ? proj->settings().mobile_target_fps : proj->settings().target_fps;
    if (target_fps > 0 && o.max_frames == 0 && o.replay.empty() && o.record.empty()) {
        render::DynamicResolutionSettings ds;
        ds.target_frame_ms = 1000.0f / static_cast<float>(target_fps);
        ds.min_scale = std::min(proj->settings().dynamic_resolution_min, quality.render_scale);
        ds.max_scale = quality.render_scale;
        dynamic_resolution.emplace(ds, quality.render_scale);
    }
    if (*tier == render::QualityTier::Low) cache.set_environment_bake(render::EnvironmentBakeSettings::low());

    // Regression captures: the replayed capture fixes the script seed; a recording picks one.
    if ((!o.record.empty() || !o.replay.empty()) && (!o.connect.empty() || o.host))
        return make_error(ErrorCode::InvalidArgument, "record/replay captures work offline only (not with --connect or --host)");
    if (o.host && !o.connect.empty()) return make_error(ErrorCode::InvalidArgument, "choose either host or connect");
    if (!o.record.empty() && !o.replay.empty()) return make_error(ErrorCode::InvalidArgument, "choose either record or replay");
    std::optional<gameplay::Capture> replay_capture;
    if (!o.replay.empty()) {
        auto c = gameplay::Capture::load(o.replay);
        if (!c) return std::move(c).error();
        replay_capture = std::move(*c);
    }
    gameplay::Capture recording;
    if (!o.record.empty())
        recording.seed = o.random_seed ? o.random_seed : Random(static_cast<std::uint64_t>(platform::Platform::seconds() * 1e9)).next_u64() | 1;
    script::HostOptions so;
    if (replay_capture) so.random_seed = replay_capture->seed;
    else if (!o.record.empty()) so.random_seed = recording.seed;
    else so.random_seed = o.random_seed ? o.random_seed : (o.max_frames ? kFixedRunSeed : 0);
    so.assets_root = (*db)->assets_dir();
    so.watch_files = o.hot_reload && !packaged;
    so.input_map = proj->settings().input;
    so.save_version = proj->settings().save_version;
    so.default_locale = proj->settings().default_locale;
    so.start_locale = o.locale;
    so.physics_layer_names = proj->settings().physics_layer_names;
    so.script_api = proj->settings().script_api;
    so.save_directory = !o.saves.empty() ? o.saves
                        : packaged      ? gameplay::default_save_directory(proj->settings().name)
                                        : proj->dev_save_directory();
    // Exported games have no .meta files; prefab UUIDs come from the asset index.
    // Nested prefabs and variant bases are found by UUID in the same index (ADR-0270).
    so.prefab_loader = [assets = db->get()](std::string_view prefab_path) -> Result<script::PrefabSource> {
        const scene::PrefabLoader by_uuid = [assets](const Uuid& asset) -> Result<scene::Prefab> {
            const assets::AssetRecord* rec = assets->find(asset);
            if (!rec || rec->kind != assets::AssetKind::Prefab)
                return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
            return scene::load_prefab_file(assets->source_path(*rec));
        };
        auto src = script::read_prefab(assets->assets_dir(), prefab_path, by_uuid);
        if (src && src->asset.is_nil())
            if (const auto* rec = assets->find_path(prefab_path)) src->asset = rec->uuid;
        return src;
    };
    so.asset_resolver = [assets = db->get()](std::string_view asset_path) -> Result<Uuid> {
        if (const auto* rec = assets->find_path(asset_path)) return rec->uuid;
        return make_error(ErrorCode::NotFound, std::format("no asset at '{}'", asset_path));
    };
    so.project_root = proj->root();
    so.bridge_launcher = [project = &*proj, saves = so.save_directory](std::string_view name) {
        return project::bridge_launch(*project, name, saves);
    };
    // Scene transitions start the next scene with a fresh physics world and silence.
    physics::PhysicsWorld* physics_for_scenes = nullptr;
    audio::AudioEngine* audio_for_scenes = nullptr;
    bool world_changed = false; // a scene transition replaces the streamed world (6h)
    // A hosting player's transitions take its clients along (level travel, ADR-0259).
    net::NetServer* server_for_scenes = nullptr;
    script::ScriptHost* scripts_for_scenes = nullptr;
    so.on_scene_loaded = [&physics_for_scenes, &audio_for_scenes, &world_changed, &server_for_scenes,
                          &scripts_for_scenes, &project_mix](scene::Scene& s, std::string_view loaded) {
        world_changed = true;
        if (physics_for_scenes) physics_for_scenes->clear();
        if (audio_for_scenes) {
            // Keep the player's own volume and mute choices (game settings); restore the effects.
            audio::Mix m = project_mix;
            for (std::size_t i = 0; i < audio::kBusCount; ++i) {
                m.buses[i].volume = audio_for_scenes->bus_volume(static_cast<audio::Bus>(i));
                m.buses[i].muted = audio_for_scenes->bus_muted(static_cast<audio::Bus>(i));
            }
            audio_for_scenes->stop_all();
            audio::apply_mix(*audio_for_scenes, m);
        }
        if (server_for_scenes && scripts_for_scenes)
            if (auto st = server_for_scenes->travel(s, loaded, scripts_for_scenes->scene_params()); !st.ok())
                GAMUT_LOG_ERROR("player", "level travel to {}: {}", loaded, st.error().message);
    };
    // Native plugins (ADR-0078) load before scripts so Luau can call their functions from the
    // first frame; their systems join the simulation after the engine's own.
    plugin::PluginManager plugins({.target = "player"});
    plugins.load_directory(proj->root() / "plugins");
    if (!plugins.function_names().empty()) {
        so.plugin_call = [&plugins](std::string_view name, std::string_view args) { return plugins.call(name, args); };
        so.plugin_has = [&plugins](std::string_view name) { return plugins.has_function(name); };
    }
    auto scripts = script::ScriptHost::create(so);
    if (!scripts) return std::move(scripts).error();
    (*scripts)->set_current_scene(rel);
    scripts_for_scenes = scripts->get();
    // Worker threads for physics (and future parallel systems); 0 = hardware_concurrency - 1.
    jobs::JobSystem workers(0);
    // Per-draw visibility of large frames runs on the same pool (ADR-0228); the renderer only uses
    // it inside render(), which never runs after `workers` is destroyed.
    view->renderer().set_job_system(&workers);
    // Declared after `workers`, so the loader detaches (waiting for decodes) before the pool dies.
    struct DetachLoader {
        runtime::GpuAssetCache& cache;
        ~DetachLoader() { cache.set_async_loading(nullptr); }
    } detach_loader{cache};
    // Residency budget (ADR-0088); "auto" (-1, ADR-0302) sizes it from a phone's RAM and turns
    // texture streaming on there and on desktop integrated GPUs (ADR-1527), and leaves other
    // desktops unlimited.
    std::size_t asset_budget_mb = static_cast<std::size_t>(std::max(proj->settings().asset_budget_mb, 0));
    bool texture_streaming = proj->settings().texture_streaming;
    if (proj->settings().asset_budget_mb < 0) {
        const render::ResidencyPolicy policy = render::residency_policy(profile, *tier);
        asset_budget_mb = policy.budget_mb;
        texture_streaming = texture_streaming || policy.mip_streaming;
        if (mobile || policy.budget_mb > 0) GAMUT_LOG_INFO("player", "asset budget auto -> {}", policy.reason);
    }
    if (asset_budget_mb > 0 || texture_streaming)
        cache.set_residency({.budget_bytes = asset_budget_mb << 20,
                             .mip_streaming = texture_streaming,
                             .screen_height = static_cast<std::uint32_t>(std::max(wd.height, 1))});
    if (o.async_assets && o.max_frames == 0 && o.replay.empty() && o.record.empty()) cache.set_async_loading(&workers);
    // World streaming (6h, ADR-0090): a WorldStreaming entity in the scene names the .vworld whose
    // cells load around streaming sources (the camera by default). Deterministic runs (frame
    // counts, captures) read cells synchronously so every run streams the same cells each frame.
    const bool deterministic = o.max_frames != 0 || !o.replay.empty() || !o.record.empty();
    std::unique_ptr<world::WorldStreamer> streamer;
    std::uint32_t peak_cells = 0, peak_proxies = 0;
    auto start_world = [&]() -> Status {
        world::bind(scene, nullptr);
        streamer.reset();
        std::string world_path;
        scene.world().each<world::WorldStreamingComponent>([&](const world::WorldStreamingComponent& w) {
            if (world_path.empty()) world_path = w.world;
        });
        if (world_path.empty()) return {};
        auto file = proj->resolve(world_path);
        if (!file) return std::move(file).error();
        auto desc = world::load_world_file(*file);
        if (!desc) return std::move(desc).error();
        GAMUT_LOG_INFO("player", "streaming world '{}' ({} cells)", desc->name, desc->cells.size());
        // Networked worlds (ADR-0714): a client leaves networked cell entities to the server,
        // which streams the same cells and replicates them; both keep entities the network built.
        world::StreamerSettings ws;
        if (!o.connect.empty()) ws.skip_components = {"NetworkIdentity"};
        ws.skip_existing = !o.connect.empty() || o.host;
        streamer = std::make_unique<world::WorldStreamer>(std::move(*desc), proj->root(), deterministic ? nullptr : &workers,
                                                          runtime::world_dependencies(cache), ws);
        return {};
    };
    GAMUT_TRY_STATUS(start_world());
    // Camera motion for prefetch (ADR-0302) when the camera is the streaming source.
    std::optional<math::Vec3> last_camera;
    std::vector<math::Vec3> remote_players; // a listen server streams around its clients too (ADR-0714)
    auto stream_world = [&](float dt) {
        if (world_changed) {
            world_changed = false;
            last_camera.reset(); // a new level is a jump, not motion
            if (auto st = start_world(); !st) GAMUT_LOG_ERROR("player", "world streaming: {}", st.error().message);
        }
        if (!streamer) return;
        GAMUT_PROFILE_SCOPE("world.stream");
        world::bind(scene, streamer.get()); // scripts see it (world.*); re-bound after transitions
        scene.update_transforms();
        std::optional<math::Vec3> camera;
        scene.world().each<scene::CameraComponent, scene::WorldTransform>(
            [&](const scene::CameraComponent&, const scene::WorldTransform& t) {
                if (!camera) camera = t.matrix.transform_point({});
            });
        math::Vec3 camera_velocity{};
        if (camera && last_camera && dt > 1e-5f) camera_velocity = (*camera - *last_camera) * (1.0f / dt);
        last_camera = camera;
        auto sources = world::gather_sources(scene, camera ? &*camera : nullptr, dt, &camera_velocity);
        for (const math::Vec3& p : remote_players) sources.push_back(world::StreamingSource{p, 1.0f}); // listen server
        // Memory pressure from the asset budget shrinks what the world keeps loaded (ADR-0302).
        const runtime::ResidencyStats rs = cache.residency();
        streamer->set_pressure(world::residency_pressure(rs.resident_bytes, cache.residency_settings().budget_bytes, rs.over_budget));
        streamer->update(scene, sources);
        peak_cells = std::max(peak_cells, streamer->stats().active);
        peak_proxies = std::max(peak_proxies, streamer->stats().hlod_proxies);
    };
    physics::PhysicsSettings ps;
    ps.jobs = &workers;
    std::copy(proj->settings().physics_layer_matrix.begin(), proj->settings().physics_layer_matrix.end(), ps.layer_matrix);
    if (!packaged) ps.decomposition_cache = proj->root() / ".gamut" / "cache" / "collision"; // ADR-0705
    auto physics_world = physics::PhysicsWorld::create(ps);
    if (!physics_world) return std::move(physics_world).error();
    physics_for_scenes = physics_world->get();
    (*physics_world)->set_mesh_provider(assets::collision_mesh_provider(**db));
    PlatformInput input((*plat)->input());
    input.set_clipboard_platform((*plat).get());
    if (xr_session)
        input.set_xr(&xr_script, [&xr_session](int hand, float amplitude, float seconds) {
            xr_session->vibrate(hand == 0 ? xr::Hand::Left : xr::Hand::Right, amplitude, seconds);
        });
    bool text_input_on = false;
    std::optional<gameui::TextInputArea> ime_area; // last area given to the window
    gameplay::Simulation sim;
    // Smooth fixed-step motion on real-time displays (ADR-0432); captures and network sessions
    // keep the exact simulated poses.
    sim.interpolate = o.max_frames == 0 && o.replay.empty() && o.record.empty() && !o.host && o.connect.empty();
    // Network sessions step whole fixed frames (ADR-2613): the server and every client advance on
    // the same 60 Hz tick whatever their frame rates, so an input frame means the same to both.
    sim.fixed_frames = o.host || !o.connect.empty();
    sim.jobs = &workers; // parallel systems (ADR-0305); `workers` outlives `sim`
    gameplay::add_builtin_systems(sim);
    gameui::add_ui_systems(sim);
    gameui::set_style_sheet_loader(gameui::style_sheet_directory_loader((*db)->assets_dir())); // ADR-2513
    script::add_script_systems(sim, **scripts);
    physics::add_physics_systems(sim, **physics_world);
    animation::AnimationSystem animations(
        {.provider = assets::animation_provider(**db),
         .controllers = animation::directory_loader((*db)->assets_dir()),
         .sheets = assets::sprite_sheet_provider(**db), .jobs = &workers,
         .ground = runtime::physics_ground_probe(**physics_world)});
    animation::add_animation_systems(sim, animations);
    tilemap::TilemapSystem tilemaps(assets::tileset_provider(**db));
    tilemap::add_tilemap_systems(sim, tilemaps);
    terrain::TerrainSystem terrains(assets::terrain_provider(**db));
    terrain::add_terrain_systems(sim, terrains);
    particles::ParticleSystem particle_system({.jobs = &workers,
                                               .collider = runtime::physics_particle_collider(**physics_world),
                                               .update_graphs = particles::particle_graph_directory_loader((*db)->assets_dir())});
    particles::add_particle_systems(sim, particle_system);
    navigation::NavigationSystem nav;
    navigation::add_navigation_systems(sim, nav);
    embody::Embodiment embodiment;
    embody::add_embody_systems(sim, **physics_world, embodiment);
    ai::AiSystem ai_system(ai::directory_loader((*db)->assets_dir()));
    ai::add_ai_systems(sim, ai_system);
    procgen::add_procgen_systems(sim);
    // ProceduralGraph components place their points on the scene's terrain (ADR-2501).
    procgen::ProceduralGraphSettings pcg_settings;
    pcg_settings.loader = procgen::procedural_graph_directory_loader((*db)->assets_dir());
    pcg_settings.resolve = [assets = db->get()](std::string_view asset_path) {
        const assets::AssetRecord* rec = assets->find_path(asset_path);
        return rec ? rec->uuid : Uuid{};
    };
    pcg_settings.prefabs = [assets = db->get()](const Uuid& asset) -> Result<scene::Prefab> {
        const assets::AssetRecord* rec = assets->find(asset);
        if (!rec || rec->kind != assets::AssetKind::Prefab)
            return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
        return scene::load_prefab_file(assets->source_path(*rec));
    };
    pcg_settings.surface_revision = [](scene::Scene& target) { return terrain::surface_revision(target); };
    pcg_settings.surface = [](scene::Scene& target) -> graph::SurfaceSampler {
        if (target.world().count<terrain::TerrainComponent>() == 0) return {}; // no terrain: points keep their height
        return [&target](float x, float z, graph::SurfaceHit& hit) {
            const auto sample = terrain::sample_at(target, x, z);
            if (!sample) return false;
            hit.height = sample->height;
            hit.normal = sample->normal;
            return true;
        };
    };
    // Mesh Surface nodes scatter over any static MeshRenderer's CPU geometry (ADR-2519).
    pcg_settings.mesh_data = [assets = db->get()](scene::Scene& target, scene::Entity e, graph::ProceduralMesh& local) {
        auto mesh = runtime::static_mesh_data(target, e, assets);
        if (!mesh) return false;
        local.positions.reserve(mesh->vertices.size());
        for (const render::Vertex3D& v : mesh->vertices) local.positions.push_back(v.position);
        local.indices = std::move(mesh->indices);
        return true;
    };
    procgen::ProceduralGraphSystem procedural_graphs(std::move(pcg_settings));
    procgen::add_procedural_graph_systems(sim, procedural_graphs);
    traffic::add_traffic_systems(sim, traffic::directory_loader((*db)->assets_dir()));
    sequencer::SequencerSystem sequencer_system(sequencer::directory_loader((*db)->assets_dir()));
    sequencer::add_sequencer_systems(sim, sequencer_system);
    plugins.attach(sim);
    // Audio is optional: without a device (or with GAMUT_NO_AUDIO=1) the game runs silently.
    audio::EngineOptions ao;
    ao.assets_root = (*db)->assets_dir();
    // A video recording mixes offline: no device, the mix is pulled once per fixed step.
    ao.null_device = audio::audio_disabled_by_env() || !o.video.empty();
    auto audio_engine = audio::AudioEngine::create(ao);
    if (audio_engine) {
        audio::add_audio_systems(sim, **audio_engine);
        audio_for_scenes = audio_engine->get();
        audio::apply_mix(**audio_engine, project_mix);
    }
    else GAMUT_LOG_WARN("player", "audio disabled: {}", audio_engine.error().message);
    for (const auto& d : sim.schedule_diagnostics()) GAMUT_LOG_WARN("player", "schedule: {}", d);
    sim.input = &input;
    // Captures drive the simulation through a ReplayInput in both directions, so a recording sees
    // exactly the input states its replay will feed back.
    gameplay::ReplayInput captured_input;
    std::optional<gameplay::CaptureReplay> replay;
    if (replay_capture) {
        replay.emplace(*replay_capture);
        sim.input = &replay->input();
        if (!replay_capture->scene.empty() && replay_capture->scene != rel)
            GAMUT_LOG_WARN("player", "capture was recorded in {}, replaying in {}", replay_capture->scene, rel);
    } else if (!o.record.empty()) {
        recording.project = proj->settings().name;
        recording.scene = rel;
        sim.input = &captured_input;
    }
    // Development runs reload changed textures, models and audio while the game runs.
    std::unique_ptr<runtime::AssetHotReloader> reloader;
    if (o.hot_reload && !packaged) {
        reloader = std::make_unique<runtime::AssetHotReloader>(**db);
        reloader->set_before_refresh([&cache] { cache.wait_loads(); }); // decodes read the records refresh() rewrites
    }
    // ADR-1560: the link conditioner both ends below send through, changed live by net.conditions.
    auto net_link = std::make_shared<net::LinkConditions>();
    if (!o.net_conditions.empty() && (!o.connect.empty() || o.host)) {
        auto c = net::parse_conditions(o.net_conditions);
        if (!c) return std::move(c).error();
        *net_link = *c;
    }
    // Multiplayer: join a server; it spawns this player's character from the scene's template.
    std::unique_ptr<net::NetClient> client;
    if (!o.connect.empty()) {
        auto addr = net::parse_address(o.connect);
        if (!addr) return std::move(addr).error();
        auto transport = net::create_udp_transport({});
        if (!transport) return std::move(transport).error();
        std::unique_ptr<net::Transport> t = net::with_conditions(std::move(*transport), std::shared_ptr<const net::LinkConditions>(net_link));
        if (!o.insecure) {
            net::SecureOptions sec;
            if (!o.server_key.empty()) {
                auto k = net::key_from_hex(o.server_key);
                if (!k) return make_error(ErrorCode::InvalidArgument, "server key: " + k.error().message);
                sec.expected_server_key = *k;
            }
            sec.password = o.net_password;
            t = net::with_encryption(std::move(t), std::move(sec));
        }
        net::ClientOptions co;
        co.host = addr->first;
        co.port = addr->second;
        co.name = o.player_name;
        co.game_id = net::make_game_id(proj->settings().name, rel);
        // The server's level travel loads the same scene here (ADR-0259).
        co.on_travel = [&scene, host = scripts->get()](std::string_view level, const json::Value& params) {
            return host->load_scene(scene, level, params);
        };
        client = std::make_unique<net::NetClient>(std::move(t), co);
        client->install(sim);
        GAMUT_LOG_INFO("player", "connecting to {}:{} as '{}'", co.host, co.port, co.name);
    }
    // Listen server: this player hosts the session and plays in it.
    std::unique_ptr<net::NetServer> server;
    if (o.host) {
        net::UdpOptions uo;
        uo.port = o.host_port ? o.host_port : net::kDefaultPort;
        uo.max_peers = o.max_clients + 4u; // room to tell extra peers the server is full
        auto transport = net::create_udp_transport(uo);
        if (!transport) return std::move(transport).error();
        std::unique_ptr<net::Transport> t = net::with_conditions(std::move(*transport), std::shared_ptr<const net::LinkConditions>(net_link));
        std::string security = "unencrypted (insecure): only use on networks you trust";
        if (o.insecure) {
            if (!o.net_password.empty()) return make_error(ErrorCode::InvalidArgument, "a password needs encryption; remove insecure");
        } else {
            fs::Path key_file = o.host_key;
            if (key_file.empty()) {
                if (packaged) {
                    const fs::Path sd = gameplay::default_save_directory(proj->settings().name);
                    key_file = sd.parent_path() / (sd.filename().string() + ".server.key");
                } else {
                    key_file = proj->root() / ".gamut" / "server.key";
                }
            }
            auto kp = net::load_or_create_key(key_file);
            if (!kp) return std::move(kp).error();
            net::SecureOptions sec;
            sec.server_secret = kp->secret;
            sec.password = o.net_password;
            t = net::with_encryption(std::move(t), std::move(sec));
            security = "encrypted; server key " + net::key_to_hex(kp->public_key);
        }
        net::ServerOptions so2;
        so2.game_id = net::make_game_id(proj->settings().name, rel);
        so2.max_clients = o.max_clients;
        so2.host_player = true;
        so2.host_name = o.player_name;
        project::apply_network_settings(proj->settings(), so2);
        so2.streamed = [](const scene::Scene& sc, scene::Entity e) { return sc.world().get<world::CellMember>(e) != nullptr; };
        server = std::make_unique<net::NetServer>(std::move(t), so2);
        server->install(sim);
        server_for_scenes = server.get();
        GAMUT_LOG_INFO("player", "hosting on UDP port {} as '{}' ({})", uo.port, o.player_name, security);
    }
    PlayerReport report;
    report.backend = dev->capabilities().driver_name;
    report.layers = mounted_layers;
    if (xr_session) report.xr_system = xr_session->runtime_name() + ": " + xr_session->system_name();
    report.packaged = packaged;
    report.plugins_loaded = plugins.loaded_count();
    report.quality = std::string(render::quality_tier_name(*tier));
    report.hdr_format = hdr_format;
    report.device_class = device_class;
    GAMUT_LOG_INFO("player", "{}: {} on {}", proj->settings().name, rel, report.backend);

    rhi::TextureHandle frame;
    std::uint32_t fw = 0, fh = 0;
    // Dear ImGui context that draws the developer console (ADR-1001), created when first opened.
    std::unique_ptr<ui::UiContext> console_ui;
    bool overlay_failed = false;
    const double start = platform::Platform::seconds();
    double last = start;
    // Frame cap (interactive runs with a target frame rate): sleep the rest of each frame period
    // instead of rendering at the panel's vsync rate. A 90 Hz phone would otherwise render 90
    // frames a second it cannot sustain, heat up and throttle; holding the target steadily is
    // what keeps a low-end GPU cool. Dynamic resolution is fed the frame's busy time (excluding
    // this sleep) so the cap does not read as a slow frame.
    // game.max_fps (ADR-1003) changes the cap while the game runs.
    const bool frame_cap_allowed = o.max_frames == 0 && o.replay.empty() && o.record.empty();
    bool frame_cap = target_fps > 0 && frame_cap_allowed;
    double frame_period = frame_cap ? 1.0 / static_cast<double>(target_fps) : 0.0;
    double frame_begin = start;
    float busy_ms = 0.0f;
    Status result;
    // Video recording (ADR-0436); the encoder opens at the first recorded frame (its size).
    const bool recording_video = !o.video.empty() && o.max_frames;
    const std::uint64_t video_every = 60u / std::clamp<std::uint32_t>(o.video_fps, 1u, 60u);
    std::unique_ptr<VideoEncoder> video_out;
    std::vector<float> video_audio;
    std::vector<float> audio_block;
    std::uint64_t audio_samples_due = 0;
    LifecycleGate lifecycle;
    std::optional<profiler::FrameProfiler> frame_profiler;
    // Last rendered frame, for the deterministic counters in the --profile report.
    runtime::SceneViewStats last_view;
    std::uint64_t last_view_draws = 0;
    std::uint32_t last_view_passes = 0;
    // Live profiling from Studio (ADR-0964): publish the rolling report to a connected Profiler.
    std::unique_ptr<net::ProfileServer> profile_server;
    if (o.profile_port != 0) {
        net::ProfileServerOptions po;
        po.port = o.profile_port;
        po.password = o.profile_password;
        po.target = std::format("{} ({})", proj->settings().name.empty() ? std::string("game") : proj->settings().name,
                                dev ? rhi::to_string(dev->capabilities().backend) : "no GPU");
        if (auto link = net::ProfileServer::listen(po)) {
            profile_server = std::move(link).value();
            GAMUT_LOG_INFO("player", "profile link listening on UDP port {}{}", o.profile_port,
                           profile_server->encrypted() ? " (encrypted, password required)" : " (open: anyone on the network can watch)");
        } else {
            GAMUT_LOG_WARN("player", "profile link: {}", link.error().message);
        }
    }
    if (!o.profile.empty() || !o.trace.empty() || profile_server) {
        frame_profiler.emplace(600);
        if (!o.trace.empty()) frame_profiler->record(600);
        // GPU pass times in the --profile report where the build and device have timestamps (ADR-0500).
        dev->set_gpu_timing(true);
    }
    // ADR-1559: the newest complete frame's GPU pass times for `stats` while r.gpu_timing is on.
    player::GpuFrameTimes gpu_times;
    bool gpu_timing_cvar = false;
    const auto profile_frame = [&] {
        if (!frame_profiler && !gpu_timing_cvar) return;
        if (dev && dev->gpu_timing()) {
            const std::vector<rhi::GpuPassTiming> timings = dev->take_gpu_timings();
            if (frame_profiler)
                for (const rhi::GpuPassTiming& t : timings) frame_profiler->gpu_pass(t.label, t.ms);
            gpu_times.add(timings);
        }
        if (frame_profiler) frame_profiler->frame();
    };
    // Engine counters appended to a frame report: the --profile file and the live link (ADR-0964).
    const auto add_profile_counters = [&](profiler::FrameReport& r) {
        const rhi::DeviceStats ds = dev ? dev->stats() : rhi::DeviceStats{};
        auto& c = r.counters;
        c.emplace_back("gpu.texture_bytes", static_cast<double>(ds.texture_bytes));
        c.emplace_back("gpu.buffer_bytes", static_cast<double>(ds.buffer_bytes));
        c.emplace_back("gpu.live_textures", static_cast<double>(ds.live_textures));
        c.emplace_back("gpu.live_buffers", static_cast<double>(ds.live_buffers));
        c.emplace_back("gpu.pass_timing", dev && dev->gpu_timing() ? 1.0 : 0.0);
        if (ds.frames_submitted > 0)
            c.emplace_back("gpu.draw_calls_per_frame", static_cast<double>(ds.draw_calls) / static_cast<double>(ds.frames_submitted));
        // Deterministic counters of the last frame (same scene, frame count and size give the
        // same values on every machine); tests/perf/budgets.json gates them.
        const auto& ss = last_view.scene;
        c.emplace_back("frame.draw_calls", static_cast<double>(last_view_draws));
        c.emplace_back("frame.render_passes", static_cast<double>(last_view_passes));
        c.emplace_back("frame.triangles", static_cast<double>(ss.triangles));
        c.emplace_back("frame.shadow_triangles", static_cast<double>(ss.shadow_triangles));
        c.emplace_back("frame.submitted", static_cast<double>(ss.submitted));
        c.emplace_back("frame.visible", static_cast<double>(ss.visible));
        c.emplace_back("frame.culled", static_cast<double>(ss.culled));
        c.emplace_back("frame.shadow_casters", static_cast<double>(ss.shadow_casters));
        c.emplace_back("frame.reflection_probes", static_cast<double>(ss.reflection_probes));
        c.emplace_back("frame.main_batches", static_cast<double>(ss.main_batches));
        c.emplace_back("frame.shadow_batches", static_cast<double>(ss.shadow_batches + ss.local_shadow_draws));
        c.emplace_back("frame.transparent_draws", static_cast<double>(ss.transparent_draws));
        c.emplace_back("frame.transparent_triangles", static_cast<double>(ss.transparent_triangles));
        c.emplace_back("frame.alpha_tested_draws", static_cast<double>(ss.alpha_tested_draws));
        c.emplace_back("frame.surface_shader_draws", static_cast<double>(ss.surface_shader_draws));
        c.emplace_back("frame.sprites", static_cast<double>(last_view.sprites));
        c.emplace_back("frame.ui_items", static_cast<double>(last_view.ui.items));
        c.emplace_back("scene.entities", static_cast<double>(scene.size()));
        c.emplace_back("sim.systems", static_cast<double>(sim.systems().size()));
        if (const auto* lod = gameplay::simulation_lod_stats(scene)) {
            c.emplace_back("sim.lod_entities", static_cast<double>(lod->entities));
            c.emplace_back("sim.lod_due", static_cast<double>(lod->due));
            for (int ti = 0; ti < gameplay::kSimulationLodTiers; ++ti)
                c.emplace_back(std::string("sim.lod_tier") + static_cast<char>('0' + ti),
                               static_cast<double>(lod->tiers[static_cast<std::size_t>(ti)]));
        }
        if (memory::allocation_tracking_enabled()) {
            const auto ms = memory::allocation_stats();
            c.emplace_back("cpu.live_bytes", static_cast<double>(ms.live_bytes));
            c.emplace_back("cpu.peak_live_bytes", static_cast<double>(ms.peak_live_bytes));
            c.emplace_back("cpu.allocations", static_cast<double>(ms.allocations));
        }
    };
    // GPU device loss (ADR-0157): the scene, scripts, physics, audio and network session live on
    // the CPU and survive; only GPU objects are rebuilt. Recovery runs at the top of a frame, when
    // no command buffer of the lost device exists any more.
    const rhi::PresentMode present_mode = proj->settings().vsync ? rhi::PresentMode::VSync : rhi::PresentMode::Immediate;
    // XR sessions hold swapchains of the device: a lost device ends the run instead (ADR-2421).
    std::uint32_t recoveries_left = o.xr ? 0 : o.device_recoveries;
    bool device_lost = false;
    const auto recover_device = [&]() -> Status {
        const std::string reason = dev->lost_reason();
        GAMUT_LOG_WARN("player", "{}; recreating the GPU device ({} of {} recoveries left)", reason, recoveries_left - 1,
                        o.device_recoveries);
        --recoveries_left;
        const render::RenderSettings settings = view->renderer().settings(); // includes the dynamic resolution scale
        // Old objects go first, on the old device: the view, the frame target, every cached asset.
        view.reset();
        console_ui.reset();
        if (frame) dev->destroy(frame);
        frame = {};
        fw = fh = 0;
        cache.wait_loads();
        cache.clear();
        gpu.reset();
        dev->detach_window(**window);
        device.reset();
        dev = nullptr;
        // A driver reset can take a few seconds: keep trying for about ten.
        rhi::DeviceDesc again = device_desc;
        again.env_fault_injection = false;
        std::string create_error;
        for (int attempt = 0; attempt < 20 && !device; ++attempt) {
            if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(500));
            auto d = rhi::Device::create(again);
            if (d) device = std::move(d).value();
            else create_error = d.error().message;
        }
        if (!device) return make_error(ErrorCode::DeviceError, reason + "; recreating the device failed: " + create_error);
        dev = device.get();
        if (frame_profiler || gpu_timing_cvar) dev->set_gpu_timing(true);
        // GLES needs an OpenGL window; switching between GLES and Vulkan/Metal would need a new window.
        if ((dev->capabilities().backend == rhi::Backend::GLES) != wd.opengl)
            return make_error(ErrorCode::DeviceError, reason + "; the new device uses a different graphics API");
        if (auto st = dev->attach_window(**window, present_mode); !st)
            return make_error(ErrorCode::DeviceError, reason + "; attaching the window to the new device failed: " + st.error().message);
        auto g = render::GpuContext::create(*dev);
        if (!g) return make_error(ErrorCode::DeviceError, reason + "; " + g.error().message);
        gpu = std::move(g).value();
        cache.rebind(*gpu);
        auto v = runtime::SceneView::create(*gpu, rhi::Format::RGBA8_UNORM, renderer_options);
        if (!v) return make_error(ErrorCode::DeviceError, reason + "; " + v.error().message);
        view = std::move(v).value();
        view->renderer().set_settings(settings);
        view->renderer().set_job_system(&workers);
        ++report.device_recoveries;
        GAMUT_LOG_INFO("player", "GPU device recreated: {}", dev->capabilities().driver_name);
        return {};
    };
    // What the game's options screen sees (ADR-0404): the tier and scale in effect, and the rate.
    {
        auto& g = gameplay::graphics_settings(scene);
        g.quality = std::string(render::quality_tier_name(*tier));
        g.render_scale = quality.render_scale;
    }
    // Console variables (ADR-0513): `+set r.quality low` on the command line, cvar.* from
    // scripts. Changes go through the game's graphics requests, so they apply between frames
    // exactly like graphics.set_quality; the vars follow what is in effect.
    auto& cvars = cvar::global();
    struct CvarScope {
        cvar::Registry& r;
        std::vector<std::string> names{"r.quality", "r.render_scale", "game.time_scale", "quit",
                                       "game.max_fps", "r.show_fps", "screenshot"};
        ~CvarScope() {
            for (const auto& n : r.pending()) GAMUT_LOG_WARN("player", "+set {}: nothing declared this console variable", n);
            for (const auto& n : names) r.remove(n);
        }
    } cvar_scope{cvars};
    bool cvar_quit = false;
    if (auto v = cvars.add_string("r.quality", std::string(render::quality_tier_name(*tier)),
                                  "rendering quality tier", {"low", "medium", "high", "ultra", "auto"});
        v) {
        (void)cvars.set("r.quality", render::quality_tier_name(*tier), true);
        cvars.on_change("r.quality", [&scene](const cvar::Var& var) {
            auto& g = gameplay::graphics_settings(scene);
            if (var.get_string() != g.quality) g.requested_quality = var.get_string();
        });
    }
    if (cvars.add_float("r.render_scale", quality.render_scale, "3D resolution scale", 0.25, 2.0)) {
        (void)cvars.set("r.render_scale", std::format("{}", quality.render_scale), true);
        cvars.on_change("r.render_scale", [&scene](const cvar::Var& var) {
            auto& g = gameplay::graphics_settings(scene);
            if (std::abs(var.get_float() - g.render_scale) > 1e-4f) g.requested_render_scale = var.get_float();
        });
    }
    const cvar::Var* time_scale = cvars.add_float("game.time_scale", 1.0, "game speed (1 = normal, 0 = frozen)", 0.0, 10.0)
                                      .value_or(nullptr);
    (void)cvars.add_command("quit", "end the game", [&cvar_quit](std::span<const std::string>) -> Result<std::string> {
        cvar_quit = true;
        return std::string("quitting");
    });
    // Player tuning from the console or `+set` (ADR-1003): the frame cap, an FPS overlay, the
    // audio bus volumes and screenshots.
    if (cvars.add_int("game.max_fps", target_fps > 0 ? target_fps : 0,
                      "frame rate cap for interactive runs (0 = the display's refresh rate)", 0, 1000)) {
        cvars.on_change("game.max_fps", [&, frame_cap_allowed](const cvar::Var& var) {
            const auto fps = var.get_int();
            frame_cap = frame_cap_allowed && fps > 0;
            frame_period = frame_cap ? 1.0 / static_cast<double>(fps) : 0.0;
            frame_begin = platform::Platform::seconds();
            // ADR-1533: dynamic resolution holds the new rate (0 returns to the project's).
            if (dynamic_resolution)
                dynamic_resolution->set_target_frame_ms(fps > 0 ? 1000.0f / static_cast<float>(fps)
                                                                : 1000.0f / static_cast<float>(target_fps));
        });
    }
    const cvar::Var* show_fps = cvars.add_bool("r.show_fps", false, "draw frames per second in the corner").value_or(nullptr);
    // ADR-1545: collider and navmesh wireframes over the 3D view.
    const cvar::Var* physics_debug =
        cvars.add_bool("physics.debug_draw", false, "draw collider wireframes over the 3D view").value_or(nullptr);
    const cvar::Var* nav_debug = cvars.add_bool("nav.debug_draw", false, "draw the navmesh and agent paths over the 3D view").value_or(nullptr);
    if (physics_debug) cvar_scope.names.emplace_back("physics.debug_draw");
    if (nav_debug) cvar_scope.names.emplace_back("nav.debug_draw");
    // ADR-1555: perception sight cones and target lines.
    const cvar::Var* ai_debug = cvars.add_bool("ai.debug_draw", false, "draw AI sight cones and target lines over the 3D view").value_or(nullptr);
    if (ai_debug) cvar_scope.names.emplace_back("ai.debug_draw");
    // ADR-1560: network variables, when this run joins or hosts a session.
    if (client || server) {
        if (cvars.add_string("net.conditions", o.net_conditions, "emulated latency/jitter/loss: profile=poor or latency=80,loss=0.05 (empty = off)")
                .value_or(nullptr)) {
            cvar_scope.names.emplace_back("net.conditions");
            cvars.on_change("net.conditions", [net_link](const cvar::Var& var) {
                if (var.get_string().empty()) {
                    *net_link = {};
                } else if (auto c = net::parse_conditions(var.get_string())) {
                    *net_link = *c;
                } else {
                    GAMUT_LOG_WARN("player", "net.conditions: {}", c.error().message);
                }
            });
        }
        if (cvars.add_command("net.status", "the network session: role, connection, round trip, bandwidth",
                              [&client, &server](std::span<const std::string>) -> Result<std::string> {
                                  const net::NetDiagnostics d = client ? client->diagnostics() : server->diagnostics();
                                  return player::format_net_status(d);
                              }))
            cvar_scope.names.emplace_back("net.status");
    }
    // ADR-1559: GPU pass timestamps for `stats` (the --profile report turns them on by itself).
    if (cvars.add_bool("r.gpu_timing", false, "time GPU passes for the stats command").value_or(nullptr)) {
        cvar_scope.names.emplace_back("r.gpu_timing");
        cvars.on_change("r.gpu_timing", [&](const cvar::Var& var) {
            gpu_timing_cvar = var.get_bool();
            if (dev) {
                (void)dev->set_gpu_timing(gpu_timing_cvar || frame_profiler.has_value());
                if (!dev->gpu_timing()) (void)dev->take_gpu_timings();
            }
            if (!gpu_timing_cvar) gpu_times = {};
        });
    }
    std::vector<physics::DebugLine> debug_lines;
    // ADR-1538: the renderer's debug views (wireframe, overdraw, LOD colours...), applied between
    // frames and kept across quality changes.
    std::optional<render::DebugView> debug_view_request;
    {
        std::vector<std::string> ids;
        for (int i = 0; i <= static_cast<int>(render::DebugView::TexelDensity); ++i)
            ids.emplace_back(render::debug_view_id(static_cast<render::DebugView>(i)));
        ids.emplace_back("none");
        if (cvars.add_string("r.debug_view", "lit", "debug view: lit, wireframe, overdraw, lod, base_color, normals, ...", ids)) {
            cvar_scope.names.emplace_back("r.debug_view");
            cvars.on_change("r.debug_view", [&debug_view_request](const cvar::Var& var) {
                if (const auto v = render::parse_debug_view(var.get_string())) debug_view_request = v;
            });
            // A `+set r.debug_view wireframe` given before the variable existed has applied now.
            if (const auto* v = cvars.find("r.debug_view"))
                if (const auto dv = render::parse_debug_view(v->get_string()); dv && *dv != render::DebugView::None) debug_view_request = dv;
        }
    }
    // ADR-1558: the bus volume variables, re-read from the engine every frame so a game's own
    // options menu (audio.set_bus_volume) shows in the console.
    std::vector<std::pair<cvar::Var*, audio::Bus>> volume_vars;
    if (audio_engine) {
        for (std::size_t i = 0; i < audio::kBusCount; ++i) {
            const auto bus = static_cast<audio::Bus>(i);
            std::string name = "audio.volume.";
            for (const char c : audio::bus_name(bus)) name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto added = cvars.add_float(name, (*audio_engine)->bus_volume(bus), std::format("{} bus volume (1 = unchanged)", audio::bus_name(bus)), 0.0, 4.0);
            if (!added) continue;
            volume_vars.emplace_back(*added, bus);
            cvar_scope.names.push_back(name);
            cvars.on_change(name, [&audio_engine, bus](const cvar::Var& var) { (*audio_engine)->set_bus_volume(bus, var.get_float()); });
        }
    }
    std::optional<fs::Path> screenshot_pending;
    player::ScreenshotRequest screenshot_options; // ADR-1557: noui and xN for the pending shot
    const fs::Path screenshot_dir = so.save_directory / "screenshots";
    if (window && frame_cap_allowed) {
        (void)cvars.add_command("screenshot", "save the next frame as a PNG: screenshot [name] [noui] [x2|x3|x4]",
                                [&](std::span<const std::string> args) -> Result<std::string> {
                                    auto req = player::parse_screenshot_args(args);
                                    if (!req) return std::move(req).error();
                                    auto shot = screenshot_path(screenshot_dir, req->name);
                                    if (!shot) return std::move(shot).error();
                                    screenshot_pending = *shot;
                                    screenshot_options = *std::move(req);
                                    return std::format("saving {}", shot->string());
                                });
    }
    // Game commands (ADR-1054): scenes, pause, gravity and stats from the console or `+set`.
    std::optional<std::pair<std::string, json::Value>> console_scene_load;
    {
        player::GameConsoleHooks hooks;
        hooks.current_scene = [host = scripts->get()] { return host->current_scene(); };
        hooks.scenes = [root = proj->root()] {
            std::vector<std::string> out;
            std::error_code scan_ec;
            for (auto it = std::filesystem::recursive_directory_iterator(root, scan_ec);
                 !scan_ec && it != std::filesystem::recursive_directory_iterator(); it.increment(scan_ec)) {
                const std::string name = it->path().filename().string();
                if (it->is_directory(scan_ec) && (name.starts_with('.') || name == "build" || name == "exports")) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (out.size() < 4096 && it->is_regular_file(scan_ec) && it->path().extension() == project::kSceneExtension)
                    out.push_back(std::filesystem::relative(it->path(), root, scan_ec).generic_string());
            }
            std::sort(out.begin(), out.end());
            return out;
        };
        hooks.load_scene = [&console_scene_load](std::string next, json::Value params) -> Status {
            console_scene_load.emplace(std::move(next), std::move(params)); // between frames, like scene.load from a script
            return {};
        };
        hooks.scene_params = [host = scripts->get()] { return host->scene_params(); };
        hooks.gravity = [w = physics_world->get()] { return w->gravity(); };
        hooks.set_gravity = [w = physics_world->get()](math::Vec3 g) { w->set_gravity(g); };
        hooks.gravity_2d = [w = physics_world->get()] { return w->gravity_2d(); };
        hooks.set_gravity_2d = [w = physics_world->get()](math::Vec2 g) { w->set_gravity_2d(g); };
        hooks.stats = [&scene, &report, &dev, &gpu_times, &gpu_timing_cvar, host = scripts->get(), audio = audio_for_scenes] {
            const auto& g = gameplay::graphics_settings(scene);
            const memory::ProcessMemory mem = memory::process_memory(); // ADR-1200
            std::string s = std::format("{:.0f} fps, frame {}, {} entities, quality {} at {:.0f}% scale, memory {} (peak {})", g.fps,
                                        report.frames, scene.world().alive_count(), g.quality, g.render_scale * 100.0f,
                                        memory::format_megabytes(mem.resident_bytes), memory::format_megabytes(mem.peak_resident_bytes));
            // ADR-1565: the systems' share of that memory.
            const ecs::WorldStats ws = scene.world().stats();
            player::CpuMemoryParts parts;
            parts.resident = mem.resident_bytes;
            parts.scripts = host ? host->stats().heap_bytes : 0;
            parts.components = ws.component_bytes_reserved;
            parts.entities = ws.entity_bytes;
            parts.audio = audio ? audio->stats().decoded_bytes : 0;
            s += ", " + player::format_cpu_memory(parts);
            // ADR-1559: GPU memory the device allocated, and pass times with r.gpu_timing on.
            if (dev) {
                const rhi::DeviceStats ds = dev->stats();
                s += std::format(", GPU memory {} ({} textures, {} buffers)", memory::format_megabytes(ds.texture_bytes + ds.buffer_bytes),
                                 memory::format_megabytes(ds.texture_bytes), memory::format_megabytes(ds.buffer_bytes));
                if (gpu_timing_cvar && dev->gpu_timing()) s += ", " + gpu_times.summary();
                else if (gpu_timing_cvar) s += ", GPU timing unavailable on this device";
            }
            return s;
        };
        for (auto& n : player::register_game_commands(cvars, std::move(hooks))) cvar_scope.names.push_back(std::move(n));
    }
    const cvar::Var* game_paused = cvars.find("game.paused");
    for (const auto& w : cvars.apply_args(o.cvar_args)) GAMUT_LOG_WARN("player", "{}", w);
    for (const auto& n : cvars.pending())
        GAMUT_LOG_INFO("player", "+set {}: no such variable yet; it applies when a script declares it (cvar.add)", n);
    // Developer console (ADR-1001): interactive windowed runs only (fixed-frame, recorded and
    // replayed runs must see exactly their scripted input).
    std::optional<DevConsole> console;
    std::shared_ptr<ConsoleLogSink> console_sink;
    const fs::Path console_history = so.save_directory / "console_history.txt";
    if (window && o.max_frames == 0 && o.replay.empty() && o.record.empty() &&
        o.console.value_or(console_enabled(proj->settings().developer_console, packaged))) {
        console.emplace(cvars);
        if (auto st = console->load_history(console_history); !st)
            GAMUT_LOG_WARN("player", "console history: {}", st.error().message);
        console_sink = std::make_shared<ConsoleLogSink>();
        log::logger().add_sink(console_sink);
        console->print("Gamut developer console. Type help for every variable and command, Tab completes, ` closes.");
    }
    struct ConsoleScope {
        std::optional<DevConsole>& c;
        std::shared_ptr<ConsoleLogSink>& sink;
        const fs::Path& history;
        ~ConsoleScope() {
            if (sink) log::logger().remove_sink(sink);
            if (c && !c->history().empty())
                if (auto st = c->save_history(history); !st) GAMUT_LOG_WARN("player", "console history: {}", st.error().message);
        }
    } console_scope{console, console_sink, console_history};
    double console_last = platform::Platform::seconds();
    // A game that binds Escape to an action (a pause or back input) handles it and offers its own
    // Quit (game.quit, ADR-0404); Escape then never closes the window. It still frees the cursor.
    bool escape_bound = false;
    for (const auto& a : proj->settings().input.actions)
        for (const auto* side : {&a.positive, &a.negative})
            for (const auto& b : *side)
                if (b.kind == gameplay::InputBinding::Kind::Key && b.key == "Escape") escape_bound = true;
    double fps_window_start = platform::Platform::seconds();
    std::uint32_t fps_window_frames = 0;
    bool master_was_muted = false;
    // Mouse capture for mouse-look games (ADR-0343): Escape releases the cursor, a click takes it back.
    bool window_focused = true, mouse_released = false, mouse_captured = false;
    // Desktop background pacing (ADR-1525): an unfocused window runs at rendering.background_fps,
    // and a minimised, hidden or covered one skips rendering. Fixed-frame, record and replay runs,
    // phones (LifecycleGate) and the web (the browser throttles hidden tabs) are not paced.
    player::WindowActivity activity;
#if defined(__EMSCRIPTEN__)
    const bool background_pacing = false;
#else
    const bool background_pacing = window && frame_cap_allowed && !mobile;
#endif
    const int background_fps = proj->settings().background_fps;
    bool was_paced = false;
    // game.time_scale / game.paused write the scene's GamePause when they change (ADR-2412), so
    // scripts (time.set_scale, game.set_paused) and the console share one state.
    float cvar_scale_seen = 1.0f;
    bool cvar_paused_seen = false;
    for (;;) {
#if defined(__EMSCRIPTEN__)
        // ADR-0902: hand control back to the browser once per frame so it can present the
        // canvas and deliver input (the web player is built with ASYNCIFY).
        emscripten_sleep(0);
#endif
        for (const auto& ev : (*plat)->poll_events()) {
            if (ev.type == platform::EventType::WindowFocusLost) window_focused = false;
            if (ev.type == platform::EventType::WindowFocusGained) window_focused = true;
            if (background_pacing && activity.on_event(ev.type))
                GAMUT_LOG_INFO("player", "window {}", !activity.visible() ? "not visible: rendering paused"
                                                     : activity.focused()  ? "in the foreground"
                                                                           : "in the background");
            if (ev.type == platform::EventType::AppLowMemory) GAMUT_LOG_WARN("player", "the OS reports low memory");
            if (!lifecycle.on_event(ev.type)) continue;
            if (audio_engine) {
                if (lifecycle.suspended()) {
                    master_was_muted = (*audio_engine)->bus_muted(audio::Bus::Master);
                    (*audio_engine)->set_bus_muted(audio::Bus::Master, true);
                } else {
                    (*audio_engine)->set_bus_muted(audio::Bus::Master, master_was_muted);
                }
            }
            GAMUT_LOG_INFO("player", "{}", lifecycle.suspended() ? "suspended: app in the background" : "resumed");
            if (!lifecycle.suspended()) last = platform::Platform::seconds(); // no time jump on resume
        }
        profile_frame();
        if (profile_server) {
            profile_server->update(platform::Platform::seconds(), [&] {
                profiler::FrameReport r = frame_profiler->report();
                add_profile_counters(r);
                return r;
            }, &scene); // the live scene answers Studio's remote inspector (ADR-1069)
            if (profile_server->take_reset_request()) frame_profiler->reset();
        }
        if ((*plat)->quit_requested()) break;
        // XR controllers play as a gamepad (ADR-2440), in the first slot no real pad holds; the
        // state is last headset frame's (one frame behind, like a pad polled before the update).
        if (xr_session) {
            if (xr_pad < 0)
                for (std::size_t i = 0; i < platform::InputState::kMaxGamepads; ++i)
                    if (!(*plat)->input().gamepad(i).connected) {
                        xr_pad = static_cast<int>(i);
                        break;
                    }
            if (xr_pad >= 0) xr::controllers_to_gamepad(xr_hands, (*plat)->input().gamepad_mut(static_cast<std::size_t>(xr_pad)));
        }
        if (lifecycle.suspended()) {
            // The surface may be gone: render nothing. Networked sessions keep simulating so the
            // connection and the shared world stay alive; offline games simply pause.
            const double now = platform::Platform::seconds();
            if (server || client) sim.tick(scene, std::clamp(static_cast<float>(now - last), 1e-4f, 0.25f));
            last = now;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }
        // The developer console takes the frame's keys while it is open (ADR-1001).
        bool console_used = false;
        if (console) {
            const double t = platform::Platform::seconds();
            console->pump(*console_sink);
            console_used = console->handle(console->read_input((*plat)->input(), static_cast<float>(t - console_last)));
            console_last = t;
            input.set_enabled(!console_used);
        }
        // Escape first releases a captured mouse; otherwise it quits windowed runs, unless it is
        // ending a text field edit.
        const bool escape = !console_used && (*plat)->input().key_pressed(platform::Key::Escape);
        if (escape && mouse_captured) {
            mouse_released = true;
        } else if (escape && !escape_bound && !o.fullscreen && o.max_frames == 0 && gameui::editing(scene).is_null()) {
#if !defined(__EMSCRIPTEN__) // a web page is closed by its tab, not by Escape
            break;
#endif
        }
        if (mouse_released && (*plat)->input().mouse_pressed(platform::MouseButton::Left)) mouse_released = false;
        const double period = background_pacing ? activity.frame_period(frame_cap ? frame_period : 0.0, background_fps)
                                                : (frame_cap ? frame_period : 0.0);
        const bool paced = period > 0.0;
        if (paced && !was_paced) frame_begin = platform::Platform::seconds(); // pacing starts now
        was_paced = paced;
        if (paced) {
            const double t = platform::Platform::seconds();
            busy_ms = static_cast<float>((t - frame_begin) * 1000.0);
            const double wait = frame_begin + period - t;
            if (wait > 0.001) std::this_thread::sleep_for(std::chrono::duration<double>(wait - 0.0005));
            const double after = platform::Platform::seconds();
            // Keep a fixed cadence; resynchronise after a long frame instead of bursting to catch up.
            frame_begin = after - frame_begin > 2.0 * period ? after : frame_begin + period;
            if (frame_begin > after + period) frame_begin = after;
        }
        const double now = platform::Platform::seconds();
        if (reloader) {
            const auto changes = reloader->poll(now);
            if (!changes.empty()) {
                runtime::AssetHotReloader::apply(changes, &cache, &animations, &tilemaps, &terrains, physics_world->get());
                if (audio_engine)
                    for (const auto& clip : changes.audio) (void)(*audio_engine)->reload_clip(clip);
                if (!changes.prefabs.empty()) (*scripts)->forget_prefabs(); // new instances use the new version
                for (const auto& t : changes.behavior_trees) ai_system.reload(t);
                for (const auto& q : changes.sequences) sequencer_system.reload(q);
                if (!changes.string_tables.empty()) (void)(*scripts)->reload_localization();
                if (!changes.procedural_graphs.empty()) procedural_graphs.reload(); // ADR-2686
                report.assets_reloaded += changes.reimported.size() + changes.audio.size() + changes.prefabs.size() +
                                          changes.materials.size() + changes.shaders.size() +
                                          changes.sprite_sheets.size() + changes.tilesets.size() +
                                          changes.terrains.size() + changes.behavior_trees.size() +
                                          changes.sequences.size() + changes.string_tables.size() +
                                          changes.anim_controllers.size() + changes.procedural_graphs.size();
            }
        }
        if (dynamic_resolution && (!background_pacing || activity.visible())) { // hidden frames render nothing
            const float before = dynamic_resolution->scale();
            const float scale = dynamic_resolution->update(paced ? busy_ms : static_cast<float>(now - last) * 1000.0f);
            if (scale != before) {
                render::RenderSettings rs = view->renderer().settings();
                rs.render_scale = scale;
                view->renderer().set_settings(rs);
            }
        }
        float dt = o.max_frames ? 1.0f / 60.0f : std::clamp(static_cast<float>(now - last), 1e-4f, 0.25f);
        last = now;
        // Scripted key presses (ADR-0952) arrive after the platform's own events for the frame.
        if (!replay)
            for (const auto& k : o.scripted_keys) {
                const std::uint64_t f = report.frames;
                if (f == k.from || f == k.to)
                    (*plat)->input().set_key(platform::key_from_name(k.key), f == k.from);
            }
        if (replay) {
            if (replay->done()) break;
            dt = replay->begin_tick();
        } else if (!o.record.empty()) {
            const auto state = gameplay::sample_input(input);
            recording.add_frame(state, dt);
            captured_input.set(state);
        }
        // The cvars apply inside the simulation, after recording (a capture stores real frame times).
        if (time_scale && !replay && time_scale->get_float() != cvar_scale_seen) {
            cvar_scale_seen = time_scale->get_float();
            gameplay::set_game_time_scale(scene, cvar_scale_seen);
        }
        if (game_paused && !replay && game_paused->get_bool() != cvar_paused_seen) {
            cvar_paused_seen = game_paused->get_bool();
            gameplay::set_game_paused(scene, cvar_paused_seen);
        }
        if (cvar_quit) break;
        if (console_scene_load) {
            auto [next, params] = std::move(*console_scene_load);
            console_scene_load.reset();
            if (auto st = (*scripts)->load_scene(scene, next, std::move(params)); !st)
                GAMUT_LOG_WARN("player", "scene.load {}: {}", next, st.error().message);
            else
                GAMUT_LOG_INFO("player", "loaded {}", next);
        }
        gameplay::set_mouse_look_suspended(scene, gameplay::mouse_capture_wanted(scene) && !mouse_captured);
        sim.tick(scene, dt);
        if (window) {
            const bool want_capture = gameplay::mouse_capture_wanted(scene) && window_focused && !mouse_released &&
                                      gameui::editing(scene).is_null() && !(console && console->is_open());
            if (want_capture != mouse_captured) {
                (*window)->set_relative_mouse(want_capture);
                mouse_captured = want_capture;
            }
        }
        // Graphics settings asked for by the game (ADR-0404), applied between frames.
        if (debug_view_request) { // ADR-1538
            quality.debug_view = *debug_view_request;
            render::RenderSettings rs = view->renderer().settings();
            rs.debug_view = *debug_view_request;
            view->renderer().set_settings(rs);
            GAMUT_LOG_INFO("player", "debug view -> {}", render::debug_view_name(*debug_view_request));
            debug_view_request.reset();
        }
        {
            auto& g = gameplay::graphics_settings(scene);
            if (g.quit_requested) break;
            if (!g.requested_quality.empty() || g.requested_render_scale > 0.0f) {
                if (!g.requested_quality.empty()) {
                    const auto t = g.requested_quality == "auto" ? std::optional<render::QualityTier>(auto_tier)
                                                                 : render::parse_quality_tier(g.requested_quality);
                    if (t && *t != *tier) {
                        const float scale = quality.render_scale;
                        tier = t;
                        quality = settings_for(*tier);
                        quality.render_scale = scale; // the scale is its own setting
                        quality.debug_view = view->renderer().settings().debug_view; // ADR-1538
                        quality = quality.sanitized();
                        GAMUT_LOG_INFO("player", "quality -> {} (asked for by the game)", render::quality_tier_name(*tier));
                    }
                }
                if (g.requested_render_scale > 0.0f) {
                    quality.render_scale = g.requested_render_scale;
                    quality = quality.sanitized();
                }
                view->renderer().set_settings(quality);
                if (dynamic_resolution) {
                    render::DynamicResolutionSettings ds = dynamic_resolution->settings();
                    ds.max_scale = quality.render_scale;
                    ds.min_scale = std::min(proj->settings().dynamic_resolution_min, quality.render_scale);
                    dynamic_resolution.emplace(ds, quality.render_scale);
                }
                report.quality = std::string(render::quality_tier_name(*tier));
                g.quality = report.quality;
                g.render_scale = quality.render_scale;
                g.requested_quality.clear();
                g.requested_render_scale = 0.0f;
                (void)cvars.set("r.quality", g.quality, true);
                (void)cvars.set("r.render_scale", std::format("{}", g.render_scale), true);
            }
            ++fps_window_frames;
            const double t = platform::Platform::seconds();
            if (t - fps_window_start >= 1.0) {
                const float rate = static_cast<float>(fps_window_frames / (t - fps_window_start));
                g.fps = g.fps > 0.0f ? g.fps * 0.5f + rate * 0.5f : rate;
                fps_window_start = t;
                fps_window_frames = 0;
            }
        }
        // Platform text input (IME, on-screen keyboard on phones) only while a UI text field edits.
        if (const bool want_text = !gameui::editing(scene).is_null() || (console && console->is_open());
            want_text != text_input_on) {
            (*window)->set_text_input(want_text);
            text_input_on = want_text;
            ime_area.reset();
        }
        // The IME candidate list follows the edited field's caret. The UI draws in framebuffer
        // pixels; the window wants logical points.
        if (text_input_on)
            if (const auto area = gameui::text_input_area(scene); area && area != ime_area) {
                const math::Vec2 pts = (*window)->size(), px = (*window)->pixel_size();
                const float sx = px.x > 0 ? pts.x / px.x : 1.0f, sy = px.y > 0 ? pts.y / px.y : 1.0f;
                (*window)->set_text_input_area({area->rect.x * sx, area->rect.y * sy}, {area->rect.w * sx, area->rect.h * sy},
                                               static_cast<int>(area->cursor * sx));
                ime_area = area;
            }
        if (replay) {
            if (!replay->end_tick(scene)) GAMUT_LOG_WARN("player", "replay diverged at {}", replay->mismatch());
        } else if (!o.record.empty()) {
            captured_input.end_frame();
            recording.after_tick(scene);
        }
        remote_players.clear();
        if (server)
            for (const net::ClientInfo& c : server->clients())
                if (c.id != net::kServerId && !c.player.is_null() && scene.world().alive(c.player))
                    remote_players.push_back(scene.world_matrix(c.player).transform_point({}));
        stream_world(dt);
        view->renderer().set_frame_time(dt);
        // Surface-shader time follows game time, not the wall clock: animated materials pause
        // with the game and fixed-frame runs render the same pixels every time (ADR-0102).
        view->renderer().set_time(sim.time().time);

        if (device_lost) {
            device_lost = false;
            if (recoveries_left == 0) {
                result = make_error(ErrorCode::DeviceError, dev->lost_reason());
                break;
            }
            if (auto st = recover_device(); !st) {
                result = std::move(st).error();
                break;
            }
        }
        // OpenXR (ADR-2421): the headset's frame first. xrWaitFrame paces the loop to the display;
        // each eye renders through its own SceneView into the runtime's swapchain image.
        if (xr_session) {
            if (!xr_session->poll_events()) {
                GAMUT_LOG_INFO("player", "XR session ended");
                break;
            }
            if (xr_session->running()) {
                auto xf = xr_session->begin_frame();
                if (!xf) {
                    result = std::move(xf).error();
                    break;
                }
                xr_hands = xf->hands;
                report.xr_controllers = std::max(report.xr_controllers, static_cast<std::uint32_t>(xr_hands[0].active) + static_cast<std::uint32_t>(xr_hands[1].active));
                scene.update_transforms();
                const auto primary = runtime::primary_camera(scene);
                const render::Camera3D game_camera = primary ? primary->camera : render::Camera3D::look_at({6, 5, 8}, {0, 0.5f, 0});
                {
                    // What scripts read next update: the same rig the eyes render from.
                    const auto place = [&](const xr::Pose& p, bool tracked) {
                        const xr::Pose w = xr::rig_pose(p, game_camera.position, game_camera.forward());
                        return gameplay::XrPoseState{tracked, w.position, w.orientation};
                    };
                    xr_script.active = true;
                    if (!xf->eyes.empty()) {
                        xr::Pose head = xf->eyes[0].pose;
                        if (xf->eyes.size() > 1) head.position = (xf->eyes[0].pose.position + xf->eyes[1].pose.position) * 0.5f;
                        xr_script.head = place(head, xf->tracked);
                    }
                    for (std::size_t h = 0; h < 2; ++h) {
                        const xr::Controller& c = xf->hands[h];
                        gameplay::XrHandState& out = xr_script.hands[h];
                        out.active = c.active;
                        out.grip = place(c.grip, c.grip_tracked);
                        out.aim = place(c.aim, c.aim_tracked);
                        out.trigger = c.trigger;
                        out.squeeze = c.squeeze;
                        out.thumbstick = c.thumbstick;
                        out.thumbstick_click = c.thumbstick_click;
                        out.primary = c.primary;
                        out.secondary = c.secondary;
                        out.menu = c.menu;
                    }
                }
                Status eyes_ok;
                if (xf->should_render) {
                    const math::Mat4 origin = xr::rig_origin(game_camera.position, game_camera.forward());
                    runtime::SceneViewOptions eye_options;
                    eye_options.draw_world = gameplay::graphics_settings(scene).draw_world;
                    eye_options.draw_ui = false; // screen-space canvases have no place in a headset yet
                    auto xcmd = dev->begin_commands();
                    for (std::size_t e = 0; e < xf->eyes.size() && e < eye_views.size() && eyes_ok; ++e) {
                        const xr::Eye& eye = xf->eyes[e];
                        render::SceneRenderer& er = eye_views[e]->renderer();
                        er.set_settings(view->renderer().settings());
                        er.set_frame_time(dt);
                        er.set_time(sim.time().time);
                        const render::Camera3D cam = xr::eye_camera(eye.pose, eye.fov, game_camera.z_near, game_camera.z_far, origin);
                        eye_options.camera_3d = &cam;
                        if (auto r = eye_views[e]->render(xcmd, scene, cache, eye.target, eye.width, eye.height, eye_options); !r)
                            eyes_ok = std::move(r).error();
                        if (e == 0) {
                            xr_mirror = xr::mirror_camera(cam, game_camera.fov_y);
                            xr_mirror_valid = true;
                        }
                    }
                    xcmd.submit(); // before end_frame releases the images to the compositor
                }
                if (!eyes_ok) {
                    result = std::move(eyes_ok).error();
                    break;
                }
                if (auto st = xr_session->end_frame(*xf); !st) {
                    result = std::move(st).error();
                    break;
                }
                report.xr_frames = xr_session->stats().frames_submitted;
            } else {
                xr_script.active = false; // scripts see no headset until the session runs
                // Not yet (or no longer) running: nothing paces the loop.
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        // Nothing on screen to draw into (ADR-1525): the game keeps running at the paced rate.
        if (background_pacing && !activity.visible()) continue;
        auto cmd = dev->begin_commands();
        std::uint32_t sw = 0, sh = 0;
        const rhi::TextureHandle swap = cmd.acquire_swapchain(**window, sw, sh);
        if (!swap) {
            cmd.submit();
            device_lost = dev->lost();
            // No swapchain image without a minimise event (some window systems send none):
            // vsync paces nothing, so wait a hidden window's period instead of spinning.
            if (background_pacing && !paced && !device_lost)
                std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / player::kHiddenWindowFps));
            continue;
        }
        if (!frame || fw != sw || fh != sh) {
            if (frame) dev->destroy(frame);
            rhi::TextureDesc d;
            d.name = "player_frame";
            d.width = fw = sw;
            d.height = fh = sh;
            d.usage = rhi::TextureUsageColorTarget | rhi::TextureUsageSampled;
            auto t = dev->create_texture(d);
            if (!t) {
                result = std::move(t).error();
                cmd.submit();
                break;
            }
            frame = *t;
        }
        GAMUT_PROFILE_SCOPE("frame.render");
        const std::uint64_t draws_before = dev->stats().draw_calls;
        {
            // Notches, cutouts and system bars (ADR-1155), in the frame's pixels.
            const platform::WindowInsets in = (*window)->safe_insets();
            gameui::set_safe_insets(scene, {in.left, in.top, in.right, in.bottom});
        }
        if (audio_engine)
            for (const auto& [var, bus] : volume_vars)
                if (const float v = (*audio_engine)->bus_volume(bus); player::volume_var_stale(var->get_float(), v))
                    (void)cvars.set(var->name(), std::format("{}", v), true);
        runtime::SceneViewOptions view_options;
        view_options.draw_world = gameplay::graphics_settings(scene).draw_world; // ADR-0404
        if (xr_mirror_valid) view_options.camera_3d = &xr_mirror; // the window mirrors the left eye
        const bool draw_colliders = physics_debug && physics_debug->get_bool(), draw_navmesh = nav_debug && nav_debug->get_bool();
        const bool draw_ai = ai_debug && ai_debug->get_bool();
        if (draw_colliders || draw_navmesh || draw_ai) {
            view_options.overlay_3d = [&](render::SceneRenderer& r) {
                debug_lines.clear();
                (void)player::debug_draw_lines(scene, draw_colliders, draw_navmesh, debug_lines, &(*physics_world)->mesh_cache(), draw_ai);
                for (const physics::DebugLine& l : debug_lines) r.line(l.a, l.b, l.color);
            };
            // ADR-1556: 2D views draw the same lines on the XY plane (2D colliders live there),
            // about 1.5 pixels wide, above every sprite layer.
            view_options.overlay_2d = [&](render::SpriteBatch& b) {
                debug_lines.clear();
                (void)player::debug_draw_lines(scene, draw_colliders, draw_navmesh, debug_lines, &(*physics_world)->mesh_cache(), draw_ai);
                const float px = (b.view_max().y - b.view_min().y) / static_cast<float>(std::max<std::uint32_t>(fh, 1u));
                for (const physics::DebugLine& l : debug_lines)
                    b.draw_line({l.a.x, l.a.y}, {l.b.x, l.b.y}, 1.5f * px, l.color, std::numeric_limits<std::int32_t>::max());
            };
        }
        if (screenshot_pending && !screenshot_options.ui) view_options.draw_ui = false;
        // ADR-1646: frames headed for capture_dir also keep their pre-tone-map colour.
        const bool hdr_capture = o.capture_hdr && !o.capture_dir.empty() && o.max_frames &&
                                 (report.frames + 1) % std::max<std::uint32_t>(o.capture_every, 1) == 0;
        view->renderer().set_hdr_readback(hdr_capture);
        auto rendered = view->render(cmd, scene, cache, frame, fw, fh, view_options);
        view->renderer().set_hdr_readback(false);
        // ADR-1557: an `xN` screenshot renders the same frame again at N times the size.
        rhi::TextureHandle shot_frame{};
        std::uint32_t shot_w = fw, shot_h = fh;
        if (rendered && screenshot_pending) {
            const std::uint32_t k = player::screenshot_scale(screenshot_options.scale, fw, fh);
            if (k > 1) {
                rhi::TextureDesc d;
                d.name = "player_screenshot";
                d.width = shot_w = fw * k;
                d.height = shot_h = fh * k;
                d.usage = rhi::TextureUsageColorTarget | rhi::TextureUsageSampled;
                if (auto t = dev->create_texture(d)) {
                    shot_frame = *t;
                    if (auto big = view->render(cmd, scene, cache, shot_frame, shot_w, shot_h, view_options); !big) {
                        GAMUT_LOG_WARN("player", "screenshot: {}", big.error().message);
                        dev->destroy(shot_frame);
                        shot_frame = {};
                    }
                } else {
                    GAMUT_LOG_WARN("player", "screenshot: {}", t.error().message);
                }
                if (!shot_frame) shot_w = fw, shot_h = fh;
            }
        }
        if (!rendered) {
            result = std::move(rendered).error();
            cmd.submit();
            break;
        }
        if (dev->lost()) { // submissions kept failing while the swapchain still worked
            cmd.submit();
            if (shot_frame) dev->destroy(shot_frame);
            device_lost = true;
            continue;
        }
        last_view = *rendered;
        last_view_draws = dev->stats().draw_calls - draws_before;
        last_view_passes = rendered->mode == runtime::ViewMode::ThreeD
                               ? static_cast<std::uint32_t>(view->renderer().graph_info().executed_passes.size())
                               : 0;
        // Overlays (the console, r.show_fps) are left out of a console screenshot's frame.
        const bool draw_console = console && console->is_open() && !screenshot_pending;
        const bool draw_fps = show_fps && show_fps->get_bool() && !screenshot_pending && window;
        if ((draw_console || draw_fps) && !overlay_failed) {
            if (!console_ui) {
                auto u = ui::UiContext::create(*gpu, rhi::Format::RGBA8_UNORM, nullptr, nullptr, {});
                if (u) {
                    console_ui = std::move(u).value();
                } else {
                    GAMUT_LOG_WARN("player", "developer console: {}", u.error().message);
                    overlay_failed = true;
                }
            }
            if (console_ui) {
                const float scale = std::max(1.0f, (*window)->display_scale());
                console_ui->new_frame(dt, {static_cast<float>(fw), static_cast<float>(fh)});
                if (draw_console)
                    draw_dev_console(ImGui::GetForegroundDrawList(), *console, static_cast<float>(fw), static_cast<float>(fh),
                                     scale, platform::Platform::seconds());
                if (draw_fps)
                    draw_fps_overlay(ImGui::GetForegroundDrawList(), gameplay::graphics_settings(scene).fps,
                                     paced ? busy_ms : dt * 1000.0f, static_cast<float>(fw), scale);
                if (auto st = console_ui->render_to(cmd, frame, false); !st)
                    GAMUT_LOG_WARN("player", "developer console: {}", st.error().message);
            }
        }
        cmd.blit(frame, swap);
        ++report.frames;
        const bool last_frame = o.max_frames && report.frames >= o.max_frames;
        // Frame sequence for perceptual comparison (ADR-0102): every capture_every-th frame of a
        // fixed-step run, so two runs of the same project write comparable sequences.
        const bool capture = !o.capture_dir.empty() && o.max_frames && report.frames % std::max<std::uint32_t>(o.capture_every, 1) == 0;
        // Video (ADR-0436): 1/60 s of mixed audio every step, a frame every 60/fps steps.
        if (recording_video && audio_engine) {
            const std::uint32_t ch = (*audio_engine)->channels();
            audio_samples_due += (*audio_engine)->sample_rate();
            const std::size_t n = static_cast<std::size_t>(audio_samples_due / 60);
            audio_samples_due %= 60;
            audio_block.assign(n * ch, 0.0f);
            const std::size_t got = (*audio_engine)->render(audio_block.data(), n);
            std::fill(audio_block.begin() + static_cast<std::ptrdiff_t>(got * ch), audio_block.end(), 0.0f);
            video_audio.insert(video_audio.end(), audio_block.begin(), audio_block.end());
        }
        const bool video_frame = recording_video && report.frames % video_every == 0;
        if (!last_frame && !capture && !video_frame && !screenshot_pending) {
            cmd.submit();
            continue;
        }
        cmd.submit_and_wait();
        const auto save_frame = [&](const fs::Path& png) -> Status {
            auto px = dev->read_texture(frame);
            if (!px) return std::move(px).error();
            render::Image img{fw, fh, std::move(px).value()};
            for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
            return render::save_png(png, img);
        };
        if (screenshot_pending) {
            std::error_code dir_ec;
            std::filesystem::create_directories(screenshot_pending->parent_path(), dir_ec);
            Status st = shot_frame ? Status{} : save_frame(*screenshot_pending);
            if (shot_frame) {
                auto px = dev->read_texture(shot_frame);
                if (px) {
                    render::Image img{shot_w, shot_h, std::move(px).value()};
                    for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
                    st = render::save_png(*screenshot_pending, img);
                } else {
                    st = std::move(px).error();
                }
                dev->destroy(shot_frame);
            }
            if (st)
                GAMUT_LOG_INFO("player", "screenshot saved to {} ({}x{})", screenshot_pending->string(), shot_w, shot_h);
            else
                GAMUT_LOG_WARN("player", "screenshot: {}", st.error().message);
            screenshot_pending.reset();
            screenshot_options = {};
        }
        if (video_frame) {
            if (!video_out) {
                auto enc = VideoEncoder::open(o.video, static_cast<int>(fw), static_cast<int>(fh), static_cast<int>(o.video_fps));
                if (!enc) {
                    result = std::move(enc).error();
                    break;
                }
                video_out = std::move(enc).value();
            }
            auto px = dev->read_texture(frame);
            if (!px) {
                result = std::move(px).error();
                break;
            }
            if (auto st = video_out->write_frame(*px); !st) {
                result = std::move(st);
                break;
            }
        }
        if (capture) {
            std::error_code dir_ec;
            std::filesystem::create_directories(o.capture_dir, dir_ec);
            char name[32];
            std::snprintf(name, sizeof name, "frame_%05llu.png", static_cast<unsigned long long>(report.frames));
            if (auto st = save_frame(o.capture_dir / name); !st) {
                result = std::move(st);
                break;
            }
            ++report.frames_captured;
            if (o.capture_hdr) {
                auto hdr = view->renderer().read_hdr_color();
                if (!hdr) {
                    result = std::move(hdr).error();
                    break;
                }
                if (hdr->empty()) {
                    GAMUT_LOG_WARN("player", "frame {}: no pre-tone-map colour (2D or debug view); no .hdr written", report.frames);
                } else {
                    auto bytes = render::encode_hdr(*hdr);
                    if (!bytes) {
                        result = std::move(bytes).error();
                        break;
                    }
                    std::snprintf(name, sizeof name, "frame_%05llu.hdr", static_cast<unsigned long long>(report.frames));
                    if (auto st = fs::write_atomic(o.capture_dir / name, *bytes); !st) {
                        result = std::move(st);
                        break;
                    }
                    ++report.hdr_frames_captured;
                }
            }
        }
        if (!last_frame) continue;
        if (!o.screenshot.empty()) result = save_frame(o.screenshot);
        break;
    }
    if (video_out) {
        report.video_frames = video_out->frames();
        const std::uint32_t ch = audio_engine ? (*audio_engine)->channels() : 0u;
        const std::uint32_t rate = audio_engine ? (*audio_engine)->sample_rate() : 0u;
        video_out->append_audio(video_audio);
        if (auto st = video_out->finish(ch, rate); !st && result.ok()) result = std::move(st).error();
    }
    report.assets_streamed = cache.async_stats().uploaded;
    // view and dev are null when a device-loss recovery failed part way (ADR-0157).
    if (view && last_view.mode == runtime::ViewMode::ThreeD) report.render_path = view->renderer().path_report();
    if (server) {
        const auto joined = server->diagnostics().clients;
        report.net_status = "hosted the session; " + std::to_string(joined) + (joined == 1 ? " client" : " clients") + " connected at exit";
        server->shutdown(sim.time().time);
    }
    if (client) {
        report.net_status = client->diagnostics().status;
        client->disconnect(sim.time().time);
    }
    if (replay) {
        report.digests_checked = replay->digests_checked();
        report.replay_mismatch = replay->mismatch();
    }
    if (!o.record.empty() && !recording.frames.empty()) {
        recording.finish(scene);
        if (auto st = recording.save(o.record); !st && result.ok()) result = std::move(st).error();
    }
    if (frame_profiler) {
        if (dev && dev->gpu_timing()) dev->wait_idle(); // the last frames' GPU timings
        profile_frame();
        report.profile = frame_profiler->report();
        add_profile_counters(report.profile);
        if (!o.profile.empty())
            if (auto st = fs::write_text_atomic(o.profile, profiler::report_json(report.profile)); !st && result.ok()) result = std::move(st).error();
        if (!o.trace.empty()) {
            frame_profiler->stop_recording(); // a shorter session keeps what was recorded
            auto zones = frame_profiler->take_recording();
            if (auto st = profiler::write_chrome_trace(o.trace, zones); !st && result.ok()) result = std::move(st).error();
        }
    }
    if (dev) {
        dev->wait_idle();
        if (frame) dev->destroy(frame);
    }
    report.seconds = platform::Platform::seconds() - start;
    report.script_errors = (*scripts)->stats().errors;
    report.scene_loads = (*scripts)->stats().scene_loads;
    report.final_scene = (*scripts)->current_scene();
    if (streamer) {
        report.world_cells_peak = peak_cells;
        report.world_hlod_peak = peak_proxies;
        report.world_cell_loads = streamer->stats().loads;
    }
    if (!result.ok()) return std::move(result).error();
    return report;
}

} // namespace gamut::player
