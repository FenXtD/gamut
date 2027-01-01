// SPDX-License-Identifier: Apache-2.0
// Skins and animation clips in cooked models and glTF (Slice 12): cooked v2 round trip and
// validation, glTF export -> import round trip, importer details and the database provider.
#include "doctest.h"
#include "skinned_model.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/json.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <ostream>

using namespace gamut;
using namespace gamut::assets;

namespace {

bool same(const math::Mat4& a, const math::Mat4& b, float eps = 1e-5f) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            if (std::abs(a.c[c][r] - b.c[c][r]) > eps) return false;
    return true;
}

bool near_all(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::abs(a[i] - b[i]) > 1e-6f) return false;
    return true;
}

void check_column(const CookedModel& m) {
    REQUIRE(m.meshes.size() == 1);
    const auto& skin = m.meshes[0].data.skin;
    REQUIRE(skin.size() == m.meshes[0].data.vertices.size());
    // Bottom segment vertices on joint 0, top on joint 1, all weight 1.
    for (std::size_t i = 0; i < skin.size(); ++i) {
        const float y = m.meshes[0].data.vertices[i].position.y;
        CHECK(skin[i].joints[0] == (y > 1.0f + 1e-4f ? 1 : (y < 1.0f - 1e-4f ? 0 : skin[i].joints[0])));
        CHECK(skin[i].weights[0] == doctest::Approx(1.0f));
    }
    REQUIRE(m.skins.size() == 1);
    CHECK(m.skins[0].name == "Skeleton");
    REQUIRE(m.skins[0].joints.size() == 2);
    CHECK(m.nodes[m.skins[0].joints[0]].name == "Hip");
    CHECK(m.nodes[m.skins[0].joints[1]].name == "Spine");
    CHECK(same(m.skins[0].inverse_bind[1], math::Mat4::translation({0, -1, 0})));
    std::int32_t skinned_nodes = 0;
    for (const auto& n : m.nodes) skinned_nodes += n.skin == 0 ? 1 : 0;
    CHECK(skinned_nodes == 1);
    REQUIRE(m.animations.size() == 2);
    const animation::Clip& bend = m.animations[0];
    CHECK(bend.name == "Bend");
    CHECK(bend.duration == doctest::Approx(1.0f));
    REQUIRE(bend.channels.size() == 1);
    CHECK(m.nodes[bend.channels[0].node].name == "Spine");
    CHECK(bend.channels[0].path == animation::Path::Rotation);
    CHECK(bend.channels[0].values.size() == 8);
    const animation::Clip& lift = m.animations[1];
    CHECK(lift.channels[0].interpolation == animation::Interpolation::Step);
    CHECK(lift.duration == doctest::Approx(2.0f));
    CHECK(validate_model(m).ok());
}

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

} // namespace

TEST_CASE("assets: cooked model v2 keeps skins and animations and rejects bad references") {
    const CookedModel model = test::make_skinned_column();
    check_column(model);
    CookedHeader h;
    const auto bytes = serialize(h, model);
    auto back = deserialize_model(bytes);
    REQUIRE(back.ok());
    check_column(*back);
    CHECK(back->meshes[0].data.skin[5].joints[0] == model.meshes[0].data.skin[5].joints[0]);
    for (std::size_t n = 0; n < bytes.size(); n += 61) CHECK_FALSE(deserialize_model(std::span(bytes.data(), n)).ok());

    auto rejects = [&](auto&& mutate) {
        CookedModel bad = test::make_skinned_column();
        mutate(bad);
        CHECK_FALSE(validate_model(bad).ok());
        CHECK_FALSE(deserialize_model(serialize(h, bad)).ok());
    };
    rejects([](CookedModel& m) { m.skins[0].joints[1] = 99; });                 // joint node out of range
    rejects([](CookedModel& m) { m.skins[0].inverse_bind.pop_back(); });        // matrix count
    rejects([](CookedModel& m) { m.nodes[0].skin = 4; });                       // node skin index
    rejects([](CookedModel& m) { m.meshes[0].data.skin.pop_back(); });          // stream size
    rejects([](CookedModel& m) { m.meshes[0].data.skin[0].joints[0] = 2; });    // vertex joint >= skin joints
    rejects([](CookedModel& m) { m.animations[0].channels[0].node = 3; });      // clip node
    rejects([](CookedModel& m) { m.animations[1].channels[0].times = {0, 2, 1}; }); // unsorted keys

    // Version bump: v1 files are reported as a version mismatch (the database re-imports them).
    auto old = bytes;
    old[5] = 1;
    auto r = deserialize_model(old);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().code == ErrorCode::VersionMismatch);
}

TEST_CASE("assets: glTF export -> import round trip with skins and animations") {
    TempDir dir("gamut_skin_rt");
    const CookedModel model = test::make_skinned_column();
    const fs::Path file = dir.path / "column.gltf";
    REQUIRE(export_gltf(model, file).ok());
    ImportResult res;
    auto imported = import_gltf(file, {}, dir.path, &res);
    REQUIRE(imported.ok());
    for (const auto& w : res.warnings) MESSAGE("warning: " << w);
    CHECK(res.warnings.empty());
    check_column(*imported);
    CHECK(imported->meshes[0].data.vertices.size() == model.meshes[0].data.vertices.size());
    CHECK(near_all(imported->animations[0].channels[0].values, model.animations[0].channels[0].values));

    // The import scale applies to root nodes and to their translation/scale animation.
    ModelImportSettings scaled;
    scaled.scale = 2.0f;
    auto big = import_gltf(file, scaled, dir.path);
    REQUIRE(big.ok());
    const auto& lift = big->animations[1].channels[0];
    CHECK(lift.values[7] == doctest::Approx(2.0f)); // Hip (a root) rises 2 m at scale 2
    CHECK(near_all(big->animations[0].channels[0].values, model.animations[0].channels[0].values)); // rotations unscaled

    const animation::AnimationSet set = make_animation_set(*imported);
    CHECK(set.nodes.size() == 3);
    CHECK(set.nodes[2].parent == 1);
    CHECK(set.find_clip("Lift") == 1);

    // Exporting an invalid model fails instead of writing a broken file.
    CookedModel bad = model;
    bad.skins[0].joints[0] = 50;
    CHECK_FALSE(export_gltf_json(bad).ok());
}

TEST_CASE("assets: importer rejects dangling joints and renders over-indexed skins unskinned") {
    TempDir dir("gamut_skin_bad");
    auto text = export_gltf_json(test::make_skinned_column());
    REQUIRE(text.ok());
    auto with_joints = [&](std::initializer_list<int> joints) {
        auto doc = json::parse(*text);
        REQUIRE(doc.ok());
        json::Value list = json::Value::array();
        for (const int j : joints) list.push(j);
        for (auto& [key, value] : doc->as_object())
            if (key == "skins") value.as_array()[0].set("joints", list);
        return json::stringify(*doc);
    };
    // A joint referencing a node that does not exist fails validation.
    REQUIRE(fs::write_text_atomic(dir.path / "dangling.gltf", with_joints({7})).ok());
    CHECK_FALSE(import_gltf(dir.path / "dangling.gltf", {}, dir.path).ok());

    // One joint but vertices use joint 1: the node is drawn unskinned (with a warning) instead
    // of reading past the joint palette.
    REQUIRE(fs::write_text_atomic(dir.path / "short.gltf", with_joints({1})).ok());
    ImportResult res;
    auto r = import_gltf(dir.path / "short.gltf", {}, dir.path, &res);
    REQUIRE(r.ok());
    CHECK(r->nodes[0].skin == -1);
    bool warned = false;
    for (const auto& w : res.warnings) warned |= w.find("rendered unskinned") != std::string::npos;
    CHECK(warned);
    CHECK(validate_model(*r).ok());
}

TEST_CASE("assets: database animation provider serves imported clips") {
    TempDir dir("gamut_skin_db");
    std::filesystem::create_directories(dir.path / "assets" / "models");
    REQUIRE(export_gltf(test::make_skinned_column(), dir.path / "assets" / "models" / "column.gltf").ok());
    auto db = AssetDatabase::open(dir.path);
    REQUIRE(db.ok());
    const AssetRecord* rec = (*db)->find_path("models/column.gltf");
    REQUIRE(rec);
    const auto provider = animation_provider(**db);
    const auto set = provider(rec->uuid);
    REQUIRE(set);
    CHECK(set->clips.size() == 2);
    CHECK(set->nodes[1].name == "Hip");
    CHECK(provider(Uuid::generate()) == nullptr);
}

TEST_CASE("assets: the clip list renames, splits and skips clips on import (ADR-0574)") {
    const CookedModel model = test::make_skinned_column();
    // Settings round-trip through JSON, and bad entries are dropped.
    ModelImportSettings s;
    s.clips = {{"Lift", "Rise", 0.0f, 1.0f, false}, {"Lift", "Hold", 1.0f, -1.0f, false}, {"Bend", "", 0.0f, -1.0f, true}};
    const auto back = ModelImportSettings::from_json(s.to_json());
    CHECK(back.clips == s.clips);
    CHECK_FALSE(ClipImportSettings::from_json(json::Value::object()).ok());
    CHECK(ModelImportSettings::from_json(*json::parse(R"({"clips":[{"name":"x"},{"source":"Lift","start":-3}]})")).clips.size() == 1);
    CHECK(ModelImportSettings::from_json(*json::parse(R"({"clips":[{"source":"Lift","start":-3}]})")).clips[0].start == 0.0f);
    CHECK(ModelImportSettings{}.to_json().find("clips") == nullptr);

    // Lift (2 s, step keys at 0, 1, 2) becomes Rise (0..1) and Hold (1..2); Bend is skipped.
    CookedModel m = model;
    REQUIRE(apply_import_clips(m, s.clips).ok());
    REQUIRE(m.animations.size() == 2);
    CHECK(m.animations[0].name == "Rise");
    CHECK(m.animations[0].duration == doctest::Approx(1.0f));
    CHECK(m.animations[1].name == "Hold");
    CHECK(m.animations[1].duration == doctest::Approx(1.0f));
    const auto& hold = m.animations[1].channels[0];
    CHECK(hold.times.front() == 0.0f);
    CHECK(hold.times.back() == doctest::Approx(1.0f));
    CHECK(animation::sample_vec3(hold, 0.0f).y == doctest::Approx(0.5f));
    CHECK(animation::sample_vec3(hold, 1.0f).y == doctest::Approx(1.0f));
    CHECK(animation::validate(m.animations[1], model.nodes.size()).ok());

    // A cut through the middle of a linear rotation samples its ends.
    const animation::Clip half = cut_clip(model.animations[0], 0.25f, 0.75f, "Half");
    CHECK(half.duration == doctest::Approx(0.5f));
    const math::Quat q0 = animation::sample_quat(half.channels[0], 0.0f), r0 = animation::sample_quat(model.animations[0].channels[0], 0.25f);
    CHECK(std::abs(q0.x * r0.x + q0.y * r0.y + q0.z * r0.z + q0.w * r0.w) == doctest::Approx(1.0f).epsilon(1e-4));
    const math::Quat q1 = animation::sample_quat(half.channels[0], 0.5f), r1 = animation::sample_quat(model.animations[0].channels[0], 0.75f);
    CHECK(std::abs(q1.x * r1.x + q1.y * r1.y + q1.z * r1.z + q1.w * r1.w) == doctest::Approx(1.0f).epsilon(1e-4));

    // Unnamed clips stay; renaming the whole clip keeps its keys exactly.
    CookedModel r = model;
    REQUIRE(apply_import_clips(r, std::vector<ClipImportSettings>{{"Bend", "Lean", 0.0f, -1.0f, false}}).ok());
    REQUIRE(r.animations.size() == 2);
    CHECK(r.animations[0].name == "Lift");
    CHECK(r.animations[1].name == "Lean");
    CHECK(near_all(r.animations[1].channels[0].values, model.animations[0].channels[0].values));

    // Errors name the problem: missing source, empty range, duplicate result names.
    CookedModel e = model;
    CHECK_FALSE(apply_import_clips(e, std::vector<ClipImportSettings>{{"Run", "", 0, -1, false}}).ok());
    CHECK_FALSE(apply_import_clips(e, std::vector<ClipImportSettings>{{"Lift", "Zero", 1.5f, 1.0f, false}}).ok());
    CHECK_FALSE(apply_import_clips(e, std::vector<ClipImportSettings>{{"Lift", "Bend", 0, 1, false}}).ok());
    CHECK(e.animations.size() == 2); // failed lists leave the model alone
}

TEST_CASE("assets: bone key layers add keyed offsets to a clip on import (ADR-1070)") {
    const CookedModel model = test::make_skinned_column();
    ClipBoneLayer spine{"Spine", {}};
    set_layer_key(spine, {1.0f, {}, {0.0f, 90.0f, 0.0f}});
    set_layer_key(spine, {0.0f, {}, {}});
    set_layer_key(spine, {1.0004f, {}, {0.0f, 45.0f, 0.0f}}); // replaces the key at 1 s
    REQUIRE(spine.keys.size() == 2);
    CHECK(spine.keys[0].time == 0.0f);
    CHECK(spine.keys[1].rotation.y == doctest::Approx(45.0f));
    CHECK(sample_layer(spine, 0.5f).rotation.y == doctest::Approx(22.5f).epsilon(0.001)); // the replaced key moved to 1.0004 s
    CHECK(sample_layer(spine, 5.0f).rotation.y == doctest::Approx(45.0f));
    ClipBoneLayer hip{"Hip", {{0.5f, {0.0f, 0.25f, 0.0f}, {}}}};

    // Settings round-trip through the .meta JSON; zero offsets are left out.
    ModelImportSettings s;
    s.clips = {{"Bend", "Bend", 0.0f, -1.0f, false}};
    s.clips[0].layers = {spine, hip};
    const json::Value js = s.to_json();
    CHECK(ModelImportSettings::from_json(js).clips == s.clips);
    CHECK(js["clips"][0]["layers"][0]["keys"][0].find("rotation") == nullptr);
    CHECK_FALSE(ClipImportSettings::from_json(*json::parse(R"({"source":"Bend","layers":[{"keys":[]}]})")).ok());

    CookedModel m = model;
    REQUIRE(apply_import_clips(m, s.clips).ok());
    REQUIRE(m.animations.size() == 2);
    const animation::Clip& bend = m.animations[1].name == "Bend" ? m.animations[1] : m.animations[0];
    REQUIRE(bend.name == "Bend");
    CHECK(animation::validate(bend, m.nodes.size()).ok());
    const animation::Channel* rot = nullptr;
    const animation::Channel* tr = nullptr;
    for (const animation::Channel& ch : bend.channels) {
        if (ch.node == 2 && ch.path == animation::Path::Rotation) rot = &ch;
        if (ch.node == 1 && ch.path == animation::Path::Translation) tr = &ch;
    }
    REQUIRE(rot);
    REQUIRE(tr); // the Hip had no translation channel: one is made from its rest pose
    // At 1 s: the clip's 90 degree roll followed by the layer's 45 degree yaw.
    const math::Quat base = math::Quat::axis_angle({0, 0, 1}, std::numbers::pi_v<float> / 2);
    const math::Quat want = math::normalize(base * math::Quat::euler(0.0f, std::numbers::pi_v<float> / 4, 0.0f));
    const math::Quat got = animation::sample_quat(*rot, 1.0f);
    CHECK(std::abs(got.x * want.x + got.y * want.y + got.z * want.z + got.w * want.w) == doctest::Approx(1.0f).epsilon(1e-4));
    const math::Quat start = animation::sample_quat(*rot, 0.0f);
    CHECK(std::abs(start.w) == doctest::Approx(1.0f).epsilon(1e-4)); // no offset at 0 s
    CHECK(animation::sample_vec3(*tr, 0.0f).y == doctest::Approx(0.25f)); // held before its only key
    CHECK(animation::sample_vec3(*tr, 1.0f).y == doctest::Approx(0.25f));

    // A step channel stays step; an unknown bone fails naming it.
    ModelImportSettings lift;
    lift.clips = {{"Lift", "Lift", 0.0f, -1.0f, false}};
    lift.clips[0].layers = {{"Hip", {{0.0f, {1.0f, 0.0f, 0.0f}, {}}}}};
    CookedModel l = model;
    REQUIRE(apply_import_clips(l, lift.clips).ok());
    const animation::Clip& lc = l.animations[1].name == "Lift" ? l.animations[1] : l.animations[0];
    CHECK(lc.channels[0].interpolation == animation::Interpolation::Step);
    CHECK(animation::sample_vec3(lc.channels[0], 1.5f).x == doctest::Approx(1.0f));
    CHECK(animation::sample_vec3(lc.channels[0], 1.5f).y == doctest::Approx(0.5f));
    lift.clips[0].layers[0].bone = "Tail";
    CookedModel bad = model;
    const auto r = apply_import_clips(bad, lift.clips);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("Tail") != std::string::npos);
}

TEST_CASE("assets: the database re-imports a model with its clip list (ADR-0574)") {
    TempDir dir("gamut_clip_db");
    std::filesystem::create_directories(dir.path / "assets" / "models");
    REQUIRE(export_gltf(test::make_skinned_column(), dir.path / "assets" / "models" / "column.gltf").ok());
    auto db = AssetDatabase::open(dir.path);
    REQUIRE(db.ok());
    const AssetRecord* rec = (*db)->find_path("models/column.gltf");
    REQUIRE(rec);
    const Uuid id = rec->uuid;
    ModelImportSettings s = ModelImportSettings::from_json(rec->settings);
    s.clips = {{"Lift", "Rise", 0.0f, 1.0f, false}, {"Bend", "", 0.0f, -1.0f, true}};
    REQUIRE((*db)->set_settings(id, s.to_json()).ok());
    REQUIRE((*db)->import(id).ok());
    const auto set = animation_provider(**db)(id);
    REQUIRE(set);
    REQUIRE(set->clips.size() == 1);
    CHECK(set->clips[0].name == "Rise");
    CHECK(set->clips[0].duration == doctest::Approx(1.0f));
}

TEST_CASE("assets: the clip list sets a loop flag that survives cooking (ADR-0588)") {
    ModelImportSettings s;
    s.clips = {{"Lift", "Rise", 0.0f, 1.0f, false, false}, {"Bend", "Lean", 0.0f, -1.0f, false, true}, {"Lift", "Hold", 1.0f, -1.0f, false}};
    const auto back = ModelImportSettings::from_json(s.to_json());
    CHECK(back.clips == s.clips);
    CHECK(back.clips[0].loop == std::optional<bool>{false});
    CHECK(back.clips[1].loop == std::optional<bool>{true});
    CHECK_FALSE(back.clips[2].loop.has_value());
    CHECK(s.clips[2].to_json().find("loop") == nullptr); // unset is not written
    CHECK_FALSE(ClipImportSettings::from_json(*json::parse(R"({"source":"Lift","loop":1})"))->loop.has_value());

    CookedModel m = test::make_skinned_column();
    REQUIRE(apply_import_clips(m, s.clips).ok());
    REQUIRE(m.animations.size() == 3);
    CHECK(m.animations[0].name == "Rise");
    CHECK(m.animations[0].loop == animation::ClipLoop::Once);
    CHECK(m.animations[1].name == "Lean"); // whole clip copied exactly, flag still applied
    CHECK(m.animations[1].loop == animation::ClipLoop::Loop);
    CHECK(m.animations[2].loop == animation::ClipLoop::Default);
    CHECK(animation::clip_loop_name(m.animations[0].loop) == "once");

    CookedHeader h;
    h.key = 7;
    const auto bytes = serialize(h, m);
    auto cooked = deserialize_model(bytes);
    REQUIRE(cooked.ok());
    REQUIRE(cooked->animations.size() == 3);
    CHECK(cooked->animations[0].loop == animation::ClipLoop::Once);
    CHECK(cooked->animations[1].loop == animation::ClipLoop::Loop);
    CHECK(cooked->animations[2].loop == animation::ClipLoop::Default);
    auto skeleton = deserialize_model_skeleton(bytes);
    REQUIRE(skeleton.ok());
    CHECK(skeleton->animations[0].loop == animation::ClipLoop::Once);
}

TEST_CASE("assets: a ping-pong clip flag round-trips through the .meta clip list and cooking (ADR-1052)") {
    auto parsed = ClipImportSettings::from_json(*json::parse(R"({"source":"Lift","loop":"ping_pong"})"));
    REQUIRE(parsed.ok());
    CHECK(parsed->loop == std::optional<bool>{true});
    CHECK(parsed->ping_pong);
    CHECK(parsed->to_json()["loop"].as_string_or("") == "ping_pong");
    CHECK(ClipImportSettings::from_json(parsed->to_json())->ping_pong);

    ModelImportSettings s;
    ClipImportSettings bounce{"Lift", "Bounce", 0.0f, -1.0f, false, true};
    bounce.ping_pong = true;
    s.clips = {bounce};
    CookedModel m = test::make_skinned_column();
    REQUIRE(apply_import_clips(m, s.clips).ok());
    const auto bounce_at = [](const auto& clips) {
        return std::find_if(clips.begin(), clips.end(), [](const animation::Clip& c) { return c.name == "Bounce"; });
    };
    const auto it = bounce_at(m.animations);
    REQUIRE(it != m.animations.end());
    CHECK(it->loop == animation::ClipLoop::PingPong);
    CHECK(animation::clip_loop_name(it->loop) == "ping_pong");
    CookedHeader h;
    h.key = 7;
    auto cooked = deserialize_model(serialize(h, m));
    REQUIRE(cooked.ok());
    const auto back = bounce_at(cooked->animations);
    REQUIRE(back != cooked->animations.end());
    CHECK(back->loop == animation::ClipLoop::PingPong);
}
