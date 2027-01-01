// SPDX-License-Identifier: Apache-2.0
// Body shape (animation/body_shape.hpp, ADR-0352) on the starter characters: proportions change
// the skeleton, girth reaches the skinned mesh without inflating child joints, feet stay on the
// ground, and the component reaches the renderer through BodySkinComponent.
#include "doctest.h"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/body_shape.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/project/characters.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using math::Mat4;
using math::Vec3;

namespace {

std::vector<Mat4> globals(const animation::AnimationSet& set, const std::vector<animation::NodePose>& pose) {
    std::vector<Mat4> g(set.nodes.size());
    for (std::size_t i = 0; i < set.nodes.size(); ++i) {
        const auto& p = pose[i];
        const Mat4 local = Mat4::trs(p.translation, p.rotation, p.scale);
        const std::int32_t par = set.nodes[i].parent;
        g[i] = par >= 0 ? g[static_cast<std::size_t>(par)] * local : local;
    }
    return g;
}

Vec3 origin(const Mat4& m) { return {m.c[3].x, m.c[3].y, m.c[3].z}; }

std::size_t node(const animation::AnimationSet& set, const std::string& name) {
    for (std::size_t i = 0; i < set.nodes.size(); ++i)
        if (set.nodes[i].name == name) return i;
    FAIL("missing node " << name);
    return 0;
}

std::vector<animation::NodePose> rest(const animation::AnimationSet& set) {
    std::vector<animation::NodePose> p;
    for (const auto& n : set.nodes) p.push_back(n.rest);
    return p;
}

// CPU skinning of every skinned mesh of `model` (model space), with optional per-node skin scales.
std::vector<Vec3> skin_vertices(const assets::CookedModel& model, const std::vector<Mat4>& g, const std::vector<Mat4>* body,
                                std::vector<float>* dominant_joint_node = nullptr) {
    std::vector<Vec3> out;
    for (const auto& n : model.nodes) {
        if (n.skin < 0) continue;
        const auto& skin = model.skins[static_cast<std::size_t>(n.skin)];
        std::vector<Mat4> palette(skin.joints.size());
        for (std::size_t j = 0; j < skin.joints.size(); ++j) {
            const std::uint32_t nd = skin.joints[j];
            palette[j] = g[nd] * (body ? (*body)[nd] : Mat4{}) * skin.inverse_bind[j];
        }
        for (const std::uint32_t mi : n.meshes) {
            const auto& md = model.meshes[mi].data;
            if (!md.skinned()) continue;
            for (std::size_t v = 0; v < md.vertices.size(); ++v) {
                Vec3 p{};
                float best = -1;
                std::uint32_t best_node = 0;
                for (int k = 0; k < 4; ++k) {
                    const float w = md.skin[v].weights[k];
                    if (w <= 0) continue;
                    p = p + palette[md.skin[v].joints[k]].transform_point(md.vertices[v].position) * w;
                    if (w > best) {
                        best = w;
                        best_node = skin.joints[md.skin[v].joints[k]];
                    }
                }
                out.push_back(p);
                if (dominant_joint_node) dominant_joint_node->push_back(static_cast<float>(best_node));
            }
        }
    }
    return out;
}

} // namespace

TEST_CASE("body shape: presets, neutral detection and factors") {
    animation::BodyShapeComponent c;
    CHECK(animation::body_is_neutral(c));
    CHECK(animation::body_preset_names().size() >= 8);
    for (const char* name : animation::body_preset_names()) {
        animation::BodyShapeComponent p;
        CHECK(animation::apply_body_preset(p, name));
    }
    CHECK(animation::apply_body_preset(c, "average"));
    CHECK(animation::body_is_neutral(c));
    c.enabled = false;
    CHECK(animation::apply_body_preset(c, "heroic"));
    CHECK_FALSE(c.enabled); // presets keep the enabled flag
    CHECK_FALSE(animation::body_is_neutral(c));
    CHECK_FALSE(animation::apply_body_preset(c, "no such preset"));
    // Muscle thickens the upper arm, weight the waist; the head group scales uniformly.
    animation::BodyShapeComponent m;
    m.muscle = 1.0f;
    CHECK(animation::body_factors(m, animation::BodyPart::UpperArm, animation::BodyPart::None).girth > 1.15f);
    m = {};
    m.weight = 1.0f;
    CHECK(animation::body_factors(m, animation::BodyPart::Spine, animation::BodyPart::None).girth > 1.2f);
    m = {};
    m.head = 1.2f;
    CHECK(animation::body_factors(m, animation::BodyPart::None, animation::BodyPart::Head).uniform == doctest::Approx(1.2f));
    m.height = std::numeric_limits<float>::quiet_NaN(); // hostile values stay finite
    CHECK(std::isfinite(animation::body_factors(m, animation::BodyPart::UpperLeg, animation::BodyPart::None).length));
}

TEST_CASE("body shape: proportions and girth reshape every starter character") {
    for (const auto& ch : project::starter_characters()) {
        INFO(ch.id);
        auto model = assets::import_gltf_memory(project::starter_character_glb(ch), ch.model_path, {});
        REQUIRE(model.ok());
        const auto set = assets::make_animation_set(*model);
        const auto rig = animation::build_body_rig(set);
        REQUIRE(rig.valid);
        // Every limb segment found its bone axis, including the twist joints.
        for (const char* name : {"Hips", "Spine", "Chest", "Neck", "Shoulder.L", "UpperArm.L", "LowerArm.R", "UpperLeg.R",
                                 "LowerLeg.L", "UpperArmTwist.L", "LowerArmTwist.R", "UpperLegTwist.L"}) {
            INFO(name);
            CHECK(rig.joints[node(set, name)].has_axis);
        }
        CHECK(rig.joints[node(set, "Index2.L")].group == animation::BodyPart::Hand);
        CHECK(rig.joints[node(set, "Jaw")].group == animation::BodyPart::Head);
        CHECK(rig.joints[node(set, "Toe.R")].group == animation::BodyPart::Foot);

        const auto base = rest(set);
        const auto g0 = globals(set, base);
        const auto shape = [&](const animation::BodyShapeComponent& c, std::vector<Mat4>& skin) {
            auto pose = base;
            CHECK(animation::apply_body_shape(rig, set, c, pose, skin) > 40u);
            return pose;
        };
        std::vector<Mat4> skin;

        // ADR-1601: the girth across each bone, for ragdolls; 1 when neutral.
        {
            auto pose = base;
            std::vector<float> girth;
            CHECK(animation::apply_body_shape(rig, set, {}, pose, skin, nullptr, &girth) > 40u);
            REQUIRE(girth.size() == set.nodes.size());
            for (const float g : girth) CHECK(g == doctest::Approx(1.0f));
            animation::BodyShapeComponent heavy;
            heavy.weight = 1;
            heavy.height = 1.2f;
            pose = base;
            (void)animation::apply_body_shape(rig, set, heavy, pose, skin, nullptr, &girth);
            const float thigh = girth[node(set, "UpperLeg.L")];
            CHECK(thigh > 1.2f * 1.1f); // heavier and taller
            const animation::BodyFactors f = animation::body_factors(heavy, animation::BodyPart::UpperLeg, animation::BodyPart::None);
            CHECK(thigh == doctest::Approx(f.girth * f.uniform * 1.2f));
        }

        // Neutral: nothing moves, every skin matrix is the identity.
        {
            const auto g = globals(set, shape({}, skin));
            for (std::size_t i = 0; i < set.nodes.size(); ++i) CHECK(math::length(origin(g[i]) - origin(g0[i])) < 1e-5f);
            for (const auto& m : skin)
                for (int c = 0; c < 4; ++c) CHECK(std::abs(m.c[c].x + m.c[c].y + m.c[c].z + m.c[c].w - 1.0f) < 1e-5f);
        }
        const std::size_t head = node(set, "Head"), foot_l = node(set, "Foot.L"), up_l = node(set, "UpperArm.L"),
                          low_l = node(set, "LowerArm.L"), hand_l = node(set, "Hand.L"), knee = node(set, "LowerLeg.L"),
                          thigh = node(set, "UpperLeg.L");
        const float ground = origin(g0[foot_l]).y;

        // Height: the head rises in proportion and the feet stay on the ground.
        {
            animation::BodyShapeComponent c;
            c.height = 1.2f;
            const auto g = globals(set, shape(c, skin));
            const float h0 = origin(g0[head]).y, h1 = origin(g[head]).y;
            CHECK(h1 == doctest::Approx(h0 * 1.2f).epsilon(0.03));
            CHECK(std::abs(origin(g[foot_l]).y - ground * 1.2f) < 0.03f);
        }
        // Legs: shin length grows by the factor; the pelvis rises so the ankle stays put.
        {
            animation::BodyShapeComponent c;
            c.legs = 1.2f;
            const auto g = globals(set, shape(c, skin));
            const float shin0 = math::length(origin(g0[foot_l]) - origin(g0[knee]));
            const float shin1 = math::length(origin(g[foot_l]) - origin(g[knee]));
            CHECK(shin1 == doctest::Approx(shin0 * 1.2f).epsilon(0.01));
            CHECK(std::abs(origin(g[foot_l]).y - ground) < 0.04f);
            CHECK(origin(g[head]).y > origin(g0[head]).y + 0.08f);
        }
        // Arms: upper and lower arm lengthen, the shoulder joint stays.
        {
            animation::BodyShapeComponent c;
            c.arms = 1.25f;
            const auto g = globals(set, shape(c, skin));
            CHECK(math::length(origin(g[up_l]) - origin(g0[up_l])) < 1e-4f);
            const float fore0 = math::length(origin(g0[hand_l]) - origin(g0[low_l]));
            const float fore1 = math::length(origin(g[hand_l]) - origin(g[low_l]));
            CHECK(fore1 == doctest::Approx(fore0 * 1.25f).epsilon(0.01));
        }
        // Muscle: the thigh's skin scale widens across the bone and keeps its length along it; the
        // child joint (knee) does not move, so nothing below inherits the girth.
        {
            animation::BodyShapeComponent c;
            c.muscle = 1.0f;
            const auto g = globals(set, shape(c, skin));
            const Vec3 a = rig.joints[thigh].axis;
            const Vec3 side = math::normalize(math::cross(a, std::abs(a.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
            CHECK(math::length(skin[thigh].transform_vector(a)) == doctest::Approx(1.0f).epsilon(0.001));
            CHECK(math::length(skin[thigh].transform_vector(side)) > 1.1f);
            CHECK(math::length(origin(g[knee]) - origin(g0[knee])) < 1e-4f);
        }

        // The skinned mesh follows: taller overall, and muscled upper-arm vertices sit farther
        // from the bone while hand vertices keep their size.
        const auto v0 = skin_vertices(*model, g0, nullptr);
        REQUIRE(v0.size() > 1000u);
        const auto extent_y = [](const std::vector<Vec3>& v) {
            float lo = std::numeric_limits<float>::max(), hi = -lo;
            for (const Vec3& p : v) {
                lo = std::min(lo, p.y);
                hi = std::max(hi, p.y);
            }
            return std::pair{lo, hi};
        };
        {
            animation::BodyShapeComponent c;
            c.height = 1.15f;
            const auto pose = shape(c, skin);
            const auto v1 = skin_vertices(*model, globals(set, pose), &skin);
            const auto [lo0, hi0] = extent_y(v0);
            const auto [lo1, hi1] = extent_y(v1);
            CHECK((hi1 - lo1) == doctest::Approx((hi0 - lo0) * 1.15f).epsilon(0.02));
            CHECK(std::abs(lo1 - lo0 * 1.15f) < 0.02f); // soles stay at the ground
        }
        {
            animation::BodyShapeComponent c;
            c.muscle = 1.0f;
            c.weight = 0.8f;
            const auto pose = shape(c, skin);
            const auto g1 = globals(set, pose);
            std::vector<float> owner;
            const auto v1 = skin_vertices(*model, g1, &skin, &owner);
            REQUIRE(v1.size() == v0.size());
            const Vec3 s0 = origin(g0[up_l]), e0 = origin(g0[low_l]);
            const Vec3 dir = math::normalize(e0 - s0);
            const auto radius = [&](Vec3 p) {
                const Vec3 d = p - s0;
                return math::length(d - dir * math::dot(d, dir));
            };
            double r0 = 0, r1 = 0, hand0 = 0, hand1 = 0;
            const Vec3 hand_pos = origin(g0[hand_l]);
            for (std::size_t i = 0; i < v0.size(); ++i) {
                const auto nd = static_cast<std::size_t>(owner[i]);
                if (nd == up_l) {
                    r0 += radius(v0[i]);
                    r1 += radius(v1[i]);
                } else if (nd == hand_l) {
                    hand0 += math::length(v0[i] - hand_pos);
                    hand1 += math::length(v1[i] - origin(g1[hand_l]));
                }
            }
            REQUIRE(r0 > 0);
            REQUIRE(hand0 > 0);
            CHECK(r1 > r0 * 1.12);
            CHECK(hand1 == doctest::Approx(hand0).epsilon(0.03));
        }
    }
}

TEST_CASE("body shape: face width, length, jaw, chin and eye size shape the head on the skin palette (ADR-0410)") {
    animation::BodyShapeComponent face;
    face.jaw = 1.2f;
    CHECK_FALSE(animation::body_is_neutral(face));
    CHECK(animation::apply_body_preset(face, "heroic"));
    CHECK(face.jaw == doctest::Approx(1.2f)); // presets keep the face

    for (const auto& ch : project::starter_characters()) {
        INFO(ch.id);
        auto model = assets::import_gltf_memory(project::starter_character_glb(ch), ch.model_path, {});
        REQUIRE(model.ok());
        const auto set = assets::make_animation_set(*model);
        const auto rig = animation::build_body_rig(set);
        REQUIRE(rig.valid);
        const std::size_t head = node(set, "Head"), jaw = node(set, "Jaw"), eye = node(set, "Eye.L");
        CHECK(rig.joints[head].face == animation::FacePart::Head);
        CHECK(rig.joints[jaw].face == animation::FacePart::Jaw);
        CHECK(rig.joints[eye].face == animation::FacePart::Eye);
        const auto base = rest(set);
        const auto g0 = globals(set, base);
        const auto v0 = skin_vertices(*model, g0, nullptr);
        std::vector<Mat4> skin;
        const auto run = [&](const animation::BodyShapeComponent& c, std::vector<Mat4>& g, std::vector<float>& owner) {
            auto pose = base;
            animation::apply_body_shape(rig, set, c, pose, skin);
            g = globals(set, pose);
            owner.clear();
            return skin_vertices(*model, g, &skin, &owner);
        };
        // Width/height extents of the vertices one joint carries, about that joint's rest origin.
        const auto extent = [&](const std::vector<Vec3>& v, const std::vector<float>& owner, std::size_t nd, int axis) {
            float lo = std::numeric_limits<float>::max(), hi = -lo;
            for (std::size_t i = 0; i < v.size(); ++i) {
                if (static_cast<std::size_t>(owner[i]) != nd) continue;
                const float x = axis == 0 ? v[i].x : axis == 1 ? v[i].y : v[i].z;
                lo = std::min(lo, x);
                hi = std::max(hi, x);
            }
            return hi - lo;
        };
        std::vector<Mat4> g;
        std::vector<float> owner0, owner;
        const auto n0 = run({}, g, owner0);
        REQUIRE(n0.size() == v0.size());
        const float head_w0 = extent(n0, owner0, head, 0), head_h0 = extent(n0, owner0, head, 1);
        const float jaw_w0 = extent(n0, owner0, jaw, 0);
        REQUIRE(head_w0 > 0.05f);
        REQUIRE(jaw_w0 > 0.02f);
        const float eye_x0 = origin(g0[eye]).x - origin(g0[head]).x;

        // Face width widens the head and moves the eyes outward with it; height stays.
        {
            animation::BodyShapeComponent c;
            c.face_width = 1.2f;
            const auto v = run(c, g, owner);
            CHECK(extent(v, owner, head, 0) == doctest::Approx(head_w0 * 1.2f).epsilon(0.03));
            CHECK(extent(v, owner, head, 1) == doctest::Approx(head_h0).epsilon(0.01));
            CHECK(origin(g[eye]).x - origin(g[head]).x == doctest::Approx(eye_x0 * 1.2f).epsilon(0.02));
            CHECK(math::length(origin(g[head]) - origin(g0[head])) < 1e-4f);
        }
        // Face length stretches the head up; the width stays.
        {
            animation::BodyShapeComponent c;
            c.face_length = 1.15f;
            const auto v = run(c, g, owner);
            CHECK(extent(v, owner, head, 1) == doctest::Approx(head_h0 * 1.15f).epsilon(0.03));
            CHECK(extent(v, owner, head, 0) == doctest::Approx(head_w0).epsilon(0.01));
        }
        // Jaw widens the lower face; chin pushes it forward and down.
        {
            animation::BodyShapeComponent c;
            c.jaw = 1.2f;
            const auto v = run(c, g, owner);
            CHECK(extent(v, owner, jaw, 0) == doctest::Approx(jaw_w0 * 1.2f).epsilon(0.03));
            CHECK(extent(v, owner, head, 0) == doctest::Approx(head_w0).epsilon(0.01));
        }
        {
            animation::BodyShapeComponent c;
            c.chin = 1.2f;
            const auto v = run(c, g, owner);
            float low0 = std::numeric_limits<float>::max(), low1 = low0;
            for (std::size_t i = 0; i < v.size(); ++i)
                if (static_cast<std::size_t>(owner[i]) == jaw) {
                    low0 = std::min(low0, n0[i].y);
                    low1 = std::min(low1, v[i].y);
                }
            CHECK(low1 < low0 - 0.003f);
        }
        // Eye size scales the eyeball skin uniformly and leaves the socket in place.
        {
            animation::BodyShapeComponent c;
            c.eyes = 1.1f;
            run(c, g, owner);
            CHECK(math::length(skin[eye].transform_vector(Vec3{1, 0, 0})) == doctest::Approx(1.1f));
            CHECK(math::length(origin(g[eye]) - origin(g0[eye])) < 1e-4f);
            c.eyes = 9.0f; // clamped
            run(c, g, owner);
            CHECK(math::length(skin[eye].transform_vector(Vec3{0, 1, 0})) == doctest::Approx(1.15f));
        }
    }
}

TEST_CASE("body shape: the BodyShape component reaches the renderer and goes away with it") {
    const auto& mannequin_m = project::starter_characters().front();
    auto model = assets::import_gltf_memory(project::starter_character_glb(mannequin_m), mannequin_m.model_path, {});
    REQUIRE(model.ok());
    auto set = std::make_shared<animation::AnimationSet>(assets::make_animation_set(*model));
    scene::Scene s;
    animation::register_components();
    auto root = project::instantiate_starter_character(s, mannequin_m, "Mannequin M", {});
    REQUIRE(root.ok());
    Uuid uuid;
    REQUIRE(Uuid::parse(mannequin_m.uuid, uuid));
    animation::AnimationSystem sys;
    sys.add_set(uuid, set);
    auto* a = s.world().get<animation::AnimatorComponent>(*root);
    REQUIRE(a);
    a->controller.clear();
    a->clip = "Idle";
    sys.update(s, 0.0f);
    CHECK_FALSE(s.world().has<animation::BodySkinComponent>(*root));
    const auto head_y = [&] {
        std::vector<scene::Entity> stack{*root};
        while (!stack.empty()) {
            const auto e = stack.back();
            stack.pop_back();
            if (const auto* n = s.world().get<scene::Name>(e); n && n->value == "Head") return s.world_matrix(e).c[3].y;
            for (auto c : s.children(e)) stack.push_back(c);
        }
        FAIL("no Head");
        return 0.0f;
    };
    const float h0 = head_y();
    auto& b = s.world().add<animation::BodyShapeComponent>(*root);
    CHECK(animation::apply_body_preset(b, "giant"));
    sys.update(s, 1.0f / 60);
    const auto* skin = s.world().get<animation::BodySkinComponent>(*root);
    REQUIRE(skin);
    CHECK(skin->skin.size() == set->nodes.size());
    CHECK(skin->joints.size() == set->nodes.size());
    CHECK(head_y() > h0 * 1.25f);
    // Disabled: the character returns to its authored shape and the renderer data is dropped.
    s.world().get<animation::BodyShapeComponent>(*root)->enabled = false;
    sys.update(s, 1.0f / 60);
    CHECK_FALSE(s.world().has<animation::BodySkinComponent>(*root));
    CHECK(head_y() == doctest::Approx(h0).epsilon(0.01));
}
