// SPDX-License-Identifier: Apache-2.0
// MIMIC humans as cooked models (ADR-0425): generated bodies are full Gamut characters.
#include "doctest.h"
#include "gamut/animation/animation.hpp"
#include "gamut/assets/human_model.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/project/characters.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ostream>
#include <string>

using namespace gamut;

namespace {
const fs::Path kDir{GAMUT_MAKEHUMAN_DIR};

const assets::CookedModel& mannequin_m() {
    static std::optional<assets::CookedModel> m;
    if (!m) {
        assets::ModelImportSettings settings;
        settings.max_texture_size = 64;
        const auto* c = project::find_starter_character("mannequin_m");
        auto r = assets::import_gltf_memory(project::starter_character_glb(*c), c->model_path, settings);
        REQUIRE(r.ok());
        m = std::move(r).value();
    }
    return *m;
}

std::map<std::string, math::Vec3> world_positions(const assets::CookedModel& m, const animation::Clip* clip = nullptr,
                                                  float time = 0) {
    std::vector<animation::NodePose> pose(m.nodes.size());
    for (std::size_t i = 0; i < m.nodes.size(); ++i)
        pose[i] = {m.nodes[i].translation, m.nodes[i].rotation, m.nodes[i].scale};
    if (clip) animation::sample(*clip, time, pose);
    std::vector<math::Mat4> w(m.nodes.size());
    std::map<std::string, math::Vec3> out;
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        const auto& n = m.nodes[i];
        const math::Mat4 l = math::Mat4::trs(pose[i].translation, pose[i].rotation, pose[i].scale);
        w[i] = n.parent < 0 ? l : w[static_cast<std::size_t>(n.parent)] * l;
        out[n.name] = {w[i].c[3].x, w[i].c[3].y, w[i].c[3].z};
    }
    return out;
}

void report(const project::CharacterReport& r) {
    for (const auto& i : r.issues) MESSAGE("[" << i.code << "] " << i.message);
}
} // namespace

TEST_CASE("human model: a generated human validates as a character and shares the clip library") {
    human::HumanSpec spec;
    spec.phenotype.gender = 1.0f;
    assets::HumanModelOptions o;
    o.name = "Mimic";
    o.height = 1.80f;
    o.clips_from = &mannequin_m();
    auto model = assets::build_human_model(spec, kDir, o);
    REQUIRE_MESSAGE(model.ok(), model.error().message);
    const auto r = project::validate_character(*model);
    report(r);
    CHECK(r.ok());
    CHECK(r.joints == project::kCharacterJointCount);
    CHECK(r.sockets == project::character_socket_names().size());
    CHECK(r.height == doctest::Approx(1.80).epsilon(0.02));
    CHECK(r.clips >= project::character_controller_clip_names().size());
    REQUIRE(model->meshes.size() == 2); // body + eyes
    CHECK(model->meshes[0].data.skin.size() == model->meshes[0].data.vertices.size());
    CHECK(model->meshes[0].data.indices.size() / 3 > 20000);

    // Joints and sockets land where the Python reference pipeline puts them.
    const auto p = world_positions(*model);
    CHECK(p.at("Hips").y == doctest::Approx(0.96318).epsilon(0.002));
    CHECK(p.at("Hand.L").x == doctest::Approx(0.54005).epsilon(0.002));
    CHECK(p.at("Socket.Head").y > p.at("Head").y + 0.1f);
    CHECK(p.at("Socket.Head").y < 1.81f);
    CHECK(p.at("Socket.Hand.L").x > 0.5f);
    CHECK(p.at("Socket.Hand.R").x < -0.5f);
    CHECK(p.at("Socket.Back").z < p.at("Chest").z);
    CHECK(p.at("Socket.Face").z > p.at("Eye.L").z);

    // Shared clips keep the generated proportions: bones keep their lengths, feet stay planted.
    const animation::Clip* walk = nullptr;
    for (const auto& c : model->animations)
        if (c.name == "Walk") walk = &c;
    REQUIRE(walk);
    for (float t : {0.0f, walk->duration * 0.25f, walk->duration * 0.5f}) {
        const auto a = world_positions(*model, walk, t);
        CHECK(math::length(a.at("Hand.L") - a.at("LowerArm.L")) ==
              doctest::Approx(math::length(p.at("Hand.L") - p.at("LowerArm.L"))).epsilon(0.01));
        CHECK(a.at("Hips").y > 0.8f);
        CHECK(a.at("Hips").y < 1.1f);
        CHECK(std::min(a.at("Foot.L").y, a.at("Foot.R").y) < 0.2f);
        CHECK(std::min(a.at("Foot.L").y, a.at("Foot.R").y) > -0.05f);
    }

    // The 52 ARKit face units, with Mannequin M's face clips mapped onto them.
    const auto& morphs = model->meshes[0].data.morphs;
    REQUIRE(morphs.size() == human::arkit_face_units().size());
    CHECK(render::validate_morphs(model->meshes[0].data).empty());
    float jaw = 0;
    for (std::size_t i = 0; i < morphs[24].positions.size(); ++i) jaw = std::max(jaw, -morphs[24].positions[i].y);
    CHECK(morphs[24].name == "jawOpen");
    CHECK(jaw > 0.005f); // the chin drops by centimetres
    CHECK(jaw < 0.08f);
    float blink_x = 0; // ARKit's Left is the character's own left: +X, the Eye.L side
    for (auto v : morphs[8].vertices) blink_x += model->meshes[0].data.vertices[v].position.x;
    CHECK(morphs[8].name == "eyeBlinkLeft");
    CHECK(blink_x / static_cast<float>(morphs[8].vertices.size()) > 0.02f);
    // Face_Blink weight tracks came from the retired Orion clip source; the mannequins carry none.

    // The skin tone follows the ethnicity mix.
    human::Phenotype dark;
    dark.african = 1;
    dark.asian = dark.caucasian = 0;
    CHECK(assets::human_skin_color(dark).r < model->materials[0].base_color.r);
    CHECK(model->materials[0].metallic == 0.0f);
    CHECK(model->materials[0].subsurface_skin); // ADR-0587 skin profile
    // The material uses the spec's complexion (ADR-0584); defaults leave the ancestry tone.
    const math::Color tone = assets::human_skin_color(spec.phenotype);
    CHECK(model->materials[0].base_color.r == doctest::Approx(tone.r));
    human::HumanSpec deeper = spec;
    deeper.skin.melanin = 0.7f;
    CHECK(assets::human_skin_color(deeper).g < tone.g);
}

TEST_CASE("human model: without a clip source only controller clips are missing; eyes follow the eye joints") {
    human::HumanSpec spec;
    spec.phenotype.gender = 0.0f;
    auto model = assets::build_human_model(spec, kDir);
    REQUIRE(model.ok());
    project::CharacterValidationOptions vo;
    vo.require_controller_clips = false;
    const auto r = project::validate_character(*model, vo);
    report(r);
    CHECK(r.ok());
    CHECK(r.clips == 0);
    const auto p = world_positions(*model);
    const auto& eyes = model->meshes[1].data;
    math::Vec3 left{}, right{};
    std::size_t nl = 0, nr = 0;
    for (const auto& v : eyes.vertices) {
        if (v.position.x > 0) left = left + v.position, ++nl;
        else right = right + v.position, ++nr;
    }
    REQUIRE(nl > 0);
    REQUIRE(nr > 0);
    CHECK(math::length(left / static_cast<float>(nl) - p.at("Eye.L")) < 0.01f);
    CHECK(math::length(right / static_cast<float>(nr) - p.at("Eye.R")) < 0.01f);
}

TEST_CASE("human model: glTF export round trip and bad proxies") {
    human::HumanSpec spec;
    assets::HumanModelOptions o;
    o.eyes = false;
    o.height = 1.70f;
    auto model = assets::build_human_model(spec, kDir, o);
    REQUIRE(model.ok());
    CHECK(model->meshes.size() == 1);
    CHECK(model->meshes[0].data.morphs.size() == 52);
    auto json = assets::export_gltf_json(*model);
    REQUIRE(json.ok());
    const auto& s = json.value();
    assets::ModelImportSettings settings;
    settings.optimize_meshes = false;
    auto back = assets::import_gltf_memory({reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}, "mimic.gltf", settings);
    REQUIRE_MESSAGE(back.ok(), back.error().message);
    project::CharacterValidationOptions vo;
    vo.require_controller_clips = false;
    const auto r = project::validate_character(*back, vo);
    report(r);
    CHECK(r.ok());
    CHECK(r.height == doctest::Approx(1.70).epsilon(0.02));
    CHECK(r.morphs == 52);

    CHECK_FALSE(human::parse_mhclo("name x\nverts 0\n1 2\n").ok());
    CHECK_FALSE(assets::build_human_model(spec, kDir / "missing").ok());
}

TEST_CASE("human model: an .mhm file in a root cooks into a rigged model (ADR-0431)") {
    const fs::Path root = std::filesystem::temp_directory_path() / "gamut_mhm_project";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "assets" / "characters");
    {
        std::ofstream f(root / "assets" / "characters" / "hero.mhm");
        f << "version v1.1.0\nname hero\nmodifier macrodetails/Gender 1.000000\n"
             "modifier macrodetails-height/Height 0.700000\nskinMaterial skins/default.mhmat\n";
    }
    CHECK(assets::kind_for_extension(".mhm") == assets::AssetKind::Model);
    // The data is found from GAMUT_MAKEHUMAN_DIR, else data/makehuman beside bin/, else the source tree.
    CHECK(assets::find_makehuman_dir({}, kDir.string(), {}) == kDir);
    CHECK(assets::find_makehuman_dir({}, (root / "nope").string(), kDir).empty());
    CHECK(assets::find_makehuman_dir(root / "bin", "", kDir) == kDir);
    CHECK(assets::find_makehuman_dir(root / "bin", "", root / "nope").empty());
    CHECK_FALSE(assets::default_makehuman_dir().empty());
    CHECK_FALSE(assets::import_mhm(root / "assets" / "characters" / "hero.mhm", {}).ok());

    auto opened = assets::AssetDatabase::open(root);
    REQUIRE(opened.ok());
    auto& db = **opened;
    const assets::AssetRecord* rec = db.find_path("characters/hero.mhm");
    REQUIRE(rec);
    CHECK(rec->kind == assets::AssetKind::Model);
    const auto ir = db.import_all();
    CHECK(ir.failed == 0);
    auto model = db.load_model(rec->uuid);
    REQUIRE_MESSAGE(model.ok(), model.error().message);
    const auto r = project::validate_character(*model);
    report(r);
    CHECK(r.joints == project::kCharacterJointCount);
    CHECK(r.height > 1.5f);
    std::filesystem::remove_all(root);
}
