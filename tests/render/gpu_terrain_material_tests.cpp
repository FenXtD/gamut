// SPDX-License-Identifier: Apache-2.0
// Terrain layer materials (ADR-1276): per-layer normal maps, cliff projection and hex tiling in
// the built-in terrain surface shader.
#include "gpu_fixture.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/render/image.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/terrain/terrain.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

using namespace gamut;
using namespace gamut::scene;
using gamut::test::gpu;
namespace sfs = std::filesystem;

namespace {

struct Project {
    sfs::path root;
    std::unique_ptr<assets::AssetDatabase> db;
    Project() = default;
    Project(Project&&) = default;
    Project& operator=(Project&&) = delete;
    ~Project() {
        db.reset();
        std::error_code ec;
        if (!root.empty()) sfs::remove_all(root, ec);
    }
};

render::Image solid(std::uint32_t size, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    render::Image img;
    img.width = img.height = size;
    img.pixels.resize(std::size_t{size} * size * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = b;
        img.pixels[i + 3] = 255;
    }
    return img;
}

// Deterministic blocky noise: cells x cells random greys, `block` texels each.
render::Image noise(std::uint32_t cells, std::uint32_t block) {
    render::Image img;
    img.width = img.height = cells * block;
    img.pixels.resize(std::size_t{img.width} * img.height * 4);
    std::uint32_t state = 12345u;
    std::vector<std::uint8_t> v(std::size_t{cells} * cells);
    for (auto& x : v) {
        state = state * 1664525u + 1013904223u;
        x = static_cast<std::uint8_t>(30 + (state >> 24) % 200);
    }
    for (std::uint32_t y = 0; y < img.height; ++y)
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const std::uint8_t g = v[(y / block) * cells + x / block];
            const std::size_t i = (std::size_t{y} * img.width + x) * 4;
            img.pixels[i] = img.pixels[i + 1] = img.pixels[i + 2] = g;
            img.pixels[i + 3] = 255;
        }
    return img;
}

// A texture asset (with a .meta choosing sRGB or linear data) in a scratch project.
Uuid add_texture(Project& p, const std::string& name, const render::Image& img, bool srgb) {
    const sfs::path file = p.root / "assets" / "textures" / name;
    REQUIRE(render::save_png(file, img).ok());
    const Uuid id = Uuid::generate();
    std::ofstream meta(file.string() + ".meta");
    meta << "{\"gamut_meta\": 1, \"uuid\": \"" << id.to_string() << "\", \"importer\": \"texture\", \"settings\": {\"srgb\": "
         << (srgb ? "true" : "false") << ", \"mipmaps\": true}}";
    return id;
}

Project make_project() {
    Project p;
    p.root = sfs::temp_directory_path() / ("gamut_terrain_mat_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(p.root / "assets" / "textures");
    return p;
}

void open_db(Project& p) {
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    p.db = std::move(*db);
    REQUIRE(p.db->import_all().failed == 0);
}

render::RenderSettings plain_settings() {
    render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::High);
    rs.taa = false;
    rs.ssao = false;
    rs.bloom = false;
    rs.auto_exposure = false;
    return rs;
}

std::vector<std::uint8_t> render_frame(Scene& s, runtime::GpuAssetCache& cache, const render::Camera3D& cam, std::uint32_t w,
                                       std::uint32_t h, const char* name) {
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    (*sr)->set_settings(plain_settings());
    s.update_transforms();
    const runtime::ExtractStats st = runtime::extract_scene(s, cache, **sr, {}, &cam);
    CHECK(st.missing_assets == 0);
    CHECK(st.loading_assets == 0);
    auto target = test::make_target(w, h);
    auto cmd = dev.begin_commands();
    REQUIRE((*sr)->render(cmd, target, w, h, rhi::Format::RGBA8_UNORM).ok());
    cmd.submit_and_wait();
    auto px = dev.read_texture(target);
    REQUIRE(px.ok());
    test::save_output(name, w, h, *px);
    dev.destroy(target);
    return std::move(*px);
}

float luma(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
    const std::size_t i = (std::size_t{y} * w + x) * 4;
    return 0.2126f * px[i] + 0.7152f * px[i + 1] + 0.0722f * px[i + 2];
}

float mean_luma(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1,
                std::uint32_t y1) {
    double sum = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) sum += luma(px, w, x, y);
    return static_cast<float>(sum / (double(x1 - x0) * double(y1 - y0)));
}

Entity add_sun(Scene& s, float yaw_deg) {
    // Shines along local -Z: pitched 50 degrees down, then turned about +y (90 = from +x).
    const Entity sun = s.create("Sun");
    s.world().get<Transform>(sun)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(yaw_deg)) *
                                              math::Quat::axis_angle({1, 0, 0}, math::radians(-50));
    auto& l = s.world().add<scene::LightComponent>(sun);
    l.shadows = false;
    l.intensity = 4.0f;
    return sun;
}

std::shared_ptr<terrain::Heightfield> flat_field() {
    auto hf = terrain::make_flat(65, 0.0f);
    REQUIRE(hf.ok());
    auto out = std::make_shared<terrain::Heightfield>(std::move(*hf));
    out->touch_all();
    return out;
}

} // namespace

TEST_CASE("terrain shading: layer bits and frequencies follow the component (ADR-1276)") {
    terrain::TerrainComponent t;
    t.size = {200, 30, 100};
    t.layer0_tiling = 50;
    t.layer1_tiling = 40;
    t.layer1_projection = true;
    t.layer2_hex = true;
    t.layer3_normal = Uuid::generate();
    t.layer3_hex = true;
    const terrain::TerrainShading a = terrain::terrain_shading(t, {true, true, true, false}, {true, false, false, true});
    CHECK(a.params[0].w == doctest::Approx(50));
    CHECK(a.params[1].w == doctest::Approx(-40.0f / 200.0f)); // repeats per metre across x
    CHECK(a.params[2].w == doctest::Approx(64));
    CHECK(a.params[3].w == 0.0f); // untextured: nothing to map the normal map or hex copies with
    CHECK(a.params[1].x == doctest::Approx(t.layer1_tint.r));
    CHECK(a.bits == (1u | (16u << 1) | (256u << 2)));
    // Non-finite inputs keep the shader numbers finite.
    t.size.x = std::numeric_limits<float>::quiet_NaN();
    t.layer1_tiling = std::numeric_limits<float>::infinity();
    const terrain::TerrainShading b = terrain::terrain_shading(t, {true, true, true, true}, {});
    for (const math::Vec4& p : b.params) CHECK(std::isfinite(p.w));
}

TEST_CASE("terrain: new layer material fields round trip and old scenes keep the old look (ADR-1276)") {
    terrain::register_components();
    const scene::ComponentSchema* schema = scene::find_schema("Terrain");
    REQUIRE(schema);
    terrain::TerrainComponent t;
    t.layer2_normal = Uuid::generate();
    t.layer1_projection = true;
    t.layer0_hex = true;
    t.projection_sharpness = 9;
    t.normal_strength = 0.5f;
    const json::Value v = schema->save(&t);
    terrain::TerrainComponent back;
    REQUIRE(schema->load(&back, v).ok());
    CHECK(back.layer2_normal == t.layer2_normal);
    CHECK(back.layer1_projection);
    CHECK(back.layer0_hex);
    CHECK_FALSE(back.layer3_hex);
    CHECK(back.projection_sharpness == 9);
    CHECK(back.normal_strength == 0.5f);
    // A component saved before ADR-1276 has none of the fields: every layer keeps planar,
    // plain-tiled mapping without a normal map.
    terrain::TerrainComponent old;
    REQUIRE(schema->load(&old, json::parse(R"({"size": [64, 10, 64], "layer0_tiling": 12})").value()).ok());
    for (std::uint32_t i = 0; i < terrain::kLayerCount; ++i) {
        CHECK(old.layer_normal(i).is_nil());
        CHECK_FALSE(old.layer_projection(i));
        CHECK_FALSE(old.layer_hex(i));
    }
    CHECK(old.normal_strength == 1.0f);
}

TEST_CASE("gpu: terrain layer normal maps tilt the shading and follow the terrain's rotation (ADR-1276)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (gpu().ctx->device().capabilities().backend == rhi::Backend::GLES) return; // no layer normal maps on ES
    Project p = make_project();
    const Uuid albedo = add_texture(p, "grey.png", solid(16, 150, 150, 150), true);
    // Normals tilted 37 degrees towards +u and towards -u (tangent space, linear data).
    const Uuid towards_u = add_texture(p, "tilt_u.png", solid(16, 204, 128, 230), false);
    const Uuid away_u = add_texture(p, "tilt_minus_u.png", solid(16, 51, 128, 230), false);
    const Uuid towards_v = add_texture(p, "tilt_v.png", solid(16, 128, 204, 230), false);
    open_db(p);

    const auto hf = flat_field();
    const Uuid data = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(data, hf);
    runtime::GpuAssetCache cache(*gpu().ctx, p.db.get());
    REQUIRE(cache.terrain_shader().ok());
    REQUIRE(cache.terrain_texture_arrays());
    const render::Camera3D cam = render::Camera3D::look_at({0, 14, 0.01f}, {0, 0, 0});
    constexpr std::uint32_t W = 64, H = 48;
    // Mean brightness of the middle of the view for a normal map, terrain yaw and sun yaw.
    auto shade = [&](const Uuid& normal, float terrain_yaw, float sun_yaw, float strength = 1.0f) {
        Scene s;
        add_sun(s, sun_yaw);
        const Entity e = s.create("Terrain");
        s.world().get<Transform>(e)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(terrain_yaw));
        terrain::TerrainComponent c;
        c.data = data;
        c.size = {40, 4, 40};
        c.layer0_texture = albedo;
        c.layer0_tint = {1, 1, 1, 1};
        c.layer0_tiling = 8;
        c.layer0_normal = normal;
        c.normal_strength = strength;
        c.collision = false;
        s.world().add<terrain::TerrainComponent>(e, c);
        s.update_transforms();
        system.update(s);
        const auto px = render_frame(s, cache, cam, W, H, "terrain_normal_map");
        return mean_luma(px, W, 16, 12, 48, 36);
    };
    // Sun from +x: the terrain's +u is world +x.
    const float flat = shade({}, 0, 90), tu = shade(towards_u, 0, 90), au = shade(away_u, 0, 90);
    MESSAGE("flat " << flat << ", towards +u " << tu << ", towards -u " << au);
    CHECK(tu > flat + 6);
    CHECK(au < flat - 6);
    // Strength 0 is the flat look.
    CHECK(std::abs(shade(towards_u, 0, 90, 0.0f) - flat) < 1.5f);
    // Turned half a turn the terrain's +u faces world -x, so the same map now faces away.
    const float turned = shade(towards_u, 180, 90);
    CHECK(turned < flat - 6);
    // +v is the terrain's +z: lit from +z (sun yaw 0 shines towards -z) it brightens, from -z
    // it darkens.
    const float flat_z = shade({}, 0, 0), tv_lit = shade(towards_v, 0, 0), tv_dark = shade(towards_v, 0, 180);
    MESSAGE("flat " << flat_z << ", +v lit from +z " << tv_lit << ", from -z " << tv_dark);
    CHECK(tv_lit > tv_dark + 10);
    cache.clear();
}

TEST_CASE("gpu: cliff projection textures steep slopes instead of stretching them (ADR-1276)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Project p = make_project();
    const Uuid tex = add_texture(p, "noise.png", noise(8, 8), true);
    open_db(p);
    // A 64 x 64 m field whose middle rises 30 m over 2 m: a near-vertical cliff facing -x.
    auto hf_r = terrain::make_flat(65, 0.0f);
    REQUIRE(hf_r.ok());
    auto hf = std::make_shared<terrain::Heightfield>(std::move(*hf_r));
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < hf->resolution; ++x) hf->heights[hf->index(x, z)] = x > 32 ? 1.0f : 0.0f;
    hf->touch_all();
    const Uuid data = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(data, hf);
    runtime::GpuAssetCache cache(*gpu().ctx, p.db.get());
    REQUIRE(cache.terrain_shader().ok());
    constexpr std::uint32_t W = 96, H = 64;
    auto frame = [&](bool projection, const render::Camera3D& cam, const char* name) {
        Scene s;
        add_sun(s, -90); // from -x, onto the cliff face
        const Entity e = s.create("Terrain");
        terrain::TerrainComponent c;
        c.data = data;
        c.size = {64, 30, 64};
        c.layer0_texture = tex;
        c.layer0_tint = {1, 1, 1, 1};
        c.layer0_tiling = 2; // 2 m noise blocks: a few pixels each in these views
        c.layer0_projection = projection;
        c.collision = false;
        s.world().add<terrain::TerrainComponent>(e, c);
        s.update_transforms();
        system.update(s);
        return render_frame(s, cache, cam, W, H, name);
    };
    // Looking straight at the face from -x: the middle of the view is all cliff.
    const render::Camera3D face = render::Camera3D::look_at({-25, 15, 0}, {1, 15, 0});
    auto vertical_variation = [&](const std::vector<std::uint8_t>& px) {
        double sum = 0;
        for (std::uint32_t y = 17; y < 47; ++y)
            for (std::uint32_t x = 24; x < 72; ++x) sum += std::abs(luma(px, W, x, y + 1) - luma(px, W, x, y));
        return sum / (30.0 * 48.0);
    };
    const double stretched = vertical_variation(frame(false, face, "terrain_cliff_planar"));
    const double projected = vertical_variation(frame(true, face, "terrain_cliff_projected"));
    MESSAGE("mean vertical step on the cliff: planar " << stretched << ", projected " << projected);
    // Planar mapping smears the two cliff samples' texture rows down the whole face.
    CHECK(projected > stretched * 4 + 2);
    // Open flat ground looks the same with the projection (the tiling is a whole even number,
    // so the per-metre projection lines up with the mesh uvs). The view keeps clear of the
    // cliff: next to it a coarse chunk's interpolated normals lean and the side planes blend in.
    const render::Camera3D top = render::Camera3D::look_at({-20, 12, 0.01f}, {-20, 0, 0});
    const auto a = frame(false, top, "terrain_ground_planar"), b = frame(true, top, "terrain_ground_projected");
    double diff = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) diff += std::abs(int(a[i]) - int(b[i]));
    diff /= double(W * H);
    MESSAGE("mean ground difference " << diff);
    CHECK(diff < 2.0);
    cache.clear();
}

TEST_CASE("gpu: hex tiling hides the repeat grid and keeps the texture's brightness (ADR-1276)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Project p = make_project();
    const Uuid tex = add_texture(p, "noise.png", noise(8, 8), true);
    open_db(p);
    const auto hf = flat_field();
    const Uuid data = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(data, hf);
    runtime::GpuAssetCache cache(*gpu().ctx, p.db.get());
    REQUIRE(cache.terrain_shader().ok());
    constexpr std::uint32_t W = 192, H = 128;
    const render::Camera3D cam = render::Camera3D::look_at({0, 20, 0.01f}, {0, 0, 0});
    auto frame = [&](bool hex, bool projection) {
        Scene s;
        add_sun(s, 30);
        const Entity e = s.create("Terrain");
        terrain::TerrainComponent c;
        c.data = data;
        c.size = {80, 4, 80};
        c.layer0_texture = tex;
        c.layer0_tint = {1, 1, 1, 1};
        c.layer0_tiling = 16;
        c.layer0_hex = hex;
        c.layer0_projection = projection;
        c.collision = false;
        s.world().add<terrain::TerrainComponent>(e, c);
        s.update_transforms();
        system.update(s);
        return render_frame(s, cache, cam, W, H, hex ? "terrain_hex" : "terrain_tiled");
    };
    // Mean difference between each pixel and the one `shift` pixels to its right.
    auto shifted = [&](const std::vector<std::uint8_t>& px, std::uint32_t shift) {
        double sum = 0;
        std::size_t n = 0;
        for (std::uint32_t y = 8; y < H - 8; ++y)
            for (std::uint32_t x = 8; x + shift < W - 8; ++x, ++n) sum += std::abs(luma(px, W, x + shift, y) - luma(px, W, x, y));
        return sum / double(n);
    };
    const auto tiled = frame(false, false);
    // The repeat period in pixels: the shift that best matches the tiled image to itself.
    std::uint32_t period = 0;
    double best = 1e30;
    for (std::uint32_t sh = 8; sh < W / 2; ++sh)
        if (const double d = shifted(tiled, sh); d < best) {
            best = d;
            period = sh;
        }
    REQUIRE(period > 0);
    const double tiled_repeat = shifted(tiled, period), tiled_random = shifted(tiled, period / 2 + 3);
    MESSAGE("period " << period << " px: tiled repeat " << tiled_repeat << ", unrelated shift " << tiled_random);
    REQUIRE(tiled_repeat < tiled_random * 0.3); // the plain tiling really repeats
    for (const bool projection : {false, true}) {
        const auto hex = frame(true, projection);
        const double hex_repeat = shifted(hex, period);
        MESSAGE("hex (projection " << projection << "): shift by the period " << hex_repeat);
        CHECK(hex_repeat > tiled_repeat * 3 + 3);
        // The same texture at the same mean: only the arrangement changes.
        const float m_tiled = mean_luma(tiled, W, 8, 8, W - 8, H - 8), m_hex = mean_luma(hex, W, 8, 8, W - 8, H - 8);
        CHECK(std::abs(m_hex - m_tiled) < m_tiled * 0.12f);
    }
    cache.clear();
}

TEST_CASE("surface shaders with four textures stay within 16 fragment samplers (ADR-1276)") {
    // Four declared textures used to keep the screen-space reflection inputs too: 18 samplers,
    // past SDL_GPU's 16 per stage, which crashed binding on Vulkan.
    for (std::size_t n = 0; n <= render::kMaxSurfaceTextures; ++n) {
        std::string code;
        for (std::size_t i = 0; i < n; ++i) code += "uniform sampler2D t" + std::to_string(i) + ";\n";
        code += "void surface(SurfaceInput i, inout Surface s) {\n";
        for (std::size_t i = 0; i < n; ++i) code += "    s.base_color.rgb *= texture(t" + std::to_string(i) + ", i.uv).rgb;\n";
        code += "}\n";
        const auto compiled = runtime::compile_surface_shader(code, "four", false);
        REQUIRE_MESSAGE(compiled.ok(), compiled.error().message);
        CHECK(compiled->counts.samplers <= 16);
        CHECK(render::surface_textures_keep_ssr(n) == (n <= 2));
    }
    // The 16-layer texture-array terrain shader is one of them (ADR-1286); the OpenGL ES variant
    // uses the built-in material slots only.
    const auto terrain_shader = runtime::compile_surface_shader(terrain::terrain_surface_code(true), "terrain", false);
    REQUIRE_MESSAGE(terrain_shader.ok(), terrain_shader.error().message);
    CHECK(terrain_shader->counts.samplers <= 16);
    const auto legacy = runtime::compile_surface_shader(terrain::terrain_surface_code(false), "terrain_es", false);
    REQUIRE_MESSAGE(legacy.ok(), legacy.error().message);
    const auto decl = render::parse_surface_declarations(terrain::terrain_surface_code(true));
    REQUIRE(decl.ok());
    REQUIRE(decl.textures.size() == 4);
    CHECK(decl.textures[0].array);
    CHECK(decl.textures[1].array);
    CHECK(decl.textures[2].array);
    CHECK_FALSE(decl.textures[3].array);
    CHECK(render::parse_surface_declarations(terrain::terrain_surface_code(false)).textures.empty());
}

// ADR-1286: layers 4..15 render through the texture-array shader; strokes re-upload only what
// changed, and unused texture sets are released.
TEST_CASE("gpu: terrain paint layers past 3 render with their tint and texture and follow strokes (ADR-1286)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (gpu().ctx->device().capabilities().backend == rhi::Backend::GLES) return; // ES draws layers 0..3
    Project p = make_project();
    const Uuid red = add_texture(p, "red.png", solid(16, 220, 30, 30), true);
    open_db(p);
    const auto hf = flat_field();
    // Left half (x < 32) layer 9, right half layer 14; the middle column keeps layer 0.
    for (std::uint32_t z = 0; z < hf->resolution; ++z)
        for (std::uint32_t x = 0; x < hf->resolution; ++x) {
            terrain::LayerWeights w{};
            w[x < 30 ? 9 : x > 34 ? 14 : 0] = 1.0f;
            (void)hf->set_sample_weights(hf->index(x, z), w);
        }
    hf->touch_all();
    CHECK(hf->splat_groups() == 4);
    const Uuid data = Uuid::generate();
    terrain::TerrainSystem system;
    system.add_data(data, hf);
    runtime::GpuAssetCache cache(*gpu().ctx, p.db.get());
    REQUIRE(cache.terrain_shader().ok());
    REQUIRE(cache.terrain_texture_arrays());
    const render::Camera3D cam = render::Camera3D::look_at({0, 30, 0.01f}, {0, 0, 0});
    constexpr std::uint32_t W = 64, H = 48;
    Scene s;
    add_sun(s, 0);
    const Entity e = s.create("Terrain");
    terrain::TerrainComponent c;
    c.data = data;
    c.size = {40, 4, 40};
    c.layer0_tint = {0.8f, 0.8f, 0.8f, 1};
    c.extra_layers[9 - 4].texture = red;          // layer 9: textured red
    c.extra_layers[9 - 4].tint = {1, 1, 1, 1};
    c.extra_layers[14 - 4].tint = {0.1f, 0.2f, 0.9f, 1}; // layer 14: plain blue
    c.layer_texture_size = 256;
    c.collision = false;
    s.world().add<terrain::TerrainComponent>(e, c);
    s.update_transforms();
    system.update(s);
    const auto px = render_frame(s, cache, cam, W, H, "terrain_layers_16");
    const auto rgb = [&](const std::vector<std::uint8_t>& im, std::uint32_t x, std::uint32_t y) {
        const std::size_t i = (std::size_t{y} * W + x) * 4;
        return math::Vec3{float(im[i]), float(im[i + 1]), float(im[i + 2])};
    };
    // The camera looks down -y with +x to the right of the image (look_at from above, z up the image).
    const math::Vec3 left = rgb(px, 18, 24), right = rgb(px, 46, 24);
    MESSAGE("layer 9 " << left.x << "," << left.y << "," << left.z << "  layer 14 " << right.x << "," << right.y << "," << right.z);
    const bool left_red = left.x > left.y * 2 && left.x > left.z * 2, right_red = right.x > right.y * 2 && right.x > right.z * 2;
    // tone mapping lifts a plain blue towards white: compare the channels by a margin
    const bool left_blue = left.z > left.x + 60, right_blue = right.z > right.x + 60;
    CHECK(((left_red && right_blue) || (left_blue && right_red))); // either mirror of the view
    CHECK(cache.terrain_texture_sets() == 1);

    // A stroke of layer 2 (untextured, its default tint) over the blue half: only its chunks re-upload.
    terrain::Brush paint{.mode = terrain::BrushMode::Paint, .radius = 6, .strength = 1.0f, .layer = 2};
    const float bx = left_blue ? -12.0f : 12.0f;
    for (int i = 0; i < 20; ++i) (void)terrain::apply_brush(*hf, c.size, paint, bx, 0, 0.25f);
    system.update(s);
    const auto px2 = render_frame(s, cache, cam, W, H, "terrain_layers_16_stroke");
    const math::Vec3 blue_before = left_blue ? left : right, after = left_blue ? rgb(px2, 18, 24) : rgb(px2, 46, 24);
    MESSAGE("after the stroke " << after.x << "," << after.y << "," << after.z);
    CHECK(after.x > blue_before.x + 60); // layer 2's sand tint replaced the blue
    const math::Vec3 red_after = left_blue ? rgb(px2, 46, 24) : rgb(px2, 18, 24);
    CHECK(red_after.x > red_after.z * 2); // the other half is untouched

    // Unused sets are released after their grace period.
    Scene empty;
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    for (int i = 0; i < 700; ++i) (void)runtime::extract_scene(empty, cache, **sr, {}, &cam);
    CHECK(cache.terrain_texture_sets() == 0);
}

TEST_CASE("gpu: splat detail draws paint finer than the height grid and re-uploads fine strokes (ADR-1289)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    if (gpu().ctx->device().capabilities().backend == rhi::Backend::GLES) return; // ES reads the vertex colours
    Project p = make_project();
    open_db(p);
    runtime::GpuAssetCache cache(*gpu().ctx, p.db.get());
    REQUIRE(cache.terrain_shader().ok());
    REQUIRE(cache.terrain_texture_arrays());
    constexpr std::uint32_t W = 160, H = 64;
    // 40 m over 64 cells: 0.625 m per height cell. The stripe sits on x = 0.3125 m (cell 32.5).
    const render::Camera3D cam = render::Camera3D::look_at({0.3125f, 1.25f, 0.01f}, {0.3125f, 0, 0});
    const auto blue_columns = [&](const std::vector<std::uint8_t>& px) {
        std::uint32_t n = 0;
        for (std::uint32_t x = 0; x < W; ++x) {
            const std::size_t i = (std::size_t{H / 2} * W + x) * 4;
            if (px[i + 2] > px[i] + 40) ++n;
        }
        return n;
    };
    const auto draw = [&](const char* name, terrain::TerrainSystem& system, Scene& s) {
        system.update(s);
        return render_frame(s, cache, cam, W, H, name);
    };
    const auto setup = [&](Scene& s, terrain::TerrainSystem& system, const std::shared_ptr<terrain::Heightfield>& hf) {
        const Uuid data = Uuid::generate();
        system.add_data(data, hf);
        add_sun(s, 0);
        const Entity e = s.create("Terrain");
        terrain::TerrainComponent c;
        c.data = data;
        c.size = {40, 4, 40};
        c.layer0_tint = {0.8f, 0.8f, 0.8f, 1};
        c.extra_layers[14 - 4].tint = {0.1f, 0.2f, 0.9f, 1};
        c.layer_texture_size = 256;
        c.collision = false;
        s.world().add<terrain::TerrainComponent>(e, c);
        s.update_transforms();
    };
    terrain::LayerWeights blue{};
    blue[14] = 1.0f;

    // Height grid: the thinnest stripe is one sample (column 33), interpolated over two cells.
    const auto coarse = flat_field();
    for (std::uint32_t z = 0; z < coarse->resolution; ++z) (void)coarse->set_sample_weights(coarse->index(33, z), blue);
    coarse->touch_all();
    Scene sc;
    terrain::TerrainSystem sys_c;
    setup(sc, sys_c, coarse);
    const std::uint32_t coarse_band = blue_columns(draw("terrain_splat_detail_1x", sys_c, sc));

    // Four times finer: one splat column between the height samples 32 and 33.
    const auto fine = flat_field();
    REQUIRE(terrain::set_splat_scale(*fine, 4).ok());
    for (std::uint32_t z = 0; z < fine->splat_resolution(); ++z) (void)fine->set_sample_weights(fine->splat_index(130, z), blue);
    fine->touch_all();
    Scene sf;
    terrain::TerrainSystem sys_f;
    setup(sf, sys_f, fine);
    const auto px = draw("terrain_splat_detail_4x", sys_f, sf);
    const std::uint32_t fine_band = blue_columns(px);
    MESSAGE("blue columns: height grid " << coarse_band << ", 4x splat detail " << fine_band);
    CHECK(fine_band >= 1u);   // the stripe between height samples shows up at all
    CHECK(coarse_band > 0u);
    CHECK(fine_band * 3 < coarse_band); // and is several times thinner

    // A fine stroke elsewhere re-uploads its chunks' splat samples (the box scales with the grid).
    terrain::Brush paint{.mode = terrain::BrushMode::Paint, .radius = 0.2f, .strength = 1.0f, .layer = 14};
    for (int i = 0; i < 10; ++i) (void)terrain::apply_brush(*fine, {40, 4, 40}, paint, -0.6f, 0, 0.25f);
    const std::uint32_t after = blue_columns(draw("terrain_splat_detail_4x_stroke", sys_f, sf));
    MESSAGE("blue columns after a 0.2 m stroke: " << after);
    CHECK(after > fine_band);
}
