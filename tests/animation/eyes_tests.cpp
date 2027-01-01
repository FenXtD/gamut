// SPDX-License-Identifier: Apache-2.0
// Eyes (ADR-0362): blink schedule, saccade models, gaze with convergence, head follow, lids
// and handing the face back.
#include "gamut/animation/animation.hpp"
#include "gamut/animation/eyes.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using math::Quat;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

// Character (faces +Z) -> Neck -> Head -> Eye.L / Eye.R, and a face mesh with lid targets.
struct Rig {
    Scene scene;
    Entity character, neck, head, eye_l, eye_r, face;
    Uuid model = Uuid::generate();
    AnimationSystem system;
    Rig() {
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Face", .parent = -1, .rest = {}});
        const std::vector<std::string> names{"eyeBlink_L", "eyeBlink_R", "eyeWide_L", "eyeWide_R", "jawOpen"};
        set->mesh_morphs.push_back({.names = names, .defaults = std::vector<float>(names.size(), 0.0f)});
        system.add_set(model, set);
        character = scene.create("Character");
        neck = scene.create("Neck", character);
        head = scene.create("Head", neck);
        eye_l = scene.create("Eye.L", head);
        eye_r = scene.create("Eye.R", head);
        face = scene.create("Face", head);
        place(neck, {0, 1.5f, 0});
        place(head, {0, 0.1f, 0});
        place(eye_l, {0.032f, 0.08f, 0.09f});
        place(eye_r, {-0.032f, 0.08f, 0.09f});
        scene.world().add<scene::MeshRendererComponent>(face).mesh_asset = model;
    }
    void place(Entity e, Vec3 p) { scene.world().get<scene::Transform>(e)->position = p; }
    // Components move when the system adds its state: fetch, never hold across updates.
    EyesComponent& eyes() {
        if (auto* c = scene.world().get<EyesComponent>(character)) return *c;
        return scene.world().add<EyesComponent>(character);
    }
    Vec3 forward(Entity e) {
        Vec3 t, s;
        Quat r;
        math::decompose(scene.world_matrix(e), t, r, s);
        return r.rotate(Vec3{0, 0, 1});
    }
    void run(float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i) system.update(scene, 1.0f / 60.0f);
    }
    float w(std::string_view name) { return system.morph_weight(scene, face, name).value_or(-1.0f); }
};

} // namespace

TEST_CASE("eyes: blink profile, saccade main sequence and minimum jerk") {
    CHECK(blink_profile(0.0f) == 0.0f);
    CHECK(blink_profile(1.0f) == 0.0f);
    CHECK(blink_profile(0.35f) == doctest::Approx(1.0f));
    CHECK(blink_profile(0.1f) > 0.3f);              // closes fast
    CHECK(blink_profile(0.7f) > blink_profile(0.9f)); // opens more slowly
    CHECK(saccade_duration(10.0f) == doctest::Approx(0.043f));
    CHECK(saccade_duration(40.0f) > saccade_duration(5.0f));
    CHECK(saccade_duration(1000.0f) <= 0.25f);
    CHECK(minimum_jerk(0.0f) == 0.0f);
    CHECK(minimum_jerk(0.5f) == doctest::Approx(0.5f));
    CHECK(minimum_jerk(1.0f) == doctest::Approx(1.0f));
}

TEST_CASE("eyes: blinks are irregular, with partial and double blinks") {
    EyesComponent c;
    c.partial_blinks = 0.2f;
    c.double_blinks = 0.1f;
    BlinkTimer t;
    t.rng = 12345;
    const float dt = 1.0f / 60.0f;
    std::vector<float> starts, peaks;
    bool closed = false;
    float peak = 0;
    for (int i = 0; i < 60 * 600; ++i) {
        const float v = step_blink(t, c, dt);
        if (v > 0 && !closed) {
            closed = true;
            starts.push_back(static_cast<float>(i) * dt);
            peak = 0;
        }
        if (closed) peak = std::max(peak, v);
        if (v == 0 && closed) {
            closed = false;
            peaks.push_back(peak);
        }
    }
    // 17 a minute for ten minutes, within a loose band.
    CHECK(t.count > 120);
    CHECK(t.count < 240);
    std::vector<float> gaps;
    for (std::size_t i = 1; i < starts.size(); ++i) gaps.push_back(starts[i] - starts[i - 1]);
    float mean = 0;
    for (const float g : gaps) mean += g;
    mean /= static_cast<float>(gaps.size());
    float var = 0;
    for (const float g : gaps) var += (g - mean) * (g - mean);
    const float cv = std::sqrt(var / static_cast<float>(gaps.size())) / mean;
    CHECK(cv > 0.3f); // not a metronome
    CHECK(std::any_of(gaps.begin(), gaps.end(), [](float g) { return g < 0.45f; })); // double blinks
    CHECK(std::any_of(peaks.begin(), peaks.end(), [](float p) { return p < 0.85f; })); // partial blinks
    CHECK(std::count_if(peaks.begin(), peaks.end(), [](float p) { return p > 0.95f; }) > static_cast<long>(peaks.size() / 2));
    // A forced blink starts at once; turning blinking off stops it.
    BlinkTimer f;
    f.wait = 100;
    f.phase = -1;
    step_blink(f, c, dt, true);
    CHECK(f.count == 1);
    c.blink = false;
    CHECK(step_blink(f, c, dt) == 0.0f);
}

TEST_CASE("eyes: gaze follows a target with saccades, the head follows part way, eyes converge") {
    register_components();
    Rig r;
    r.eyes();
    r.eyes().wander = 0;
    r.eyes().micro_saccades = false;
    r.eyes().blink = false;
    r.eyes().gaze_aversion = 0; // hold the gaze for the aim checks (aversion: ADR-0408)
    const Entity target = r.scene.create("Target");
    r.place(target, {2.0f, 1.7f, 2.0f}); // ahead and to the character's left (+X)
    r.eyes().target = r.scene.uuid(target);
    r.run(1.5f);
    const EyesStatus s = eyes_status(r.scene, r.character);
    CHECK(s.active);
    CHECK_FALSE(s.saccade);
    const Vec3 eye = r.forward(r.eye_l), head = r.forward(r.head);
    const Vec3 to = math::normalize(Vec3{2.0f, 1.7f, 2.0f} - r.scene.world_matrix(r.eye_l).transform_point({}));
    CHECK(math::dot(eye, to) > 0.995f); // on target
    CHECK(head.x > 0.1f);               // the head turned toward it...
    CHECK(head.x < eye.x);              // ...less than the eyes
    CHECK(s.yaw > 0.0f);

    // A near target straight ahead: the eyes turn inward toward each other.
    r.place(target, {0.0f, 1.68f, 0.35f});
    r.run(1.0f);
    CHECK(r.forward(r.eye_l).x < -0.02f);
    CHECK(r.forward(r.eye_r).x > 0.02f);

    // A jump starts a new saccade that lands within a fraction of a second.
    const std::uint32_t before = eyes_status(r.scene, r.character).saccades;
    r.place(target, {-2.0f, 1.6f, 2.0f});
    r.system.update(r.scene, 1.0f / 60.0f);
    CHECK(eyes_status(r.scene, r.character).saccades == before + 1);
    CHECK(r.system.stats().eyes.characters == 1);
    r.run(0.15f);
    CHECK(r.forward(r.eye_l).x < 0.0f);

    // Gaze limits hold for a target behind the character's shoulder.
    r.eyes().head_follow = 0;
    r.place(target, {5.0f, 1.7f, -0.2f});
    r.run(1.0f);
    CHECK(eyes_status(r.scene, r.character).yaw <= r.eyes().eye_yaw_limit + 0.01f);
}

TEST_CASE("eyes: attend_tag picks the nearest tagged entity in front") {
    register_components();
    Rig r;
    r.eyes();
    r.eyes().wander = 0;
    r.eyes().micro_saccades = false;
    r.eyes().attend_tag = "Player";
    r.eyes().head_follow = 0;
    r.eyes().gaze_aversion = 0;
    const Entity near_left = r.scene.create("A");
    r.place(near_left, {1.0f, 1.7f, 1.5f});
    r.scene.world().add<gameplay::TagsComponent>(near_left).tags = "Player";
    const Entity behind = r.scene.create("B");
    r.place(behind, {-0.3f, 1.7f, -1.0f});
    r.scene.world().add<gameplay::TagsComponent>(behind).tags = "Player";
    r.run(1.0f);
    CHECK(r.forward(r.eye_l).x > 0.1f);
}

TEST_CASE("eyes: lids blink and follow the gaze; disabling hands the face back") {
    register_components();
    Rig r;
    r.eyes();
    r.eyes().blink_rate = 40;
    r.eyes().wander = 0;
    float max_blink = 0;
    for (int i = 0; i < 600; ++i) {
        r.system.update(r.scene, 1.0f / 60.0f);
        max_blink = std::max(max_blink, r.w("eyeBlink_L"));
        CHECK(r.w("eyeBlink_L") == doctest::Approx(r.w("eyeBlink_R")));
    }
    CHECK(max_blink > 0.9f);
    CHECK(eyes_status(r.scene, r.character).blinks > 2);
    CHECK(r.w("jawOpen") == 0.0f);

    // Looking down droops the lids, looking up widens them.
    r.eyes().blink = false;
    const Entity target = r.scene.create("Target");
    r.eyes().target = r.scene.uuid(target);
    r.place(target, {0.0f, 0.3f, 1.2f});
    r.run(1.0f);
    CHECK(r.w("eyeBlink_L") > 0.1f);
    CHECK(r.w("eyeWide_L") == doctest::Approx(0.0f));
    r.place(target, {0.0f, 3.0f, 1.2f});
    r.run(1.0f);
    CHECK(r.w("eyeWide_L") > 0.1f);

    // Blink on request.
    r.eyes().blink = true;
    r.eyes().blink_rate = 0.5f;
    r.eyes().partial_blinks = 0; // a partial blink closes the lids only 40-80%
    REQUIRE(blink_now(r.scene, r.character));
    r.system.update(r.scene, 1.0f / 60.0f);
    r.run(0.07f);
    CHECK(eyes_status(r.scene, r.character).blink > 0.5f);

    // Off: the eyes, head and lids go back to what the Animator left (here, rest).
    r.eyes().enabled = false;
    r.run(1.0f);
    CHECK(r.w("eyeBlink_L") == doctest::Approx(0.0f));
    CHECK(r.w("eyeWide_L") == doctest::Approx(0.0f));
    for (const Entity e : {r.eye_l, r.eye_r, r.head, r.neck})
        CHECK(std::abs(r.scene.world().get<scene::Transform>(e)->rotation.w) == doctest::Approx(1.0f));
    // Removing the component also releases everything.
    r.eyes().enabled = true;
    r.run(0.5f);
    r.scene.world().remove<EyesComponent>(r.character);
    r.system.update(r.scene, 1.0f / 60.0f);
    CHECK(std::abs(r.scene.world().get<scene::Transform>(r.eye_l)->rotation.w) == doctest::Approx(1.0f));
}

TEST_CASE("eyes: social gaze looks away from the partner part of the time and comes back (ADR-0408)") {
    register_components();
    const auto share_away = [](float aversion, std::uint32_t& looks, float& lowest_dot, float& mean_pitch) {
        Rig r;
        r.eyes();
        r.eyes().wander = 0;
        r.eyes().micro_saccades = false;
        r.eyes().blink = false;
        r.eyes().head_follow = 0;
        r.eyes().gaze_aversion = aversion;
        const Entity partner = r.scene.create("Partner");
        r.place(partner, {0.0f, 1.68f, 1.5f});
        r.eyes().target = r.scene.uuid(partner);
        int away = 0, frames = 0;
        lowest_dot = 1.0f;
        mean_pitch = 0.0f;
        for (int i = 0; i < 60 * 120; ++i) {
            r.system.update(r.scene, 1.0f / 60.0f);
            const EyesStatus s = eyes_status(r.scene, r.character);
            ++frames;
            if (s.averted) {
                ++away;
                mean_pitch += s.pitch;
            }
            const Vec3 to = math::normalize(Vec3{0.0f, 1.68f, 1.5f} - r.scene.world_matrix(r.eye_l).transform_point({}));
            if (i >= 60) lowest_dot = std::min(lowest_dot, math::dot(r.forward(r.eye_l), to)); // after settling
        }
        looks = eyes_status(r.scene, r.character).aversions;
        if (away) mean_pitch /= static_cast<float>(away);
        return static_cast<float>(away) / static_cast<float>(frames);
    };
    std::uint32_t looks = 0;
    float lowest = 1, pitch = 0;
    const float listening = share_away(0.25f, looks, lowest, pitch);
    CHECK(listening > 0.12f);
    CHECK(listening < 0.40f);
    CHECK(looks > 10);      // many short look-aways, not one long one
    CHECK(lowest < 0.985f); // the eyes really leave the partner (more than ~10 degrees)
    CHECK(pitch < 0.0f);    // mostly down and aside

    const float speaking = share_away(0.55f, looks, lowest, pitch);
    CHECK(speaking > listening + 0.15f);

    const float stare = share_away(0.0f, looks, lowest, pitch);
    CHECK(stare == 0.0f);
    CHECK(looks == 0);
    CHECK(lowest > 0.995f);
}

TEST_CASE("eyes: a rig without a model holds its target across rescans") {
    register_components();
    Rig r;
    r.eyes();
    r.eyes().wander = 0;
    r.eyes().micro_saccades = false;
    r.eyes().blink = false;
    r.eyes().head_follow = 0;
    r.eyes().gaze_aversion = 0; // conversational look-aways (ADR-0408) would end the run anywhere
    r.eyes().speaking_aversion = 0;
    const Entity partner = r.scene.create("Partner");
    r.place(partner, {0.6f, 1.68f, 1.5f});
    r.eyes().target = r.scene.uuid(partner);
    r.run(30.0f); // many rescans
    const Vec3 to = math::normalize(Vec3{0.6f, 1.68f, 1.5f} - r.scene.world_matrix(r.eye_l).transform_point({}));
    CHECK(math::dot(r.forward(r.eye_l), to) > 0.995f);
}
