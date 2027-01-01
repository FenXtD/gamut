// SPDX-License-Identifier: Apache-2.0
// Gamut Anatomy (ADR-0600): the template-deformation body generator.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ostream>

using namespace gamut;

// Sanitizer builds run 10-50x slower; their timing budgets only guard against regressions in kind.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define GAMUT_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define GAMUT_TEST_SANITIZED 1
#endif
#endif
#ifndef GAMUT_TEST_SANITIZED
#define GAMUT_TEST_SANITIZED 0
#endif
using namespace gamut::anatomy;
using math::Vec3;

namespace {

float ymax(const Body& b) {
    float m = -1e9f;
    for (const Vec3& p : b.positions) m = std::max(m, p.y);
    return m;
}
float ymin(const Body& b) {
    float m = 1e9f;
    for (const Vec3& p : b.positions) m = std::min(m, p.y);
    return m;
}
bool torso_vertex(const Body& b, std::size_t v) {
    const std::string& n = b.joints[b.skin_joints[v][0]].name;
    return n == "Hips" || n == "Spine" || n == "Chest" || n.starts_with("UpperLeg") || n.starts_with("Shoulder");
}
// Widest |x| among torso and thigh vertices in a height band (fractions of the body height).
float half_width(const Body& b, float lo, float hi) {
    float w = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const Vec3& p = b.positions[v];
        const float t = p.y / b.height_m;
        if (t >= lo && t <= hi && torso_vertex(b, v)) w = std::max(w, std::fabs(p.x));
    }
    return w;
}
float depth(const Body& b, float lo, float hi) {
    float z0 = 1e9f, z1 = -1e9f;
    for (const Vec3& p : b.positions) {
        const float t = p.y / b.height_m;
        if (t >= lo && t <= hi && std::fabs(p.x) < 0.12f * b.height_m) {
            z0 = std::min(z0, p.z);
            z1 = std::max(z1, p.z);
        }
    }
    return z1 - z0;
}
int joint(const Body& b, std::string_view name) {
    for (std::size_t i = 0; i < b.joints.size(); ++i)
        if (b.joints[i].name == name) return int(i);
    return -1;
}

} // namespace

TEST_CASE("Anatomy: the default body is valid, sized and skinned") {
    const Body b = generate(BodyParams{});
    CHECK(b.positions.size() == template_vertex_count());
    CHECK(b.positions.size() > 10000);
    CHECK(b.indices.size() % 3 == 0);
    CHECK(b.uvs.size() == b.positions.size());
    CHECK(b.joints.size() == 60);
    CHECK(b.sockets.size() == 8);
    for (const Socket& k : b.sockets) CHECK((k.name == "Socket.Root" ? k.parent < 0 : k.parent >= 0));
    CHECK(validate(b).empty());
    CHECK(std::fabs(ymin(b)) < 1e-5f);
    CHECK(ymax(b) == doctest::Approx(1.75f).epsilon(1e-4));
    CHECK(b.height_m == doctest::Approx(1.75f));
    for (const auto& w : b.skin_weights) {
        float sum = 0;
        for (const float x : w) sum += x;
        CHECK(sum == doctest::Approx(1.0f).epsilon(1e-4));
    }
    for (const auto& n : b.normals) CHECK(std::sqrt(math::dot(n, n)) == doctest::Approx(1.0f).epsilon(1e-3));
    // The skeleton stands inside the body: Hips around the pelvis, Head near the top.
    const int hips = joint(b, "Hips"), head = joint(b, "Head");
    REQUIRE(hips >= 0);
    REQUIRE(head >= 0);
    CHECK(b.joints[std::size_t(hips)].world_position.y > 0.45f * b.height_m);
    CHECK(b.joints[std::size_t(hips)].world_position.y < 0.62f * b.height_m);
    CHECK(b.joints[std::size_t(head)].world_position.y > 0.82f * b.height_m);
}

TEST_CASE("Anatomy: generation is deterministic and shares one topology") {
    BodyParams p;
    p.muscle = 0.6f;
    p.waist = -0.4f;
    const Body a = generate(p), b = generate(p);
    REQUIRE(a.positions.size() == b.positions.size());
    CHECK(std::memcmp(a.positions.data(), b.positions.data(), a.positions.size() * sizeof(Vec3)) == 0);
    const Body c = generate(find_preset("heavy")->params);
    CHECK(c.indices == a.indices);
    CHECK(c.skin_joints == a.skin_joints);
}

TEST_CASE("Anatomy: height is exact for every preset and the presets are valid") {
    for (const Preset& pr : presets()) {
        INFO(std::string(pr.id));
        const Body b = generate(pr.params);
        CHECK(validate(b).empty());
        CHECK(ymax(b) - ymin(b) == doctest::Approx(pr.params.height_cm * 0.01f).epsilon(1e-4));
    }
}

TEST_CASE("Anatomy: sliders move the regions they name") {
    BodyParams base;
    const Body b0 = generate(base);
    auto with = [&](float BodyParams::* f, float v) {
        BodyParams p = base;
        p.*f = v;
        return generate(p);
    };
    // Hips widen the pelvis band; waist narrows the waist band; belly deepens the abdomen.
    CHECK(half_width(with(&BodyParams::hips, 1.0f), 0.47f, 0.53f) > half_width(b0, 0.47f, 0.53f) + 0.004f);
    CHECK(half_width(with(&BodyParams::waist, -1.0f), 0.60f, 0.63f) < half_width(b0, 0.60f, 0.63f) - 0.002f);
    CHECK(depth(with(&BodyParams::belly, 1.0f), 0.55f, 0.60f) > depth(b0, 0.55f, 0.60f) + 0.005f);
    // Fullness grows the thighs; leg length raises the hips (same total height).
    CHECK(half_width(with(&BodyParams::fullness, 1.0f), 0.35f, 0.42f) > half_width(b0, 0.35f, 0.42f) + 0.004f);
    const Body legs = with(&BodyParams::leg_length, 1.0f);
    CHECK(legs.joints[std::size_t(joint(legs, "Hips"))].world_position.y >
          b0.joints[std::size_t(joint(b0, "Hips"))].world_position.y + 0.01f);
    // Sex 0 vs 1: narrower shoulders relative to hips.
    BodyParams f = base;
    f.sex = 0;
    const Body bf = generate(f);
    CHECK(half_width(bf, 0.78f, 0.82f) / half_width(bf, 0.48f, 0.52f) <
          half_width(b0, 0.78f, 0.82f) / half_width(b0, 0.48f, 0.52f));
}

TEST_CASE("Anatomy: parameters round-trip as text") {
    BodyParams p = find_preset("athletic_female")->params;
    p.jaw = 0.25f;
    const ParseResult r = parse_params(write_params(p));
    CHECK(r.warnings.empty());
    for (const ParamInfo& i : parameters()) CHECK(r.params.*(i.field) == doctest::Approx(p.*(i.field)).epsilon(1e-3));
    const ParseResult q = parse_params("preset heroic\nwaist 0.5\nnot_a_slider 1\nheight_cm 400\n");
    CHECK(q.params.waist == doctest::Approx(0.5f));
    CHECK(q.params.muscle == doctest::Approx(find_preset("heroic")->params.muscle));
    CHECK(q.params.height_cm == doctest::Approx(220.0f));
    CHECK(q.warnings.size() == 2);
}

TEST_CASE("Anatomy: the GLB carries the skinned mesh, UVs and the joint names") {
    const Body b = generate(find_preset("average_female")->params);
    const std::vector<std::uint8_t> glb = write_glb(b, "Test", {}, {0.8f, 0.7f, 0.6f});
    REQUIRE(glb.size() > 20);
    CHECK(std::memcmp(glb.data(), "glTF", 4) == 0);
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl));
    REQUIRE(doc);
    const json::Value& j = *doc;
    const json::Value* meshes = j.find("meshes");
    REQUIRE(meshes);
    const json::Value* attrs = (*meshes)[0].find("primitives") ? (*(*meshes)[0].find("primitives"))[0].find("attributes") : nullptr;
    REQUIRE(attrs);
    CHECK(attrs->find("TEXCOORD_0"));
    CHECK(attrs->find("JOINTS_0"));
    CHECK(attrs->find("WEIGHTS_0"));
    bool hips = false, body = false;
    for (const auto& n : j.find("nodes")->as_array()) {
        const json::Value* name = n.find("name");
        if (!name) continue;
        hips |= name->as_string() == "Hips";
        body |= name->as_string() == "Test_Body";
    }
    CHECK(hips);
    CHECK(body);
}

TEST_CASE("Anatomy: bodies carry more than 256 joints and export 16-bit JOINTS_0 (ADR-1121)") {
    Body b = generate(find_preset("average_female")->params);
    const std::size_t base = b.joints.size();
    // Append a chain of 300 helper joints under Head and bind a few vertices to the last ones.
    for (int i = 0; i < 300; ++i) {
        Joint j = b.joints[4];
        j.name = "Helper" + std::to_string(i);
        j.parent = i == 0 ? 4 : int(base) + i - 1;
        j.translation = {0, 0.001f, 0};
        b.joints.push_back(j);
    }
    const auto last = std::uint16_t(b.joints.size() - 1);
    CHECK(last > 255);
    for (std::size_t v = 0; v < 8; ++v) b.skin_joints[v] = {last, 0, 0, 0}, b.skin_weights[v] = {1, 0, 0, 0};
    CHECK(validate(b).empty());
    b.skin_joints[0][0] = std::uint16_t(b.joints.size());
    CHECK_FALSE(validate(b).empty());
    b.skin_joints[0][0] = last;
    const std::vector<std::uint8_t> glb = write_glb(b, "Wide", {}, {0.8f, 0.7f, 0.6f});
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl));
    REQUIRE(doc);
    const json::Value& prim = (*(*(*doc).find("meshes"))[0].find("primitives"))[0];
    const auto ja = std::size_t(prim.find("attributes")->find("JOINTS_0")->as_int(-1));
    const json::Value& acc = (*(*doc).find("accessors"))[ja];
    CHECK(acc.find("componentType")->as_int(0) == 5123);
    // The joint index survives in the binary chunk.
    const json::Value& view = (*(*doc).find("bufferViews"))[std::size_t(acc.find("bufferView")->as_int(0))];
    const std::size_t bin0 = 20 + jl + 8;
    std::uint16_t first = 0;
    std::memcpy(&first, glb.data() + bin0 + std::size_t(view.find("byteOffset")->as_int(0)), 2);
    CHECK(first == last);
    // Up to 256 joints keep the compact byte form.
    const Body plain = generate(find_preset("average_female")->params);
    const std::vector<std::uint8_t> g2 = write_glb(plain, "Plain", {}, {0.8f, 0.7f, 0.6f});
    std::memcpy(&jl, g2.data() + 12, 4);
    const auto d2 = json::parse(std::string_view(reinterpret_cast<const char*>(g2.data() + 20), jl));
    REQUIRE(d2);
    const json::Value& p2 = (*(*(*d2).find("meshes"))[0].find("primitives"))[0];
    const auto j2 = std::size_t(p2.find("attributes")->find("JOINTS_0")->as_int(-1));
    CHECK((*(*d2).find("accessors"))[j2].find("componentType")->as_int(0) == 5121);
}

TEST_CASE("Anatomy: eight skin influences per vertex, exported as JOINTS_1/WEIGHTS_1 (ADR-1132)") {
    Body b = mimic::generate({});
    const auto fj = mimic::add_face_joints(b);
    REQUIRE(fj.ok());
    REQUIRE(mimic::add_tongue_joints(b).ok());
    CHECK(validate(b).empty());
    std::size_t over4 = 0, most = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        std::size_t used = 0;
        float sum = 0;
        for (const float w : b.skin_weights[v]) used += w > 0 ? 1 : 0, sum += w;
        CHECK(std::fabs(sum - 1.0f) < 1e-4f);
        over4 += used > 4 ? 1 : 0;
        most = std::max(most, used);
    }
    MESSAGE("face rig: " << over4 << " vertices with more than four influences, at most " << most << "; folded "
                         << fj.folded_weight << ", dropped " << fj.dropped_weight);
    CHECK(over4 > 500);
    CHECK(most <= std::size_t(kSkinInfluences));
    // With eight slots the face joints keep (nearly) all of their weight.
    CHECK(fj.folded_weight < 0.2f);
    CHECK(fj.dropped_weight < 0.05f);

    const std::vector<std::uint8_t> glb = write_glb(b, "Eight", {}, {0.8f, 0.7f, 0.6f});
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl));
    REQUIRE(doc);
    const json::Value& prim = (*(*(*doc).find("meshes"))[0].find("primitives"))[0];
    const json::Value* attrs = prim.find("attributes");
    REQUIRE(attrs->find("JOINTS_1"));
    REQUIRE(attrs->find("WEIGHTS_1"));
    const std::size_t bin0 = 20 + jl + 8;
    const auto locate = [&](const char* name, std::size_t& at, std::size_t& stride, int& type) {
        const json::Value& acc = (*(*doc).find("accessors"))[std::size_t(attrs->find(name)->as_int(-1))];
        const json::Value& view = (*(*doc).find("bufferViews"))[std::size_t(acc.find("bufferView")->as_int(0))];
        type = int(acc.find("componentType")->as_int(0));
        at = bin0 + std::size_t(view.find("byteOffset")->as_int(0)) +
             (acc.find("byteOffset") ? std::size_t(acc.find("byteOffset")->as_int(0)) : 0);
        stride = view.find("byteStride") ? std::size_t(view.find("byteStride")->as_int(0)) : 0;
    };
    std::size_t ja[2], js[2], wa[2], ws[2];
    int jt[2], wt[2];
    locate("JOINTS_0", ja[0], js[0], jt[0]);
    locate("JOINTS_1", ja[1], js[1], jt[1]);
    locate("WEIGHTS_0", wa[0], ws[0], wt[0]);
    locate("WEIGHTS_1", wa[1], ws[1], wt[1]);
    CHECK(jt[0] == 5121); // 116 joints: bytes
    CHECK(wt[1] == 5121);
    CHECK(js[0] == 8);
    CHECK(ws[0] == 8);
    float worst = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        std::vector<float> want(b.joints.size(), 0.0f), got(b.joints.size(), 0.0f);
        for (std::size_t k = 0; k < std::size_t(kSkinInfluences); ++k) want[b.skin_joints[v][k]] += b.skin_weights[v][k];
        int total = 0;
        for (int s = 0; s < 2; ++s)
            for (std::size_t k = 0; k < 4; ++k) {
                const std::uint8_t j = glb[ja[s] + v * js[s] + k], w = glb[wa[s] + v * ws[s] + k];
                got[j] += float(w) / 255.0f;
                total += w;
            }
        CHECK(total == 255);
        for (std::size_t j = 0; j < want.size(); ++j) worst = std::max(worst, std::fabs(want[j] - got[j]));
    }
    MESSAGE("largest exported weight error " << worst * 255.0f << "/255");
    CHECK(worst < 3.0f / 255.0f);
    // Bodies with four influences keep the packed single set.
    const Body plain = mimic::generate({});
    const std::vector<std::uint8_t> g2 = write_glb(plain, "Plain", {}, {0.8f, 0.7f, 0.6f});
    std::memcpy(&jl, g2.data() + 12, 4);
    const auto d2 = json::parse(std::string_view(reinterpret_cast<const char*>(g2.data() + 20), jl));
    REQUIRE(d2);
    const json::Value& p2 = (*(*(*d2).find("meshes"))[0].find("primitives"))[0];
    CHECK_FALSE(p2.find("attributes")->find("JOINTS_1"));
}

TEST_CASE("Anatomy: a body generates within the performance budget") {
    (void)generate(BodyParams{}); // template load
    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kBodies = 20;
    for (int i = 0; i < kBodies; ++i) {
        BodyParams p;
        p.muscle = float(i) / kBodies;
        (void)generate(p);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / kBodies;
    MESSAGE("anatomy: " << ms << " ms per body");
    // Debug and sanitizer builds are far slower; the budget guards against regressions in kind.
    // ADR-1496: Debug (no NDEBUG) gets the slow budget too; Windows Debug CI measured 307 ms.
#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED
    constexpr double kBudgetMs = 250.0;
#else
    constexpr double kBudgetMs = 2500.0;
#endif
    CHECK(ms < kBudgetMs);
}

TEST_CASE("Anatomy: tape measurements are plausible and follow the sliders") {
    const Measurements m = measure(generate(find_preset("average_male")->params));
    CHECK(m.height_cm == doctest::Approx(176.0f).epsilon(1e-3));
    // Adult ranges, wide enough to survive template tweaks but not a broken slicer.
    CHECK(m.chest_cm > 80.0f);
    CHECK(m.chest_cm < 120.0f);
    CHECK(m.waist_cm > 60.0f);
    CHECK(m.waist_cm < m.chest_cm);
    CHECK(m.hips_cm > 75.0f);
    CHECK(m.neck_cm > 20.0f);
    CHECK(m.neck_cm < 50.0f);
    CHECK(m.thigh_cm > 35.0f);
    CHECK(m.thigh_cm < m.hips_cm);
    CHECK(m.calf_cm < m.thigh_cm);
    CHECK(m.ankle_cm < m.calf_cm);
    CHECK(m.wrist_cm < m.upper_arm_cm);
    CHECK(m.inside_leg_cm > 70.0f);
    CHECK(m.inside_leg_cm < m.height_cm * 0.6f);

    BodyParams slim = find_preset("average_male")->params, wide = slim;
    slim.waist = -1.0f;
    wide.waist = 1.0f;
    CHECK(measure(generate(slim)).waist_cm + 5.0f < measure(generate(wide)).waist_cm);

    const std::string csv = measurements_csv(m);
    CHECK(csv.starts_with("measurement,cm\n"));
    CHECK(csv.find("\nwaist,") != std::string::npos);
    CHECK(std::count(csv.begin(), csv.end(), '\n') == int(m.rows().size()) + 1);
}

TEST_CASE("Anatomy: pose presets keep the feet planted and move the limbs they name") {
    for (const BodyParams& params : {BodyParams{}, find_preset("average_female")->params, find_preset("heavy")->params}) {
        const std::vector<Joint> rest = skeleton(params);
        const auto index = [&](std::string_view n) {
            for (std::size_t i = 0; i < rest.size(); ++i)
                if (rest[i].name == n) return i;
            FAIL("missing joint");
            return std::size_t(0);
        };
        const float foot_rest = std::min(rest[index("Foot.L")].world_position.y, rest[index("Toe.L")].world_position.y);
        REQUIRE(poses().size() == 7);
        CHECK_FALSE(pose(rest, "moonwalk"));
        for (const PoseInfo& info : poses()) {
            CAPTURE(info.id);
            const auto P = pose(rest, info.id);
            REQUIRE(P);
            REQUIRE(P->rotation.size() == rest.size());
            float low = 1e9f;
            for (std::size_t j = 0; j < rest.size(); ++j) {
                const auto& q = P->rotation[j];
                CHECK(std::abs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1.0f) < 1e-4f);
                if (rest[j].name.starts_with("Foot.") || rest[j].name.starts_with("Toe.")) low = std::min(low, P->world_position[j].y);
            }
            CHECK(std::abs(low - std::min(foot_rest, std::min(rest[index("Foot.R")].world_position.y, rest[index("Toe.R")].world_position.y))) < 1e-3f);
        }
        const auto at = [&](std::string_view id, std::string_view j) { return pose(rest, id)->world_position[index(j)]; };
        // A-pose is the rest pose.
        CHECK(std::abs(at("a_pose", "Hand.L").y - rest[index("Hand.L")].world_position.y) < 1e-4f);
        // T-pose: hands level with the shoulders, symmetric.
        CHECK(std::abs(at("t_pose", "Hand.L").y - rest[index("UpperArm.L")].world_position.y) < 0.03f);
        CHECK(std::abs(at("t_pose", "Hand.L").x + at("t_pose", "Hand.R").x) < 1e-3f);
        // Relaxed: hands below the hips' height band and close to the thighs.
        CHECK(at("relaxed", "Hand.L").y < rest[index("Hand.L")].world_position.y);
        // Stride: left foot ahead, right foot behind, hips lower than standing.
        CHECK(at("stride", "Foot.L").z > rest[index("Foot.L")].world_position.z + 0.15f);
        CHECK(at("stride", "Foot.R").z < rest[index("Foot.R")].world_position.z - 0.15f);
        CHECK(at("stride", "Hips").y < rest[index("Hips")].world_position.y);
        // Squat: hips drop below half their standing height and sit behind the feet.
        CHECK(at("squat", "Hips").y < 0.5f * rest[index("Hips")].world_position.y);
        CHECK(at("squat", "Hips").z < at("squat", "Foot.L").z);
        // Reach: right hand above the head.
        CHECK(at("reach", "Hand.R").y > at("reach", "Head").y + 0.15f);
    }
}

TEST_CASE("Anatomy: the GLB carries one clip per pose and can show a pose in its nodes") {
    const Body body = generate({});
    const auto read = [](const std::vector<std::uint8_t>& glb) {
        std::uint32_t jl = 0;
        std::memcpy(&jl, glb.data() + 12, 4);
        return json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl)).value();
    };
    const json::Value doc = read(write_glb(body, "P"));
    std::vector<std::string> names;
    for (std::size_t a = 0; a < doc["animations"].size(); ++a) names.push_back(doc["animations"][a]["name"].as_string_or(""));
    for (const char* n : {"Pose_APose", "Pose_TPose", "Pose_Relaxed", "Pose_Contrapposto", "Pose_Stride", "Pose_Squat", "Pose_Reach"})
        CHECK(std::find(names.begin(), names.end(), n) != names.end());
    CHECK_FALSE(read(write_glb(body, "P", {}, {0.6f, 0.6f, 0.6f}, false)).find("animations"));
    // Shown pose: the Hips node moves down for a squat; the inverse bind matrices are unchanged.
    const json::Value squat = read(write_glb(body, "P", {}, {0.6f, 0.6f, 0.6f}, false, "squat"));
    CHECK(squat["nodes"][2]["translation"][1].as_float() < 0.6f * doc["nodes"][2]["translation"][1].as_float());
}

TEST_CASE("Anatomy: CPU skinning reproduces the rest pose and stands posed bodies on the floor") {
    const Body body = generate({});
    std::vector<Vec3> pos, nrm;
    skin(body, *pose(body.joints, "a_pose"), pos, nrm);
    REQUIRE(pos.size() == body.positions.size());
    float err = 0;
    for (std::size_t v = 0; v < pos.size(); ++v) err = std::max(err, math::length(pos[v] - body.positions[v]));
    CHECK(err < 1e-4f);
    const auto t0 = std::chrono::steady_clock::now();
    skin(body, *pose(body.joints, "squat"), pos, nrm);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("squat skin: " << ms << " ms");
    float lo = 1e9f, hi = -1e9f;
    for (const Vec3& p : pos) lo = std::min(lo, p.y), hi = std::max(hi, p.y);
    CHECK(std::abs(lo - ymin(body)) < 0.03f); // soles stay on the floor
    CHECK(hi < 0.7f * ymax(body));           // the squat is well below standing height
    for (const Vec3& n : nrm) CHECK(std::abs(math::length(n) - 1.0f) < 1e-3f);
}

TEST_CASE("Anatomy: face sliders sculpt only the face and keep the body valid") {
    const Body base = generate(BodyParams{});
    const float top = ymax(base);
    // The neutral face is mirror-symmetric: every face vertex has a twin at -x.
    float worst = 0;
    for (const Vec3& p : base.positions) {
        if (p.y < top - 0.25f || p.z < 0.06f) continue;
        float best = 1e9f;
        for (const Vec3& q : base.positions)
            if (std::fabs(q.y - p.y) < 0.004f)
                best = std::min(best, std::fabs(q.x + p.x) + std::fabs(q.y - p.y) + std::fabs(q.z - p.z));
        worst = std::max(worst, best);
    }
    CHECK(worst < 0.004f);
    for (const ParamInfo& info : parameters()) {
        if (info.group != "Face") continue;
        for (const float x : {-1.0f, 1.0f}) {
            BodyParams p;
            p.*info.field = x;
            const Body b = generate(p);
            CAPTURE(info.id);
            CHECK(validate(b).empty());
            float moved = 0, outside = 0;
            for (std::size_t v = 0; v < b.positions.size(); ++v) {
                const Vec3 d = b.positions[v] - base.positions[v];
                const float l = std::sqrt(math::dot(d, d));
                moved = std::max(moved, l);
                if (b.positions[v].y < top - 0.30f) outside = std::max(outside, l);
            }
            CHECK(moved > 0.0005f); // every slider does something
            CHECK(moved < 0.02f);   // and stays a facial change
            CHECK(outside == 0.0f); // nothing below the head moves
        }
    }
    BodyParams nose;
    nose.nose_bridge = 1;
    float front0 = -1e9f, front1 = -1e9f;
    for (const Vec3& p : base.positions)
        if (p.y > top - 0.25f) front0 = std::max(front0, p.z);
    for (const Vec3& p : generate(nose).positions)
        if (p.y > top - 0.25f) front1 = std::max(front1, p.z);
    CHECK(front1 > front0 + 0.001f); // a higher bridge sticks out further
}

TEST_CASE("Anatomy: expression shapes are ARKit-named, mirrored and local to the face") {
    const Body b = generate(find_preset("average_female")->params);
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<Expression> shapes = expressions(b);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("anatomy: " << shapes.size() << " expression shapes in " << ms << " ms");
    REQUIRE(shapes.size() == expression_names().size());
    REQUIRE(shapes.size() == 52);
    const float top = ymax(b);
    auto find = [&](std::string_view n) -> const Expression* {
        for (const Expression& e : shapes)
            if (e.name == n) return &e;
        return nullptr;
    };
    for (const Expression& e : shapes) {
        CAPTURE(e.name);
        if (&e - shapes.data() >= 43) { // eye-look and tongueOut: the mannequin has no eyes or tongue
            CHECK(e.indices.empty());
            continue;
        }
        REQUIRE(!e.indices.empty());
        CHECK(e.indices.size() == e.position_deltas.size());
        CHECK(e.indices.size() == e.normal_deltas.size());
        CHECK(std::is_sorted(e.indices.begin(), e.indices.end()));
        float big = 0;
        for (std::size_t k = 0; k < e.indices.size(); ++k) {
            const Vec3 d = e.position_deltas[k];
            CHECK(std::isfinite(d.x + d.y + d.z));
            big = std::max(big, std::sqrt(math::dot(d, d)));
            if (big > 0) CHECK(b.positions[e.indices[k]].y > top - 0.32f);
        }
        CHECK(big > 0.001f);
        CHECK(big < 0.03f);
        // Left shapes mirror their Right twin.
        if (e.name.ends_with("Left")) {
            const std::string twin = std::string(e.name.substr(0, e.name.size() - 4)) + "Right";
            const Expression* r = find(twin);
            REQUIRE(r);
            Vec3 sl{0, 0, 0}, sr{0, 0, 0};
            for (const Vec3& d : e.position_deltas) sl = sl + d;
            for (const Vec3& d : r->position_deltas) sr = sr + d;
            CHECK(sl.x == doctest::Approx(-sr.x).epsilon(0.05).scale(1e-3));
            CHECK(sl.y == doctest::Approx(sr.y).epsilon(0.05).scale(1e-3));
            // and act on the character's left (+X): jawLeft and mouthLeft move the whole jaw or
            // mouth towards it, the others move that side.
            CHECK((e.name == "jawLeft" || e.name == "mouthLeft" ? sl.x > 0 : true));
            if (e.name == "jawLeft" || e.name == "mouthLeft") continue;
            float lx = 0;
            for (std::size_t k = 0; k < e.indices.size(); ++k)
                lx += b.positions[e.indices[k]].x * std::sqrt(math::dot(e.position_deltas[k], e.position_deltas[k]));
            CHECK(lx > 0);
        }
    }
    // jawOpen lowers the chin; the smile lifts the mouth corner.
    const Expression* jaw = find("jawOpen");
    REQUIRE(jaw);
    float drop = 0;
    for (const Vec3& d : jaw->position_deltas) drop = std::min(drop, d.y);
    CHECK(drop < -0.008f);
    std::vector<float> w(shapes.size(), 0.0f);
    std::vector<Vec3> pos, nrm;
    apply_expressions(b, shapes, w, pos, nrm);
    CHECK(pos == b.positions);
    w[std::size_t(jaw - shapes.data())] = 1.0f;
    apply_expressions(b, shapes, w, pos, nrm);
    CHECK(pos != b.positions);
    for (const Vec3& n : nrm) CHECK(std::fabs(math::dot(n, n) - 1.0f) < 1e-3f);
    // The GLB carries them as named, sparse morph targets.
    const std::vector<std::uint8_t> glb = write_glb(b, "Face", {}, {0.8f, 0.7f, 0.6f}, false);
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl));
    REQUIRE(doc);
    const json::Value& mesh = (*doc)["meshes"][0];
    CHECK(mesh["extras"]["targetNames"].size() == 43);
    CHECK(!doc->find("extensionsUsed")); // MIMIC material profiles (ADR-0619) are MIMIC-only
    CHECK(mesh["extras"]["targetNames"][16].as_string() == "jawOpen");
    const json::Value& t0j = (*doc)["accessors"][std::size_t(mesh["primitives"][0]["targets"][0]["POSITION"].as_int())];
    CHECK(t0j.find("sparse"));
    CHECK(!t0j.find("bufferView"));
    CHECK(write_glb(b, "Face", {}, {0.8f, 0.7f, 0.6f}, false, {}, false).size() < glb.size());
}

TEST_CASE("Anatomy: write_glb skips clip accessors whose bounds overflow (ADR-1415)") {
    // A clip source whose accessors wrap the old `off + stride * (count - 1) + elem` check: a 2^62
    // count (the copy buffer wrapped to 0 bytes and was then overrun), a negative byteOffset (read
    // before the binary chunk) and a zero byteStride with a huge count. Only "Good" may survive.
    const auto glb_of = [](const std::string& text, const std::vector<std::uint8_t>& bin) {
        std::string j = text;
        while (j.size() % 4) j.push_back(' ');
        std::vector<std::uint8_t> out(28 + j.size() + bin.size());
        const auto put = [&](std::size_t at, std::uint32_t v) { std::memcpy(out.data() + at, &v, 4); };
        std::memcpy(out.data(), "glTF", 4);
        put(4, 2), put(8, std::uint32_t(out.size())), put(12, std::uint32_t(j.size())), put(16, 0x4E4F534Au);
        std::memcpy(out.data() + 20, j.data(), j.size());
        put(20 + j.size(), std::uint32_t(bin.size())), put(24 + j.size(), 0x004E4942u);
        std::memcpy(out.data() + 28 + j.size(), bin.data(), bin.size());
        return out;
    };
    std::vector<std::uint8_t> bin(40, 0);
    const float keys[10] = {0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    std::memcpy(bin.data(), keys, sizeof keys);
    const std::string doc = R"({"asset":{"version":"2.0"},"nodes":[{"name":"Hips","translation":[0,1,0]}],
      "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":8},{"buffer":0,"byteOffset":8,"byteLength":32},
                     {"buffer":0,"byteOffset":-16,"byteLength":8},{"buffer":0,"byteOffset":0,"byteLength":8,"byteStride":0}],
      "accessors":[{"bufferView":0,"componentType":5126,"count":2,"type":"SCALAR"},
                   {"bufferView":1,"componentType":5126,"count":2,"type":"VEC4"},
                   {"bufferView":0,"componentType":5126,"count":4611686018427387904,"type":"SCALAR"},
                   {"bufferView":2,"componentType":5126,"count":2,"type":"SCALAR"},
                   {"bufferView":3,"componentType":5126,"count":1099511627776,"type":"SCALAR"}],
      "animations":[
        {"name":"Good","samplers":[{"input":0,"output":1}],"channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]},
        {"name":"Wrap","samplers":[{"input":2,"output":1}],"channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]},
        {"name":"Before","samplers":[{"input":3,"output":1}],"channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]},
        {"name":"Stride0","samplers":[{"input":4,"output":1}],"channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]}]})";
    const Body b = generate(find_preset("average_female")->params);
    const std::vector<std::uint8_t> glb = write_glb(b, "Clips", glb_of(doc, bin), {0.8f, 0.7f, 0.6f}, false, {}, false);
    REQUIRE(glb.size() > 20);
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    const auto out = json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl));
    REQUIRE(out);
    std::vector<std::string> names;
    if (const json::Value* anims = out->find("animations"))
        for (std::size_t i = 0; i < anims->size(); ++i) names.push_back((*anims)[i]["name"].as_string_or(""));
    CHECK(std::find(names.begin(), names.end(), "Good") != names.end());
    for (const char* bad : {"Wrap", "Before", "Stride0"}) CHECK(std::find(names.begin(), names.end(), bad) == names.end());
}
