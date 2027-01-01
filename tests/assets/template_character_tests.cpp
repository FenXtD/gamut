// SPDX-License-Identifier: Apache-2.0
// The Mannequin M starter character (docs/CHARACTERS.md, ADR-0179, ADR-0689): the GLB imports through
// the asset database without warnings, shares one 60-joint skeleton layout (the 21 core joints
// first) and the clip library, carry the facial blend shapes, PBR texture sets and sockets, meet
// the triangle budget, match the template scene's hierarchy, and the shared controller drives them.
#include "doctest.h"
#include "gamut/animation/animation.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/instantiate.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/project/project.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <filesystem>
#include <optional>
#include <ostream>
#include <set>

using namespace gamut;

namespace {

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::remove_all(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string model_rel(const project::StarterCharacter& c) {
    return std::string(c.model_path.substr(std::string_view("assets/").size()));
}

// Position of `e` in the space of `root` (the character's model space).
math::Vec3 model_space(scene::Scene& s, scene::Entity root, scene::Entity e) {
    s.update_transforms();
    return math::inverse(s.world_matrix(root)).transform_point(s.world_matrix(e).transform_point({0, 0, 0}));
}

} // namespace

TEST_CASE("starter characters: the mannequins import cleanly with one shared skeleton and clip library") {
    TempDir dir("gamut_tpl_chars");
    project::register_components();
    auto p = project::Project::create(dir.path, "Mannequins", "3d");
    if (!p.ok()) MESSAGE(p.error().message);
    REQUIRE(p.ok());
    auto db = assets::AssetDatabase::open(dir.path);
    REQUIRE(db.ok());
    REQUIRE(project::starter_characters().size() == 1);

    std::vector<assets::CookedModel> models;
    for (const auto& c : project::starter_characters()) {
        INFO(c.id);
        const assets::AssetRecord* rec = (*db)->find_path(model_rel(c));
        REQUIRE(rec);
        CHECK(rec->uuid.to_string() == c.uuid); // stable identity from the .meta
        auto meta = fs::read_text(dir.path / (std::string(c.model_path) + ".meta"), 1u << 16);
        REQUIRE(meta.ok());
        // The written GLB is the embedded one.
        auto bytes = fs::read_binary(dir.path / std::string(c.model_path), 1u << 26);
        REQUIRE(bytes.ok());
        const auto glb = project::starter_character_glb(c);
        CHECK(bytes->size() == glb.size());
        CHECK(std::equal(glb.begin(), glb.end(), bytes->begin()));

        std::vector<std::string> messages;
        REQUIRE((*db)->import(rec->uuid, &messages).ok());
        for (const auto& m : messages) MESSAGE(m);
        CHECK(messages.empty()); // zero importer warnings
        auto model = (*db)->load_model(rec->uuid);
        REQUIRE(model.ok());
        REQUIRE(model->skins.size() == 1);
        CHECK(model->skins[0].joints.size() == project::kCharacterJointCount);
        REQUIRE_FALSE(c.head_variants);
        // The basic mannequins: one skinned primitive, one textured material, a low budget.
        REQUIRE(model->meshes.size() == 1);
        REQUIRE(model->materials.size() == 1);
        const auto& mat = model->materials[0];
        CHECK(mat.name.size() > 6);
        CHECK(mat.name.ends_with("_Shell"));
        CHECK(mat.base_color_texture >= 0);
        CHECK(mat.normal_texture >= 0);
        CHECK(mat.metallic_roughness_texture >= 0);
        CHECK(model->meshes[0].data.skinned());
        const std::size_t tris = model->triangle_count();
        MESSAGE(c.id << ": " << tris << " triangles");
        CHECK(tris >= 15000);
        CHECK(tris <= 40000);
        // Feet on the ground plane, arms in an A-pose, the character's own height to the top of the
        // helmet (the taller head variant).
        math::Aabb bounds;
        for (const auto& m : model->meshes)
            for (const auto& v : m.data.vertices) bounds.expand(v.position);
        CHECK(bounds.min.y == doctest::Approx(0.0f).epsilon(0.005));
        MESSAGE(c.id << ": " << bounds.max.y << " m tall");
        CHECK(bounds.max.y == doctest::Approx(c.height).epsilon(0.01));
        CHECK(bounds.max.x == doctest::Approx(-bounds.min.x).epsilon(0.01)); // symmetric
        // Clips (seconds): the original seven keep their durations; the library adds strafes,
        // crouch, turns, combat, emotes, gestures and facial clips (docs/ANIMATION.md).
        const std::pair<const char*, float> clips[] = {{"Idle", 4.0f}, {"Walk", 0.8f}, {"Run", 0.55f}, {"Jump", 0.6f},
                                                       {"Fall", 0.8f}, {"Land", 0.4f}, {"Interact", 0.9f}};
        CHECK(model->animations.size() >= 40);
        for (const auto& [name, seconds] : clips) {
            const auto it = std::find_if(model->animations.begin(), model->animations.end(),
                                         [&](const animation::Clip& k) { return k.name == name; });
            INFO(name);
            REQUIRE(it != model->animations.end());
            CHECK(it->duration == doctest::Approx(seconds).epsilon(0.01));
        }
        const std::pair<const char*, const char*> sockets[] = {{"Socket.Head", "Head"},     {"Socket.Hand.L", "Hand.L"},
                                                               {"Socket.Hand.R", "Hand.R"}, {"Socket.Back", "Chest"},
                                                               {"Socket.Root", "Rig"},      {"Socket.Face", "Head"},
                                                               {"Socket.Hip.L", "Hips"},    {"Socket.Hip.R", "Hips"}};
        for (const auto& [socket, parent] : sockets) {
            const auto it = std::find_if(model->nodes.begin(), model->nodes.end(),
                                         [&](const assets::ModelNode& n) { return n.name == socket; });
            INFO(socket);
            REQUIRE(it != model->nodes.end());
            REQUIRE(it->parent >= 0);
            CHECK(model->nodes[static_cast<std::size_t>(it->parent)].name == parent);
        }
        models.push_back(std::move(model).value());
    }

    // One starter character since ADR-0689 (Mannequin F retired); its skeleton profile is
    // GamutHumanoid.MannequinM and clips store rotations plus the Hips translation.
    REQUIRE(models.size() == 1);
    const auto& a = models[0];
    // The original 21-joint layout comes first, in its original order.
    const char* original[] = {"Hips",       "Spine",      "Chest",      "Neck",       "Head",       "Shoulder.L", "UpperArm.L",
                              "LowerArm.L", "Hand.L",     "Shoulder.R", "UpperArm.R", "LowerArm.R", "Hand.R",     "UpperLeg.L",
                              "LowerLeg.L", "Foot.L",     "Toe.L",     "UpperLeg.R", "LowerLeg.R", "Foot.R",     "Toe.R"};
    static_assert(std::size(original) == project::kCharacterCoreJointCount);
    for (std::size_t j = 0; j < std::size(original); ++j) CHECK(a.nodes[a.skins[0].joints[j]].name == original[j]);
    std::set<std::string> extra;
    for (const auto j : a.skins[0].joints) extra.insert(a.nodes[j].name);
    for (const char* n : {"Thumb1.L", "Index3.L", "Pinky3.R", "UpperArmTwist.L", "LowerArmTwist.R", "UpperLegTwist.L", "Jaw",
                          "Eye.L", "Eye.R"})
        CHECK(extra.count(n) == 1);
    // Mannequin M is the one starter character (ADR-0689); Mannequin F is gone.
    CHECK(project::starter_characters().size() == 1);
    CHECK(project::find_starter_character("mannequin_f") == nullptr);
    const std::set<std::string> core = {"Hips", "Spine", "Head", "UpperArm.L", "LowerArm.L", "UpperArm.R", "LowerArm.R",
                                        "UpperLeg.L", "LowerLeg.L", "UpperLeg.R", "LowerLeg.R"};
    std::set<std::string> joints;
    for (const auto j : a.skins[0].joints) joints.insert(a.nodes[j].name);
    for (const auto& n : core) CHECK(joints.count(n) == 1); // the template character's joint names survive
}

TEST_CASE("starter characters: template scene mirrors the model and the shared controller drives it") {
    TempDir dir("gamut_tpl_chars_scene");
    project::register_components();
    auto p = project::Project::create(dir.path, "Mannequins", "3d");
    REQUIRE(p.ok());
    auto db = assets::AssetDatabase::open(dir.path);
    REQUIRE(db.ok());
    const auto* v01 = project::find_starter_character("mannequin_m");
    REQUIRE(v01);
    const assets::AssetRecord* rec = (*db)->find_path(model_rel(*v01));
    REQUIRE(rec);
    REQUIRE((*db)->import(rec->uuid).ok());
    auto model = (*db)->load_model(rec->uuid);
    REQUIRE(model.ok());

    // Player > Robot is exactly what instantiate_model creates for the imported model.
    scene::Scene s;
    auto scene_path = p->startup_scene_path();
    REQUIRE(scene_path.ok());
    REQUIRE(s.load_file(*scene_path).ok());
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    CHECK(s.parent(robot) == s.find_by_name("Player"));
    scene::Scene ref;
    const scene::Entity ref_root = assets::instantiate_model(ref, rec->uuid, *model, "Robot");
    std::function<void(scene::Entity, scene::Entity)> same = [&](scene::Entity x, scene::Entity y) {
        const auto cx = s.children(x);
        const auto cy = ref.children(y);
        REQUIRE(cx.size() == cy.size());
        for (std::size_t i = 0; i < cx.size(); ++i) {
            CHECK(s.world().get<scene::Name>(cx[i])->value == ref.world().get<scene::Name>(cy[i])->value);
            CHECK(math::length(s.world().get<scene::Transform>(cx[i])->position -
                               ref.world().get<scene::Transform>(cy[i])->position) < 1e-6f);
            const auto* mx = s.world().get<scene::MeshRendererComponent>(cx[i]);
            const auto* my = ref.world().get<scene::MeshRendererComponent>(cy[i]);
            CHECK((mx == nullptr) == (my == nullptr));
            if (mx && my) CHECK(mx->mesh_index == my->mesh_index);
            same(cx[i], cy[i]);
        }
    };
    same(robot, ref_root);
    const auto* animator = s.world().get<animation::AnimatorComponent>(robot);
    REQUIRE(animator);
    CHECK(animator->model == rec->uuid);
    CHECK(animator->controller == project::kCharacterControllerAsset);
    // The companion is the same character (Mannequin M) at companion size.
    const scene::Entity buddy = s.find_by_name("Buddy");
    REQUIRE_FALSE(buddy.is_null());
    scene::Entity buddy_model;
    for (const auto c : s.children(buddy))
        if (s.world().get<scene::Name>(c)->value == "Robot") buddy_model = c;
    REQUIRE_FALSE(buddy_model.is_null());
    CHECK(s.world().get<animation::AnimatorComponent>(buddy_model)->model.to_string() ==
          project::find_starter_character("mannequin_m")->uuid);

    // The project's loader runs the shared controller: Locomotion by speed, Jump -> Fall while
    // airborne -> Land on touch-down -> Locomotion, and Interact from its trigger.
    animation::AnimationSettings cs;
    cs.provider = assets::animation_provider(**db);
    cs.controllers = animation::directory_loader(dir.path / "assets");
    animation::AnimationSystem ctl(cs);
    ctl.update(s, 0.0f);
    auto st = ctl.controller_status(s, robot);
    REQUIRE(st.valid);
    CHECK(st.error.empty());
    CHECK(st.state == "Locomotion");
    REQUIRE(st.weights.size() == 3);
    for (const auto& w : st.weights) CHECK_FALSE(w.missing);
    CHECK(ctl.status(s, robot).bound_nodes >= project::kCharacterJointCount);

    // Idle keeps the feet planted: the ankles stay at their rest height in model space.
    const scene::Entity foot = s.find_by_name("Foot.L");
    const scene::Entity knee = s.find_by_name("LowerLeg.L");
    const scene::Entity hips = s.find_by_name("Hips");
    const float rest_ankle = model_space(s, robot, foot).y;
    CHECK(rest_ankle > 0.05f);
    CHECK(rest_ankle < 0.11f);
    // ...and lets the arms hang from the rest A-pose: shoulder to wrist within about 25 degrees of
    // vertical (the bind pose holds them about 45 degrees out, which an idle must not keep).
    const scene::Entity shoulder = s.find_by_name("UpperArm.L");
    const scene::Entity wrist = s.find_by_name("Hand.L");
    for (int i = 0; i < 4; ++i) {
        ctl.update(s, 0.5f);
        CHECK(model_space(s, robot, foot).y == doctest::Approx(rest_ankle).epsilon(0.1));
        const math::Vec3 arm = model_space(s, robot, shoulder) - model_space(s, robot, wrist);
        INFO("idle arm drop " << arm.y / math::length(arm));
        CHECK(arm.y > 0.9f * math::length(arm));
    }
    // Walk strides: the legs swing in opposition, about 0.2 m each side of the hips (the clip
    // starts with the left leg back; the model faces +Z).
    REQUIRE(ctl.set_parameter(s, robot, "speed", 2.5f));
    ctl.update(s, 0.0f);
    const float hz = model_space(s, robot, hips).z;
    CHECK(model_space(s, robot, knee).z < hz - 0.1f);
    CHECK(model_space(s, robot, s.find_by_name("LowerLeg.R")).z > hz + 0.1f);

    REQUIRE(ctl.set_trigger(s, robot, "jump"));
    ctl.update(s, 1.0f / 60);
    CHECK(ctl.controller_status(s, robot).state == "Jump");
    REQUIRE(ctl.set_parameter(s, robot, "grounded", 0.0f));
    for (int i = 0; i < 50; ++i) ctl.update(s, 1.0f / 60);
    CHECK(ctl.controller_status(s, robot).state == "Fall");
    REQUIRE(ctl.set_parameter(s, robot, "grounded", 1.0f));
    ctl.update(s, 1.0f / 60);
    CHECK(ctl.controller_status(s, robot).state == "Land");
    for (int i = 0; i < 40; ++i) ctl.update(s, 1.0f / 60);
    CHECK(ctl.controller_status(s, robot).state == "Locomotion");
    REQUIRE(ctl.set_trigger(s, robot, "interact"));
    ctl.update(s, 1.0f / 60);
    CHECK(ctl.controller_status(s, robot).state == "Interact");
    for (int i = 0; i < 70; ++i) ctl.update(s, 1.0f / 60);
    CHECK(ctl.controller_status(s, robot).state == "Locomotion");
}

TEST_CASE("character validation: starters pass, broken skeletons, sockets and clips are reported") {
    assets::ModelImportSettings settings;
    settings.max_texture_size = 64;
    std::optional<assets::CookedModel> mannequin_m;
    for (const auto& c : project::starter_characters()) {
        auto model = assets::import_gltf_memory(project::starter_character_glb(c), c.model_path, settings);
        REQUIRE(model.ok());
        const auto r = project::validate_character(*model);
        for (const auto& i : r.issues) MESSAGE(c.id << ": [" << i.code << "] " << i.message);
        CHECK(r.ok());
        CHECK(r.issues.empty()); // the starters are the reference: no warnings either
        CHECK(r.joints == project::kCharacterJointCount);
        CHECK(r.sockets == project::character_socket_names().size());
        CHECK(r.lods >= 1);
        CHECK(r.height == doctest::Approx(c.height).epsilon(0.01));
        if (c.id == "mannequin_m") mannequin_m = std::move(model).value();
    }
    REQUIRE(mannequin_m);
    auto has = [](const project::CharacterReport& r, std::string_view code, std::string_view text) {
        return std::any_of(r.issues.begin(), r.issues.end(), [&](const project::CharacterIssue& i) {
            return i.severity == project::CharacterIssue::Severity::Error && i.code == code &&
                   i.message.find(text) != std::string::npos;
        });
    };
    auto node = [](assets::CookedModel& m, std::string_view name) -> assets::ModelNode& {
        return *std::find_if(m.nodes.begin(), m.nodes.end(), [&](const auto& n) { return n.name == name; });
    };
    {
        auto m = *mannequin_m; // a renamed core joint breaks scripts that look it up
        node(m, "LowerArm.L").name = "Forearm.L";
        const auto r = project::validate_character(m);
        CHECK_FALSE(r.ok());
        CHECK(has(r, "joints", "'LowerArm.L' is missing"));
    }
    {
        auto m = *mannequin_m; // a missing socket and a missing controller clip
        node(m, "Socket.Hand.R").name = "Grip";
        std::erase_if(m.animations, [](const animation::Clip& k) { return k.name == "Land"; });
        const auto r = project::validate_character(m);
        CHECK(has(r, "sockets", "Socket.Hand.R"));
        CHECK(has(r, "clips", "'Land'"));
        project::CharacterValidationOptions lax;
        lax.require_sockets = lax.require_controller_clips = false;
        CHECK(project::validate_character(m, lax).ok()); // reported as warnings instead
    }
    {
        auto m = *mannequin_m; // centimetre units: 100x too tall
        for (auto& mesh : m.meshes)
            for (auto& v : mesh.data.vertices) v.position = v.position * 100.0f;
        CHECK(has(project::validate_character(m), "scale", "outside"));
    }
    {
        auto m = *mannequin_m; // swapped joint order breaks skin-index based retarget maps
        std::swap(m.skins[0].joints[1], m.skins[0].joints[2]);
        std::swap(m.skins[0].inverse_bind[1], m.skins[0].inverse_bind[2]);
        CHECK(has(project::validate_character(m), "joints", "must be joint"));
    }
}

TEST_CASE("starter characters: template options pick Mannequin M, refuse Mannequin F, or no character") {
    project::register_components();
    {
        TempDir dir("gamut_tpl_mf");
        project::TemplateOptions o;
        o.character = "mannequin_f"; // retired by ADR-0689
        CHECK_FALSE(project::Project::create(dir.path, "MannequinFGame", "3d", o).ok());
    }
    {
        TempDir dir("gamut_tpl_mm");
        project::TemplateOptions o;
        o.character = "mannequin_m";
        auto p = project::Project::create(dir.path, "MannequinMGame", "3d", o);
        REQUIRE(p.ok());
        scene::Scene s;
        REQUIRE(s.load_file(*p->startup_scene_path()).ok());
        const scene::Entity robot = s.find_by_name("Robot");
        REQUIRE_FALSE(robot.is_null());
        CHECK(s.world().get<animation::AnimatorComponent>(robot)->model.to_string() ==
              project::find_starter_character("mannequin_m")->uuid);
        CHECK_FALSE(s.find_by_name("MannequinM_Body").is_null());
        CHECK_FALSE(project::character_helmet(s, robot).has_value()); // the mannequins have no head variants
        CHECK(fs::exists(dir.path / "assets/models/characters/gamut_mannequin_m.glb")); // swap target ships too
    }
    {
        TempDir dir("gamut_tpl_nochar");
        project::TemplateOptions o;
        o.character = std::string(project::kNoCharacter);
        auto p = project::Project::create(dir.path, "Plain", "3d", o);
        REQUIRE(p.ok());
        scene::Scene s;
        REQUIRE(s.load_file(*p->startup_scene_path()).ok());
        CHECK(s.find_by_name("Robot").is_null());
        const scene::Entity body = s.find_by_name("Body");
        REQUIRE_FALSE(body.is_null());
        CHECK(s.parent(body) == s.find_by_name("Player"));
        CHECK(s.world().has<scene::MeshRendererComponent>(body));
        CHECK_FALSE(fs::exists(dir.path / "assets/models/characters"));
        CHECK_FALSE(fs::exists(dir.path / project::kCharacterControllerPath));
    }
    {
        TempDir dir("gamut_tpl_badchar");
        project::TemplateOptions o;
        o.character = "v03";
        auto p = project::Project::create(dir.path, "Bad", "3d", o);
        REQUIRE_FALSE(p.ok());
        CHECK(p.error().message.find("v03") != std::string::npos);
    }
    {
        // The multiplayer arena's player template uses the same character; 2D does not get one.
        TempDir mp("gamut_tpl_mp");
        auto p = project::Project::create(mp.path, "Arena", "multiplayer");
        REQUIRE(p.ok());
        scene::Scene s;
        REQUIRE(s.load_file(*p->startup_scene_path()).ok());
        CHECK_FALSE(s.find_by_name("MannequinM_Body").is_null());
        TempDir d2("gamut_tpl_2d");
        REQUIRE(project::Project::create(d2.path, "Flat", "2d").ok());
        CHECK_FALSE(fs::exists(d2.path / "assets/models/characters"));
    }
}

TEST_CASE("assets: import_gltf_memory reads self-contained models and rejects external references") {
    const auto* c = project::find_starter_character("mannequin_m");
    REQUIRE(c);
    assets::ImportResult res;
    auto m = assets::import_gltf_memory(project::starter_character_glb(*c), "mannequin_m.glb", {}, &res);
    REQUIRE(m.ok());
    CHECK(res.warnings.empty());
    CHECK(m->skins.size() == 1);
    const std::string external = R"({"asset":{"version":"2.0"},"buffers":[{"uri":"data.bin","byteLength":4}]})";
    auto bad = assets::import_gltf_memory({reinterpret_cast<const std::uint8_t*>(external.data()), external.size()},
                                          "ext.gltf", {});
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("external reference") != std::string::npos);
}
