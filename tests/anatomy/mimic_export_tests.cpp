// MIMIC export (M8): a dressed, textured, LOD'd MIMIC character written by write_glb() comes back
// through Gamut's own glTF importer with every part, material, map, morph target, joint and clip.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/render/mesh.hpp"
#include <doctest.h>
#include <algorithm>
#include <cctype>
#include <cmath>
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
    // Blended eye layers import alpha-tested until the transparency pass lands; nothing else warns.
    for (const auto& w : result.warnings) {
        CAPTURE(w);
        CHECK(w.find("alpha blending is rendered as alpha-tested") != std::string::npos);
    }
    CHECK(assets::validate_model(*model).ok());

    // Every body part arrives as a material of the same name with its colour, maps and modes.
    for (const BodyPart& p : body.parts) {
        CAPTURE(p.name);
        const assets::ModelMaterial* mat = material(*model, material_name("mimic_export", p.name));
        REQUIRE(mat != nullptr);
        CHECK(mat->double_sided == p.double_sided);
        // Blended layers come back alpha-tested at 0.5 until the transparency pass lands.
        const float cutoff = p.base_color[3] < 1.0f && p.alpha_cutoff <= 0.0f ? 0.5f : p.alpha_cutoff;
        CHECK(std::abs(mat->alpha_cutoff - cutoff) < 1e-4f);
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
