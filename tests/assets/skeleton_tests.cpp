// SPDX-License-Identifier: Apache-2.0
// Skeleton inspection, extension and versioned migration (assets/skeleton.hpp, ADR-0205), tested on
// the real Mannequin M model: extending them must not change a single deformed vertex of any
// existing pose, keep joint indices, sockets and clips, and pass character validation.
#include "doctest.h"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/reference_rigs.hpp"
#include "gamut/assets/skeleton.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/render/skinning.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <ostream>

using namespace gamut;
using namespace gamut::assets;
using math::Mat4;
using math::Quat;
using math::Vec3;

namespace {

const CookedModel& starter(std::string_view id) {
    static std::map<std::string, CookedModel, std::less<>> cache;
    if (auto it = cache.find(id); it != cache.end()) return it->second;
    const project::StarterCharacter* c = project::find_starter_character(id);
    REQUIRE(c);
    ModelImportSettings s;
    s.import_textures = false; // skeleton and skin only
    s.lods = 0;
    auto m = import_gltf_memory(project::starter_character_glb(*c), c->model_path, s);
    REQUIRE(m.ok());
    return cache.emplace(std::string(id), std::move(m.value())).first->second;
}

const animation::Clip* clip(const CookedModel& m, std::string_view name) {
    for (const auto& c : m.animations)
        if (c.name == name) return &c;
    return nullptr;
}

// Largest vertex difference between two models' skinned body meshes at a clip time.
float max_deformation_delta(const CookedModel& a, const CookedModel& b, std::string_view clip_name, float t,
                            render::SkinningMethod method = render::SkinningMethod::Linear) {
    const auto pa = pose_palette(a, pose_world(a, clip(a, clip_name), t));
    const auto pb = pose_palette(b, pose_world(b, clip(b, clip_name), t));
    float worst = 0;
    std::vector<render::Vertex3D> va, vb;
    for (std::size_t mi = 0; mi < a.meshes.size(); ++mi) {
        if (!a.meshes[mi].data.skinned()) continue;
        render::skin_vertices(a.meshes[mi].data, pa, method, va);
        render::skin_vertices(b.meshes[mi].data, pb, method, vb);
        for (std::size_t i = 0; i < va.size(); ++i) worst = std::max(worst, math::length(va[i].position - vb[i].position));
    }
    return worst;
}

std::vector<BoneEdit> extension_edits() { return complex_humanoid_extension(); }

} // namespace

TEST_CASE("skeleton: Mannequin M's skeleton is described with roles, joints, sockets and one layout hash") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    const SkeletonInfo info = describe_skeleton(mannequin_m);
    CHECK(info.joints == project::kCharacterJointCount);
    CHECK(info.sockets == 8);
    CHECK(info.count(kBoneFinger) == 30);
    CHECK(info.count(kBoneTwist) == 6);
    CHECK(info.count(kBoneEye) == 2);
    CHECK(info.count(kBoneJaw) == 1);
    CHECK(info.count(kBoneToe) == 2);
    CHECK(info.max_depth >= 7);
    const SkeletonBone* hand = info.find("Hand.R");
    REQUIRE(hand);
    CHECK(hand->joint == 12);
    CHECK((hand->roles & kBoneHand) != 0);
    CHECK(hand->weighted_vertices > 0);
    CHECK(hand->animated);
    CHECK(info.find("Socket.Hand.R")->joint == -1);
    CHECK(info.layout_hash != 0);
    CHECK(info.layout_hash == skeleton_layout_hash(mannequin_m));
    MESSAGE("Mannequin M skeleton: " << info.bones.size() << " bones, " << info.joints << " joints, " << info.sockets << " sockets, "
                               << info.helpers << " helpers, depth " << info.max_depth << ", unweighted joints "
                               << info.unweighted_joints);
    CHECK(bone_roles_string(kBoneArm | kBoneTwist) == "arm|twist");
    CHECK(parse_bone_roles("arm|twist|nonsense") == (kBoneArm | kBoneTwist));
    CHECK((infer_bone_roles("IK.Foot.L") & kBoneIkTarget) != 0);
    CHECK((infer_bone_roles("Mech.Piston.A") & kBoneMechanical) != 0);
    CHECK((infer_bone_roles("Dyn.Tail3") & kBoneSecondary) != 0);
    CHECK((infer_bone_roles("Dyn.Tail3") & kBoneTail) != 0);
}

TEST_CASE("skeleton: extending Mannequin M keeps every existing joint, socket, clip and deformed vertex") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    CookedModel ext = mannequin_m;
    const auto edits = extension_edits();
    SkeletonEditOptions opt;
    for (const char* n : project::character_core_joint_names()) opt.protected_bones.emplace_back(n);
    auto rep = apply_skeleton_edits(ext, edits, opt);
    REQUIRE_MESSAGE(rep.ok(), (rep.ok() ? "" : rep.error().message));
    CHECK(rep->added.size() == edits.size());
    CHECK(rep->vertices_reweighted > 100); // the forearm roll joints took part of the forearms
    CHECK(rep->layout_before == skeleton_layout_hash(mannequin_m));
    CHECK(rep->layout_after != rep->layout_before);
    // Existing nodes and joints keep their indices.
    for (std::size_t i = 0; i < mannequin_m.nodes.size(); ++i) CHECK(ext.nodes[i].name == mannequin_m.nodes[i].name);
    for (std::size_t j = 0; j < mannequin_m.skins[0].joints.size(); ++j) CHECK(ext.skins[0].joints[j] == mannequin_m.skins[0].joints[j]);
    CHECK(ext.skins[0].joints.size() == mannequin_m.skins[0].joints.size() + 14); // 5 IK/pole/socket helpers do not deform
    // Compatibility: only additions.
    const SkeletonCompatibility compat = check_skeleton_compatibility(mannequin_m, ext);
    for (const auto& i : compat.issues)
        if (i.severity != SkeletonCompatibilityIssue::Severity::Info) MESSAGE(i.bone << ": " << i.message);
    CHECK(compat.ok());
    CHECK(compat.missing_bones == 0);
    CHECK(compat.added_bones == edits.size());
    // Every pose of every clip deforms exactly as before (the new joints follow their parents
    // until a clip or constraint moves them; moved weights sit on joints with the same matrix).
    float worst = 0;
    for (const auto& c : mannequin_m.animations)
        for (const float t : {0.0f, c.duration * 0.37f, c.duration})
            worst = std::max(worst, max_deformation_delta(mannequin_m, ext, c.name, t));
    MESSAGE("largest vertex change across " << mannequin_m.animations.size() << " clips: " << worst << " m");
    CHECK(worst < 1e-4f);
    // The extended model still validates as a starter character (any joint count).
    project::CharacterValidationOptions vo;
    vo.expect_joint_count = 0;
    const project::CharacterReport cr = project::validate_character(ext, vo);
    for (const auto& i : cr.issues)
        if (i.severity == project::CharacterIssue::Severity::Error) MESSAGE(i.code << ": " << i.message);
    CHECK(cr.ok());
    // The new bones are posable: rolling the forearm roll joint now twists the wrist region.
    const SkeletonInfo info = describe_skeleton(ext);
    const SkeletonBone* roll = info.find("ForeArmRoll.R");
    REQUIRE(roll);
    CHECK(roll->joint >= static_cast<std::int32_t>(project::kCharacterJointCount));
    CHECK(roll->weighted_vertices > 0);
    CHECK((info.find("IK.Hand.L")->roles & kBoneIkTarget) != 0);
    CHECK(info.find("IK.Hand.L")->joint == -1);
    const std::pair<std::uint32_t, Quat> twist[1] = {{static_cast<std::uint32_t>(roll->node), Quat::axis_angle({0, 1, 0}, 1.2f)}};
    const auto rest = pose_palette(ext, pose_world(ext, nullptr, 0));
    const auto rolled = pose_palette(ext, pose_world(ext, nullptr, 0, twist));
    std::vector<render::Vertex3D> v0, v1;
    float moved = 0;
    for (const auto& mesh : ext.meshes) {
        if (!mesh.data.skinned()) continue;
        render::skin_vertices(mesh.data, rest, render::SkinningMethod::DualQuaternion, v0);
        render::skin_vertices(mesh.data, rolled, render::SkinningMethod::DualQuaternion, v1);
        for (std::size_t i = 0; i < v0.size(); ++i) moved = std::max(moved, math::length(v1[i].position - v0[i].position));
    }
    CHECK(moved > 0.005f);
}

TEST_CASE("skeleton: versioned migrations round-trip as JSON, apply to Mannequin M and refuse other skeletons") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    SkeletonMigration mig;
    mig.profile = "GamutHumanoid";
    mig.from_version = 1;
    mig.to_version = 2;
    mig.requires_layout = skeleton_layout_hash(mannequin_m);
    mig.description = "Facial, toe, roll, IK and secondary bones";
    mig.edits = extension_edits();
    const std::string text = write_skeleton_migration(mig);
    auto parsed = parse_skeleton_migration(text);
    REQUIRE(parsed.ok());
    CHECK(parsed->edits.size() == mig.edits.size());
    CHECK(parsed->requires_layout == mig.requires_layout);
    CHECK(parsed->edits.back().deform == false);
    CHECK(parsed->edits[6].weights_from == "LowerArm.L");
    CHECK(write_skeleton_migration(*parsed) == text);

    for (const CookedModel* src : {&mannequin_m}) {
        CookedModel m = *src;
        auto r = apply_skeleton_migration(m, *parsed);
        REQUIRE(r.ok());
        CHECK(check_skeleton_compatibility(*src, m).ok());
        // Applying the same migration twice is refused: the layout no longer matches.
        auto again = apply_skeleton_migration(m, *parsed);
        CHECK_FALSE(again.ok());
        CHECK(again.error().code == ErrorCode::VersionMismatch);
    }
    // Malformed documents are rejected.
    CHECK_FALSE(parse_skeleton_migration("{\"edits\": [{\"op\": \"explode\", \"bone\": \"x\"}]}").ok());
    CHECK_FALSE(parse_skeleton_migration("{\"from_version\": 3, \"to_version\": 2, \"edits\": []}").ok());
    CHECK_FALSE(parse_skeleton_migration("{\"edits\": [{\"op\": \"add\", \"bone\": \"x\", \"translation\": [1, 2]}]}").ok());
    CHECK_FALSE(parse_skeleton_migration("[]").ok());
}

TEST_CASE("skeleton: unsafe edits are refused and the model is left untouched") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    SkeletonEditOptions opt;
    for (const char* n : project::character_core_joint_names()) opt.protected_bones.emplace_back(n);
    const auto refuse = [&](BoneEdit e) {
        CookedModel m = mannequin_m;
        const BoneEdit one[1] = {e};
        auto r = apply_skeleton_edits(m, one, opt);
        CHECK_FALSE(r.ok());
        CHECK(m.nodes.size() == mannequin_m.nodes.size());
        CHECK(skeleton_layout_hash(m) == skeleton_layout_hash(mannequin_m));
    };
    refuse({.op = BoneEdit::Op::Add, .bone = "Hand.R", .parent = "LowerArm.R"});   // duplicate
    refuse({.op = BoneEdit::Op::Add, .bone = "Extra", .parent = "NoSuchBone"});    // missing parent
    refuse({.op = BoneEdit::Op::Rename, .bone = "Hand.R", .name = "RightHand"});   // protected core joint
    refuse({.op = BoneEdit::Op::Remove, .bone = "Spine"});                         // protected
    refuse({.op = BoneEdit::Op::Reparent, .bone = "Chest", .parent = "Hand.L"});   // cycle
    refuse({.op = BoneEdit::Op::Rename, .bone = "Jaw", .name = "Head"});           // name taken
    // A forced rename of a core joint is allowed but reported as a broken reference unless the
    // compatibility check is told about the rename.
    CookedModel m = mannequin_m;
    const BoneEdit rn[1] = {{.op = BoneEdit::Op::Rename, .bone = "Hand.R", .name = "RightHand", .force = true}};
    auto r = apply_skeleton_edits(m, rn, opt);
    REQUIRE(r.ok());
    CHECK_FALSE(check_skeleton_compatibility(mannequin_m, m).ok());
    CompatibilityOptions co;
    co.renames = r->renamed;
    CHECK(check_skeleton_compatibility(mannequin_m, m, co).ok());
    CHECK_FALSE(project::validate_character(m).ok()); // the templates need Hand.R
}

TEST_CASE("skeleton: reparenting keeps rest and animated world transforms by re-baking clips") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    CookedModel m = mannequin_m;
    // Move the back socket from Chest to Spine, and the left eye from Head to Jaw.
    const BoneEdit edits[2] = {{.op = BoneEdit::Op::Reparent, .bone = "Socket.Back", .parent = "Spine"},
                               {.op = BoneEdit::Op::Reparent, .bone = "Eye.L", .parent = "Jaw"}};
    auto r = apply_skeleton_edits(m, edits);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->channels_rebaked > 0);
    const auto find = [](const CookedModel& c, std::string_view n) {
        for (std::size_t i = 0; i < c.nodes.size(); ++i)
            if (c.nodes[i].name == n) return i;
        return std::size_t{0};
    };
    float worst = 0;
    for (const char* clip_name : {"Walk", "Run", "Interact", "Face_Talk", "Idle"})
        for (const float f : {0.0f, 0.21f, 0.5f, 0.77f, 1.0f}) {
            const animation::Clip* ca = clip(mannequin_m, clip_name);
            REQUIRE(ca);
            const auto wa = pose_world(mannequin_m, ca, ca->duration * f);
            const auto wb = pose_world(m, clip(m, clip_name), ca->duration * f);
            for (const char* bone : {"Socket.Back", "Eye.L"}) {
                const Vec3 pa = wa[find(mannequin_m, bone)].c[3].xyz(), pb = wb[find(m, bone)].c[3].xyz();
                worst = std::max(worst, math::length(pa - pb));
            }
        }
    MESSAGE("largest world drift of re-parented bones over five clips: " << worst << " m");
    CHECK(worst < 2e-3f);
    const SkeletonCompatibility compat = check_skeleton_compatibility(mannequin_m, m);
    CHECK(compat.ok()); // parents changed (warnings) but nothing moved or vanished
    CHECK(std::any_of(compat.issues.begin(), compat.issues.end(), [](const auto& i) { return i.bone == "Eye.L"; }));
    CHECK(max_deformation_delta(mannequin_m, m, "Walk", 0.3f) < 1e-3f);
}

TEST_CASE("skeleton: removing a bone hands its weights on and keeps joint indices stable") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    CookedModel m = mannequin_m;
    const BoneEdit rm[1] = {{.op = BoneEdit::Op::Remove, .bone = "UpperLegTwist.L"}};
    auto r = apply_skeleton_edits(m, rm);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->vertices_reweighted > 0);
    CHECK(m.nodes.size() == mannequin_m.nodes.size() - 1);
    CHECK(m.skins[0].joints.size() == mannequin_m.skins[0].joints.size()); // slot kept
    const SkeletonInfo info = describe_skeleton(m);
    CHECK(info.find("UpperLegTwist.L") == nullptr);
    CHECK(info.find("UpperLeg.L")->weighted_vertices > describe_skeleton(mannequin_m).find("UpperLeg.L")->weighted_vertices);
    const SkeletonCompatibility compat = check_skeleton_compatibility(mannequin_m, m);
    CHECK_FALSE(compat.ok()); // a missing bone is an error for dependants
    CHECK(compat.missing_bones == 1);
    // At rest the deformation is unchanged; the clips did not animate the removed joint.
    CHECK(max_deformation_delta(mannequin_m, m, "Idle", 0.0f) < 1e-4f);
    // Compacting renumbers the joints after it, which the compatibility check reports.
    CookedModel c = mannequin_m;
    SkeletonEditOptions compact;
    compact.compact_joints = true;
    auto rc = apply_skeleton_edits(c, rm, compact);
    REQUIRE(rc.ok());
    CHECK(c.skins[0].joints.size() == mannequin_m.skins[0].joints.size() - 1);
    CHECK(std::count(rc->joint_remap.begin(), rc->joint_remap.end(), -1) == 1);
    CHECK(check_skeleton_compatibility(mannequin_m, c).issues.size() > compat.issues.size());
    CHECK(max_deformation_delta(mannequin_m, c, "Idle", 0.0f) < 1e-4f);
}

TEST_CASE("skeleton: Mannequin M deforms under extreme poses without collapsing with dual quaternions") {
    // The forearm and thigh rolled 150 degrees and the elbow and knee bent 140 degrees: LBS loses
    // volume around the joints, DQS keeps it. Measured on the real body mesh with the CPU skinner,
    // which the GPU test (gpu_skinning_tests) shows matches the runtime renderer.
    const CookedModel& mannequin_m = starter("mannequin_m");
    const SkeletonInfo info = describe_skeleton(mannequin_m);
    const auto node = [&](const char* n) { return static_cast<std::uint32_t>(info.find(n)->node); };
    const std::pair<std::uint32_t, Quat> pose[4] = {
        {node("LowerArm.R"), Quat::axis_angle({0, 1, 0}, 2.6f) * Quat::axis_angle({1, 0, 0}, 2.4f)},
        {node("Hand.R"), Quat::axis_angle({0, 1, 0}, 1.4f)},
        {node("LowerLeg.L"), Quat::axis_angle({1, 0, 0}, 2.4f)},
        {node("UpperArm.L"), Quat::axis_angle({0, 1, 0}, 2.6f)},
    };
    const auto rest = pose_palette(mannequin_m, pose_world(mannequin_m, nullptr, 0));
    const auto posed = pose_palette(mannequin_m, pose_world(mannequin_m, nullptr, 0, pose));
    std::size_t body = 0;
    for (std::size_t i = 0; i < mannequin_m.meshes.size(); ++i)
        if (mannequin_m.meshes[i].data.skinned() && mannequin_m.meshes[i].data.indices.size() > mannequin_m.meshes[body].data.indices.size()) body = i;
    const render::MeshData& d = mannequin_m.meshes[body].data;
    std::vector<render::Vertex3D> v_rest, v_lbs, v_dqs;
    render::skin_vertices(d, rest, render::SkinningMethod::Linear, v_rest);
    const auto t0 = std::chrono::steady_clock::now();
    render::skin_vertices(d, posed, render::SkinningMethod::Linear, v_lbs);
    const auto t1 = std::chrono::steady_clock::now();
    render::skin_vertices(d, posed, render::SkinningMethod::DualQuaternion, v_dqs);
    const auto t2 = std::chrono::steady_clock::now();
    const render::DeformationMetrics lbs = render::measure_deformation(v_rest, v_lbs, d.indices);
    const render::DeformationMetrics dqs = render::measure_deformation(v_rest, v_dqs, d.indices);
    MESSAGE("Mannequin M body (" << d.vertices.size() << " verts): volume LBS " << lbs.volume_ratio << " DQS " << dqs.volume_ratio
                           << ", collapsed tris LBS " << lbs.collapsed_triangles << " DQS " << dqs.collapsed_triangles
                           << ", min area ratio LBS " << lbs.min_area_ratio << " DQS " << dqs.min_area_ratio
                           << ", flipped LBS " << lbs.flipped_triangles << " DQS " << dqs.flipped_triangles
                           << "; CPU skin LBS " << std::chrono::duration<double, std::milli>(t1 - t0).count() << " ms, DQS "
                           << std::chrono::duration<double, std::milli>(t2 - t1).count() << " ms");
    CHECK(dqs.collapsed_triangles <= lbs.collapsed_triangles);
    CHECK(std::abs(dqs.volume_ratio - 1.0f) <= std::abs(lbs.volume_ratio - 1.0f) + 1e-3f);
}

TEST_CASE("skeleton: model import settings apply migrations from files and fail loudly on a mismatch") {
    const project::StarterCharacter* c = project::find_starter_character("mannequin_m");
    REQUIRE(c);
    const fs::Path dir = std::filesystem::temp_directory_path() / ("gamut_skel_mig_" + Uuid::generate().to_string().substr(0, 8));
    std::filesystem::create_directories(dir / "rigs");
    struct Cleanup {
        fs::Path p;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        }
    } cleanup{dir};
    const auto glb = project::starter_character_glb(*c);
    REQUIRE(fs::write_atomic(dir / "mannequin_m.glb", glb).ok());
    SkeletonMigration mig;
    mig.profile = "GamutHumanoid";
    mig.requires_layout = skeleton_layout_hash(starter("mannequin_m"));
    mig.edits = extension_edits();
    REQUIRE(fs::write_text_atomic(dir / "rigs" / "rig_v2.json", write_skeleton_migration(mig)).ok());

    ModelImportSettings s;
    s.import_textures = false;
    s.lods = 0;
    s.skeleton_migrations = {"rigs/rig_v2.json"};
    // The setting round-trips through the .meta JSON.
    CHECK(ModelImportSettings::from_json(s.to_json()).skeleton_migrations == s.skeleton_migrations);
    CHECK(ModelImportSettings{}.to_json().find("skeleton_migrations") == nullptr);
    ImportResult res;
    auto m = import_gltf(dir / "mannequin_m.glb", s, dir, &res);
    REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
    CHECK(describe_skeleton(*m).find("ForeArmRoll.L"));
    CHECK(check_skeleton_compatibility(starter("mannequin_m"), *m).ok());
    CHECK(std::any_of(res.dependencies.begin(), res.dependencies.end(),
                      [](const fs::Path& p) { return p.filename() == "rig_v2.json"; }));
    // Listing it twice fails: the second copy no longer matches the layout.
    s.skeleton_migrations = {"rigs/rig_v2.json", "rigs/rig_v2.json"};
    auto twice = import_gltf(dir / "mannequin_m.glb", s, dir);
    REQUIRE_FALSE(twice.ok());
    CHECK(twice.error().message.find("rig_v2.json") != std::string::npos);
    // Paths outside the sandbox and missing files are refused.
    s.skeleton_migrations = {"../elsewhere.json"};
    CHECK_FALSE(import_gltf(dir / "mannequin_m.glb", s, dir).ok());
    s.skeleton_migrations = {"rigs/missing.json"};
    CHECK_FALSE(import_gltf(dir / "mannequin_m.glb", s, dir).ok());
    // Memory imports cannot read files: they warn and import the original skeleton.
    ImportResult mem_res;
    auto mem = import_gltf_memory(glb, "mannequin_m.glb", s, &mem_res);
    REQUIRE(mem.ok());
    CHECK(mem_res.warnings.size() == 1);
    CHECK(describe_skeleton(*mem).find("ForeArmRoll.L") == nullptr);
}

TEST_CASE("skeleton: moving a socket changes only that socket, round-trips as JSON and refuses deforming joints") {
    const CookedModel& mannequin_m = starter("mannequin_m");
    std::int32_t hand = -1;
    for (std::size_t i = 0; i < mannequin_m.nodes.size(); ++i)
        if (mannequin_m.nodes[i].name == "Socket.Hand.R") hand = static_cast<std::int32_t>(i);
    REQUIRE(hand >= 0);
    BoneEdit mv{.op = BoneEdit::Op::Move, .bone = "Socket.Hand.R"};
    mv.translation = mannequin_m.nodes[static_cast<std::size_t>(hand)].translation + Vec3{0.0f, 0.05f, 0.02f};
    mv.rotation = Quat::axis_angle({0, 0, 1}, 0.5f);
    mv.scale = {1, 1, 1};

    SkeletonMigration mig;
    mig.requires_layout = skeleton_layout_hash(mannequin_m);
    mig.edits = {mv};
    const std::string text = write_skeleton_migration(mig);
    CHECK(text.find("\"move\"") != std::string::npos);
    auto parsed = parse_skeleton_migration(text);
    REQUIRE(parsed.ok());
    REQUIRE(parsed->edits.size() == 1);
    CHECK(parsed->edits[0].op == BoneEdit::Op::Move);
    CHECK(math::length(parsed->edits[0].translation - mv.translation) < 1e-5f);
    CHECK(write_skeleton_migration(*parsed) == text);

    CookedModel m = mannequin_m;
    auto r = apply_skeleton_migration(m, *parsed);
    REQUIRE(r.ok());
    REQUIRE(r->moved.size() == 1);
    CHECK(r->moved[0] == "Socket.Hand.R");
    const ModelNode& n = m.nodes[static_cast<std::size_t>(hand)];
    CHECK(math::length(n.translation - mv.translation) < 1e-6f);
    CHECK(std::abs(n.rotation.x * mv.rotation.x + n.rotation.y * mv.rotation.y + n.rotation.z * mv.rotation.z + n.rotation.w * mv.rotation.w) > 0.9999f);
    // Same nodes, same joints: no deformed vertex changes in any pose.
    CHECK(m.nodes.size() == mannequin_m.nodes.size());
    CHECK(max_deformation_delta(mannequin_m, m, "Idle", 0.4f) == 0.0f);
    CHECK(max_deformation_delta(mannequin_m, m, "Run", 0.2f, render::SkinningMethod::DualQuaternion) == 0.0f);
    // The compatibility check reports the moved socket, so references to it can be reviewed.
    CHECK_FALSE(check_skeleton_compatibility(mannequin_m, m).ok());

    // Deforming joints (and nodes carrying them) cannot be moved: that would change the bind pose.
    for (const char* joint : {"Hand.R", "Spine", "Hips"}) {
        CookedModel bad = mannequin_m;
        const BoneEdit one[1] = {{.op = BoneEdit::Op::Move, .bone = joint, .translation = {0, 1, 0}}};
        auto refused = apply_skeleton_edits(bad, one, {});
        CHECK_FALSE(refused.ok());
        CHECK(skeleton_layout_hash(bad) == skeleton_layout_hash(mannequin_m));
    }
    CookedModel missing = mannequin_m;
    const BoneEdit nobody[1] = {{.op = BoneEdit::Op::Move, .bone = "NoSuchSocket"}};
    CHECK_FALSE(apply_skeleton_edits(missing, nobody, {}).ok());
}

TEST_CASE("skeleton: re-baking a clip with a huge or infinite duration stays within max_bake_samples (ADR-1413)") {
    // Root -> A, Root -> B; the clip rotates A. Reparenting B under A re-bakes B's channels. A
    // corrupt duration used to overflow the uint32 sample count (undefined) or fill the sample
    // set with billions of times (an infinite one put NaN in it); max_bake_samples of 1 divided by zero.
    CookedModel base;
    base.nodes.resize(3);
    base.nodes[0].name = "Root";
    base.nodes[1].name = "A";
    base.nodes[1].parent = 0;
    base.nodes[1].translation = {0, 1, 0};
    base.nodes[2].name = "B";
    base.nodes[2].parent = 0;
    base.nodes[2].translation = {1, 0, 0};
    base.skins.push_back({.name = "skin", .joints = {0, 1, 2}, .inverse_bind = {Mat4{}, Mat4{}, Mat4{}}});
    animation::Channel ch;
    ch.node = 1;
    ch.path = animation::Path::Rotation;
    ch.times = {0.0f, 1.0f};
    const Quat q1 = Quat::axis_angle({0, 0, 1}, 1.0f);
    ch.values = {0, 0, 0, 1, q1.x, q1.y, q1.z, q1.w};
    const BoneEdit edit[1] = {{.op = BoneEdit::Op::Reparent, .bone = "B", .parent = "A"}};
    for (const float duration : {1e9f, 1e30f, std::numeric_limits<float>::infinity()})
        for (const std::uint32_t max_samples : {1u, 64u}) {
            CookedModel m = base;
            m.animations.push_back({.name = "spin", .duration = duration, .channels = {ch}});
            SkeletonEditOptions o;
            o.max_bake_samples = max_samples;
            auto r = apply_skeleton_edits(m, edit, o);
            if (!std::isfinite(duration)) { // rejected by validation, not sampled (0 * inf is NaN)
                CHECK_FALSE(r.ok());
                continue;
            }
            REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
            CHECK(r->channels_rebaked > 0);
            for (const animation::Channel& c : m.animations[0].channels)
                if (c.node == 2) {
                    CHECK(c.times.size() >= 2);
                    CHECK(c.times.size() <= std::max(max_samples, 2u));
                }
        }
}
