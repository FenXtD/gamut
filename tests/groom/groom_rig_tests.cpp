// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom hair rigs and simulation/animation blending (ADR-1916, ADR-1917), and the
// Groom component's rigs (ADR-1918).
#include "gamut/groom/component.hpp"
#include "gamut/groom/rig.hpp"
#include "gamut/groom/simulation.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <cmath>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

constexpr float kPi = 3.14159265358979f;

Surface rig_head(float r = 0.1f) {
    Surface s;
    const int rings = 32, sectors = 48;
    for (int i = 0; i <= rings; ++i) {
        const float th = kPi * static_cast<float>(i) / static_cast<float>(rings);
        for (int j = 0; j <= sectors; ++j) {
            const float ph = 2 * kPi * static_cast<float>(j) / static_cast<float>(sectors);
            const Vec3 n{std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            s.positions.push_back(n * r);
            s.normals.push_back(n);
            s.mask.push_back(n.y > 0.2f ? 1.0f : 0.0f);
        }
    }
    for (int i = 0; i < rings; ++i)
        for (int j = 0; j < sectors; ++j) {
            const auto a = static_cast<std::uint32_t>(i * (sectors + 1) + j), b = a + static_cast<std::uint32_t>(sectors + 1);
            s.indices.insert(s.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    return s;
}

Layer rig_layer(float length = 0.15f) {
    Style st = region_style(Region::Scalp);
    st.length = length;
    auto l = grow_layer(rig_head(), Region::Scalp, st, 7);
    REQUIRE(l.ok());
    return std::move(*l);
}

float dist(Vec3 a, Vec3 b) { return std::sqrt(math::dot(a - b, a - b)); }

std::vector<Vec3> rest_of(const Layer& l) {
    std::vector<Vec3> out;
    for (const Guide& g : l.guides)
        for (const Vec3& p : g.points) out.push_back(p);
    return out;
}

// Every chain's first joint turned by `angle` about +X.
std::vector<JointPose> swing(const HairRig& rig, float angle) {
    std::vector<Quat> local(rig.joints.size());
    for (std::size_t j = 0; j < rig.joints.size(); ++j)
        if (rig.joints[j].parent == kNoJoint) local[j] = rig.joints[j].rotation.conjugate() * Quat::axis_angle({1, 0, 0}, angle) * rig.joints[j].rotation;
    return forward_kinematics(rig, local);
}

} // namespace

TEST_CASE("hair rig: auto_rig builds deterministic chains that reproduce the bind pose") {
    const Layer layer = rig_layer();
    RigSpec spec;
    spec.chains = 10, spec.joints_per_chain = 5;
    auto rig = auto_rig(layer, spec);
    REQUIRE(rig.ok());
    CHECK(rig->joints.size() == 50);
    CHECK(rig->chains.size() == 10);
    CHECK(rig->influences.size() == layer.guides.size() * layer.guides[0].points.size());
    for (const JointInfluence& inf : rig->influences) {
        float sum = 0;
        for (float w : inf.weight) {
            CHECK(w >= 0.0f);
            sum += w;
        }
        CHECK(sum == doctest::Approx(1.0f).epsilon(1e-5));
    }
    auto again = auto_rig(layer, spec);
    REQUIRE(again.ok());
    for (std::size_t j = 0; j < rig->joints.size(); ++j) CHECK(rig->joints[j].position == again->joints[j].position);

    const std::vector<JointPose> bind = forward_kinematics(*rig, {});
    std::vector<Vec3> posed(rig->influences.size());
    REQUIRE(pose_guides(*rig, layer, bind, posed));
    const std::vector<Vec3> rest = rest_of(layer);
    float worst = 0;
    for (std::size_t i = 0; i < rest.size(); ++i) worst = std::max(worst, dist(rest[i], posed[i]));
    CHECK(worst < 1e-5f);
}

TEST_CASE("hair rig: posing joints bends the guides and keeps their lengths") {
    const Layer layer = rig_layer();
    auto rig = auto_rig(layer, {.chains = 8, .joints_per_chain = 6});
    REQUIRE(rig.ok());
    const std::uint32_t per = rig->points_per_guide;
    // Bend every joint of every chain by 12 degrees about X: the tips curl.
    std::vector<Quat> local(rig->joints.size(), Quat::axis_angle({1, 0, 0}, 12.0f * kPi / 180.0f));
    const std::vector<JointPose> pose = forward_kinematics(*rig, local);
    std::vector<Vec3> posed(rig->influences.size()), loose(rig->influences.size());
    REQUIRE(pose_guides(*rig, layer, pose, posed, true));
    REQUIRE(pose_guides(*rig, layer, pose, loose, false));
    float moved = 0, stretch = 0, loose_stretch = 0;
    for (std::size_t g = 0; g < layer.guides.size(); ++g) {
        const auto& pts = layer.guides[g].points;
        CHECK(dist(posed[g * per], pts[0]) < 1e-5f); // roots stay on the scalp
        moved = std::max(moved, dist(posed[g * per + per - 1], pts[per - 1]));
        for (std::uint32_t j = 1; j < per; ++j) {
            const float rl = dist(pts[j], pts[j - 1]);
            stretch = std::max(stretch, std::abs(dist(posed[g * per + j], posed[g * per + j - 1]) / rl - 1.0f));
            loose_stretch = std::max(loose_stretch, std::abs(dist(loose[g * per + j], loose[g * per + j - 1]) / rl - 1.0f));
        }
    }
    MESSAGE("tip moved " << moved << " m, stretch " << stretch << " (plain skinning " << loose_stretch << ")");
    CHECK(moved > 0.02f);
    CHECK(stretch < 1e-4f);
    CHECK(loose_stretch > stretch);
    CHECK_FALSE(pose_guides(*rig, layer, std::span<const JointPose>(pose.data(), 3), posed));
}

TEST_CASE("hair rig: bind_rig binds authored chains, one guide per chain moves rigidly") {
    Layer layer;
    layer.style = region_style(Region::Scalp);
    for (int c = 0; c < 2; ++c) {
        Guide g;
        for (int j = 0; j < 9; ++j) g.points.push_back({0.1f * static_cast<float>(c), -0.01f * static_cast<float>(j), 0});
        g.root = g.points[0];
        layer.guides.push_back(g);
    }
    HairRig rig;
    for (int c = 0; c < 2; ++c)
        for (int j = 0; j < 3; ++j)
            rig.joints.push_back({{0.1f * static_cast<float>(c), -0.04f * static_cast<float>(j), 0}, {}, j == 0 ? kNoJoint : static_cast<std::uint32_t>(rig.joints.size() - 1)});
    REQUIRE(bind_rig(rig, layer, {.chains_per_guide = 1}).ok());
    CHECK(rig.chains.size() == 2);
    // Turn chain 1's root 90 degrees about Z: guide 1 swings out rigidly, guide 0 does not move.
    std::vector<Quat> local(6);
    local[3] = Quat::axis_angle({0, 0, 1}, kPi / 2);
    const auto pose = forward_kinematics(rig, local);
    std::vector<Vec3> out(18);
    REQUIRE(pose_guides(rig, layer, pose, out));
    for (int j = 0; j < 9; ++j) {
        CHECK(dist(out[std::size_t(j)], layer.guides[0].points[std::size_t(j)]) < 1e-6f);
        const Vec3 want{0.1f + 0.01f * static_cast<float>(j), 0, 0};
        CHECK(dist(out[9 + std::size_t(j)], want) < 1e-5f);
    }
    HairRig cyclic;
    cyclic.joints.push_back({{}, {}, 0});
    CHECK_FALSE(bind_rig(cyclic, layer).ok());
}

TEST_CASE("hair animation: weight 1 follows the animation exactly under gravity and wind") {
    const Layer layer = rig_layer();
    auto rig = auto_rig(layer);
    REQUIRE(rig.ok());
    GuideSim sim;
    sim.reset(layer, Attachment{});
    SimSettings s;
    s.wind = {3, 0, 0};
    std::vector<Vec3> pose(rig->influences.size());
    const float one = 1.0f;
    float worst = 0;
    for (int f = 0; f < 90; ++f) {
        const float a = 0.4f * std::sin(static_cast<float>(f) / 60.0f * 2 * kPi);
        REQUIRE(pose_guides(*rig, layer, swing(*rig, a), pose));
        REQUIRE(sim.set_animation(pose, std::span<const float>(&one, 1)));
        sim.step(1.0f / 60.0f, Attachment{}, s);
        for (std::size_t i = 0; i < pose.size(); ++i) worst = std::max(worst, dist(sim.positions()[i], pose[i]));
    }
    MESSAGE("worst gap to the animation " << worst << " m");
    CHECK(worst < 1e-4f);
    CHECK(sim.animated());
    CHECK_FALSE(sim.set_animation(std::span<const Vec3>(pose.data(), 5)));
    const std::vector<float> bad_w(7, 1.0f);
    CHECK_FALSE(sim.set_animation(pose, bad_w));
    REQUIRE(sim.set_animation({}));
    CHECK_FALSE(sim.animated());
}

TEST_CASE("hair animation: weight 0 adds secondary motion around the animated shape") {
    const Layer layer = rig_layer();
    auto rig = auto_rig(layer);
    REQUIRE(rig.ok());
    SimSettings s;
    s.gravity = {};
    s.global_stiffness = 0.05f;
    std::vector<Vec3> pose(rig->influences.size());
    REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.5f), pose));
    GuideSim free_sim, anim_sim;
    free_sim.reset(layer, Attachment{});
    anim_sim.reset(layer, Attachment{});
    REQUIRE(anim_sim.set_animation(pose));
    for (int f = 0; f < 240; ++f) {
        free_sim.step(1.0f / 60.0f, Attachment{}, s);
        REQUIRE(anim_sim.set_animation(pose));
        anim_sim.step(1.0f / 60.0f, Attachment{}, s);
    }
    const std::vector<Vec3> rest = rest_of(layer);
    float to_pose = 0, free_to_rest = 0, pose_to_rest = 0;
    for (std::size_t i = 0; i < pose.size(); ++i) {
        to_pose = std::max(to_pose, dist(anim_sim.positions()[i], pose[i]));
        free_to_rest = std::max(free_to_rest, dist(free_sim.positions()[i], rest[i]));
        pose_to_rest = std::max(pose_to_rest, dist(pose[i], rest[i]));
    }
    MESSAGE("settled " << to_pose << " m from the animation, which is " << pose_to_rest << " m from rest");
    CHECK(pose_to_rest > 0.05f);
    CHECK(to_pose < 0.05f * pose_to_rest);
    CHECK(free_to_rest < 1e-3f);
}

TEST_CASE("hair animation: partial pins do not depend on the frame rate and hand over without a pop") {
    const Layer layer = rig_layer();
    auto rig = auto_rig(layer);
    REQUIRE(rig.ok());
    std::vector<Vec3> pose(rig->influences.size());
    REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.6f), pose));
    const std::vector<float> w = ramp_weights(layer, 0.4f, 0.0f);
    CHECK(w.size() == pose.size());
    CHECK(w[1] > w[rig->points_per_guide - 2]);
    // The pin is a rate per 1/120 s, compounded for the substep: with the pin the only pull (no
    // gravity or shape stiffness), one substep per 1/60 s (the half simulation LOD) and four close
    // the same share of the gap in 0.25 s.
    const auto run = [&](std::uint32_t substeps) {
        GuideSim sim;
        sim.reset(layer, Attachment{});
        SimSettings s;
        s.substeps = substeps;
        s.gravity = {}, s.global_stiffness = 0, s.local_stiffness = 0, s.follow = 0;
        for (int f = 0; f < 15; ++f) {
            REQUIRE(sim.set_animation(pose, w));
            sim.step(1.0f / 60.0f, Attachment{}, s);
        }
        return std::vector<Vec3>(sim.positions().begin(), sim.positions().end());
    };
    const auto a = run(1), b = run(4);
    const std::vector<Vec3> rest = rest_of(layer);
    float gap = 0, travel = 0;
    for (std::size_t i = 0; i < a.size(); ++i) gap = std::max(gap, dist(a[i], b[i])), travel = std::max(travel, dist(b[i], rest[i]));
    MESSAGE("1 vs 4 substeps after 0.25 s: " << gap << " m apart, " << travel << " m travelled");
    CHECK(gap < 0.15f * travel); // 13% measured: the length constraints act between the pins

    // Pinned fully while the animation swings, then released: the first free frame moves the
    // hair no further than the animation was moving it.
    GuideSim sim;
    sim.reset(layer, Attachment{});
    SimSettings s;
    const float one = 1.0f;
    std::vector<Vec3> last;
    float anim_step = 0;
    for (int f = 0; f < 60; ++f) {
        REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.01f * static_cast<float>(f)), pose));
        REQUIRE(sim.set_animation(pose, std::span<const float>(&one, 1)));
        const std::vector<Vec3> before(sim.positions().begin(), sim.positions().end());
        sim.step(1.0f / 60.0f, Attachment{}, s);
        anim_step = 0;
        for (std::size_t i = 0; i < pose.size(); ++i) anim_step = std::max(anim_step, dist(sim.positions()[i], before[i]));
    }
    last.assign(sim.positions().begin(), sim.positions().end());
    REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.6f), pose));
    REQUIRE(sim.set_animation(pose)); // weight 0 from now on
    sim.step(1.0f / 60.0f, Attachment{}, s);
    float jump = 0;
    for (std::size_t i = 0; i < last.size(); ++i) jump = std::max(jump, dist(sim.positions()[i], last[i]));
    MESSAGE("animated step " << anim_step << " m, first released step " << jump << " m");
    CHECK(jump < 2.0f * anim_step + 1e-3f);
}

TEST_CASE("hair animation: kinematic layers and snaps follow the animation; settle_rest keeps it") {
    const Layer layer = rig_layer();
    auto rig = auto_rig(layer);
    REQUIRE(rig.ok());
    std::vector<Vec3> pose(rig->influences.size());
    REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.3f), pose));
    GuideSim sim;
    sim.reset(layer, Attachment{});
    REQUIRE(sim.set_animation(pose));
    sim.settle_rest(SimSettings{});
    CHECK(sim.animated());
    float snapped = 0;
    for (std::size_t i = 0; i < pose.size(); ++i) snapped = std::max(snapped, dist(sim.positions()[i], pose[i]));
    CHECK(snapped < 1e-5f);
    SimSettings k;
    k.kinematic = true, k.rest_blend = 0;
    sim.step(1.0f / 60.0f, Attachment{}, k);
    float kin = 0;
    for (std::size_t i = 0; i < pose.size(); ++i) kin = std::max(kin, dist(sim.positions()[i], pose[i]));
    CHECK(kin < 1e-5f);
}

TEST_CASE("hair animation: Cosserat rods take the animated rest shape and the pins") {
    const Layer layer = rig_layer();
    auto rig = auto_rig(layer);
    REQUIRE(rig.ok());
    std::vector<Vec3> pose(rig->influences.size());
    REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.5f), pose));
    const std::vector<Vec3> rest = rest_of(layer);
    // Without gravity the rods' equilibrium is their rest shape: the animated pose with weight 0.
    SimSettings s;
    s.solver = Solver::Rods;
    s.gravity = {};
    s.rods.thickness_scale = 3.0f;
    GuideSim sim;
    sim.reset(layer, Attachment{});
    for (int f = 0; f < 10; ++f) sim.step(1.0f / 60.0f, Attachment{}, s); // live rods at rest
    float first = 0;
    for (int f = 0; f < 240; ++f) {
        REQUIRE(sim.set_animation(pose));
        if (f == 1)
            for (std::size_t i = 0; i < pose.size(); ++i) first = std::max(first, dist(sim.positions()[i], rest[i]));
        sim.step(1.0f / 60.0f, Attachment{}, s);
    }
    float to_pose = 0, pose_to_rest = 0;
    for (std::size_t i = 0; i < pose.size(); ++i) {
        to_pose = std::max(to_pose, dist(sim.positions()[i], pose[i]));
        pose_to_rest = std::max(pose_to_rest, dist(pose[i], rest[i]));
    }
    MESSAGE("rods settled " << to_pose << " m from the animation, which is " << pose_to_rest << " m from rest; first frame moved " << first << " m");
    CHECK(first < 0.5f * pose_to_rest); // they move there, they do not snap
    CHECK(to_pose < 0.05f * pose_to_rest);
    // Ending the animation brings them back to the groomed shape.
    REQUIRE(sim.set_animation({}));
    for (int f = 0; f < 240; ++f) sim.step(1.0f / 60.0f, Attachment{}, s);
    float back = 0;
    for (std::size_t i = 0; i < rest.size(); ++i) back = std::max(back, dist(sim.positions()[i], rest[i]));
    MESSAGE("back to " << back << " m from rest");
    CHECK(back < 0.05f * pose_to_rest);

    // Weight 1 under gravity and wind follows a swinging animation.
    GuideSim pinned;
    pinned.reset(layer, Attachment{});
    SimSettings g;
    g.solver = Solver::Rods;
    g.wind = {3, 0, 0};
    const float one = 1.0f;
    float worst = 0;
    for (int f = 0; f < 60; ++f) {
        REQUIRE(pose_guides(*rig, layer, swing(*rig, 0.4f * std::sin(static_cast<float>(f) / 60.0f * 2 * kPi)), pose));
        REQUIRE(pinned.set_animation(pose, std::span<const float>(&one, 1)));
        pinned.step(1.0f / 60.0f, Attachment{}, g);
        for (std::size_t i = 0; i < pose.size(); ++i) worst = std::max(worst, dist(pinned.positions()[i], pose[i]));
    }
    MESSAGE("pinned rods: worst gap " << worst << " m");
    CHECK(worst < 1e-4f);
}

// ADR-1918: the Groom component's rigs.
TEST_CASE("hair rig component: live fields do not regrow the groom") {
    GroomComponent a;
    GroomComponent b = a;
    b.wind = {3, 0, 0}, b.wind_eddy = 0.1f, b.volume = 0.2f, b.quality = 2, b.sim_pixels = 3, b.roughness = 0.5f;
    b.shift = 0.1f, b.scatter = 0.2f, b.animation_root = 0.5f, b.animation_tip = 0.5f, b.rig_sway = 0.4f;
    b.rig_sway_rate = 2, b.rig_bend = {0.3f, 0, 0};
    CHECK(same_build(a, b));
    CHECK_FALSE(a == b);
    // Studio's inspector and Luau's entity:set("Groom", {...}) reach the fields by name.
    register_components();
    const auto* schema = scene::find_schema("Groom");
    REQUIRE(schema);
    for (const char* f : {"rig", "rig_chains", "rig_joints", "rig_bones", "animation_root", "animation_tip", "rig_sway",
                          "rig_sway_rate", "rig_bend"})
        CHECK(schema->field(f));
    for (const auto edit : {+[](GroomComponent& c) { c.seed = 9; }, +[](GroomComponent& c) { c.rig = HairRigSource::Auto; },
                            +[](GroomComponent& c) { c.rig_chains = 3; }, +[](GroomComponent& c) { c.rig_bones = "pony"; },
                            +[](GroomComponent& c) { c.stiffness = 2; }, +[](GroomComponent& c) { c.gravity = 0.5f; },
                            +[](GroomComponent& c) { c.solver = Solver::Rods; }}) {
        GroomComponent d = a;
        edit(d);
        CHECK_FALSE(same_build(a, d));
    }
}

TEST_CASE("hair rig component: which layers get a rig") {
    GroomComponent c;
    c.regions = "scalp, eyebrows, beard";
    const Groom g = build_component_groom(c);
    REQUIRE(g.layers.size() == 3);
    for (const Layer& l : g.layers) CHECK_FALSE(rigs_layer(c, l));
    c.rig = HairRigSource::Auto;
    for (const Layer& l : g.layers) CHECK(rigs_layer(c, l) == (l.region != Region::Eyebrows));
    c.rig = HairRigSource::Skeleton;
    for (const Layer& l : g.layers) CHECK(rigs_layer(c, l) == (l.region == Region::Scalp));
    c.simulate = false;
    for (const Layer& l : g.layers) CHECK_FALSE(rigs_layer(c, l));
}

TEST_CASE("hair rig component: auto rig bends and sways the simulated hair") {
    GroomComponent c;
    c.regions = "scalp";
    c.rig = HairRigSource::Auto;
    c.rig_chains = 8, c.rig_joints = 5;
    const Groom g = build_component_groom(c);
    REQUIRE(!g.layers.empty());
    const Layer& layer = g.layers[0];
    auto built = build_component_rig(c, layer);
    REQUIRE(built);
    ComponentRig r = std::move(*built);
    CHECK(r.rig.chains.size() == 8);
    GuideSim sim;
    sim.reset(layer, Attachment{});
    // Nothing to pose: no animation.
    CHECK_FALSE(animate_component_rig(r, c, layer, 0.0f, sim));
    CHECK_FALSE(sim.animated());
    // A bend, pinned all the way: the hair takes the bent pose.
    c.rig_bend = {0.8f, 0, 0};
    c.animation_tip = 1.0f;
    SimSettings s;
    for (int f = 0; f < 30; ++f) {
        REQUIRE(animate_component_rig(r, c, layer, static_cast<float>(f) / 60, sim));
        sim.step(1.0f / 60, Attachment{}, s);
    }
    const auto rest = guide_points(layer);
    float gap = 0, moved = 0;
    for (std::size_t i = 0; i < rest.size(); ++i) {
        gap = std::max(gap, math::length(sim.positions()[i] - r.pose[i]));
        moved = std::max(moved, math::length(r.pose[i] - rest[i]));
    }
    MESSAGE("bend 0.8 rad: tips moved " << moved << " m, simulation " << gap << " m from it");
    CHECK(gap < 1e-4f);
    CHECK(moved > 0.03f);
    // Pins follow the fields live: tips free now.
    c.animation_tip = 0.0f;
    REQUIRE(animate_component_rig(r, c, layer, 0.5f, sim));
    CHECK(r.weights_tip == 0.0f);
    CHECK(r.weights.back() < 0.05f);
    CHECK(r.weights.front() > 0.95f);
    // Sway: half a period apart the pose swings the other way; chains are out of phase.
    c.rig_bend = {};
    c.rig_sway = 0.5f, c.rig_sway_rate = 1.0f;
    REQUIRE(animate_component_rig(r, c, layer, 0.25f, sim));
    const auto a = r.pose;
    REQUIRE(animate_component_rig(r, c, layer, 0.75f, sim));
    const auto b = r.pose;
    REQUIRE(animate_component_rig(r, c, layer, 0.25f, sim));
    float swing = 0, repeat = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        swing = std::max(swing, math::length(a[i] - b[i]));
        repeat = std::max(repeat, math::length(a[i] - r.pose[i]));
    }
    MESSAGE("sway 0.5 rad: tips swing " << swing << " m between half periods");
    CHECK(swing > 0.03f);
    CHECK(repeat == 0.0f); // deterministic in time
    // Stopping both clears the animation.
    c.rig_sway = 0;
    CHECK_FALSE(animate_component_rig(r, c, layer, 1.0f, sim));
    CHECK_FALSE(sim.animated());
}

TEST_CASE("hair rig component: skeleton bones drive the scalp") {
    GroomComponent c;
    c.regions = "scalp";
    c.rig = HairRigSource::Skeleton;
    const Groom g = build_component_groom(c);
    const Layer& layer = g.layers[0];
    CHECK_FALSE(build_component_rig(c, layer)); // no bones
    // Bones as a DCC tool would author them: here, the chains of an auto rig.
    auto ref = auto_rig(layer, RigSpec{.chains = 6, .joints_per_chain = 4});
    REQUIRE(ref);
    auto built = build_component_rig(c, layer, ref->joints);
    REQUIRE(built);
    ComponentRig r = std::move(*built);
    CHECK(r.skeleton);
    std::vector<Quat> local(ref->joints.size(), Quat::axis_angle({0, 0, 1}, 0.2f));
    const auto pose = forward_kinematics(r.rig, local);
    std::vector<Vec3> expect(r.pose.size());
    REQUIRE(pose_guides(r.rig, layer, pose, expect));
    GuideSim sim;
    sim.reset(layer, Attachment{});
    CHECK_FALSE(animate_component_rig(r, c, layer, 0.0f, sim)); // bones not posed this frame
    REQUIRE(animate_component_rig(r, c, layer, 0.0f, sim, pose));
    CHECK(sim.animated());
    float d = 0, moved = 0;
    const auto rest = guide_points(layer);
    for (std::size_t i = 0; i < expect.size(); ++i) {
        d = std::max(d, math::length(r.pose[i] - expect[i]));
        moved = std::max(moved, math::length(expect[i] - rest[i]));
    }
    CHECK(d == 0.0f);
    CHECK(moved > 0.01f);
}
