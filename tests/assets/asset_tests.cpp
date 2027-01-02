// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gltf_writer.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/render/environment_map.hpp"

#include <cmath>
#include <ostream>
#include <thread>
#include <filesystem>
#include <format>

using namespace gamut;
using namespace gamut::assets;

namespace {

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_bytes(const fs::Path& p, const std::vector<std::uint8_t>& b) {
    std::filesystem::create_directories(p.parent_path());
    REQUIRE(fs::write_atomic(p, b).ok());
}
void write_text(const fs::Path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    REQUIRE(fs::write_text_atomic(p, s).ok());
}
std::vector<std::uint8_t> png(std::uint32_t size, std::uint32_t a, std::uint32_t b) {
    auto bytes = render::encode_png(render::make_checker(size, 4, a, b));
    REQUIRE(bytes.ok());
    return *bytes;
}

void check_fixture_model(const CookedModel& m) {
    REQUIRE(m.meshes.size() == 1);
    CHECK(m.meshes[0].data.vertices.size() == 4);
    CHECK(m.meshes[0].data.indices.size() == 6);
    // Tangents were generated (source has none) and are unit length.
    CHECK(math::length(m.meshes[0].data.vertices[0].tangent.xyz()) == doctest::Approx(1.0f).epsilon(1e-3));
    REQUIRE(m.materials.size() == 1);
    CHECK(m.materials[0].name == "Brick");
    CHECK(m.materials[0].base_color.r == doctest::Approx(0.8f));
    CHECK(m.materials[0].metallic == doctest::Approx(0.25f));
    CHECK(m.materials[0].roughness == doctest::Approx(0.75f));
    CHECK(m.materials[0].double_sided);
    REQUIRE(m.nodes.size() == 2);
    CHECK(m.nodes[0].name == "Root");
    CHECK(m.nodes[0].parent == -1);
    CHECK(m.nodes[0].translation.x == doctest::Approx(2.0f));
    CHECK(m.nodes[1].name == "Child");
    CHECK(m.nodes[1].parent == 0);
    CHECK(m.nodes[1].scale.y == doctest::Approx(2.0f));
    CHECK(m.nodes[1].meshes == std::vector<std::uint32_t>{0});
}

} // namespace

TEST_CASE("assets: cooked texture/model round trip and corruption rejection") {
    CookedTexture tex;
    tex.name = "checker";
    tex.srgb = false;
    tex.mips = render::build_mip_chain(render::make_checker(16, 4, 0xff0000ff, 0xffffffff), false);
    CookedHeader h;
    h.key = 0x1234;
    h.dependencies.push_back({"assets/x.bin", 99});
    const auto bytes = serialize(h, tex);
    auto back = deserialize_texture(bytes);
    REQUIRE(back.ok());
    CHECK(back->name == "checker");
    CHECK_FALSE(back->srgb);
    CHECK(back->mips.size() == 5);
    CHECK(back->mips[0].pixels == tex.mips[0].pixels);
    auto header = read_header(bytes);
    REQUIRE(header.ok());
    CHECK(header->key == 0x1234);
    CHECK(header->kind == AssetKind::Texture);
    REQUIRE(header->dependencies.size() == 1);
    CHECK(header->dependencies[0].hash == 99);
    CHECK_FALSE(deserialize_model(bytes).ok()); // wrong kind

    // Every truncation and a sweep of single-byte corruptions must fail cleanly (run under ASan).
    for (std::size_t n = 0; n < bytes.size(); n += 7) {
        CHECK_FALSE(deserialize_texture(std::span(bytes.data(), n)).ok());
    }
    std::size_t rejected = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        auto copy = bytes;
        copy[i] ^= 0xA5;
        if (!deserialize_texture(copy).ok()) ++rejected;
    }
    CHECK(rejected > 0);

    CookedModel model;
    model.materials.push_back({});
    model.meshes.push_back({"cube", render::make_cube(), 0});
    model.nodes.push_back({"root", -1, {1, 2, 3}, {}, {1, 1, 1}, {0}});
    model.textures.push_back(tex);
    model.materials[0].base_color_texture = 0;
    const auto mbytes = serialize(h, model);
    auto mback = deserialize_model(mbytes);
    REQUIRE(mback.ok());
    CHECK(mback->meshes[0].data.vertices.size() == model.meshes[0].data.vertices.size());
    CHECK(mback->nodes[0].translation.z == 3.0f);
    CHECK(mback->materials[0].base_color_texture == 0);
    CHECK(mback->triangle_count() == 12);
    for (std::size_t n = 0; n < mbytes.size(); n += 97) CHECK_FALSE(deserialize_model(std::span(mbytes.data(), n)).ok());
}

TEST_CASE("assets: glTF import from .gltf (external buffer+image), data URIs and .glb") {
    TempDir dir("gamut_gltf");
    test::GltfFixture fx;
    write_bytes(dir.path / "quad.bin", fx.bin);
    write_bytes(dir.path / "tex" / "albedo.png", png(32, 0xff0000ff, 0xff00ff00));
    fx.add_texture("tex/albedo.png");
    fx.set_buffer_uri("quad.bin");
    write_text(dir.path / "quad.gltf", json::stringify(fx.doc));

    ImportResult result;
    auto m = import_gltf(dir.path / "quad.gltf", {}, dir.path, &result);
    REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
    check_fixture_model(*m);
    REQUIRE(m->textures.size() == 1);
    CHECK(m->textures[0].srgb);
    CHECK(m->textures[0].mips[0].width == 32);
    CHECK(m->textures[0].mips.size() == 6);
    CHECK(m->materials[0].base_color_texture == 0);
    CHECK(result.dependencies.size() == 2); // quad.bin + albedo.png

    // Data URIs for buffer and image.
    test::GltfFixture fx2;
    fx2.add_texture("data:image/png;base64," + test::base64(png(8, 0xffffffff, 0xff000000)));
    write_text(dir.path / "embedded.gltf", fx2.gltf_with_data_uri());
    ImportResult r2;
    auto m2 = import_gltf(dir.path / "embedded.gltf", {}, dir.path, &r2);
    REQUIRE_MESSAGE(m2.ok(), (m2.ok() ? "" : m2.error().message));
    check_fixture_model(*m2);
    CHECK(m2->textures.size() == 1);
    CHECK(r2.dependencies.empty());

    // Binary glTF with scale setting.
    test::GltfFixture fx3;
    write_bytes(dir.path / "quad.glb", fx3.glb());
    ModelImportSettings s;
    s.scale = 0.5f;
    auto m3 = import_gltf(dir.path / "quad.glb", s, dir.path);
    REQUIRE_MESSAGE(m3.ok(), (m3.ok() ? "" : m3.error().message));
    CHECK(m3->nodes[0].translation.x == doctest::Approx(1.0f));
    CHECK(m3->nodes[0].scale.x == doctest::Approx(0.5f));
}

TEST_CASE("assets: alpha-tested textures get coverage-preserving mips") {
    TempDir dir("gamut_alpha_coverage");
    render::Image speckles;
    speckles.width = speckles.height = 64;
    speckles.pixels.assign(64 * 64 * 4, 255);
    for (std::uint32_t i = 0; i < 64 * 64; ++i) {
        std::uint32_t h = i; // lowbias32 integer hash
        h ^= h >> 16;
        h *= 0x7feb352du;
        h ^= h >> 15;
        h *= 0x846ca68bu;
        h ^= h >> 16;
        speckles.pixels[i * 4 + 3] = h % 4 == 0 ? 255 : 0;
    }
    const float source = render::alpha_coverage(speckles, 0.5f);
    auto png_bytes = render::encode_png(speckles);
    REQUIRE(png_bytes.ok());
    write_bytes(dir.path / "leaves.png", *png_bytes);

    // Texture importer: opt-in setting, persisted in the .meta JSON.
    TextureImportSettings ts;
    CHECK(ts.alpha_coverage_cutoff == 0.0f);
    CHECK(ts.to_json().find("alpha_coverage_cutoff") == nullptr);
    ts.alpha_coverage_cutoff = 0.4f;
    const auto back = TextureImportSettings::from_json(ts.to_json());
    CHECK(back.alpha_coverage_cutoff == doctest::Approx(0.4f));
    json::Value bad = ts.to_json();
    bad.set("alpha_coverage_cutoff", 3.0);
    CHECK(TextureImportSettings::from_json(bad).alpha_coverage_cutoff == 0.0f);
    TextureImportSettings plain_settings, kept_settings;
    kept_settings.alpha_coverage_cutoff = 0.5f;
    auto plain = import_texture(dir.path / "leaves.png", plain_settings);
    auto kept = import_texture(dir.path / "leaves.png", kept_settings);
    REQUIRE(plain.ok());
    REQUIRE(kept.ok());
    CHECK(render::alpha_coverage(plain->mips[3], 0.5f) < 0.05f);
    CHECK(std::abs(render::alpha_coverage(kept->mips[3], 0.5f) - source) < 0.1f);
    // Oversized sources drop whole levels; coverage still matches the full-resolution source.
    kept_settings.max_size = 16;
    auto small = import_texture(dir.path / "leaves.png", kept_settings);
    REQUIRE(small.ok());
    CHECK(small->mips[0].width == 16);
    CHECK(std::abs(render::alpha_coverage(small->mips[0], 0.5f) - source) < 0.1f);

    // glTF importer: a MASK material's base colour texture is processed at its alphaCutoff; the
    // same image on an OPAQUE material keeps box-filtered alpha.
    for (const bool mask : {true, false}) {
        test::GltfFixture fx;
        fx.add_texture("leaves.png");
        if (mask) {
            json::Value mat = fx.doc["materials"][0];
            mat.set("alphaMode", "MASK");
            mat.set("alphaCutoff", 0.5);
            fx.doc.set("materials", json::Value(json::Array{mat}));
        }
        fx.set_buffer_uri("quad.bin");
        write_bytes(dir.path / "quad.bin", fx.bin);
        write_text(dir.path / "leaves.gltf", json::stringify(fx.doc));
        auto m = import_gltf(dir.path / "leaves.gltf", {}, dir.path);
        REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
        REQUIRE(m->textures.size() == 1);
        INFO("mask " << mask);
        CHECK(m->materials[0].alpha_cutoff == doctest::Approx(mask ? 0.5f : 0.0f));
        const float c = render::alpha_coverage(m->textures[0].mips[3], 0.5f);
        if (mask) CHECK(std::abs(c - source) < 0.1f);
        else CHECK(c < 0.05f);
    }
}

// Issue #32 (ADR-2413): glTF alphaMode BLEND cooks as a blended material; blend_as opts back.
TEST_CASE("assets: glTF BLEND materials import as blended unless blend_as is alpha_test") {
    TempDir dir("gamut_gltf_blend");
    const auto import_mode = [&](const char* mode, const ModelImportSettings& settings) {
        test::GltfFixture fx;
        json::Value mat = fx.doc["materials"][0];
        if (mode) mat.set("alphaMode", mode);
        fx.doc.set("materials", json::Value(json::Array{mat}));
        fx.set_buffer_uri("quad.bin");
        write_bytes(dir.path / "quad.bin", fx.bin);
        write_text(dir.path / "glass.gltf", json::stringify(fx.doc));
        auto m = import_gltf(dir.path / "glass.gltf", settings, dir.path);
        REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
        return *m;
    };
    const ModelImportSettings defaults;
    CHECK(defaults.blend_as == "blend");
    const CookedModel blended = import_mode("BLEND", defaults);
    CHECK(blended.materials[0].blend == MaterialBlendMode::Alpha);
    CHECK(blended.materials[0].alpha_cutoff == 0.0f);
    CHECK(import_mode("MASK", defaults).materials[0].blend == MaterialBlendMode::Opaque);
    CHECK(import_mode(nullptr, defaults).materials[0].blend == MaterialBlendMode::Opaque);
    ModelImportSettings cutout;
    cutout.blend_as = "alpha_test";
    const CookedModel old = import_mode("BLEND", cutout);
    CHECK(old.materials[0].blend == MaterialBlendMode::Opaque);
    CHECK(old.materials[0].alpha_cutoff == doctest::Approx(0.5f));
    // The setting round-trips through .meta JSON, is omitted at its default and rejects junk.
    CHECK(defaults.to_json().find("blend_as") == nullptr);
    CHECK(ModelImportSettings::from_json(cutout.to_json()).blend_as == "alpha_test");
    json::Value junk = cutout.to_json();
    junk.set("blend_as", "sometimes");
    CHECK(ModelImportSettings::from_json(junk).blend_as == "blend");
    // The cooked model keeps the mode; a corrupt mode byte is refused.
    CookedHeader h;
    const auto bytes = serialize(h, blended);
    auto back = deserialize_model(bytes);
    REQUIRE(back.ok());
    CHECK(back->materials[0].blend == MaterialBlendMode::Alpha);
    CookedModel additive = blended;
    additive.materials[0].blend = MaterialBlendMode::Additive;
    auto add_back = deserialize_model(serialize(h, additive));
    REQUIRE(add_back.ok());
    CHECK(add_back->materials[0].blend == MaterialBlendMode::Additive);
}

TEST_CASE("assets: glTF importer rejects escapes, missing files and garbage") {
    TempDir dir("gamut_gltf_bad");
    test::GltfFixture fx;
    write_bytes(dir.path / "outside.bin", fx.bin);
    fx.set_buffer_uri("../outside.bin");
    write_text(dir.path / "sub" / "escape.gltf", json::stringify(fx.doc));
    auto m = import_gltf(dir.path / "sub" / "escape.gltf", {}, dir.path / "sub");
    REQUIRE_FALSE(m.ok());
    CHECK(m.error().message.find("escapes") != std::string::npos);

    fx.set_buffer_uri("missing.bin");
    write_text(dir.path / "missing.gltf", json::stringify(fx.doc));
    CHECK_FALSE(import_gltf(dir.path / "missing.gltf", {}, dir.path).ok());
    write_text(dir.path / "garbage.gltf", "{ this is not json");
    CHECK_FALSE(import_gltf(dir.path / "garbage.gltf", {}, dir.path).ok());
    write_bytes(dir.path / "garbage.glb", {0x67, 0x6C, 0x54, 0x46, 2, 0, 0, 0, 0xff, 0xff, 0, 0});
    CHECK_FALSE(import_gltf(dir.path / "garbage.glb", {}, dir.path).ok());

    // Out-of-range index is caught (validation or importer), never read out of bounds.
    test::GltfFixture bad;
    bad.bin[128] = 200;
    write_bytes(dir.path / "badidx.bin", bad.bin);
    bad.set_buffer_uri("badidx.bin");
    write_text(dir.path / "badidx.gltf", json::stringify(bad.doc));
    CHECK_FALSE(import_gltf(dir.path / "badidx.gltf", {}, dir.path).ok());
}

TEST_CASE("assets: database metas, stable UUIDs, incremental cooking and dependency tracking") {
    TempDir project("gamut_project");
    const fs::Path assets = project.path / "assets";
    write_bytes(assets / "textures" / "wall.png", png(16, 0xff112233, 0xff445566));
    write_bytes(assets / "textures" / "wall_n.png", png(16, 0xffff8080, 0xff8080ff));
    test::GltfFixture fx;
    write_bytes(assets / "models" / "quad.bin", fx.bin);
    fx.set_buffer_uri("quad.bin");
    write_text(assets / "models" / "quad.gltf", json::stringify(fx.doc));
    write_text(assets / "readme.txt", "hello");

    RefreshReport report;
    auto opened = AssetDatabase::open(project.path, &report);
    REQUIRE(opened.ok());
    auto& db = **opened;
    CHECK(report.added.size() == 5);
    CHECK(std::filesystem::exists(assets / "textures" / "wall.png.meta"));
    const AssetRecord* wall = db.find_path("textures/wall.png");
    const AssetRecord* normal = db.find_path("textures/wall_n.png");
    const AssetRecord* model = db.find_path("models/quad.gltf");
    REQUIRE(wall);
    REQUIRE(normal);
    REQUIRE(model);
    CHECK(wall->kind == AssetKind::Texture);
    CHECK(wall->settings["srgb"].as_bool());
    CHECK_FALSE(normal->settings["srgb"].as_bool(true)); // naming convention → linear
    CHECK(model->kind == AssetKind::Model);
    CHECK(db.find_path("readme.txt")->kind == AssetKind::Unknown);
    CHECK(kind_for_extension(".vbt") == AssetKind::BehaviorTree);
    CHECK(std::string(to_string(AssetKind::BehaviorTree)) == "behavior_tree");
    CHECK(kind_for_extension(".vseq") == AssetKind::Sequence);
    CHECK(std::string(to_string(AssetKind::Sequence)) == "sequence");
    CHECK(kind_for_extension(".vstrings") == AssetKind::StringTable);
    CHECK(std::string(to_string(AssetKind::StringTable)) == "string_table");
    CHECK(kind_for_extension(".vanim") == AssetKind::AnimController);
    CHECK(std::string(to_string(AssetKind::AnimController)) == "anim_controller");
    CHECK(kind_for_extension(".vtable") == AssetKind::DataTable); // ADR-1153
    CHECK(std::string(to_string(AssetKind::DataTable)) == "data_table");
    CHECK(kind_for_extension(".vcurve") == AssetKind::Curve); // ADR-1158
    CHECK(std::string(to_string(AssetKind::Curve)) == "curve");
    CHECK(kind_for_extension(".vgroom") == AssetKind::Groom); // ADR-1929
    CHECK(std::string(to_string(AssetKind::Groom)) == "groom");
    CHECK(kind_for_extension(".vpcg") == AssetKind::ProceduralGraph); // ADR-2686
    CHECK(kind_for_extension(".VPCG") == AssetKind::ProceduralGraph);
    CHECK(std::string(to_string(AssetKind::ProceduralGraph)) == "procedural_graph");
    const Uuid wall_id = wall->uuid, model_id = model->uuid;

    jobs::JobSystem js(2);
    ImportReport ir = db.import_all(&js);
    CHECK(ir.imported == 3);
    CHECK(ir.failed == 0);
    ir = db.import_all(&js);
    CHECK(ir.imported == 0);
    CHECK(ir.up_to_date == 3);

    auto tex = db.load_texture(wall_id);
    REQUIRE(tex.ok());
    CHECK(tex->mips[0].width == 16);
    auto mdl = db.load_model(model_id);
    REQUIRE(mdl.ok());
    check_fixture_model(*mdl);

    // UUIDs survive reopening.
    auto reopened = AssetDatabase::open(project.path);
    REQUIRE(reopened.ok());
    CHECK((*reopened)->find_path("textures/wall.png")->uuid == wall_id);

    // Changing a source re-cooks only that asset.
    write_bytes(assets / "textures" / "wall.png", png(16, 0xff000000, 0xffffffff));
    CHECK_FALSE(*db.is_up_to_date(wall_id));
    ir = db.import_all();
    CHECK(ir.imported == 1);
    CHECK(ir.up_to_date == 2);

    // Changing an external dependency (the .bin) re-cooks the model.
    fx.bin[0] ^= 1;
    write_bytes(assets / "models" / "quad.bin", fx.bin);
    CHECK_FALSE(*db.is_up_to_date(model_id));
    CHECK(*db.import(model_id));

    // Settings changes re-cook and are persisted in the .meta.
    json::Value settings = db.find(wall_id)->settings;
    settings.set("max_size", 8);
    REQUIRE(db.set_settings(wall_id, settings).ok());
    auto small = db.load_texture(wall_id);
    REQUIRE(small.ok());
    CHECK(small->mips[0].width == 8);
    CHECK(fs::read_text(assets / "textures" / "wall.png.meta")->find("\"max_size\": 8") != std::string::npos);

    // A corrupt cache entry is detected as stale and rebuilt.
    write_bytes(db.cooked_path(wall_id), {1, 2, 3});
    CHECK_FALSE(*db.is_up_to_date(wall_id));
    CHECK(db.load_texture(wall_id).ok());

    // Copying a file together with its .meta yields a fresh UUID for the copy.
    std::filesystem::copy_file(assets / "textures" / "wall.png", assets / "textures" / "wall_copy.png");
    std::filesystem::copy_file(assets / "textures" / "wall.png.meta", assets / "textures" / "wall_copy.png.meta");
    // Deleting a source leaves its .meta reported as missing.
    std::filesystem::remove(assets / "readme.txt");
    // Invalid metas are reported and never overwritten.
    write_bytes(assets / "broken.png", png(4, 0xffffffff, 0xff000000));
    write_text(assets / "broken.png.meta", "{ not json");
    report = db.refresh();
    REQUIRE(report.reassigned.size() == 1);
    CHECK(report.reassigned[0] == "textures/wall_copy.png");
    CHECK(db.find_path("textures/wall.png")->uuid == wall_id);
    CHECK(db.find_path("textures/wall_copy.png")->uuid != wall_id);
    CHECK(report.missing == std::vector<std::string>{"readme.txt"});
    REQUIRE(report.errors.size() == 1);
    CHECK(*fs::read_text(assets / "broken.png.meta") == "{ not json");
    CHECK(db.find_path("broken.png") == nullptr);
}

TEST_CASE("assets: material emissive accepts 3 or 4 numbers") {
    // Regression (ASan, parser fuzzing): a 4-element emissive array overflowed a 3-float buffer.
    for (const char* text : {R"({"gamut_material": 1, "emissive": [0.5, 0.25, 1]})",
                             R"({"gamut_material": 1, "emissive": [0.5, 0.25, 1, 7]})"}) {
        auto doc = json::parse(text);
        REQUIRE(doc.ok());
        auto m = MaterialAsset::from_json(*doc);
        REQUIRE(m.ok());
        CHECK(m->emissive.r == doctest::Approx(0.5f));
        CHECK(m->emissive.g == doctest::Approx(0.25f));
        CHECK(m->emissive.b == doctest::Approx(1.0f));
        CHECK(m->emissive.a == doctest::Approx(1.0f));
    }
    auto bad = json::parse(R"({"gamut_material": 1, "emissive": [1, 2, 3, 4, 5]})");
    REQUIRE(bad.ok());
    CHECK_FALSE(MaterialAsset::from_json(*bad).ok());
}

TEST_CASE("assets: material instances inherit, override, round trip and reject broken chains") {
    // JSON: an instance records exactly the keys it sets and writes only those back.
    auto doc = json::parse(R"({"gamut_material": 1, "parent": "5c0a7e11-7f1b-4c2e-9a3d-c4a7e5b0f003",
                               "base_color": [0, 0, 1, 1], "base_color_texture": null})");
    REQUIRE(doc.ok());
    auto inst = MaterialAsset::from_json(*doc);
    REQUIRE(inst.ok());
    CHECK(inst->is_instance());
    CHECK(inst->overrides == (field_bit(MaterialField::BaseColor) | field_bit(MaterialField::BaseColorTexture)));
    const json::Value written = inst->to_json();
    CHECK(written.size() == 4); // gamut_material, parent, base_color, base_color_texture
    CHECK(written.find("roughness") == nullptr);
    auto back = MaterialAsset::from_json(written);
    REQUIRE(back.ok());
    CHECK(*back == *inst);
    auto plain = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1})"));
    REQUIRE(plain.ok());
    CHECK(plain->overrides == kAllMaterialFields); // standalone materials own every field
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "parent": 3})")).ok());

    TempDir project("gamut_matinst");
    const fs::Path dir = project.path / "assets";
    std::filesystem::create_directories(dir);
    auto opened = AssetDatabase::open(project.path);
    REQUIRE(opened.ok());
    AssetDatabase& db = **opened;
    auto write = [&](const char* name, const MaterialAsset& m) {
        REQUIRE(save_material_file(dir / name, m).ok());
        (void)db.refresh();
        return db.find_path(name)->uuid;
    };
    MaterialAsset base;
    base.base_color = {1, 0, 0, 1};
    base.roughness = 0.2f;
    base.uv_scale = {4, 4};
    base.base_color_texture = Uuid::generate();
    const Uuid base_id = write("base.vmat", base);
    MaterialAsset child;
    child.parent = base_id;
    child.base_color = {0, 0, 1, 1};
    child.overrides = field_bit(MaterialField::BaseColor);
    const Uuid child_id = write("child.vmat", child);
    MaterialAsset grandchild;
    grandchild.parent = child_id;
    grandchild.metallic = 1.0f;
    grandchild.base_color_texture = {};
    grandchild.overrides = field_bit(MaterialField::Metallic) | field_bit(MaterialField::BaseColorTexture);
    const Uuid gc_id = write("grandchild.vmat", grandchild);

    auto r = db.resolve_material(gc_id);
    REQUIRE(r.ok());
    CHECK(r->base_color == math::Color{0, 0, 1, 1}); // from child
    CHECK(r->roughness == doctest::Approx(0.2f));    // from base
    CHECK(r->uv_scale == math::Vec2{4, 4});
    CHECK(r->metallic == doctest::Approx(1.0f));     // own
    CHECK(r->base_color_texture.is_nil());           // overridden to "none"
    CHECK(r->parent == child_id);                    // the leaf's own parent and mask are kept
    CHECK(r->overrides == grandchild.overrides);
    // Saving the file content (not the resolved values) is untouched by inheritance.
    auto raw = db.load_material(gc_id);
    REQUIRE(raw.ok());
    CHECK(raw->base_color == math::Color{1, 1, 1, 1});

    // Parent edits propagate.
    base.roughness = 0.7f;
    (void)write("base.vmat", base);
    CHECK(db.resolve_material(gc_id)->roughness == doctest::Approx(0.7f));

    // Cycles, missing parents and overly deep chains are errors naming the files.
    MaterialAsset loop = base;
    loop.parent = gc_id;
    loop.overrides = 0;
    (void)write("base.vmat", loop);
    auto cyc = db.resolve_material(gc_id);
    REQUIRE_FALSE(cyc.ok());
    CHECK(cyc.error().message.find("cycle") != std::string::npos);
    CHECK(cyc.error().message.find("grandchild.vmat") != std::string::npos);
    std::filesystem::remove(dir / "base.vmat");
    std::filesystem::remove(dir / "base.vmat.meta");
    (void)db.refresh();
    auto missing = db.resolve_material(gc_id);
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().message.find("child.vmat: parent material") != std::string::npos);

    MaterialAsset root;
    Uuid prev = write("chain0.vmat", root);
    for (int i = 1; i <= static_cast<int>(kMaxMaterialDepth); ++i) {
        MaterialAsset link;
        link.parent = prev;
        link.overrides = 0;
        prev = write(std::format("chain{}.vmat", i).c_str(), link);
    }
    auto deep = db.resolve_material(prev);
    REQUIRE_FALSE(deep.ok());
    CHECK(deep.error().code == ErrorCode::LimitExceeded);
}

TEST_CASE("material blend and coverage fields round trip and inherit") {
    auto doc = json::parse(R"({"gamut_material": 1, "blend": "alpha", "vertex_alpha": "coverage_mask", "coverage_response": 0.25})");
    REQUIRE(doc.ok());
    auto m = MaterialAsset::from_json(*doc);
    REQUIRE(m.ok());
    CHECK(m->blend == MaterialBlendMode::Alpha);
    CHECK(m->vertex_alpha_coverage_mask);
    CHECK(m->coverage_response == doctest::Approx(0.25f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->blend == MaterialBlendMode::Alpha);
    MaterialAsset parent;
    parent.blend = MaterialBlendMode::Additive;
    MaterialAsset child = *m;
    child.parent = Uuid::generate();
    child.overrides = field_bit(MaterialField::CoverageResponse);
    const MaterialAsset merged = apply_instance(parent, child);
    CHECK(merged.blend == MaterialBlendMode::Additive); // inherited
    CHECK(merged.coverage_response == doctest::Approx(0.25f));
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "blend": "glass"})")).ok());
}

TEST_CASE("material responsive flag round trips, clamps, inherits and is omitted at its default (ADR-0187)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "blend": "alpha", "responsive": 0.75})"));
    REQUIRE(m.ok());
    CHECK(m->responsive == doctest::Approx(0.75f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->responsive == doctest::Approx(0.75f));
    CHECK(MaterialAsset{}.to_json().find("responsive") == nullptr);
    auto high = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "responsive": 4})"));
    REQUIRE(high.ok());
    CHECK(high->responsive == doctest::Approx(1.0f));
    MaterialAsset parent;
    parent.responsive = 0.5f;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).responsive == doctest::Approx(0.5f)); // inherited
    child.overrides = field_bit(MaterialField::Responsive);
    child.responsive = 1.0f;
    CHECK(apply_instance(parent, child).responsive == doctest::Approx(1.0f));
}

TEST_CASE("material triplanar mapping round trips, clamps, inherits and is omitted at its default (ADR-0197)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "triplanar": true, "triplanar_sharpness": 8})"));
    REQUIRE(m.ok());
    CHECK(m->triplanar);
    CHECK(m->triplanar_sharpness == doctest::Approx(8.0f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->triplanar);
    CHECK(back->triplanar_sharpness == doctest::Approx(8.0f));
    CHECK(MaterialAsset{}.to_json().find("triplanar") == nullptr);
    CHECK(MaterialAsset{}.to_json().find("triplanar_sharpness") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "triplanar": true, "triplanar_sharpness": 1000})"));
    REQUIRE(wild.ok());
    CHECK(wild->triplanar_sharpness == doctest::Approx(64.0f));
    auto low = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "triplanar_sharpness": 0})"));
    REQUIRE(low.ok());
    CHECK(low->triplanar_sharpness == doctest::Approx(1.0f));
    MaterialAsset parent;
    parent.triplanar = true;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).triplanar); // inherited
    child.overrides = field_bit(MaterialField::Triplanar);
    child.triplanar = false;
    CHECK_FALSE(apply_instance(parent, child).triplanar);
}

TEST_CASE("material clear coat round trips, clamps, inherits and is omitted at its default (ADR-0203)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "clearcoat": 0.8, "clearcoat_roughness": 0.1})"));
    REQUIRE(m.ok());
    CHECK(m->clearcoat == doctest::Approx(0.8f));
    CHECK(m->clearcoat_roughness == doctest::Approx(0.1f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->clearcoat == doctest::Approx(0.8f));
    CHECK(back->clearcoat_roughness == doctest::Approx(0.1f));
    CHECK(MaterialAsset{}.to_json().find("clearcoat") == nullptr);
    CHECK(MaterialAsset{}.to_json().find("clearcoat_roughness") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "clearcoat": 7, "clearcoat_roughness": -2})"));
    REQUIRE(wild.ok());
    CHECK(wild->clearcoat == doctest::Approx(1.0f));
    CHECK(wild->clearcoat_roughness == doctest::Approx(0.0f));
    MaterialAsset parent;
    parent.clearcoat = 0.5f;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).clearcoat == doctest::Approx(0.5f)); // inherited
    child.overrides = field_bit(MaterialField::Clearcoat);
    child.clearcoat = 0.0f;
    CHECK(apply_instance(parent, child).clearcoat == doctest::Approx(0.0f));
}

TEST_CASE("material sheen round trips, clamps, inherits and is omitted at its default (ADR-0231)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "sheen_color": [0.9, 0.4, 0.2], "sheen_roughness": 0.6})"));
    REQUIRE(m.ok());
    CHECK(m->sheen_color.x == doctest::Approx(0.9f));
    CHECK(m->sheen_color.z == doctest::Approx(0.2f));
    CHECK(m->sheen_roughness == doctest::Approx(0.6f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->sheen_color.y == doctest::Approx(0.4f));
    CHECK(back->sheen_roughness == doctest::Approx(0.6f));
    CHECK(MaterialAsset{}.to_json().find("sheen_color") == nullptr);
    CHECK(MaterialAsset{}.to_json().find("sheen_roughness") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "sheen_color": [3, -1, 0.5], "sheen_roughness": 9})"));
    REQUIRE(wild.ok());
    CHECK(wild->sheen_color.x == doctest::Approx(1.0f));
    CHECK(wild->sheen_color.y == doctest::Approx(0.0f));
    CHECK(wild->sheen_roughness == doctest::Approx(1.0f));
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "sheen_color": [1, 1]})")).ok());
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "sheen_color": "red"})")).ok());
    MaterialAsset parent;
    parent.sheen_color = {0.5f, 0.5f, 0.5f};
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).sheen_color.x == doctest::Approx(0.5f)); // inherited
    child.overrides = field_bit(MaterialField::SheenColor);
    child.sheen_color = {};
    CHECK(apply_instance(parent, child).sheen_color.x == doctest::Approx(0.0f));
}

TEST_CASE("assets: glTF KHR_materials_sheen factors import and survive the cooked format (ADR-0231)") {
    TempDir dir("gamut_gltf_sheen");
    test::GltfFixture fx;
    json::Value mat = fx.doc["materials"][0];
    json::Value sheen = json::Value::object();
    sheen.set("sheenColorFactor", json::Value(json::Array{json::Value(0.8), json::Value(0.3), json::Value(0.1)}));
    sheen.set("sheenRoughnessFactor", 0.55);
    json::Value ext = json::Value::object();
    ext.set("KHR_materials_sheen", sheen);
    mat.set("extensions", ext);
    fx.doc.set("materials", json::Value(json::Array{mat}));
    fx.doc.set("extensionsUsed", json::Value(json::Array{json::Value("KHR_materials_sheen")}));
    fx.set_buffer_uri("quad.bin");
    write_bytes(dir.path / "quad.bin", fx.bin);
    write_text(dir.path / "velvet.gltf", json::stringify(fx.doc));
    auto m = import_gltf(dir.path / "velvet.gltf", {}, dir.path);
    REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
    REQUIRE(m->materials.size() == 1);
    CHECK(m->materials[0].sheen_color[0] == doctest::Approx(0.8f));
    CHECK(m->materials[0].sheen_color[1] == doctest::Approx(0.3f));
    CHECK(m->materials[0].sheen_color[2] == doctest::Approx(0.1f));
    CHECK(m->materials[0].sheen_roughness == doctest::Approx(0.55f));
    CookedHeader h;
    h.kind = AssetKind::Model;
    auto back = deserialize_model(serialize(h, *m));
    REQUIRE(back.ok());
    CHECK(back->materials[0].sheen_color[0] == doctest::Approx(0.8f));
    CHECK(back->materials[0].sheen_roughness == doctest::Approx(0.55f));
}

TEST_CASE("material anisotropy round trips, clamps, wraps, inherits and is omitted at its default (ADR-0232)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "anisotropy": 0.7, "anisotropy_rotation": 1.25})"));
    REQUIRE(m.ok());
    CHECK(m->anisotropy == doctest::Approx(0.7f));
    CHECK(m->anisotropy_rotation == doctest::Approx(1.25f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->anisotropy == doctest::Approx(0.7f));
    CHECK(back->anisotropy_rotation == doctest::Approx(1.25f));
    CHECK(MaterialAsset{}.to_json().find("anisotropy") == nullptr);
    CHECK(MaterialAsset{}.to_json().find("anisotropy_rotation") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "anisotropy": 4, "anisotropy_rotation": 7.0})"));
    REQUIRE(wild.ok());
    CHECK(wild->anisotropy == doctest::Approx(1.0f));
    CHECK(wild->anisotropy_rotation == doctest::Approx(7.0f - 6.2831853f)); // wrapped to one turn
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "anisotropy": "brushed"})")).ok());
    MaterialAsset parent;
    parent.anisotropy = 0.5f;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).anisotropy == doctest::Approx(0.5f)); // inherited
    child.overrides = field_bit(MaterialField::Anisotropy);
    child.anisotropy = 0.0f;
    CHECK(apply_instance(parent, child).anisotropy == doctest::Approx(0.0f));
}

TEST_CASE("assets: glTF KHR_materials_anisotropy factors import and survive the cooked format (ADR-0232)") {
    TempDir dir("gamut_gltf_aniso");
    test::GltfFixture fx;
    json::Value mat = fx.doc["materials"][0];
    json::Value an = json::Value::object();
    an.set("anisotropyStrength", 0.6);
    an.set("anisotropyRotation", 0.8);
    json::Value ext = json::Value::object();
    ext.set("KHR_materials_anisotropy", an);
    mat.set("extensions", ext);
    fx.doc.set("materials", json::Value(json::Array{mat}));
    fx.doc.set("extensionsUsed", json::Value(json::Array{json::Value("KHR_materials_anisotropy")}));
    fx.set_buffer_uri("quad.bin");
    write_bytes(dir.path / "quad.bin", fx.bin);
    write_text(dir.path / "brushed.gltf", json::stringify(fx.doc));
    auto m = import_gltf(dir.path / "brushed.gltf", {}, dir.path);
    REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
    REQUIRE(m->materials.size() == 1);
    CHECK(m->materials[0].anisotropy == doctest::Approx(0.6f));
    CHECK(m->materials[0].anisotropy_rotation == doctest::Approx(0.8f));
    CookedHeader h;
    h.kind = AssetKind::Model;
    auto back = deserialize_model(serialize(h, *m));
    REQUIRE(back.ok());
    CHECK(back->materials[0].anisotropy == doctest::Approx(0.6f));
    CHECK(back->materials[0].anisotropy_rotation == doctest::Approx(0.8f));
}

TEST_CASE("material anti-tiling round trips, clamps, inherits and is omitted at its default (ADR-0240)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "anti_tiling": 0.75})"));
    REQUIRE(m.ok());
    CHECK(m->anti_tiling == doctest::Approx(0.75f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->anti_tiling == doctest::Approx(0.75f));
    CHECK(MaterialAsset{}.to_json().find("anti_tiling") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "anti_tiling": 7})"));
    REQUIRE(wild.ok());
    CHECK(wild->anti_tiling == doctest::Approx(1.0f));
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "anti_tiling": "yes"})")).ok());
    MaterialAsset parent;
    parent.anti_tiling = 0.5f;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).anti_tiling == doctest::Approx(0.5f)); // inherited
    child.overrides = field_bit(MaterialField::AntiTiling);
    child.anti_tiling = 0.0f;
    CHECK(apply_instance(parent, child).anti_tiling == doctest::Approx(0.0f)); // overridden
}

TEST_CASE("material object-space triplanar round trips, inherits and is omitted when off (ADR-0246)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "triplanar": true, "triplanar_object": true})"));
    REQUIRE(m.ok());
    CHECK(m->triplanar_object);
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->triplanar_object);
    CHECK(MaterialAsset{}.to_json().find("triplanar_object") == nullptr);
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "triplanar_object": 3})")).ok());
    MaterialAsset parent;
    parent.triplanar_object = true;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).triplanar_object); // inherited
    child.overrides = field_bit(MaterialField::TriplanarObject);
    CHECK_FALSE(apply_instance(parent, child).triplanar_object); // overridden
}

TEST_CASE("material max vertex offset round trips, clamps, inherits and is omitted at its default (ADR-0245)") {
    auto m = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "max_vertex_offset": 0.4})"));
    REQUIRE(m.ok());
    CHECK(m->max_vertex_offset == doctest::Approx(0.4f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->max_vertex_offset == doctest::Approx(0.4f));
    CHECK(MaterialAsset{}.to_json().find("max_vertex_offset") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "max_vertex_offset": 1e6})"));
    REQUIRE(wild.ok());
    CHECK(wild->max_vertex_offset == doctest::Approx(100.0f));
    auto negative = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "max_vertex_offset": -2})"));
    REQUIRE(negative.ok());
    CHECK(negative->max_vertex_offset == 0.0f);
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "max_vertex_offset": "far"})")).ok());
    MaterialAsset parent;
    parent.max_vertex_offset = 2.0f;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).max_vertex_offset == doctest::Approx(2.0f)); // inherited
    child.overrides = field_bit(MaterialField::MaxVertexOffset);
    child.max_vertex_offset = 0.0f;
    CHECK(apply_instance(parent, child).max_vertex_offset == doctest::Approx(0.0f)); // overridden
    CHECK(std::string(field_key(MaterialField::MaxVertexOffset)) == "max_vertex_offset");
}

TEST_CASE("material subsurface round trips, clamps, inherits and is omitted at its default (ADR-0233)") {
    auto m = MaterialAsset::from_json(
        *json::parse(R"({"gamut_material": 1, "subsurface_color": [1.0, 0.3, 0.2], "subsurface_thickness": 0.2})"));
    REQUIRE(m.ok());
    CHECK(m->subsurface_color.y == doctest::Approx(0.3f));
    CHECK(m->subsurface_thickness == doctest::Approx(0.2f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->subsurface_color.z == doctest::Approx(0.2f));
    CHECK(back->subsurface_thickness == doctest::Approx(0.2f));
    CHECK(MaterialAsset{}.to_json().find("subsurface_color") == nullptr);
    CHECK(MaterialAsset{}.to_json().find("subsurface_thickness") == nullptr);
    auto wild = MaterialAsset::from_json(
        *json::parse(R"({"gamut_material": 1, "subsurface_color": [2, -1, 0.5], "subsurface_thickness": -3})"));
    REQUIRE(wild.ok());
    CHECK(wild->subsurface_color.x == doctest::Approx(1.0f));
    CHECK(wild->subsurface_color.y == doctest::Approx(0.0f));
    CHECK(wild->subsurface_thickness == doctest::Approx(0.0f));
    CHECK_FALSE(MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "subsurface_color": [1, 1]})")).ok());
    MaterialAsset parent;
    parent.subsurface_color = {0.5f, 0.2f, 0.1f};
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).subsurface_color.x == doctest::Approx(0.5f)); // inherited
    child.overrides = field_bit(MaterialField::SubsurfaceColor);
    child.subsurface_color = {};
    CHECK(apply_instance(parent, child).subsurface_color.x == doctest::Approx(0.0f));
}

TEST_CASE("assets: glTF KHR_materials_diffuse_transmission maps onto subsurface and survives cooking (ADR-0233)") {
    TempDir dir("gamut_gltf_sss");
    test::GltfFixture fx;
    json::Value mat = fx.doc["materials"][0];
    json::Value dt = json::Value::object();
    dt.set("diffuseTransmissionFactor", 0.75);
    dt.set("diffuseTransmissionColorFactor", json::Value(json::Array{json::Value(0.4), json::Value(1.0), json::Value(0.2)}));
    json::Value ext = json::Value::object();
    ext.set("KHR_materials_diffuse_transmission", dt);
    mat.set("extensions", ext);
    fx.doc.set("materials", json::Value(json::Array{mat}));
    fx.doc.set("extensionsUsed", json::Value(json::Array{json::Value("KHR_materials_diffuse_transmission")}));
    fx.set_buffer_uri("quad.bin");
    write_bytes(dir.path / "quad.bin", fx.bin);
    write_text(dir.path / "leaf.gltf", json::stringify(fx.doc));
    auto m = import_gltf(dir.path / "leaf.gltf", {}, dir.path);
    REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
    REQUIRE(m->materials.size() == 1);
    CHECK(m->materials[0].subsurface_color[0] == doctest::Approx(0.3f));
    CHECK(m->materials[0].subsurface_color[1] == doctest::Approx(0.75f));
    CHECK(m->materials[0].subsurface_color[2] == doctest::Approx(0.15f));
    CHECK(m->materials[0].subsurface_thickness == doctest::Approx(0.25f));
    CookedHeader h;
    h.kind = AssetKind::Model;
    auto back = deserialize_model(serialize(h, *m));
    REQUIRE(back.ok());
    CHECK(back->materials[0].subsurface_color[1] == doctest::Approx(0.75f));
    CHECK(back->materials[0].subsurface_thickness == doctest::Approx(0.25f));
}

TEST_CASE("assets: HDR textures cook to half floats with SH irradiance and an LDR preview") {
    TempDir dir("gamut_hdr_cook");
    render::ImageF env;
    env.width = 64;
    env.height = 32;
    env.pixels.resize(64 * 32 * 4);
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            float* p = &env.pixels[(y * 64 + x) * 4];
            p[0] = y < 16 ? 4.0f : 0.1f;
            p[1] = p[2] = y < 16 ? 2.0f : 0.1f;
            p[3] = 1;
        }
    auto bytes = render::encode_hdr(env);
    REQUIRE(bytes.ok());
    const fs::Path file = dir.path / "sky.hdr";
    write_bytes(file, *bytes);
    TextureImportSettings settings;
    settings.max_size = 32; // forces a 32x16 downsample
    auto tex = import_texture(file, settings);
    REQUIRE(tex.ok());
    CHECK(tex->hdr);
    CHECK(tex->hdr_width == 32);
    CHECK(tex->hdr_height == 16);
    REQUIRE(tex->hdr_pixels.size() == 32 * 16 * 4);
    CHECK(render::half_to_float(tex->hdr_pixels[0]) == doctest::Approx(4.0f).epsilon(0.02));
    REQUIRE_FALSE(tex->mips.empty());
    CHECK(tex->mips[0].pixels[0] > tex->mips[0].pixels[(tex->mips[0].pixels.size() / 4 - 1) * 4]); // tonemapped preview
    render::SphericalHarmonics9 sh;
    sh.coefficients = tex->sh;
    CHECK(sh.diffuse({0, 1, 0}).x > sh.diffuse({0, -1, 0}).x * 5.0f);

    CookedHeader header;
    header.kind = AssetKind::Texture;
    const auto blob = serialize(header, *tex);
    auto back = deserialize_texture(blob);
    REQUIRE(back.ok());
    CHECK(back->hdr);
    CHECK(back->hdr_pixels == tex->hdr_pixels);
    CHECK(back->sh[0].x == doctest::Approx(tex->sh[0].x));
    const auto img = back->hdr_image();
    CHECK(img.width == 32);
    CHECK(img.at(0, 0).x == doctest::Approx(4.0f).epsilon(0.02));
    // Truncated HDR payloads are rejected.
    std::vector<std::uint8_t> cut(blob.begin(), blob.end() - 40);
    CHECK_FALSE(deserialize_texture(cut).ok());
}

namespace {
json::Value sparse_block(int count, int indices_view, int values_view) {
    json::Value idx = json::Value::object();
    idx.set("bufferView", indices_view);
    idx.set("componentType", 5121); // UNSIGNED_BYTE
    json::Value val = json::Value::object();
    val.set("bufferView", values_view);
    json::Value sp = json::Value::object();
    sp.set("count", count);
    sp.set("indices", idx);
    sp.set("values", val);
    return sp;
}
json::Value buffer_view(std::uint64_t offset, std::uint64_t length, int stride = 0) {
    json::Value v = json::Value::object();
    v.set("buffer", 0);
    v.set("byteOffset", offset);
    v.set("byteLength", length);
    if (stride) v.set("byteStride", stride);
    return v;
}
void append_bytes(std::vector<std::uint8_t>& bin, const void* p, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    bin.insert(bin.end(), b, b + n);
    while (bin.size() % 4) bin.push_back(0);
}
} // namespace

// cgltf <= 1.15 advisories CVE-2026-112018/112019/32845/75148: crafted accessors must be rejected by
// the importer's own checked validation, and valid sparse accessors over strided views must read
// tightly packed sparse values.
TEST_CASE("assets: glTF importer hardening against crafted accessors (cgltf advisories)") {
    TempDir dir("gamut_gltf_crafted");
    auto import_doc = [&](const test::GltfFixture& fx, const char* name) {
        test::GltfFixture copy = fx;
        write_text(dir.path / name, copy.gltf_with_data_uri());
        ImportResult res;
        ModelImportSettings plain;
        plain.optimize_meshes = false;
        return import_gltf(dir.path / name, plain, dir.path, &res);
    };

    SUBCASE("accessor counts that overflow the bounds check are rejected") {
        for (double count : {0.0, 4294967296.0, 1099511627776.0, 268435456.0}) {
            test::GltfFixture fx;
            json::Value acc = fx.doc["accessors"];
            json::Value pos = acc[0];
            pos.set("count", count);
            json::Array list = acc.as_array();
            list[0] = pos;
            fx.doc.set("accessors", json::Value(list));
            auto m = import_doc(fx, "overflow.gltf");
            REQUIRE_FALSE(m.ok());
            if (count > 0) CHECK(m.error().message.find("accessor 0") != std::string::npos);
        }
    }

    SUBCASE("sparse indices outside the accessor are rejected") {
        test::GltfFixture fx;
        const std::uint8_t indices[] = {7};
        const float values[] = {9, 9, 9};
        const auto idx_at = fx.bin.size();
        append_bytes(fx.bin, indices, sizeof indices);
        const auto val_at = fx.bin.size();
        append_bytes(fx.bin, values, sizeof values);
        json::Array views = fx.doc["bufferViews"].as_array();
        views.push_back(buffer_view(idx_at, 1));
        views.push_back(buffer_view(val_at, 12));
        fx.doc.set("bufferViews", json::Value(views));
        json::Array accs = fx.doc["accessors"].as_array();
        accs[0].set("sparse", sparse_block(1, 4, 5));
        fx.doc.set("accessors", json::Value(accs));
        auto m = import_doc(fx, "sparse_oob.gltf");
        REQUIRE_FALSE(m.ok());
        CHECK(m.error().message.find("sparse index 7") != std::string::npos);
    }

    SUBCASE("sparse values over a strided base view are read tightly packed") {
        test::GltfFixture fx;
        // Positions re-laid out with a 16-byte stride; two sparse replacements for vertices 1 and 2.
        const float base[] = {-0.5f, 0, -0.5f, 0, 0.5f, 0, -0.5f, 0, 0.5f, 0, 0.5f, 0, -0.5f, 0, 0.5f, 0};
        const std::uint8_t indices[] = {1, 2};
        const float values[] = {1, 2, 3, 4, 5, 6};
        const auto base_at = fx.bin.size();
        append_bytes(fx.bin, base, sizeof base);
        const auto idx_at = fx.bin.size();
        append_bytes(fx.bin, indices, sizeof indices);
        const auto val_at = fx.bin.size();
        append_bytes(fx.bin, values, sizeof values);
        json::Array views = fx.doc["bufferViews"].as_array();
        views.push_back(buffer_view(base_at, sizeof base, 16));
        views.push_back(buffer_view(idx_at, 2));
        views.push_back(buffer_view(val_at, sizeof values));
        fx.doc.set("bufferViews", json::Value(views));
        json::Array accs = fx.doc["accessors"].as_array();
        accs[0].set("bufferView", 4);
        accs[0].set("sparse", sparse_block(2, 5, 6));
        accs[0].set("min", json::Value(json::Array{-0.5, 0.0, -0.5}));
        accs[0].set("max", json::Value(json::Array{4.0, 5.0, 6.0}));
        fx.doc.set("accessors", json::Value(accs));
        auto m = import_doc(fx, "sparse_strided.gltf");
        REQUIRE(m.ok());
        REQUIRE(m->meshes.size() == 1);
        const auto& v = m->meshes[0].data.vertices;
        REQUIRE(v.size() == 4);
        CHECK(v[0].position.x == doctest::Approx(-0.5f));
        CHECK(v[1].position.x == doctest::Approx(1.0f));
        CHECK(v[1].position.z == doctest::Approx(3.0f));
        CHECK(v[2].position.x == doctest::Approx(4.0f));
        CHECK(v[2].position.y == doctest::Approx(5.0f));
        CHECK(v[2].position.z == doctest::Approx(6.0f));
        CHECK(v[3].position.z == doctest::Approx(0.5f));
    }
}

TEST_CASE("assets: collision meshes come from primitives and cooked models") {
    for (const char* name : {"cube", "sphere", "plane", "cylinder"}) {
        CAPTURE(name);
        const auto m = primitive_collision_mesh(name);
        REQUIRE(m);
        CHECK(m->indices.size() % 3 == 0);
        CHECK(m->bounds.max.x == doctest::Approx(0.5f).epsilon(0.01));
    }
    CHECK_FALSE(primitive_collision_mesh("teapot"));
    CHECK(primitive_collision_mesh("cube") == primitive_collision_mesh("cube")); // shared

    TempDir project("gamut_collision");
    test::GltfFixture fx;
    write_bytes(project.path / "assets" / "models" / "quad.bin", fx.bin);
    fx.set_buffer_uri("quad.bin");
    write_text(project.path / "assets" / "models" / "quad.gltf", json::stringify(fx.doc));
    auto opened = AssetDatabase::open(project.path);
    REQUIRE(opened.ok());
    auto& db = **opened;
    REQUIRE(db.import_all().failed == 0);
    const AssetRecord* model = db.find_path("models/quad.gltf");
    REQUIRE(model);
    const physics::CollisionMeshProvider provider = collision_mesh_provider(db);
    const auto quad = provider({model->uuid, 0, {}});
    REQUIRE(quad);
    CHECK(quad->positions.size() == 4);
    CHECK(quad->indices.size() == 6);
    CHECK_FALSE(provider({model->uuid, 1, {}}));          // no such mesh
    CHECK_FALSE(provider({Uuid::generate(), 0, {}}));     // no such asset
    CHECK(provider({{}, 0, "sphere"}) == primitive_collision_mesh("sphere"));
}

namespace {
std::vector<std::uint8_t> solid_png(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    render::Image img;
    img.width = w;
    img.height = h;
    img.pixels.resize(std::size_t{w} * h * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = b;
        img.pixels[i + 3] = 255;
    }
    return render::encode_png(img).value();
}
// Material 0 of `fx` gets the given images as textures: metallicRoughnessTexture `mr` and
// occlusionTexture `occ` (image indices, -1 = none).
void set_orm(test::GltfFixture& fx, const std::vector<std::string>& uris, int mr, int occ, double strength) {
    using json::Value;
    json::Array imgs, texs;
    for (std::size_t i = 0; i < uris.size(); ++i) {
        Value img = Value::object();
        img.set("uri", uris[i]);
        imgs.push_back(img);
        Value tex = Value::object();
        tex.set("source", static_cast<int>(i));
        texs.push_back(tex);
    }
    fx.doc.set("images", Value(imgs));
    fx.doc.set("textures", Value(texs));
    Value mat = fx.doc["materials"][0];
    Value pbr = mat["pbrMetallicRoughness"];
    if (mr >= 0) {
        Value info = Value::object();
        info.set("index", mr);
        pbr.set("metallicRoughnessTexture", info);
    }
    mat.set("pbrMetallicRoughness", pbr);
    if (occ >= 0) {
        Value info = Value::object();
        info.set("index", occ);
        info.set("strength", strength);
        mat.set("occlusionTexture", info);
    }
    fx.doc.set("materials", Value(json::Array{mat}));
}
} // namespace

TEST_CASE("assets: glTF occlusion lands in the red channel of the metallic-roughness texture (ADR-0139)") {
    TempDir dir("gamut_gltf_orm");
    write_bytes(dir.path / "orm.png", solid_png(8, 8, 60, 128, 32));
    write_bytes(dir.path / "mr.png", solid_png(8, 8, 255, 128, 32));
    write_bytes(dir.path / "ao.png", solid_png(8, 8, 64, 64, 64));
    write_bytes(dir.path / "ao_small.png", solid_png(4, 4, 64, 64, 64));
    const auto import = [&](const char* name, const std::vector<std::string>& uris, int mr, int occ, double strength,
                            ImportResult* result = nullptr) {
        test::GltfFixture fx;
        write_bytes(dir.path / "quad.bin", fx.bin);
        fx.set_buffer_uri("quad.bin");
        set_orm(fx, uris, mr, occ, strength);
        write_text(dir.path / name, json::stringify(fx.doc));
        auto m = import_gltf(dir.path / name, {}, dir.path, result);
        REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
        return std::move(*m);
    };
    const auto texel = [](const CookedModel& m, std::int32_t t) {
        REQUIRE(t >= 0);
        const auto& px = m.textures[static_cast<std::size_t>(t)].mips[0].pixels;
        return std::array<int, 3>{px[0], px[1], px[2]};
    };
    {   // Packed ORM (one image for both): used as is, with the glTF strength.
        const auto m = import("packed.gltf", {"orm.png"}, 0, 0, 0.7);
        CHECK(m.textures.size() == 1);
        CHECK(m.materials[0].occlusion_strength == doctest::Approx(0.7f));
        CHECK(texel(m, m.materials[0].metallic_roughness_texture)[0] == 60);
    }
    {   // Separate occlusion image: merged into one texture, roughness and metallic kept.
        const auto m = import("separate.gltf", {"mr.png", "ao.png"}, 0, 1, 1.0);
        CHECK(m.textures.size() == 1); // the plain metallic-roughness texture is not cooked as well
        CHECK(m.materials[0].occlusion_strength == doctest::Approx(1.0f));
        CHECK(texel(m, m.materials[0].metallic_roughness_texture) == std::array<int, 3>{64, 128, 32});
        CHECK_FALSE(m.textures[0].srgb);
    }
    {   // Occlusion only: roughness and metallic channels are 1, so the factors still apply.
        const auto m = import("aoonly.gltf", {"ao.png"}, -1, 0, 0.5);
        CHECK(m.materials[0].occlusion_strength == doctest::Approx(0.5f));
        CHECK(texel(m, m.materials[0].metallic_roughness_texture) == std::array<int, 3>{64, 255, 255});
        CHECK(m.materials[0].roughness == doctest::Approx(0.75f));
    }
    {   // Different sizes: occlusion skipped with a warning, metallic-roughness unchanged.
        ImportResult r;
        const auto m = import("mismatch.gltf", {"mr.png", "ao_small.png"}, 0, 1, 1.0, &r);
        CHECK(m.materials[0].occlusion_strength == 0.0f);
        CHECK(texel(m, m.materials[0].metallic_roughness_texture)[0] == 255);
        bool warned = false;
        for (const auto& w : r.warnings) warned |= w.find("occlusion texture differs in size") != std::string::npos;
        CHECK(warned);
    }
    {   // Survives the cooked model format.
        const auto m = import("packed2.gltf", {"orm.png"}, 0, 0, 0.7);
        CookedHeader h;
        auto back = deserialize_model(serialize(h, m));
        REQUIRE(back.ok());
        CHECK(back->materials[0].occlusion_strength == doctest::Approx(0.7f));
    }
}

TEST_CASE("assets: material occlusion_strength round trips and is omitted at its default (ADR-0139)") {
    MaterialAsset m;
    CHECK(m.to_json().find("occlusion_strength") == nullptr); // older files and tools see no change
    m.occlusion_strength = 0.8f;
    auto back = MaterialAsset::from_json(m.to_json());
    REQUIRE(back.ok());
    CHECK(back->occlusion_strength == doctest::Approx(0.8f));
    auto doc = json::parse(R"({"gamut_material": 1, "occlusion_strength": 3})");
    REQUIRE(doc.ok());
    auto clamped = MaterialAsset::from_json(*doc);
    REQUIRE(clamped.ok());
    CHECK(clamped->occlusion_strength == 1.0f);
}

TEST_CASE("assets: databases refreshing the same project at once agree on new identities") {
    // Studio's background project check opens its own database while the editor imports; both
    // used to give a new file different UUIDs and the last .meta written won on disk only.
    TempDir dir("gamut_meta_race");
    for (int round = 0; round < 8; ++round) {
        auto a = AssetDatabase::open(dir.path);
        auto b = AssetDatabase::open(dir.path);
        REQUIRE(a.ok());
        REQUIRE(b.ok());
        for (int i = 0; i < 24; ++i) write_text(dir.path / "assets" / std::format("r{}/s{}.luau", round, i), "return {}\n");
        std::thread other([&] { (void)(*b)->refresh(); });
        (void)(*a)->refresh();
        other.join();
        auto c = AssetDatabase::open(dir.path); // what is on disk now
        REQUIRE(c.ok());
        for (int i = 0; i < 24; ++i) {
            const std::string rel = std::format("r{}/s{}.luau", round, i);
            const AssetRecord* ra = (*a)->find_path(rel);
            const AssetRecord* rb = (*b)->find_path(rel);
            const AssetRecord* rc = (*c)->find_path(rel);
            REQUIRE(ra);
            REQUIRE(rb);
            REQUIRE(rc);
            CHECK(ra->uuid == rc->uuid);
            CHECK(rb->uuid == rc->uuid);
        }
    }
}

TEST_CASE("material skin subsurface profile round trips, clamps, inherits and cooks (ADR-0587)") {
    auto m = MaterialAsset::from_json(*json::parse(
        R"({"gamut_material": 1, "subsurface_color": [1, 0.3, 0.2], "subsurface_skin": true, "subsurface_radius": 2.5})"));
    REQUIRE(m.ok());
    CHECK(m->subsurface_skin);
    CHECK(m->subsurface_radius == doctest::Approx(2.5f));
    auto back = MaterialAsset::from_json(m->to_json());
    REQUIRE(back.ok());
    CHECK(back->subsurface_skin);
    CHECK(back->subsurface_radius == doctest::Approx(2.5f));
    CHECK(MaterialAsset{}.to_json().find("subsurface_skin") == nullptr);
    CHECK(MaterialAsset{}.to_json().find("subsurface_radius") == nullptr);
    auto wild = MaterialAsset::from_json(*json::parse(R"({"gamut_material": 1, "subsurface_radius": 100})"));
    REQUIRE(wild.ok());
    CHECK(wild->subsurface_radius == doctest::Approx(4.0f));
    MaterialAsset parent;
    parent.subsurface_skin = true;
    MaterialAsset child;
    child.parent = Uuid::generate();
    child.overrides = 0;
    CHECK(apply_instance(parent, child).subsurface_skin); // inherited
    child.overrides = field_bit(MaterialField::SubsurfaceSkin);
    CHECK_FALSE(apply_instance(parent, child).subsurface_skin);

    CookedModel model;
    ModelMaterial skin;
    skin.subsurface_skin = true;
    skin.subsurface_radius = 1.5f;
    model.materials.push_back(skin);
    CookedHeader h;
    h.kind = AssetKind::Model;
    auto cooked = deserialize_model(serialize(h, model));
    REQUIRE(cooked.ok());
    REQUIRE(cooked->materials.size() == 1);
    CHECK(cooked->materials[0].subsurface_skin);
    CHECK(cooked->materials[0].subsurface_radius == doctest::Approx(1.5f));
}

TEST_CASE("assets: labels are normalised, saved in the .meta and kept out of the import key (ADR-0591)") {
    CHECK(normalize_asset_label("  Enemy  ") == std::optional<std::string>("enemy"));
    CHECK(normalize_asset_label("Boss Fight") == std::optional<std::string>("boss-fight"));
    CHECK(normalize_asset_label("v1.2_final") == std::optional<std::string>("v1.2_final"));
    CHECK_FALSE(normalize_asset_label(""));
    CHECK_FALSE(normalize_asset_label("   "));
    CHECK_FALSE(normalize_asset_label("a,b"));
    CHECK_FALSE(normalize_asset_label("l:x"));
    CHECK_FALSE(normalize_asset_label(std::string(33, 'a')));
    CHECK(normalize_asset_labels({"b", "A", "a", "bad/one", "b"}) == std::vector<std::string>{"a", "b"});
    std::vector<std::string> many;
    for (int i = 0; i < 20; ++i) many.push_back(std::format("l{:02}", i));
    CHECK(normalize_asset_labels(many).size() == kMaxAssetLabels);

    TempDir project("gamut_labels");
    const fs::Path assets = project.path / "assets";
    write_text(assets / "scripts" / "enemy.luau", "return {}\n");
    write_bytes(assets / "textures" / "wall.png", png(8, 0xff0000ff, 0xffffffff));
    auto opened = AssetDatabase::open(project.path);
    REQUIRE(opened.ok());
    AssetDatabase& db = **opened;
    (void)db.refresh();
    (void)db.import_all();
    const Uuid script = db.find_path("scripts/enemy.luau")->uuid;
    const Uuid wall = db.find_path("textures/wall.png")->uuid;
    CHECK(db.find(script)->labels.empty());
    // No labels: the .meta has no "labels" key, so existing projects' files do not change.
    CHECK(fs::read_text(assets / "scripts" / "enemy.luau.meta")->find("labels") == std::string::npos);

    REQUIRE(db.set_labels(script, {"Enemy", "AI", "enemy"}).ok());
    CHECK(db.find(script)->labels == std::vector<std::string>{"ai", "enemy"});
    REQUIRE(db.set_labels(wall, {"enemy", "level-1"}).ok());
    CHECK(*db.is_up_to_date(wall)); // labels do not re-cook
    using LabelCounts = std::vector<std::pair<std::string, std::size_t>>;
    CHECK(db.labels() == LabelCounts{{"ai", 1}, {"enemy", 2}, {"level-1", 1}});
    { auto st = db.set_labels(Uuid::generate(), {"x"}); REQUIRE_FALSE(st.ok()); CHECK(st.error().code == ErrorCode::NotFound); }

    // Reopened (as after a git pull): labels come from the .meta; bad entries there are dropped.
    write_text(assets / "scripts" / "enemy.luau.meta",
               std::format("{{\"gamut_meta\": 1, \"uuid\": \"{}\", \"importer\": \"\", \"settings\": {{}}, "
                           "\"labels\": [\"enemy\", 3, \"has space ok\", \"no/slash\"]}}\n",
                           script.to_string()));
    auto again = AssetDatabase::open(project.path);
    REQUIRE(again.ok());
    (void)(*again)->refresh();
    CHECK((*again)->find(script)->labels == std::vector<std::string>{"enemy", "has-space-ok"});
    CHECK((*again)->find(wall)->labels == std::vector<std::string>{"enemy", "level-1"});

    // Exported games keep them in the asset index.
    const json::Value index = (*again)->index_json();
    bool found = false;
    for (const json::Value& a : index["assets"].as_array())
        if (a["path"].as_string_or("") == "textures/wall.png") found = a["labels"].size() == 2;
    CHECK(found);
}
