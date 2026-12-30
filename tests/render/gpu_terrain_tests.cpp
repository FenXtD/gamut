// SPDX-License-Identifier: Apache-2.0
// Terrain (ADR-0063) renders its chunks through the built-in splat surface shader: layer tints
// follow the splat map and edits re-upload only the touched chunks.
#include <limits>
#include "gpu_fixture.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/procgen/tree.hpp"
#include "gamut/terrain/terrain.hpp"

#include <chrono>
#include <cmath>

using namespace gamut;
using namespace gamut::scene;
using gamut::test::channel;
using gamut::test::gpu;
using gamut::test::pixel;

namespace {
constexpr std::uint32_t W = 96, H = 64;

struct Frame {
    std::vector<std::uint8_t> px;
    runtime::ExtractStats stats;
    render::SceneStats render;
    double extract_ms{0}, render_ms{0}; // CPU time of extract_scene and render() recording+submit
};

Frame draw(Scene& s, runtime::GpuAssetCache& cache, const render::RenderSettings* settings = nullptr) {
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    if (settings) (*sr)->set_settings(*settings);
    auto target = test::make_target(W, H);
    s.update_transforms();
    Frame f;
    const auto t0 = std::chrono::steady_clock::now();
    f.stats = runtime::extract_scene(s, cache, **sr, {});
    const auto t1 = std::chrono::steady_clock::now();
    auto cmd = dev.begin_commands();
    REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
    const auto t2 = std::chrono::steady_clock::now();
    cmd.submit_and_wait();
    f.render = (*sr)->stats();
    f.extract_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    f.render_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
    auto px = dev.read_texture(target);
    REQUIRE(px.ok());
    test::save_output("terrain", W, H, *px);
    f.px = std::move(*px);
    dev.destroy(target);
    return f;
}
} // namespace

TEST_CASE("gpu: terrain chunks draw with splat-blended layer tints") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    // Flat field: layer 0 (red) for x < 0, layer 1 (green) for x > 0.
    auto hf_r = terrain::make_flat(65, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < hf->resolution; ++x)
            hf->splat[hf->index(x, z)] = terrain::pack_weights(x < 32 ? math::Vec4{1, 0, 0, 0} : math::Vec4{0, 1, 0, 0});
    hf->touch_all();
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(id, hf);

    Scene s;
    const Entity cam = s.create("Camera");
    s.world().get<Transform>(cam)->position = {0, 12, 0};
    s.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
    s.world().add<CameraComponent>(cam);
    const Entity t = s.create("Terrain");
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {40, 4, 40};
    comp.layer0_tint = {0.8f, 0.05f, 0.05f, 1};
    comp.layer1_tint = {0.05f, 0.8f, 0.05f, 1};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(t, comp);
    s.update_transforms();
    system.update(s);

    runtime::GpuAssetCache cache(*gpu().ctx, nullptr);
    REQUIRE(cache.terrain_shader().ok());
    Frame a = draw(s, cache);
    CHECK(a.stats.terrain_chunks == 4);
    CHECK(a.stats.missing_assets == 0);
    const auto l = pixel(a.px, W, 20, 32), r = pixel(a.px, W, 76, 32);
    MESSAGE("left " << channel(l, 0) << "," << channel(l, 1) << " right " << channel(r, 0) << "," << channel(r, 1));
    CHECK(channel(l, 0) > channel(l, 1) + 40);
    CHECK(channel(r, 1) > channel(r, 0) + 40);
    CHECK(cache.procedural_count() == 4);

    // Repaint the left half green: only the two left chunks are rebuilt and uploaded.
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < 30; ++x) hf->splat[hf->index(x, z)] = terrain::pack_weights({0, 1, 0, 0});
    hf->touch(0, 0, 29, 64);
    const std::uint32_t rebuilds = system.stats().chunk_rebuilds;
    system.update(s);
    CHECK(system.stats().chunk_rebuilds == rebuilds + 2);
    a = draw(s, cache);
    const auto l2 = pixel(a.px, W, 20, 32);
    CHECK(channel(l2, 1) > channel(l2, 0) + 40);
    cache.clear();
}

TEST_CASE("gpu: foliage draws its mesh renderer on the painted layer within the draw distance") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    // Layer 1 painted on the right half only: blue cubes scatter there and nowhere else.
    auto hf_r = terrain::make_flat(65, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < hf->resolution; ++x)
            hf->splat[hf->index(x, z)] = terrain::pack_weights(x < 32 ? math::Vec4{1, 0, 0, 0} : math::Vec4{0, 1, 0, 0});
    hf->touch_all();
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(id, hf);

    Scene s;
    const Entity cam = s.create("Camera");
    s.world().get<Transform>(cam)->position = {0, 12, 0};
    s.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
    s.world().add<CameraComponent>(cam);
    const Entity t = s.create("Terrain");
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {40, 4, 40};
    comp.layer0_tint = {0.6f, 0.6f, 0.6f, 1};
    comp.layer1_tint = {0.6f, 0.6f, 0.6f, 1};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(t, comp);
    const Entity bushes = s.create("Bushes", t);
    terrain::FoliageComponent f;
    f.layer = 1;
    f.min_weight = 0.5f;
    f.density = 2.0f;
    f.min_scale = f.max_scale = 0.6f;
    s.world().add<terrain::FoliageComponent>(bushes, f);
    MeshRendererComponent mr;
    mr.primitive = "cube";
    mr.base_color = {0.05f, 0.1f, 0.9f, 1};
    s.world().add<MeshRendererComponent>(bushes, mr);
    s.update_transforms();
    system.update(s);
    const auto* rt = s.world().get<terrain::FoliageRuntime>(bushes);
    REQUIRE(rt);
    CHECK(rt->instances > 1000u);
    for (const auto& chunk : rt->chunks)
        for (const auto& m : chunk) CHECK(m.transform_point({}).x >= -0.4f);

    runtime::GpuAssetCache cache(*gpu().ctx, nullptr);
    Frame a = draw(s, cache);
    CHECK(a.stats.foliage_instances == rt->instances);
    CHECK(a.stats.meshes == 1);
    // GPU instancing: the hundreds of visible cubes are a handful of instanced draws (split only by LOD level
    // and reflection probe), not one draw per instance; shadows likewise per cascade.
    MESSAGE("foliage " << rt->instances << " instances: visible " << a.render.visible << ", main batches "
                       << a.render.main_batches << ", shadow batches " << a.render.shadow_batches << " ("
                       << a.render.shadow_cascades << " cascades), extract " << a.extract_ms << " ms, render "
                       << a.render_ms << " ms");
    // Foliage draws from a retained instance group (ADR-0164): visibility is per cluster.
    CHECK(a.render.group_instances_drawn > 200u); // the rest is outside the top-down frustum
    CHECK(a.render.group_instances_drawn < rt->instances);
    CHECK(a.render.instances_uploaded <= a.stats.terrain_chunks * 2u); // terrain only, no foliage copies
    // Visible clusters merge into runs; frustum-culled clusters split them (ADR-0164).
    CHECK(a.render.main_batches <= a.stats.terrain_chunks + 2u + a.render.group_clusters_visible / 4u);
    CHECK(a.render.shadow_batches <= (a.stats.terrain_chunks + 2u) * std::max(a.render.shadow_cascades, 1u));
    const auto l = pixel(a.px, W, 20, 32), r = pixel(a.px, W, 76, 32);
    MESSAGE("left " << channel(l, 0) << "," << channel(l, 2) << " right " << channel(r, 0) << "," << channel(r, 2));
    // Bare (lit grey) ground on the left; the right is mostly covered by blue cubes.
    CHECK(channel(r, 0) + 60 < channel(l, 0));
    CHECK(channel(r, 2) > channel(r, 0) + 100);
    CHECK(channel(l, 2) < channel(l, 0) + 80);

    // A short draw distance keeps only instances near the camera (12 m above the centre).
    s.world().get<terrain::FoliageComponent>(bushes)->draw_distance = 14.0f;
    system.update(s);
    a = draw(s, cache);
    CHECK(a.stats.foliage_instances > 0u);
    CHECK(a.stats.foliage_instances < rt->instances / 2);

    // Tier foliage range (ADR-0150): half the distance keeps about a quarter of the instances,
    // and a zero shadow fraction leaves them lit but out of every shadow pass.
    {
        s.world().get<terrain::FoliageComponent>(bushes)->draw_distance = 30.0f;
        const Entity sun = s.create("Sun");
        s.world().get<Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-60));
        s.world().add<scene::LightComponent>(sun).shadows = true;
        system.update(s);
        render::RenderSettings full = render::RenderSettings::preset(render::QualityTier::High);
        const Frame base = draw(s, cache, &full);
        render::RenderSettings near = full;
        near.foliage_distance_scale = 0.5f;
        near.foliage_shadow_fraction = 0.0f;
        const Frame reduced = draw(s, cache, &near);
        MESSAGE("foliage range: instances " << base.stats.foliage_instances << " -> " << reduced.stats.foliage_instances
                                            << ", shadow casters " << base.render.shadow_casters << " -> "
                                            << reduced.render.shadow_casters << ", shadow triangles "
                                            << base.render.shadow_triangles << " -> " << reduced.render.shadow_triangles);
        CHECK(reduced.stats.foliage_instances > 0u);
        CHECK(reduced.stats.foliage_instances * 2u < base.stats.foliage_instances);
        // Shadow casters are counted per cluster for foliage; triangles show the work removed.
        CHECK(reduced.render.shadow_casters < base.render.shadow_casters);
        CHECK(reduced.render.shadow_triangles * 2u < base.render.shadow_triangles);
        CHECK(reduced.render.shadow_casters <= base.stats.terrain_chunks + 1u); // terrain only
        render::RenderSettings bad = full;
        bad.foliage_distance_scale = std::numeric_limits<float>::quiet_NaN();
        bad.foliage_shadow_fraction = 7.0f;
        const render::RenderSettings clean = bad.sanitized();
        CHECK(clean.foliage_distance_scale == 1.0f);
        CHECK(clean.foliage_shadow_fraction == 1.0f);
        CHECK(render::RenderSettings::preset(render::QualityTier::Low).foliage_distance_scale < 1.0f);
        CHECK(full.foliage_distance_scale == 1.0f);
        s.destroy(sun);
    }

    // Dense scatter (tens of thousands of instances): still a handful of instanced draws. The
    // CPU times are reported for the record (lavapipe host, not a gate).
    auto* fc = s.world().get<terrain::FoliageComponent>(bushes);
    fc->draw_distance = 1000.0f;
    fc->density = 32.0f;
    system.update(s);
    REQUIRE(rt->instances > 20000u);
    a = draw(s, cache);
    MESSAGE("dense foliage " << rt->instances << " instances: visible " << a.render.visible << ", main batches "
                             << a.render.main_batches << ", shadow batches " << a.render.shadow_batches
                             << ", extract " << a.extract_ms << " ms, render " << a.render_ms << " ms");
    CHECK(a.stats.foliage_instances == rt->instances);
    // Visible clusters merge into runs; frustum-culled clusters split them (ADR-0164).
    CHECK(a.render.main_batches <= a.stats.terrain_chunks + 2u + a.render.group_clusters_visible / 4u);
    CHECK(a.render.shadow_batches <= (a.stats.terrain_chunks + 2u) * std::max(a.render.shadow_cascades, 1u));
    {
        // Steady state with one renderer (pipelines and groups warm): CPU time of extract_scene and
        // render() recording, mean of frames 3..12, for the record (lavapipe host, not a gate).
        auto& dev = gpu().ctx->device();
        auto sr = render::SceneRenderer::create(*gpu().ctx);
        REQUIRE(sr.ok());
        auto target = test::make_target(W, H);
        double extract = 0, record = 0;
        for (int frame = 0; frame < 12; ++frame) {
            const auto t0 = std::chrono::steady_clock::now();
            const auto st = runtime::extract_scene(s, cache, **sr, {});
            const auto t1 = std::chrono::steady_clock::now();
            auto cmd = dev.begin_commands();
            REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
            const auto t2 = std::chrono::steady_clock::now();
            cmd.submit_and_wait();
            CHECK(st.foliage_instances == rt->instances);
            if (frame < 2) continue;
            extract += std::chrono::duration<double, std::milli>(t1 - t0).count();
            record += std::chrono::duration<double, std::milli>(t2 - t1).count();
        }
        MESSAGE("dense foliage steady state: extract " << extract / 10 << " ms, render " << record / 10
                                                       << " ms per frame, instances uploaded "
                                                       << (*sr)->stats().instances_uploaded);
        // A brush dab touches one chunk: only that tile's retained group is rebuilt, not the
        // whole layer (one group per tile of chunks).
        const std::uint64_t warm = (*sr)->cached_instance_group_builds();
        CHECK((*sr)->cached_instance_groups() > 1u);
        hf->touch(40, 2, 44, 6);
        system.update(s);
        for (int frame = 0; frame < 2; ++frame) {
            const auto st = runtime::extract_scene(s, cache, **sr, {});
            CHECK(st.foliage_instances == rt->instances);
            auto cmd = dev.begin_commands();
            REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
            cmd.submit_and_wait();
        }
        CHECK((*sr)->cached_instance_group_builds() == warm + 1u);
        dev.destroy(target);
    }
    cache.clear();
}

// Chunk boundaries during zoom. Rolling hills seen
// at a grazing angle mix LOD levels between neighbouring chunks; at every FOV the LOD frame must
// not open a crack where the LOD 0 frame shows ground (skirts hide level mismatches).
TEST_CASE("gpu: foliage beyond its impostor distance draws baked octahedral cards (ADR-0956)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto hf_r = terrain::make_flat(65, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(id, hf);
    Scene s;
    const Entity cam = s.create("Camera");
    s.world().get<Transform>(cam)->position = {0, 12, 0};
    s.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90));
    s.world().add<CameraComponent>(cam);
    const Entity sun = s.create("Sun");
    s.world().get<Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-60));
    s.world().add<scene::LightComponent>(sun).shadows = true;
    const Entity t = s.create("Terrain");
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {40, 4, 40};
    comp.layer0_tint = {0.6f, 0.6f, 0.6f, 1};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(t, comp);
    const Entity bushes = s.create("Bushes", t);
    terrain::FoliageComponent f;
    f.layer = 0;
    f.density = 0.5f;
    f.min_scale = f.max_scale = 1.2f;
    f.draw_distance = 1000.0f;
    s.world().add<terrain::FoliageComponent>(bushes, f);
    MeshRendererComponent mr;
    mr.primitive = "sphere";
    mr.base_color = {0.05f, 0.1f, 0.9f, 1};
    s.world().add<MeshRendererComponent>(bushes, mr);
    s.update_transforms();
    system.update(s);
    const auto* rt = s.world().get<terrain::FoliageRuntime>(bushes);
    REQUIRE(rt);
    REQUIRE(rt->instances > 100u);
    runtime::GpuAssetCache cache(*gpu().ctx, nullptr);
    const auto blue_share = [](const Frame& fr) {
        double blue = 0, all = 0;
        for (std::size_t i = 0; i + 3 < fr.px.size(); i += 4) {
            blue += fr.px[i + 2];
            all += fr.px[i] + fr.px[i + 1] + fr.px[i + 2];
        }
        return blue / std::max(all, 1.0);
    };

    // Meshes only.
    const Frame mesh = draw(s, cache);
    CHECK(mesh.stats.foliage_instances == rt->instances);
    CHECK(mesh.stats.foliage_impostors == 0u);
    CHECK(cache.impostor_bakes() == 0u);
    if (gpu().ctx->device().capabilities().backend == rhi::Backend::GLES) {
        // The impostor shader samples two atlases; GLES surface shaders get one texture, so the
        // bake is refused and every instance keeps drawing as a mesh.
        s.world().get<terrain::FoliageComponent>(bushes)->impostor_distance = 5.0f;
        const Frame fallback = draw(s, cache);
        CHECK(cache.impostor_bakes() == 0u);
        CHECK(fallback.stats.foliage_instances == rt->instances);
        CHECK(fallback.stats.foliage_impostors == 0u);
        return;
    }

    // Every instance is farther than 5 m from the camera 12 m up: all cards, baked once.
    s.world().get<terrain::FoliageComponent>(bushes)->impostor_distance = 5.0f;
    const Frame cards = draw(s, cache);
    CHECK(cache.impostor_bakes() == 1u);
    CHECK(cards.stats.foliage_instances == rt->instances);
    CHECK(cards.stats.foliage_impostors == rt->instances);
    // The cards draw through the impostor surface shader, the meshes through built-in PBR.
    MESSAGE("impostors: surface shader draws " << mesh.render.surface_shader_draws << " -> " << cards.render.surface_shader_draws
                                               << ", extract " << mesh.extract_ms << " -> " << cards.extract_ms << " ms (bake included)"
                                               << "; blue share " << blue_share(mesh) << " -> " << blue_share(cards));
    CHECK(cards.render.surface_shader_draws > mesh.render.surface_shader_draws);
    // They look like the spheres from above: the frame stays about as blue.
    CHECK(blue_share(mesh) > 0.4);
    CHECK(std::abs(blue_share(cards) - blue_share(mesh)) < 0.08);
    (void)draw(s, cache);
    CHECK(cache.impostor_bakes() == 1u); // cached

    // A distance between the nearest and farthest instances splits them: near meshes, far cards.
    s.world().get<terrain::FoliageComponent>(bushes)->impostor_distance = 16.0f;
    const Frame split = draw(s, cache);
    CHECK(split.stats.foliage_impostors > 0u);
    CHECK(split.stats.foliage_impostors < rt->instances);
    CHECK(split.stats.foliage_instances >= rt->instances); // the cross-fade band counts both

    // Beyond the draw distance (or 0) there are no cards.
    s.world().get<terrain::FoliageComponent>(bushes)->impostor_distance = 2000.0f;
    CHECK(draw(s, cache).stats.foliage_impostors == 0u);

    // With asynchronous loading the bake runs on a Background job: meshes keep drawing at
    // every distance until it finishes, then the cards take over.
    {
        jobs::JobSystem js(2);
        runtime::GpuAssetCache async_cache(*gpu().ctx, nullptr);
        async_cache.set_async_loading(&js);
        s.world().get<terrain::FoliageComponent>(bushes)->impostor_distance = 5.0f;
        const Frame first = draw(s, async_cache);
        // The terrain shader was compiled on a worker when async loading began (ADR-1537); the
        // first draw only created the GPU object from it. So was the impostor bake's (ADR-1541).
        CHECK(async_cache.builtin_shaders_prewarmed() >= 1u);
        CHECK(first.stats.foliage_instances == rt->instances);
        CHECK(first.stats.foliage_impostors <= rt->instances);
        if (async_cache.impostor_bakes_pending() == 1u) CHECK(first.stats.foliage_impostors == 0u);
        async_cache.finish_loads();
        const Frame later = draw(s, async_cache);
        CHECK(async_cache.builtin_shaders_prewarmed() == 2u);
        CHECK(async_cache.impostor_bakes_pending() == 0u);
        CHECK(async_cache.impostor_bakes() == 1u);
        CHECK(later.stats.foliage_impostors == rt->instances);
        async_cache.set_async_loading(nullptr);
        async_cache.clear();
    }

    // Background bakes alone (ADR-0963, what Studio uses): synchronous asset loads, the bake on
    // a job; meshes draw until it lands.
    {
        jobs::JobSystem js(2);
        runtime::GpuAssetCache bg_cache(*gpu().ctx, nullptr);
        bg_cache.set_background_bakes(&js);
        CHECK_FALSE(bg_cache.async_loading());
        CHECK(bg_cache.bake_jobs() == &js);
        const Frame first = draw(s, bg_cache);
        CHECK(first.stats.foliage_instances == rt->instances);
        if (bg_cache.impostor_bakes_pending() == 1u) CHECK(first.stats.foliage_impostors == 0u);
        bg_cache.finish_loads(); // waits; the atlas uploads on the next draw
        const Frame later = draw(s, bg_cache);
        CHECK(bg_cache.impostor_bakes_pending() == 0u);
        CHECK(bg_cache.impostor_bakes() == 1u);
        CHECK(later.stats.foliage_impostors == rt->instances);
        bg_cache.set_background_bakes(nullptr);
        CHECK(bg_cache.bake_jobs() == nullptr);
        bg_cache.clear();
    }
}

TEST_CASE("gpu: procedural trees scatter as a foliage species with impostors (ADR-0962)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    procgen::register_tree_components();
    auto hf_r = terrain::make_flat(65, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(id, hf);
    Scene s;
    const Entity cam = s.create("Camera");
    s.world().get<Transform>(cam)->position = {0, 14, 34};
    s.world().get<Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-22));
    s.world().add<CameraComponent>(cam);
    const Entity sun = s.create("Sun");
    s.world().get<Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-55));
    s.world().add<scene::LightComponent>(sun).shadows = true;
    const Entity t = s.create("Terrain");
    terrain::TerrainComponent comp;
    comp.data = id;
    comp.size = {80, 4, 80};
    comp.layer0_tint = {0.45f, 0.4f, 0.32f, 1};
    comp.collision = false;
    s.world().add<terrain::TerrainComponent>(t, comp);
    const Entity forest = s.create("Forest", t);
    terrain::FoliageComponent f;
    f.layer = 0;
    f.density = 0.02f;
    f.draw_distance = 1000.0f;
    s.world().add<terrain::FoliageComponent>(forest, f);
    auto& tree = s.world().add<procgen::TreeComponent>(forest);
    tree.kind = procgen::TreeKind::Branched;
    tree.single_mesh = true;
    tree.height = 6.0f;
    REQUIRE(procgen::build_trees(s) == 1);
    REQUIRE(s.world().get<MeshRendererComponent>(forest));
    s.update_transforms();
    system.update(s);
    const auto* rt = s.world().get<terrain::FoliageRuntime>(forest);
    REQUIRE(rt);
    REQUIRE(rt->instances > 40u);
    runtime::GpuAssetCache cache(*gpu().ctx, nullptr);
    const auto green_share = [](const Frame& fr) {
        double g = 0, all = 0;
        for (std::size_t i = 0; i + 3 < fr.px.size(); i += 4) {
            g += fr.px[i + 1];
            all += fr.px[i] + fr.px[i + 1] + fr.px[i + 2];
        }
        return g / std::max(all, 1.0);
    };
    const Frame mesh = draw(s, cache);
    test::save_output("tree_foliage_meshes", W, H, mesh.px);
    CHECK(mesh.stats.foliage_instances == rt->instances);
    CHECK(mesh.stats.foliage_impostors == 0u);
    if (gpu().ctx->device().capabilities().backend == rhi::Backend::GLES) return; // no impostors on GLES (one shader texture)

    // Past 30 m the far trees become cards baked from the merged tree mesh.
    s.world().get<terrain::FoliageComponent>(forest)->impostor_distance = 30.0f;
    const Frame mixed = draw(s, cache);
    test::save_output("tree_foliage_impostors", W, H, mixed.px);
    CHECK(cache.impostor_bakes() == 1u);
    CHECK(mixed.stats.foliage_impostors > 0u);
    CHECK(mixed.stats.foliage_impostors < rt->instances);
    MESSAGE("tree foliage: " << rt->instances << " trees, " << mixed.stats.foliage_impostors << " impostors; green share "
                             << green_share(mesh) << " -> " << green_share(mixed) << ", extract " << mesh.extract_ms << " -> "
                             << mixed.extract_ms << " ms");
    CHECK(green_share(mesh) > 0.34); // grey terrain alone is 1/3
    CHECK(std::abs(green_share(mixed) - green_share(mesh)) < 0.05);
}

TEST_CASE("gpu: terrain chunk seams stay closed across FOV zoom and mixed LODs") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto hf_r = terrain::make_flat(129, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < hf->resolution; ++x)
            hf->heights[hf->index(x, z)] =
                0.5f + 0.25f * std::sin(static_cast<float>(x) * 0.21f) * std::cos(static_cast<float>(z) * 0.17f) +
                0.1f * std::sin(static_cast<float>(x + 2 * z) * 0.53f);
    hf->touch_all();
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(id, hf);
    auto build = [&](bool with_terrain) {
        auto s = std::make_unique<Scene>();
        if (with_terrain) {
            const Entity t = s->create("Terrain");
            terrain::TerrainComponent comp;
            comp.data = id;
            comp.size = {160, 12, 160};
            comp.layer0_tint = {0.2f, 0.5f, 0.15f, 1};
            comp.collision = false;
            s->world().add<terrain::TerrainComponent>(t, comp);
        }
        s->update_transforms();
        system.update(*s);
        return s;
    };
    auto with = build(true);
    auto without = build(false);

    runtime::GpuAssetCache cache(*gpu().ctx, nullptr);
    REQUIRE(cache.terrain_shader().ok());
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    constexpr std::uint32_t TW = 240, TH = 136;
    float budget = 1.0f;
    auto frame = [&](Scene& s, float fov_deg, bool lods, render::SceneStats* st) {
        render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::High);
        rs.taa = false;
        rs.ssao = false;
        rs.bloom = false;
        rs.auto_exposure = false;
        rs.lods = lods;
        rs.lod_error_pixels = budget;
        sr.value()->set_settings(rs);
        render::Camera3D cam = render::Camera3D::look_at({-70, 16, -70}, {10, 4, 10});
        cam.fov_y = math::radians(fov_deg);
        s.update_transforms();
        (void)runtime::extract_scene(s, cache, **sr, {}, &cam);
        auto target = test::make_target(TW, TH);
        auto cmd = dev.begin_commands();
        REQUIRE(sr.value()->render(cmd, target, TW, TH, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target).value();
        if (st) *st = sr.value()->stats();
        dev.destroy(target);
        return px;
    };
    auto dmax = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::size_t i) {
        int m = 0;
        for (int c = 0; c < 3; ++c) m = std::max(m, std::abs(int(a[i + c]) - int(b[i + c])));
        return m;
    };
    // The default 1 px budget, then a loose 8 px budget that forces large level differences
    // between neighbours (the skirts must still cover them).
    for (const float b : {1.0f, 8.0f})
    for (float fov : {75.0f, 35.0f, 12.0f, 4.0f}) {
        budget = b;
        render::SceneStats st{}, st_full{};
        const auto empty = frame(*without, fov, true, nullptr);
        const auto full = frame(*with, fov, false, &st_full);
        const auto lod = frame(*with, fov, true, &st);
        if (fov == 75.0f) test::save_output(budget > 1.0f ? "terrain_seams_lod8" : "terrain_seams_lod", TW, TH, lod);
        // A hole is a pixel where the LOD frame shows sky but LOD 0 shows ground. On a ridge line a
        // coarser level may lower the silhouette by up to the pixel budget (ground below, sky
        // above); a crack is a hole inside the ground, with LOD-frame ground both above and below
        // it within two pixels (a seam opening anywhere below the horizon has farther ground
        // above it).
        auto sky = [&](int x, int y) {
            if (x < 0 || y < 0 || x >= int(TW) || y >= int(TH)) return true;
            return dmax(lod, empty, (std::size_t(y) * TW + std::size_t(x)) * 4) <= 6;
        };
        std::size_t ground = 0, holes = 0, cracks = 0;
        for (int y = 0; y < int(TH); ++y)
            for (int x = 0; x < int(TW); ++x) {
                const std::size_t i = (std::size_t(y) * TW + std::size_t(x)) * 4;
                if (dmax(full, empty, i) <= 24) continue; // no ground at LOD 0 either
                ++ground;
                if (!sky(x, y)) continue;
                ++holes;
                if ((!sky(x, y - 1) || !sky(x, y - 2)) && (!sky(x, y + 1) || !sky(x, y + 2))) ++cracks;
            }
        INFO("budget " << budget << " px, fov " << fov << ": " << st.visible << " chunks, " << st.lod_draws << " at a coarser level, ground " << ground
                    << ", silhouette holes " << holes << ", cracks " << cracks);
        CHECK(ground > TW * TH / 4);
        CHECK(cracks == 0);
        if (budget <= 1.0f) CHECK(holes <= ground / 1000 + 4);
        CHECK(st.triangles <= st_full.triangles);
        if (fov >= 70.0f) {
            // Neighbouring chunks really are at different levels in the wide view.
            CHECK(st.lod_draws > 0);
            CHECK(st.lod_draws < st.visible);
        }
    }
    cache.clear();
}

TEST_CASE("gpu: holed terrain chunks draw coarse levels with the same cut and no cracks (ADR-1294)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto hf_r = terrain::make_flat(129, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < hf->resolution; ++x)
            hf->heights[hf->index(x, z)] =
                0.5f + 0.25f * std::sin(static_cast<float>(x) * 0.21f) * std::cos(static_cast<float>(z) * 0.17f) +
                0.1f * std::sin(static_cast<float>(x + 2 * z) * 0.53f);
    hf->ensure_hole_mask();
    // Three cave mouths: across a chunk corner, along a chunk edge and inside a chunk.
    const auto cut = [&](std::uint32_t cx, std::uint32_t cz, float r) {
        for (std::uint32_t z = 0; z < hf->resolution; ++z)
            for (std::uint32_t x = 0; x < hf->resolution; ++x) {
                const float dx = float(x) - float(cx), dz = float(z) - float(cz);
                if (dx * dx + dz * dz <= r * r) hf->holes[hf->index(x, z)] = 1;
            }
    };
    cut(64, 64, 5.5f);
    cut(32, 90, 3.0f);
    cut(100, 40, 2.5f);
    hf->touch_all();
    const Uuid id = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(id, hf);
    auto build = [&](bool with_terrain) {
        auto s = std::make_unique<Scene>();
        if (with_terrain) {
            const Entity t = s->create("Terrain");
            terrain::TerrainComponent comp;
            comp.data = id;
            comp.size = {160, 12, 160};
            comp.layer0_tint = {0.2f, 0.5f, 0.15f, 1};
            comp.collision = false;
            s->world().add<terrain::TerrainComponent>(t, comp);
        }
        s->update_transforms();
        system.update(*s);
        return s;
    };
    auto with = build(true);
    auto without = build(false);
    // Every holed chunk carries its coarse levels now.
    std::size_t holed_lods = 0;
    for (std::uint32_t cz = 0; cz < hf->chunks_per_side(); ++cz)
        for (std::uint32_t cx = 0; cx < hf->chunks_per_side(); ++cx) {
            auto m = terrain::build_chunk(*hf, {160, 12, 160}, cx, cz);
            REQUIRE(m.ok());
            holed_lods += (*m)->lods.size();
        }
    CHECK(holed_lods == 16u * 5u);

    runtime::GpuAssetCache cache(*gpu().ctx, nullptr);
    REQUIRE(cache.terrain_shader().ok());
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    constexpr std::uint32_t TW = 200, TH = 200;
    auto frame = [&](Scene& s, int level, render::SceneStats* st) {
        render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::High);
        rs.taa = false;
        rs.ssao = false;
        rs.bloom = false;
        rs.auto_exposure = false;
        rs.lods = level >= 0;
        rs.force_lod = level;
        sr.value()->set_settings(rs);
        // Straight down from high up: the holes show the sky below the terrain.
        render::Camera3D cam = render::Camera3D::look_at({0, 150, 0.01f}, {0, 0, 0});
        cam.fov_y = math::radians(60.0f);
        s.update_transforms();
        (void)runtime::extract_scene(s, cache, **sr, {}, &cam);
        auto target = test::make_target(TW, TH);
        auto cmd = dev.begin_commands();
        REQUIRE(sr.value()->render(cmd, target, TW, TH, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        auto px = dev.read_texture(target).value();
        if (st) *st = sr.value()->stats();
        dev.destroy(target);
        return px;
    };
    const auto empty = frame(*without, -1, nullptr);
    render::SceneStats st_full{};
    const auto full = frame(*with, -1, &st_full);
    const auto sky = [&](const std::vector<std::uint8_t>& im, int x, int y) {
        const std::size_t i = (std::size_t(y) * TW + std::size_t(x)) * 4;
        int m = 0;
        for (int c = 0; c < 3; ++c) m = std::max(m, std::abs(int(im[i + c]) - int(empty[i + c])));
        return m <= 6;
    };
    // Inside the terrain only: coarse levels may move its outer silhouette by a few pixels.
    constexpr int kIn0 = 20, kIn1 = 180;
    std::size_t full_sky = 0;
    for (int y = kIn0; y < kIn1; ++y)
        for (int x = kIn0; x < kIn1; ++x) full_sky += sky(full, x, y) ? 1 : 0;
    MESSAGE("sky through the holes at full detail: " << full_sky << " px");
    CHECK(full_sky > 200u);
    for (const int level : {1, 2, 3, 4, 5}) {
        render::SceneStats st{};
        const auto lod = frame(*with, level, &st);
        if (level == 3) test::save_output("terrain_holes_lod3", TW, TH, lod);
        // A crack: sky in the coarse frame where full detail shows ground all around (the hole
        // outlines may move by a pixel where the coarse surface beside them is higher or lower).
        std::size_t cracks = 0, lod_sky = 0, covered = 0;
        for (int y = kIn0; y < kIn1; ++y)
            for (int x = kIn0; x < kIn1; ++x) {
                const bool s_lod = sky(lod, x, y);
                lod_sky += s_lod ? 1 : 0;
                bool ground_around = true;
                for (int oy = -1; oy <= 1; ++oy)
                    for (int ox = -1; ox <= 1; ++ox) ground_around &= !sky(full, x + ox, y + oy);
                if (s_lod && ground_around) ++cracks;
                if (!s_lod && sky(full, x, y)) {
                    bool sky_around = true;
                    for (int oy = -1; oy <= 1; ++oy)
                        for (int ox = -1; ox <= 1; ++ox) sky_around &= sky(full, x + ox, y + oy);
                    if (sky_around) ++covered; // a hole drawn over by the coarse level
                }
            }
        MESSAGE("level " << level << ": " << st.triangles << " triangles (full " << st_full.triangles << "), sky " << lod_sky
                         << " px, cracks " << cracks << ", covered " << covered);
        CHECK(cracks == 0u);
        CHECK(covered == 0u);
        CHECK(st.triangles < st_full.triangles);
        CHECK(std::abs(double(lod_sky) - double(full_sky)) < 0.05 * double(full_sky));
    }
    cache.clear();
}
