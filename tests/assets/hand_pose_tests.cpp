// SPDX-License-Identifier: Apache-2.0
// Hand poses (animation/hand_pose.hpp) on the starter characters: the derived curl axes agree
// with the authored clips, fists close toward the palm, spread fans the fingers, both hands mirror.
#include "doctest.h"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/hand_pose.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/project/characters.hpp"

#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using math::Vec3;

namespace {

std::vector<Vec3> model_positions(const animation::AnimationSet& set, const std::vector<animation::NodePose>& pose) {
    std::vector<Vec3> pos(set.nodes.size()), scl(set.nodes.size());
    std::vector<math::Quat> rot(set.nodes.size());
    for (std::size_t i = 0; i < set.nodes.size(); ++i) {
        const auto& p = pose[i];
        const std::int32_t par = set.nodes[i].parent;
        if (par >= 0) {
            const auto q = static_cast<std::size_t>(par);
            pos[i] = pos[q] + rot[q].rotate(scl[q] * p.translation);
            rot[i] = math::normalize(rot[q] * p.rotation);
            scl[i] = scl[q] * p.scale;
        } else {
            pos[i] = p.translation;
            rot[i] = p.rotation;
            scl[i] = p.scale;
        }
    }
    return pos;
}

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

} // namespace

TEST_CASE("hand poses: presets bend every starter character's fingers the way its clips do") {
    CHECK(animation::hand_preset("fist").has_value());
    CHECK(animation::hand_preset("point").has_value());
    CHECK_FALSE(animation::hand_preset("custom").has_value());
    CHECK_FALSE(animation::hand_preset("none").has_value());
    CHECK(animation::hand_preset_names().size() >= 10);
    for (const char* name : animation::hand_preset_names()) CHECK(animation::hand_preset(name).has_value());

    for (const auto& c : project::starter_characters()) {
        INFO(c.id);
        auto model = assets::import_gltf_memory(project::starter_character_glb(c), c.model_path, {});
        REQUIRE(model.ok());
        const auto set = assets::make_animation_set(*model);
        const auto rig = animation::build_hand_rig(set);
        REQUIRE(rig.hands[0].valid);
        REQUIRE(rig.hands[1].valid);

        const auto base = rest(set);
        const auto p0 = model_positions(set, base);
        for (int side = 0; side < 2; ++side) {
            const std::string t = side == 0 ? ".L" : ".R";
            INFO(t);
            const std::size_t hand = node(set, "Hand" + t), mid1 = node(set, "Middle1" + t);
            const Vec3 palm_centre = (p0[hand] + p0[mid1]) * 0.5f;
            // A light custom curl moves the index fingertip joint the same way the authored Idle
            // clip's relaxed curl does (the pipeline bends toward the palm).
            const std::int32_t idle = set.find_clip("Idle");
            REQUIRE(idle >= 0);
            auto idle_pose = base;
            animation::sample(set.clips[static_cast<std::size_t>(idle)], 0.0f, idle_pose);
            // Compare finger motion only: keep the rest pose above the hand.
            for (std::size_t i = 0; i < set.nodes.size(); ++i)
                if (set.nodes[i].name.find("Index") != 0 && set.nodes[i].name.find("Middle") != 0) idle_pose[i] = base[i];
            const auto pi = model_positions(set, idle_pose);
            animation::HandShape light;
            light.curl = {0.0f, 0.2f, 0.2f, 0.0f, 0.0f};
            auto curled = base;
            CHECK(animation::apply_hand_shape(rig, set, side, light, 1.0f, curled) == 15);
            const auto pc = model_positions(set, curled);
            for (const char* f : {"Index3", "Middle3"}) {
                const std::size_t tip = node(set, std::string(f) + t);
                const Vec3 authored = pi[tip] - p0[tip], ours = pc[tip] - p0[tip];
                INFO(f);
                REQUIRE(math::length(authored) > 1e-4f);
                CHECK(math::dot(math::normalize(authored), math::normalize(ours)) > 0.6f);
            }
            // A fist brings every fingertip joint well toward the palm; open leaves the rest pose.
            auto fist = base;
            (void)animation::apply_hand_shape(rig, set, side, *animation::hand_preset("fist"), 1.0f, fist);
            const auto pf = model_positions(set, fist);
            for (const char* f : {"Index3", "Middle3", "Ring3", "Pinky3"}) {
                const std::size_t tip = node(set, std::string(f) + t);
                INFO(f);
                CHECK(math::length(pf[tip] - palm_centre) < 0.75f * math::length(p0[tip] - palm_centre));
            }
            auto open = base;
            (void)animation::apply_hand_shape(rig, set, side, *animation::hand_preset("open"), 1.0f, open);
            for (std::size_t i = 0; i < open.size(); ++i) {
                CHECK(open[i].rotation.w == doctest::Approx(base[i].rotation.w).epsilon(1e-4));
            }
            // Spread fans the index and little fingers apart.
            auto spread = base;
            (void)animation::apply_hand_shape(rig, set, side, *animation::hand_preset("spread"), 1.0f, spread);
            const auto ps = model_positions(set, spread);
            const std::size_t i3 = node(set, "Index3" + t), k3 = node(set, "Pinky3" + t);
            CHECK(math::length(ps[i3] - ps[k3]) > math::length(p0[i3] - p0[k3]) + 0.01f);
            // Weight 0 leaves the pose alone; weight 0.5 lands between.
            auto none = base;
            CHECK(animation::apply_hand_shape(rig, set, side, *animation::hand_preset("fist"), 0.0f, none) == 0);
            auto half = base;
            (void)animation::apply_hand_shape(rig, set, side, *animation::hand_preset("fist"), 0.5f, half);
            const auto ph = model_positions(set, half);
            const std::size_t m3 = node(set, "Middle3" + t);
            const float dh = math::length(ph[m3] - palm_centre);
            CHECK(dh < math::length(p0[m3] - palm_centre));
            CHECK(dh > math::length(pf[m3] - palm_centre));
        }
        // Both hands mirror (the rigs are symmetric about X = 0).
        auto both = base;
        (void)animation::apply_hand_shape(rig, set, 0, *animation::hand_preset("point"), 1.0f, both);
        (void)animation::apply_hand_shape(rig, set, 1, *animation::hand_preset("point"), 1.0f, both);
        const auto pb = model_positions(set, both);
        for (const char* f : {"Thumb3", "Index3", "Middle3", "Pinky3"}) {
            const Vec3 l = pb[node(set, std::string(f) + ".L")], r = pb[node(set, std::string(f) + ".R")];
            INFO(f);
            CHECK(l.x == doctest::Approx(-r.x).epsilon(0.02));
            CHECK(l.y == doctest::Approx(r.y).epsilon(0.02));
            CHECK(l.z == doctest::Approx(r.z).epsilon(0.02));
        }
    }
}

TEST_CASE("hand poses: the HandPose component drives an Animator's fingers and eases between presets") {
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
    const auto find = [&](std::string_view name) {
        scene::Entity out;
        std::vector<scene::Entity> stack{*root};
        while (!stack.empty()) {
            const auto e = stack.back();
            stack.pop_back();
            if (const auto* n = s.world().get<scene::Name>(e); n && n->value == name) out = e;
            for (auto c : s.children(e)) stack.push_back(c);
        }
        return out;
    };
    const scene::Entity tip = find("Index3.R"), hand = find("Hand.R");
    REQUIRE(!tip.is_null());
    REQUIRE(!hand.is_null());
    const auto dist = [&] {
        const auto pt = s.world_matrix(tip), ph = s.world_matrix(hand);
        return math::length(Vec3{pt.c[3].x, pt.c[3].y, pt.c[3].z} - Vec3{ph.c[3].x, ph.c[3].y, ph.c[3].z});
    };
    const float idle = dist();
    auto& hp = s.world().add<animation::HandPoseComponent>(*root);
    hp.left = "none";
    hp.right = "fist";
    hp.transition = 0.0f;
    sys.update(s, 1.0f / 60);
    const float fist = dist();
    CHECK(fist < idle - 0.02f);
    // A transition eases: one short step from a fist toward open lands in between.
    s.world().get<animation::HandPoseComponent>(*root)->transition = 0.2f;
    s.world().get<animation::HandPoseComponent>(*root)->right = "open";
    sys.update(s, 0.05f);
    const float mid = dist();
    CHECK(mid > fist);
    for (int i = 0; i < 60; ++i) sys.update(s, 1.0f / 60);
    CHECK(dist() > mid);
    CHECK(dist() >= idle - 0.002f); // open is straighter than the relaxed idle curl
    // "none" hands back to the clip.
    s.world().get<animation::HandPoseComponent>(*root)->right = "none";
    sys.update(s, 1.0f / 60);
    CHECK(dist() == doctest::Approx(idle).epsilon(0.02));
}
