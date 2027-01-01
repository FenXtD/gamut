// SPDX-License-Identifier: Apache-2.0
// Embodiment controller tests (ADR-1311, EXPERIMENTAL). Thresholds are measured baselines from
// docs/EMBODIMENT.md: they guard against regressions, they are not realism claims.
#include "embody_rig.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <ostream>

using namespace gamut;
using namespace gamut::embody_test;
using embody::LimbKind;
using embody::Strategy;

namespace {

enum class Drive { Passive, Powered, Embodied };

struct Rig {
    World w;
    Body b;
    embody::Controller* c{nullptr};
    explicit Rig(Drive d, embody::Profile pr = embody::human_profile(), bool quad = false) {
        b = quad ? quadruped(w.scene) : humanoid(w.scene);
        auto* rc = w.scene.world().get<physics::RagdollComponent>(b.root);
        rc->mode = d == Drive::Passive ? physics::RagdollComponent::Mode::Passive : physics::RagdollComponent::Mode::Powered;
        if (d == Drive::Embodied) c = &w.bodies.add(b.root, pr);
    }
    float head() const { return world_pos(w.scene, b["Head"]).y; }
};

// Still upright 3 s after a chest push of `impulse` N s along `dir`, applied after 1 s of standing.
bool survives_push(Drive d, float impulse, math::Vec3 dir) {
    Rig r(d);
    r.w.run(1.0f);
    r.w.physics->add_impulse(r.b["Chest"], dir * impulse);
    r.w.run(3.0f);
    return r.head() > 1.3f;
}

int first_limb(const embody::Morphology& m, LimbKind k) {
    for (std::size_t i = 0; i < m.limbs.size(); ++i)
        if (m.limbs[i].kind == k) return static_cast<int>(i);
    return -1;
}

bool all_finite(const std::vector<physics::RagdollBoneState>& bs) {
    for (const auto& s : bs) {
        const float v[] = {s.pivot.x, s.pivot.y, s.pivot.z, s.velocity.x, s.velocity.y, s.velocity.z,
                           s.rotation.x, s.rotation.y, s.rotation.z, s.rotation.w};
        for (const float x : v)
            if (!std::isfinite(x)) return false;
    }
    return true;
}

} // namespace

TEST_CASE("embody: morphology classifies a humanoid from layout, not names") {
    Rig r(Drive::Embodied);
    r.w.run(2.0f / 60.0f);
    REQUIRE(r.c->ready());
    const auto& m = r.c->morphology();
    CHECK(m.count(LimbKind::Support) == 2);
    CHECK(m.count(LimbKind::Reach) == 2);
    CHECK(m.count(LimbKind::Head) == 1);
    CHECK(m.total_mass == doctest::Approx(70.0f).epsilon(0.02));
    CHECK(m.leg_length > 0.8f);
    CHECK(m.leg_length < 1.0f);
    // Legs sit on opposite sides.
    float sides = 0;
    for (const auto& l : m.limbs)
        if (l.kind == LimbKind::Support) sides += l.side > 0 ? 1.0f : -1.0f;
    CHECK(sides == 0.0f);
}

TEST_CASE("embody: morphology classifies a quadruped with no humanoid bone names") {
    Rig r(Drive::Embodied, embody::quadruped_profile(), true);
    r.w.run(2.0f / 60.0f);
    REQUIRE(r.c->ready());
    const auto& m = r.c->morphology();
    CHECK(m.count(LimbKind::Support) == 4);
    CHECK(m.count(LimbKind::Head) == 1);
    CHECK(m.count(LimbKind::Tail) == 1);
    CHECK(m.count(LimbKind::Reach) == 0);
}

TEST_CASE("embody: an embodied humanoid stands unaided where a powered ragdoll falls") {
    Rig powered(Drive::Powered);
    powered.w.run(4.0f);
    CHECK(powered.head() < 1.0f); // baseline: motors alone cannot balance

    Rig r(Drive::Embodied);
    r.w.run(10.0f);
    CHECK(r.head() > 1.5f);
    CHECK(r.c->strategy() != Strategy::Fall);
    CHECK(r.c->strategy() != Strategy::Down);
    CHECK(r.c->telemetry().falls == 0);
    CHECK(r.c->truth().tilt < 0.15f);
    CHECK(r.c->truth().margin > 0.0f); // XCoM inside the feet
}

TEST_CASE("embody: push recovery beats the passive and powered baselines") {
    const math::Vec3 dirs[] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {-1, 0, 0}};
    for (const math::Vec3 d : dirs) {
        CAPTURE(d.x);
        CAPTURE(d.z);
        CHECK_FALSE(survives_push(Drive::Passive, 10, d));
        CHECK_FALSE(survives_push(Drive::Powered, 10, d));
        // Measured 90-120 N s (docs/EMBODIMENT.md, ADR-1323); 70 N s leaves regression headroom
        // (before load-shared stance forces the sideways pushes failed at 80-90 N s).
        CHECK(survives_push(Drive::Embodied, 70, d));
    }
}

TEST_CASE("embody: a large push makes it fall with protective reactions, then lie down") {
    Rig r(Drive::Embodied);
    r.w.run(1.0f);
    r.c->hit(*r.w.physics, static_cast<std::size_t>(r.c->bone_index(r.b["Chest"])), {0, 0, -250});
    bool fell = false, reached = false;
    for (int i = 0; i < 120 && !reached; ++i) {
        r.w.run(1.0f / 60.0f);
        if (r.c->strategy() == Strategy::Fall) {
            fell = true;
            // Arms reach forward, towards the fall.
            const auto bs = r.w.physics->ragdoll_bones(r.b.root);
            const int arm = first_limb(r.c->morphology(), LimbKind::Reach);
            const int hand = r.c->morphology().limbs[static_cast<std::size_t>(arm)].effector();
            const int upper = r.c->morphology().limbs[static_cast<std::size_t>(arm)].chain.front();
            if (bs[static_cast<std::size_t>(hand)].pivot.z < bs[static_cast<std::size_t>(upper)].pivot.z - 0.15f) reached = true;
        }
    }
    CHECK(fell);
    CHECK(reached);
    r.w.run(4.0f);
    CHECK(r.c->strategy() == Strategy::Down);
    CHECK(r.c->telemetry().falls == 1);
    CHECK(r.head() < 0.6f);
}

TEST_CASE("embody: the controller reacts only after the reflex latency") {
    embody::Profile pr = embody::human_profile();
    pr.reflex_latency = 0.1f;
    Rig r(Drive::Embodied, pr);
    r.w.run(1.0f);
    r.w.physics->add_impulse(r.b["Chest"], {0, 0, -40});
    r.w.run(3.0f / 60.0f); // 50 ms: the perceived state is still the pre-push one
    CHECK(std::abs(r.c->perception().com_velocity.z) < 0.1f);
    CHECK(std::abs(r.c->truth().com_velocity.z) > 0.3f);
    r.w.run(5.0f / 60.0f); // 133 ms: the push has been perceived
    CHECK(std::abs(r.c->perception().com_velocity.z) > 0.3f);
}

TEST_CASE("embody: a requested step lands near its target and keeps the body up") {
    Rig r(Drive::Embodied);
    r.w.run(1.0f);
    const int leg = first_limb(r.c->morphology(), LimbKind::Support);
    const auto eff = static_cast<std::size_t>(r.c->morphology().limbs[static_cast<std::size_t>(leg)].effector());
    const math::Vec3 start = r.w.physics->ragdoll_bones(r.b.root)[eff].pivot;
    const math::Vec3 target = start + math::Vec3{0, 0, -0.25f};
    REQUIRE(r.c->request_step(static_cast<std::size_t>(leg), target));
    CHECK_FALSE(r.c->request_step(static_cast<std::size_t>(leg), target)); // one at a time
    r.w.run(2.0f);
    const math::Vec3 end = r.w.physics->ragdoll_bones(r.b.root)[eff].pivot;
    CHECK(end.z < start.z - 0.15f);              // moved forward
    CHECK(std::abs(end.z - target.z) < 0.1f);    // measured overshoot ~5 cm
    CHECK(r.head() > 1.5f);
    CHECK(r.c->telemetry().total_steps >= 1);
}

TEST_CASE("embody: three-compartment fatigue stays bounded, conserves units and recovers") {
    embody::MuscleFatigue f;
    float last = f.capacity();
    for (int i = 0; i < 6000; ++i) {
        f.step(0.8f, 1.0f / 60.0f, 0.02f, 0.004f);
        CHECK(f.active >= 0.0f);
        CHECK(f.fatigued >= 0.0f);
        CHECK(f.resting >= 0.0f);
        CHECK(f.active + f.fatigued + f.resting == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(f.capacity() <= last + 1e-5f); // sustained effort never restores capacity
        last = f.capacity();
    }
    CHECK(f.capacity() < 0.6f);
    const float tired = f.capacity();
    for (int i = 0; i < 6000; ++i) f.step(0.0f, 1.0f / 60.0f, 0.02f, 0.004f);
    CHECK(f.capacity() > tired + 0.1f);
}

TEST_CASE("embody: fatigue ignores non-finite steps and bounds huge ones (ADR-1334)") {
    embody::MuscleFatigue f;
    f.step(0.8f, 1.0f, 0.02f, 0.004f);
    const embody::MuscleFatigue before = f;
    f.step(0.8f, std::numeric_limits<float>::infinity(), 0.02f, 0.004f);
    f.step(0.8f, std::numeric_limits<float>::quiet_NaN(), 0.02f, 0.004f);
    CHECK(f.active == before.active);
    CHECK(f.fatigued == before.fatigued);
    CHECK(f.resting == before.resting);
    f.step(0.8f, 1e30f, 0.02f, 0.004f); // finite but absurd: capped sub-steps, still bounded
    CHECK(std::isfinite(f.active));
    CHECK(f.active + f.fatigued + f.resting == doctest::Approx(1.0f).epsilon(1e-4));
}

TEST_CASE("embody: an injured leg carries less load and a crippled body falls") {
    Rig r(Drive::Embodied);
    r.w.run(1.0f);
    const auto& m = r.c->morphology();
    const auto& leg = m.limbs[static_cast<std::size_t>(first_limb(m, LimbKind::Support))];
    for (const int j : leg.chain) r.c->injure(static_cast<std::size_t>(j), 0.6f);
    CHECK(r.c->injury(static_cast<std::size_t>(leg.chain[0])) == doctest::Approx(0.6f));
    r.w.run(1.0f / 60.0f);
    CHECK(r.c->strength(static_cast<std::size_t>(leg.chain[0])) <= 0.5f);
    r.w.run(4.0f);
    // Survives on one weakened leg, with the body shifted over the healthy one.
    CHECK(r.head() > 1.3f);
    const auto bs = r.w.physics->ragdoll_bones(r.b.root);
    float mid = 0;
    for (const auto& l : m.limbs)
        if (l.kind == LimbKind::Support) mid += 0.5f * bs[static_cast<std::size_t>(l.effector())].pivot.x;
    const float injured_side = bs[static_cast<std::size_t>(leg.effector())].pivot.x - mid;
    const float shift = r.c->truth().com.x - mid;
    MESSAGE("antalgic COM shift " << shift << " m (injured foot at " << injured_side << ")");
    CHECK(shift * injured_side < 0.0f);
    CHECK(std::abs(shift) > 0.02f);

    for (const auto& l : m.limbs)
        if (l.kind == LimbKind::Support)
            for (const int j : l.chain) r.c->injure(static_cast<std::size_t>(j), 1.0f);
    r.w.run(4.0f);
    CHECK(r.head() < 0.8f);
    r.c->heal();
    CHECK(r.c->injury(static_cast<std::size_t>(leg.chain[0])) == 0.0f);
}

TEST_CASE("embody: a quadruped stands and survives a side push") {
    Rig r(Drive::Embodied, embody::quadruped_profile(), true);
    r.w.run(4.0f);
    const float back = world_pos(r.w.scene, r.b["Back"]).y;
    CHECK(back > 0.4f);
    CHECK(r.c->telemetry().falls == 0);
    // Measured 90 N s to the left (docs/EMBODIMENT.md, quadruped push sweep); 50 leaves headroom.
    r.w.physics->add_impulse(r.b["Back"], {50, 0, 0});
    r.w.run(3.0f);
    CHECK(world_pos(r.w.scene, r.b["Back"]).y > 0.4f);
    CHECK(r.c->telemetry().falls == 0);
}

TEST_CASE("embody: identical runs are bit-identical") {
    auto run = [] {
        Rig r(Drive::Embodied);
        r.w.run(1.0f);
        r.w.physics->add_impulse(r.b["Chest"], {0, 0, -40});
        r.w.run(2.0f);
        return r.w.physics->ragdoll_bones(r.b.root);
    };
    const auto a = run(), b = run();
    REQUIRE(a.size() == b.size());
    bool same = true;
    for (std::size_t i = 0; i < a.size(); ++i)
        same = same && std::memcmp(&a[i].pivot, &b[i].pivot, sizeof(math::Vec3)) == 0 &&
               std::memcmp(&a[i].rotation, &b[i].rotation, sizeof(math::Quat)) == 0;
    CHECK(same);
}

TEST_CASE("embody: huge and degenerate inputs keep the simulation finite") {
    Rig r(Drive::Embodied);
    r.w.run(0.5f);
    const auto chest = static_cast<std::size_t>(r.c->bone_index(r.b["Chest"]));
    r.c->hit(*r.w.physics, chest, {0, 1e5f, 1e5f});
    r.c->injure(chest, 1e9f);
    r.c->injure(chest, std::nanf(""));
    CHECK_FALSE(r.c->request_step(0, {std::nanf(""), 0, 0}));
    CHECK_FALSE(r.c->request_step(999, {}));
    r.w.run(2.0f);
    CHECK(all_finite(r.w.physics->ragdoll_bones(r.b.root)));
    CHECK(r.c->injury(chest) <= 1.0f);
}

// Measurement, not a check: GAMUT_EMBODY_SWEEP=1 prints the largest survived push per direction
// for the passive, powered and embodied bodies (docs/EMBODIMENT.md "Push recovery").
// GAMUT_EMBODY_SWEEP_NOSTEP=1 disables stepping, GAMUT_EMBODY_SWEEP_LATENCY overrides the delay.
TEST_CASE("embody: push sweep (measurement, opt-in)") {
    if (!std::getenv("GAMUT_EMBODY_SWEEP")) return;
    embody::Profile pr = embody::human_profile();
    if (std::getenv("GAMUT_EMBODY_SWEEP_NOSTEP")) pr.can_step = false;
    if (const char* l = std::getenv("GAMUT_EMBODY_SWEEP_LATENCY")) pr.reflex_latency = static_cast<float>(std::atof(l));
    const math::Vec3 dirs[] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {-1, 0, 0}};
    const char* names[] = {"forward", "backward", "left", "right"};
    for (const Drive d : {Drive::Passive, Drive::Powered, Drive::Embodied}) {
        for (int i = 0; i < 4; ++i) {
            float best = 0;
            for (float p = 10; p <= 200; p += 10) {
                Rig r(d, pr);
                r.w.run(1.0f);
                r.w.physics->add_impulse(r.b["Chest"], dirs[i] * p);
                r.w.run(3.0f);
                if (r.head() <= 1.3f) break;
                best = p;
            }
            std::printf("drive=%d %s max=%.0f N s\n", static_cast<int>(d), names[i], best);
        }
    }
}

// Measurement, not a check: GAMUT_EMBODY_SWEEP_QUAD=1 prints the largest survived push on the
// quadruped's back per direction (the back still above 0.4 m 3 s later), passive and embodied.
TEST_CASE("embody: quadruped push sweep (measurement, opt-in)") {
    if (!std::getenv("GAMUT_EMBODY_SWEEP_QUAD")) return;
    const math::Vec3 dirs[] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {-1, 0, 0}};
    const char* names[] = {"forward", "backward", "left", "right"};
    for (const Drive d : {Drive::Passive, Drive::Embodied}) {
        for (int i = 0; i < 4; ++i) {
            float best = 0, slide = 0;
            int steps = 0;
            for (float p = 10; p <= 300; p += 10) {
                Rig r(d, embody::quadruped_profile(), true);
                r.w.run(2.0f);
                const math::Vec3 start = world_pos(r.w.scene, r.b["Back"]);
                r.w.physics->add_impulse(r.b["Back"], dirs[i] * p);
                r.w.run(3.0f);
                const math::Vec3 end = world_pos(r.w.scene, r.b["Back"]);
                if (end.y <= 0.4f) break;
                best = p;
                slide = math::length(math::Vec3{end.x - start.x, 0, end.z - start.z});
                steps = r.c ? r.c->telemetry().total_steps : 0;
            }
            std::printf("quad drive=%d %s max=%.0f N s (moved %.2f m, %d steps)\n", static_cast<int>(d), names[i], best, slide, steps);
        }
    }
}

TEST_CASE("embody: get_up_after stands a fallen body back up by itself, then it balances again (ADR-1448)") {
    World w;
    Body b = humanoid(w.scene);
    embody::EmbodiedComponent ec;
    ec.get_up_after = 1.0f;
    w.scene.world().add<embody::EmbodiedComponent>(b.root, ec);
    w.run(1.0f);
    embody::Controller* c = w.bodies.find(b.root);
    REQUIRE(c);
    REQUIRE(c->ready());
    c->hit(*w.physics, static_cast<std::size_t>(c->bone_index(b["Chest"])), {0, 0, -250});
    bool down = false, rising = false;
    for (int i = 0; i < 60 * 8 && !rising; ++i) {
        w.run(1.0f / 60.0f);
        down |= c->strategy() == Strategy::Down;
        rising = c->strategy() == Strategy::GettingUp;
    }
    REQUIRE(down);
    REQUIRE(rising);
    CHECK(c->getting_up());
    CHECK(std::strcmp(embody::strategy_name(c->strategy()), "getting_up") == 0);
    CHECK(w.scene.world().get<physics::RagdollComponent>(b.root)->mode == physics::RagdollComponent::Mode::Kinematic);
    w.run(1.5f); // the 0.8 s blend ends, the ragdoll is powered again
    CHECK_FALSE(c->getting_up());
    CHECK(c->telemetry().get_ups == 1);
    CHECK(w.scene.world().get<physics::RagdollComponent>(b.root)->mode == physics::RagdollComponent::Mode::Powered);
    w.run(2.0f);
    const Strategy s = c->strategy();
    CHECK((s == Strategy::Ankle || s == Strategy::Hip || s == Strategy::Step));
    CHECK(world_pos(w.scene, b["Head"]).y > 1.5f);
    CHECK(c->telemetry().falls == 1); // the stale lying perception does not count a second fall
    // Balancing for real again: a moderate push is absorbed.
    c->hit(*w.physics, static_cast<std::size_t>(c->bone_index(b["Chest"])), {0, 0, -40});
    w.run(3.0f);
    CHECK(world_pos(w.scene, b["Head"]).y > 1.5f);
    CHECK(c->telemetry().falls == 1);
}

TEST_CASE("embody: with get_up_after 0 a fallen body stays down") {
    Rig r(Drive::Embodied);
    r.w.run(1.0f);
    r.c->hit(*r.w.physics, static_cast<std::size_t>(r.c->bone_index(r.b["Chest"])), {0, 0, -250});
    r.w.run(6.0f);
    CHECK(r.c->strategy() == Strategy::Down);
    CHECK(r.c->telemetry().get_ups == 0);
}

TEST_CASE("embody: the Embodied component round-trips through its schema") {
    embody::register_components();
    const auto* schema = scene::find_schema("Embodied");
    REQUIRE(schema);
    embody::EmbodiedComponent c;
    c.species = embody::EmbodiedComponent::Species::Quadruped;
    c.reflex_latency = 0.12f;
    c.can_step = false;
    c.fatigue_scale = 2.5f;
    c.heal_rate = 0.01f;
    c.get_up_after = 2.5f;
    c.get_up_blend = 1.2f;
    embody::EmbodiedComponent back;
    REQUIRE(schema->load(&back, schema->save(&c)).ok());
    CHECK(back == c);
    const embody::Profile p = embody::profile_for(c);
    CHECK(p.species == "quadruped");
    CHECK(p.reflex_latency == doctest::Approx(0.12f));
    CHECK_FALSE(p.can_step);
    CHECK(p.fatigue_rate == doctest::Approx(embody::quadruped_profile().fatigue_rate * 2.5f));
    CHECK(embody::profile_for({}).reflex_latency == doctest::Approx(embody::human_profile().reflex_latency));
}

TEST_CASE("embody: an Embodied component powers the ragdoll and is followed by its controller") {
    World w;
    Body b = humanoid(w.scene); // Ragdoll mode Off, as authored
    embody::EmbodiedComponent ec;
    w.scene.world().add<embody::EmbodiedComponent>(b.root, ec);
    w.run(2.0f);
    CHECK(w.scene.world().get<physics::RagdollComponent>(b.root)->mode == physics::RagdollComponent::Mode::Powered);
    REQUIRE(w.bodies.find(b.root));
    CHECK(w.bodies.find(b.root)->ready());
    CHECK(world_pos(w.scene, b["Head"]).y > 1.5f); // standing, not collapsing
    CHECK(embody::embodiment_of(w.scene) == &w.bodies);
    // Edits reach the running controller.
    w.scene.world().get<embody::EmbodiedComponent>(b.root)->can_step = false;
    w.run(1.0f / 60.0f);
    CHECK_FALSE(w.bodies.find(b.root)->profile().can_step);
    // Disabling removes the controller; the powered ragdoll then collapses on its own.
    w.scene.world().get<embody::EmbodiedComponent>(b.root)->enabled = false;
    w.run(1.0f / 60.0f);
    CHECK(w.bodies.find(b.root) == nullptr);
    w.run(3.0f);
    CHECK(world_pos(w.scene, b["Head"]).y < 1.0f);
    // Removing the component of a re-enabled body removes its controller too.
    w.scene.world().get<embody::EmbodiedComponent>(b.root)->enabled = true;
    w.run(1.0f / 60.0f);
    CHECK(w.bodies.find(b.root) != nullptr);
    w.scene.world().remove<embody::EmbodiedComponent>(b.root);
    w.run(1.0f / 60.0f);
    CHECK(w.bodies.find(b.root) == nullptr);
}

TEST_CASE("embody: the scene-bound systems find the physics world themselves") {
    scene::Scene scene;
    physics::register_components();
    auto pw = physics::PhysicsWorld::create({});
    REQUIRE(pw.ok());
    gameplay::Simulation sim(1.0f / 60.0f);
    physics::add_physics_systems(sim, *pw.value());
    embody::Embodiment bodies;
    embody::add_embody_systems(sim, bodies);
    ground(scene);
    Body b = humanoid(scene);
    scene.world().add<embody::EmbodiedComponent>(b.root, embody::EmbodiedComponent{});
    for (int i = 0; i < 120; ++i) sim.tick(scene, 1.0f / 60.0f);
    REQUIRE(bodies.find(b.root));
    CHECK(bodies.find(b.root)->ready());
    CHECK(world_pos(scene, b["Head"]).y > 1.5f);
}

TEST_CASE("embody: knees bend backwards and elbows forwards only") {
    // Limp left leg under pinned hips, pushed at the foot forwards (hyperextension) then backwards.
    // Returns the range of the knee's flexion angle in degrees (+ = foot backwards).
    auto knee_range = [](bool one_way, float& lo, float& hi) {
        World w;
        Body b = humanoid(w.scene);
        auto* knee = w.scene.world().get<physics::RagdollBoneComponent>(b["LowerLeg.L"]);
        if (!one_way) {
            // The same hinge range, centred on the rest pose (what the presets did before ADR-1322).
            knee->swing_offset = knee->swing_plane_offset = 0;
        }
        auto* rc = w.scene.world().get<physics::RagdollComponent>(b.root);
        rc->mode = physics::RagdollComponent::Mode::Powered;
        rc->pin_root = true;
        w.scene.world().get<scene::Transform>(b.root)->position = {0, 1.0f, 0}; // feet clear of the ground
        for (const char* n : {"UpperLeg.L", "LowerLeg.L", "Foot.L"})
            w.scene.world().get<physics::RagdollBoneComponent>(b[n])->strength = 0;
        auto flexion = [&] {
            const math::Vec3 hip = world_pos(w.scene, b["UpperLeg.L"]), k = world_pos(w.scene, b["LowerLeg.L"]),
                             a = world_pos(w.scene, b["Foot.L"]);
            const math::Vec3 t = math::normalize(k - hip), s = math::normalize(a - k);
            return std::atan2(math::dot(math::cross(t, s), math::Vec3{-1, 0, 0}), math::dot(t, s)) * 57.29578f;
        };
        w.run(0.1f);
        lo = 1e9f;
        hi = -1e9f;
        for (const float dir : {-1.0f, 1.0f})
            for (int i = 0; i < 60; ++i) {
                w.physics->add_impulse(b["Foot.L"], {0, 0, dir * 0.6f});
                w.run(1.0f / 60.0f);
                lo = std::min(lo, flexion());
                hi = std::max(hi, flexion());
            }
    };
    {
        World w;
        Body b = humanoid(w.scene);
        const auto* knee = w.scene.world().get<physics::RagdollBoneComponent>(b["LowerLeg.L"]);
        const auto* elbow = w.scene.world().get<physics::RagdollBoneComponent>(b["LowerArm.L"]);
        // The rig's bones have local Z lateral, so the knee hinge is the normal axis.
        CHECK(knee->swing_plane == doctest::Approx(72.0f));
        CHECK(knee->swing == doctest::Approx(5.0f));
        CHECK(std::abs(knee->swing_plane_offset) == doctest::Approx(67.0f));
        CHECK(std::abs(elbow->swing_offset) + std::abs(elbow->swing_plane_offset) == doctest::Approx(70.0f));
        // Hips: -30..110 degrees of flexion on the same axis, +-40 abduction (ADR-1323).
        const auto* hip = w.scene.world().get<physics::RagdollBoneComponent>(b["UpperLeg.L"]);
        CHECK(hip->swing_plane == doctest::Approx(70.0f));
        CHECK(std::abs(hip->swing_plane_offset) == doctest::Approx(40.0f));
        CHECK(hip->swing == doctest::Approx(40.0f));
    }
    float lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
    knee_range(false, lo0, hi0);
    knee_range(true, lo1, hi1);
    MESSAGE("knee flexion, centred limits " << lo0 << " .. " << hi0 << ", one-way " << lo1 << " .. " << hi1 << " degrees");
    CHECK(lo0 < -20.0f);  // centred: the push bends the knee far backwards
    CHECK(lo1 > -8.0f);   // one-way: at most the 5 degrees allowed plus solver give
    CHECK(hi1 > 40.0f);   // and it still flexes freely
}

TEST_CASE("embody: a stepping recovery does not launch the body off the ground") {
    // A lunge leg straightening under its drives used to lift the hips 38 cm and the feet off the
    // floor after a 90 N s forward push; vertical damping in the balance force stops it (ADR-1323).
    Rig r(Drive::Embodied);
    r.w.run(1.0f);
    const float stand = world_pos(r.w.scene, r.b["Hips"]).y;
    r.w.physics->add_impulse(r.b["Chest"], math::Vec3{0, 0, -1} * 90.0f);
    float top = stand;
    for (int i = 0; i < 180; ++i) {
        r.w.run(1.0f / 60.0f);
        top = std::max(top, world_pos(r.w.scene, r.b["Hips"]).y);
    }
    CHECK(top < stand + 0.08f);
    CHECK(r.head() > 1.3f);
}
