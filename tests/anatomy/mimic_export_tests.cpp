// MIMIC export (M8): a dressed, textured, LOD'd MIMIC character written by write_glb() comes back
// through Gamut's own glTF importer with every part, material, map, morph target, joint and clip.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/pose_network.hpp"
#include "gamut/assets/wrinkles.hpp"
#include "gamut/render/mesh.hpp"
#include <doctest.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
const assets::ModelMaterial* material(const assets::CookedModel& m, std::string_view name) {
    for (const auto& mat : m.materials)
        if (mat.name == name) return &mat;
    return nullptr;
}
// write_glb() names a part's material "<base>_<PascalCase part>" ("eye_sclera" -> "_EyeSclera").
std::string material_name(std::string_view base, std::string_view part) {
    std::string out{base};
    out += '_';
    bool up = true;
    for (const char ch : part) {
        if (ch == '_') {
            up = true;
            continue;
        }
        out += up ? char(std::toupper(static_cast<unsigned char>(ch))) : ch;
        up = false;
    }
    return out;
}
} // namespace

TEST_CASE("MIMIC export: the dressed character re-imports with every part, map, morph and joint") {
    mimic::Look look;
    look.texture_size = 256;
    look.hair_style = mimic::HairStyle::Crop;
    look.skin.freckles = 0.3f;
    Body body = mimic::generate(mimic::Design{}, look, true);
    mimic::build_lods(body);
    REQUIRE(!body.textures.empty());

    const auto glb = write_glb(body, "mimic_export", {}, {0.8f, 0.66f, 0.56f}, true, "apose");
    REQUIRE(glb.size() > 1000);

    assets::ModelImportSettings settings;
    assets::ImportResult result;
    auto model = assets::import_gltf_memory(glb, "mimic_export.glb", settings, &result);
    REQUIRE(model.ok());
    // Blended eye layers import as blended materials (ADR-2413); nothing warns.
    for (const auto& w : result.warnings) {
        CAPTURE(w);
        CHECK(w.find("alpha blending is rendered as alpha-tested") == std::string::npos);
    }
    CHECK(assets::validate_model(*model).ok());

    // Every body part arrives as a material of the same name with its colour, maps and modes.
    for (const BodyPart& p : body.parts) {
        CAPTURE(p.name);
        const assets::ModelMaterial* mat = material(*model, material_name("mimic_export", p.name));
        REQUIRE(mat != nullptr);
        CHECK(mat->double_sided == p.double_sided);
        // Blended layers come back blended, without a cutoff (ADR-2413).
        const bool blended = p.base_color[3] < 1.0f && p.alpha_cutoff <= 0.0f;
        CHECK(std::abs(mat->alpha_cutoff - (blended ? 0.0f : p.alpha_cutoff)) < 1e-4f);
        CHECK((mat->blend == assets::MaterialBlendMode::Alpha) == blended);
        CHECK(std::abs(mat->base_color.a - p.base_color[3]) < 1e-3f);
        CHECK((mat->base_color_texture >= 0) == (p.base_color_texture >= 0));
        CHECK((mat->normal_texture >= 0) == (p.normal_texture >= 0));
        if (mat->base_color_texture >= 0) {
            REQUIRE(std::size_t(mat->base_color_texture) < model->textures.size());
            CHECK(model->textures[std::size_t(mat->base_color_texture)].mips.at(0).width ==
                  body.textures[std::size_t(p.base_color_texture)].width);
        }
    }
    const assets::ModelMaterial* skin = material(*model, "mimic_export_Skin");
    REQUIRE(skin != nullptr);
    const assets::ModelMaterial* cornea = material(*model, "mimic_export_EyeCornea");
    REQUIRE(cornea != nullptr);
    CHECK(cornea->clearcoat > 0.9f); // the cornea's wet film (ADR-0619)
    CHECK(skin->subsurface_color[0] > skin->subsurface_color[2]);

    // The body mesh holds every triangle, and the baked levels arrive as its LODs (MSFT_lod, ADR-1369):
    // no separate "<base>_Body_LOD<n>" meshes, each body primitive carrying the level's share of
    // its part with the level's measured error.
    std::size_t triangles = 0, lod_meshes = 0;
    std::vector<std::size_t> level_triangles(body.lods.size(), 0);
    for (const auto& mesh : model->meshes) {
        CHECK(render::validate_morphs(mesh.data).empty());
        if (mesh.name.starts_with("mimic_export_Body#")) {
            triangles += mesh.data.indices.size() / 3;
            REQUIRE(mesh.data.lods.size() == body.lods.size());
            for (std::size_t l = 0; l < body.lods.size(); ++l) {
                level_triangles[l] += mesh.data.lods[l].indices.size() / 3;
                CHECK(mesh.data.lods[l].error == doctest::Approx(body.lods[l].max_error).epsilon(1e-4));
            }
        } else if (mesh.name.starts_with("mimic_export_Body_LOD")) {
            ++lod_meshes;
        }
    }
    CHECK(triangles == body.indices.size() / 3);
    CHECK(lod_meshes == 0);
    for (std::size_t l = 0; l < body.lods.size(); ++l) CHECK(level_triangles[l] == body.lods[l].indices.size() / 3);

    // The skin keeps all 52 ARKit shapes by name, and jawOpen moves it as much as the source shape.
    const assets::ModelMesh* skin_mesh = nullptr;
    for (const auto& mesh : model->meshes)
        if (mesh.name.starts_with("mimic_export_Body#") && model->materials[mesh.material].name == "mimic_export_Skin")
            skin_mesh = &mesh;
    REQUIRE(skin_mesh != nullptr);
    // The 52 shapes first, then one corrective per pose preset (ADR-0621).
    REQUIRE(skin_mesh->data.morphs.size() >= expression_names().size());
    for (std::size_t i = expression_names().size(); i < skin_mesh->data.morphs.size(); ++i)
        CHECK(skin_mesh->data.morphs[i].name.starts_with("corrective_"));
    const auto shapes = expressions(body);
    for (std::size_t i = 0; i < shapes.size(); ++i) {
        CAPTURE(expression_names()[i]);
        CHECK(skin_mesh->data.morphs[i].name == expression_names()[i]);
    }
    const auto jaw = std::find(expression_names().begin(), expression_names().end(), "jawOpen");
    REQUIRE(jaw != expression_names().end());
    const std::size_t ji = std::size_t(jaw - expression_names().begin());
    float src = 0.0f, dst = 0.0f;
    for (const auto& d : shapes[ji].position_deltas)
        src = std::max(src, math::length(d));
    for (const auto& d : skin_mesh->data.morphs[ji].positions)
        dst = std::max(dst, math::length(d));
    CHECK(dst == doctest::Approx(src).epsilon(0.01));

    // One skin over the 60-joint starter skeleton, the pose clips and the body's height.
    REQUIRE(model->skins.size() == 1);
    CHECK(model->skins[0].joints.size() == 60);
    CHECK(model->animations.size() == poses().size());
    float lo = 1e9f, hi = -1e9f;
    for (const auto& mesh : model->meshes)
        for (const auto& v : mesh.data.vertices)
            lo = std::min(lo, v.position.y), hi = std::max(hi, v.position.y);
    MESSAGE("imported: " << model->meshes.size() << " meshes, " << model->materials.size() << " materials, "
                         << model->textures.size() << " textures, " << triangles << " triangles, height " << (hi - lo)
                         << " m (body " << body.height_m << " m)");
    CHECK(hi - lo >= body.height_m - 0.001f);
}

// ADR-1378: the pose-corrective network travels in the GLB and Gamut evaluates it for any pose.
namespace {
// Skin matrices (joint world x inverse bind) of `pose`, as the renderer builds them from the
// posed skeleton, optionally under a global rotation and scale.
std::vector<math::Mat4> skin_matrices(const Body& body, const Pose& pose, math::Quat global = {}, float scale = 1.0f) {
    std::vector<math::Quat> wr(body.joints.size());
    std::vector<math::Mat4> out(body.joints.size());
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        const int p = body.joints[j].parent;
        wr[j] = p < 0 ? pose.rotation[j] : wr[std::size_t(p)] * pose.rotation[j];
        const math::Quat d = math::normalize(global * wr[j] * body.joints[j].world_rotation.conjugate());
        out[j] = math::Mat4::trs(pose.world_position[j], d, {scale, scale, scale});
    }
    return out;
}
} // namespace

TEST_CASE("MIMIC export: the pose-corrective network round-trips and matches pose_correctives (ADR-1378)") {
    mimic::Look look;
    look.texture_size = 64;
    Body body = mimic::generate(mimic::Design{}, look, false);
    const std::vector<std::uint8_t> blob = mimic::pose_network_blob(body);
    REQUIRE(blob.size() > 1000000);
    std::vector<std::uint32_t> vmap;
    auto net = assets::parse_pose_network(blob, body.joints.size(), vmap);
    REQUIRE(net.ok());
    REQUIRE(vmap.size() == body.positions.size());
    CHECK(assets::validate_pose_network(*net, body.joints.size()).empty());
    // Corrupt blobs are refused, not read past their end.
    std::vector<std::uint32_t> scratch;
    CHECK_FALSE(assets::parse_pose_network(std::span(blob).first(blob.size() / 2), body.joints.size(), scratch).ok());
    CHECK_FALSE(assets::parse_pose_network(blob, 10, scratch).ok());

    // The bind pose is uncorrected.
    {
        const Pose rest = pose(body, "t_pose").value();
        Pose bind = rest;
        for (std::size_t j = 0; j < body.joints.size(); ++j) {
            bind.rotation[j] = body.joints[j].rotation;
            bind.world_position[j] = body.joints[j].world_position;
        }
        std::vector<math::Vec3> off;
        CHECK(assets::pose_network_offsets(*net, skin_matrices(body, bind), off) == 0);
    }
    for (const char* id : {"squat", "stride", "reach", "contrapposto"}) {
        CAPTURE(id);
        const std::optional<Pose> P = pose(body, id);
        if (!P) continue;
        std::vector<math::Vec3> want;
        REQUIRE(mimic::pose_correctives(body, *P, want));
        for (const auto& [global, scale] : {std::pair{math::Quat{}, 1.0f},
                                            std::pair{math::Quat::axis_angle(math::normalize(math::Vec3{0.3f, 1.0f, 0.2f}), 1.1f), 0.01f}}) {
            std::vector<math::Vec3> off;
            const std::uint64_t sig = assets::pose_network_offsets(*net, skin_matrices(body, *P, global, scale), off);
            CHECK(sig != 0);
            float worst = 0.0f, peak = 0.0f;
            for (std::size_t v = 0; v < vmap.size(); ++v) {
                const math::Vec3 got = vmap[v] < off.size() ? off[vmap[v]] : math::Vec3{};
                worst = std::max(worst, math::length(got - want[v]));
                peak = std::max(peak, math::length(want[v]));
            }
            CHECK(peak > 1e-3f);
            CHECK(worst < 1e-5f + 1e-3f * peak);
        }
    }

    // Through the GLB and the importer: one network on the body skin, every body primitive mapped
    // through mesh optimisation onto welded positions, and no per-preset corrective targets.
    const auto glb = write_glb(body, "pc", {}, {0.8f, 0.66f, 0.56f}, true, {}, true, {}, {}, true);
    const auto plain = write_glb(body, "pc", {}, {0.8f, 0.66f, 0.56f}, true, {}, true, {}, {}, false);
    CHECK(glb.size() > plain.size() + 1000000);
    assets::ModelImportSettings settings;
    auto model = assets::import_gltf_memory(glb, "pc.glb", settings);
    REQUIRE(model.ok());
    REQUIRE(model->pose_networks.size() == 1);
    CHECK(model->pose_networks[0].rest.size() == net->rest.size());
    std::vector<math::Vec3> welded(net->total_positions());
    for (std::size_t v = 0; v < vmap.size(); ++v)
        if (vmap[v] < welded.size()) welded[vmap[v]] = body.positions[v];
    std::size_t mapped = 0;
    for (const assets::ModelMesh& m : model->meshes) {
        for (const render::MorphTarget& t : m.data.morphs) CHECK(t.name.rfind("corrective_", 0) != 0);
        if (m.pose_network < 0) continue;
        REQUIRE(m.pose_positions.size() == m.data.vertices.size());
        for (std::size_t v = 0; v < m.pose_positions.size(); ++v) {
            if (m.pose_positions[v] == ~0u) continue;
            ++mapped;
            CHECK(math::length(m.data.vertices[v].position - welded[m.pose_positions[v]]) < 1e-5f);
        }
    }
    CHECK(mapped > 10000);
    // The cooked form keeps it.
    const auto cooked = assets::serialize(assets::CookedHeader{.kind = assets::AssetKind::Model}, *model);
    auto back = assets::deserialize_model(cooked);
    REQUIRE(back.ok());
    REQUIRE(back->pose_networks.size() == 1);
    CHECK(back->pose_networks[0].unit_offset == model->pose_networks[0].unit_offset);
    for (std::size_t i = 0; i < model->meshes.size(); ++i) CHECK(back->meshes[i].pose_positions == model->meshes[i].pose_positions);
    // Without the option the export keeps the preset shapes and carries no network.
    auto old = assets::import_gltf_memory(plain, "plain.glb", settings);
    REQUIRE(old.ok());
    CHECK(old->pose_networks.empty());
}

// ADR-1381: the expression wrinkle maps (ADR-0696) import onto the skin material, survive the
// cooked format, and the region weights the renderer computes from the mesh's morph weights
// match mimic::wrinkle_weights for the same expression weights.
TEST_CASE("MIMIC export: wrinkle maps import onto the skin and drive the same region weights (ADR-1381)") {
    Body body = mimic::generate({});
    mimic::BakeOptions bake;
    bake.skin_size = 128;
    REQUIRE(mimic::bake_materials(body, {}, bake));
    REQUIRE(mimic::bake_wrinkles(body));
    const auto glb = write_glb(body, "wr", {}, {0.8f, 0.66f, 0.56f}, false);
    assets::ModelImportSettings settings;
    auto model = assets::import_gltf_memory(glb, "wr.glb", settings);
    REQUIRE(model.ok());
    const assets::ModelMaterial* skin = nullptr;
    std::size_t with = 0;
    for (const auto& m : model->materials)
        if (m.wrinkles.present()) {
            skin = &m;
            ++with;
        }
    REQUIRE(with == 1);
    const auto regions = mimic::wrinkle_regions();
    REQUIRE(skin->wrinkles.regions.size() == regions.size());
    for (const std::int32_t t : skin->wrinkles.normal) CHECK((t >= 0 && std::size_t(t) < model->textures.size()));
    for (const std::int32_t t : skin->wrinkles.color) CHECK((t >= 0 && std::size_t(t) < model->textures.size()));
    for (const std::int32_t t : skin->wrinkles.mask) CHECK((t >= 0 && std::size_t(t) < model->textures.size()));
    CHECK(model->textures[std::size_t(skin->wrinkles.color[0])].srgb);
    CHECK_FALSE(model->textures[std::size_t(skin->wrinkles.normal[0])].srgb);
    CHECK_FALSE(model->textures[std::size_t(skin->wrinkles.mask[0])].srgb);
    CHECK(skin->wrinkles.normal[0] != skin->normal_texture);

    // The skin mesh: its morph targets drive the regions.
    const std::uint32_t skin_index = static_cast<std::uint32_t>(skin - model->materials.data());
    const assets::ModelMesh* mesh = nullptr;
    for (const auto& m : model->meshes)
        if (m.material == skin_index) mesh = &m;
    REQUIRE(mesh);
    auto setup = assets::wrinkle_setup(skin->wrinkles, mesh->data.morphs);
    REQUIRE(setup.has_value());
    const auto names = expression_names();
    std::vector<float> expr(names.size(), 0.0f), morph(mesh->data.morphs.size(), 0.0f);
    std::uint64_t seed = 7;
    for (int trial = 0; trial < 4; ++trial) {
        for (std::size_t e = 0; e < names.size(); ++e) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            const float v = trial == 0 ? 0.0f : float((seed >> 40) % 1000) / 1000.0f * 1.2f - 0.1f;
            expr[e] = v;
            for (std::size_t m = 0; m < mesh->data.morphs.size(); ++m)
                if (mesh->data.morphs[m].name == names[e]) morph[m] = v;
        }
        const auto want = mimic::wrinkle_weights(expr);
        const auto got = assets::wrinkle_region_weights(*setup, morph);
        const auto params = assets::wrinkle_shader_params(*setup, morph);
        for (std::size_t r = 0; r < regions.size(); ++r) {
            const std::size_t slot = std::size_t(regions[r].mask_texture) * 4 + std::size_t(regions[r].mask_channel);
            CAPTURE(regions[r].name);
            CHECK(setup->map[slot] == regions[r].map);
            CHECK(got[slot] == doctest::Approx(want[r]).epsilon(1e-5));
            const float p = params[slot / 4][int(slot % 4)];
            if (want[r] > 1e-3f) CHECK(p == doctest::Approx(2.0f * float(regions[r].map) + want[r]).epsilon(1e-5));
            if (trial == 0) CHECK(p == 0.0f);
        }
    }

    // Cooked round trip keeps them.
    const auto cooked = assets::serialize(assets::CookedHeader{.kind = assets::AssetKind::Model}, *model);
    auto back = assets::deserialize_model(cooked);
    REQUIRE(back.ok());
    const assets::ModelWrinkles& a = skin->wrinkles;
    const assets::ModelWrinkles& b = back->materials[skin_index].wrinkles;
    REQUIRE(b.regions.size() == a.regions.size());
    for (std::size_t k = 0; k < 3; ++k) CHECK((b.normal[k] == a.normal[k] && b.color[k] == a.color[k]));
    for (std::size_t k = 0; k < 4; ++k) CHECK(b.mask[k] == a.mask[k]);
    for (std::size_t r = 0; r < a.regions.size(); ++r) {
        CHECK(b.regions[r].name == a.regions[r].name);
        CHECK((b.regions[r].map == a.regions[r].map && b.regions[r].mask == a.regions[r].mask && b.regions[r].channel == a.regions[r].channel));
        CHECK(b.regions[r].drivers == a.regions[r].drivers);
    }
    // validate_model refuses out-of-range textures and maps.
    auto bad = *model;
    bad.materials[skin_index].wrinkles.mask[2] = static_cast<std::int32_t>(bad.textures.size());
    CHECK_FALSE(assets::validate_model(bad).ok());
    bad = *model;
    bad.materials[skin_index].wrinkles.regions[0].map = 3;
    CHECK_FALSE(assets::validate_model(bad).ok());
    // Without the exported morph targets nothing drives the regions.
    CHECK_FALSE(assets::wrinkle_setup(skin->wrinkles, {}).has_value());
}
