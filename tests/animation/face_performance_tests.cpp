// SPDX-License-Identifier: Apache-2.0
// Face performance (ADR-1165): captured face weights played on a character over the face channels.
#include "gamut/animation/animation.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/animation/face_performance.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <ostream>
#include <string_view>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using scene::Entity;
using scene::Scene;

namespace {

// ARKit-named, `_L`-named and capitalised targets, as different exporters write them.
const std::vector<std::string> kNames{"eyeBlinkLeft", "eyeBlink_R", "JawOpen", "mouthSmileLeft", "mouthSmileRight",
                                      "browInnerUp", "mouthLeft", "corrective_elbow"};

struct Rig {
    Scene scene;
    Entity character, face;
    Uuid model = Uuid::generate();
    AnimationSystem system;
    std::vector<std::pair<std::string, float>> animated; // an Animator-like writer
    Rig() {
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Face", .parent = -1, .rest = {}});
        set->mesh_morphs.push_back({.names = kNames, .defaults = std::vector<float>(kNames.size(), 0.0f)});
        system.add_set(model, set);
        character = scene.create("Character");
        face = scene.create("Face", character);
        scene.world().add<scene::MeshRendererComponent>(face).mesh_asset = model;
    }
    std::size_t index(std::string_view n) { return static_cast<std::size_t>(std::find(kNames.begin(), kNames.end(), n) - kNames.begin()); }
    // Runs `seconds` at 60 Hz, handing over `frame` each update when it is not empty.
    void run(float seconds, std::span<const std::string_view> names = {}, std::span<const float> weights = {}) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i) {
            if (auto* mw = scene.world().get<MorphWeightsComponent>(face))
                for (const auto& [n, v] : animated) mw->weights[index(n)] = v;
            if (!names.empty()) set_face_performance(scene, character, names, weights);
            system.update(scene, 1.0f / 60.0f);
        }
    }
    float w(std::string_view name) { return system.morph_weight(scene, face, name).value_or(-1.0f); }
};

constexpr std::array<std::string_view, 6> kFeed{"eyeBlinkLeft", "eyeBlinkRight", "jawOpen", "mouthSmileLeft", "mouthLeft", "tongueOut"};
constexpr std::array<float, 6> kValues{0.8f, 0.6f, 0.5f, 0.0f, 0.3f, 1.0f};

} // namespace

TEST_CASE("face performance: ARKit names answer to their capitalised and _L/_R targets") {
    const auto blink = face_performance_targets("eyeBlinkLeft");
    CHECK(blink.front() == "eyeBlinkLeft");
    CHECK(std::find(blink.begin(), blink.end(), "eyeBlink_L") != blink.end());
    CHECK(std::find(blink.begin(), blink.end(), "EyeBlink_L") != blink.end());
    const auto jaw = face_performance_targets("jawOpen");
    CHECK(std::find(jaw.begin(), jaw.end(), "JawOpen") != jaw.end());
    const auto side = face_performance_targets("mouthLeft"); // a shape of its own, not a side
    CHECK(std::find(side.begin(), side.end(), "mouth_L") == side.end());
    CHECK(face_performance_targets("").empty());
}

TEST_CASE("face performance: a live feed owns the face, then hands it back when frames stop") {
    register_components();
    Rig r;
    r.animated = {{"mouthSmileLeft", 0.2f}, {"JawOpen", 0.1f}, {"corrective_elbow", 0.7f}};
    r.run(1.0f, kFeed, kValues);
    MESSAGE("blink " << r.w("eyeBlinkLeft") << " / " << r.w("eyeBlink_R") << ", jaw " << r.w("JawOpen") << ", smile " << r.w("mouthSmileLeft"));
    CHECK(r.w("eyeBlinkLeft") == doctest::Approx(0.8f).epsilon(0.01));
    CHECK(r.w("eyeBlink_R") == doctest::Approx(0.6f).epsilon(0.01));
    CHECK(r.w("JawOpen") == doctest::Approx(0.5f).epsilon(0.01));
    CHECK(r.w("mouthSmileLeft") < 0.005f); // replaced, not added to the animated 0.2
    CHECK(r.w("mouthLeft") == doctest::Approx(0.3f).epsilon(0.01));
    CHECK(r.w("corrective_elbow") == doctest::Approx(0.7f)); // not a face shape of the feed
    CHECK(r.w("browInnerUp") == 0.0f);
    FacePerformanceStatus s = face_performance_status(r.scene, r.character);
    CHECK(s.active);
    CHECK(s.meshes == 1);
    CHECK(s.targets == 5); // tongueOut has no target on this mesh
    CHECK(s.frames == 60);
    CHECK(r.system.stats().face_performance.characters == 1);
    CHECK(r.system.stats().face_performance.weights == 5);
    // Another second of the same frames: nothing drifts.
    r.run(1.0f, kFeed, kValues);
    CHECK(r.w("eyeBlinkLeft") == doctest::Approx(0.8f).epsilon(0.001));
    CHECK(r.w("mouthSmileLeft") < 0.001f);
    // The phone stops: after `hold` the face eases back to the animated pose.
    r.run(0.4f);
    CHECK(r.w("eyeBlinkLeft") == doctest::Approx(0.8f).epsilon(0.01)); // still inside hold (0.5 s)
    r.run(1.0f);
    s = face_performance_status(r.scene, r.character);
    CHECK_FALSE(s.active);
    CHECK(r.w("eyeBlinkLeft") < 0.001f);
    CHECK(r.w("mouthSmileLeft") == doctest::Approx(0.2f).epsilon(0.01));
    CHECK(r.w("JawOpen") == doctest::Approx(0.1f).epsilon(0.01));
    // Frames resume: it takes the face again.
    r.run(1.0f, kFeed, kValues);
    CHECK(r.w("eyeBlinkLeft") == doctest::Approx(0.8f).epsilon(0.01));
}

TEST_CASE("face performance: weight, the mouth switch and a disabled component") {
    register_components();
    Rig r;
    r.animated = {{"JawOpen", 0.1f}};
    set_face_performance(r.scene, r.character, kFeed, kValues);
    auto* c = r.scene.world().get<FacePerformanceComponent>(r.character);
    REQUIRE(c);
    c->weight = 0.5f;
    r.run(1.0f, kFeed, kValues);
    CHECK(r.w("eyeBlinkLeft") == doctest::Approx(0.4f).epsilon(0.01));
    CHECK(r.w("JawOpen") == doctest::Approx(0.3f).epsilon(0.01)); // halfway from 0.1 to 0.5
    c = r.scene.world().get<FacePerformanceComponent>(r.character);
    c->weight = 1.0f;
    c->mouth = false;
    r.run(1.0f, kFeed, kValues);
    CHECK(r.w("eyeBlinkLeft") == doctest::Approx(0.8f).epsilon(0.01));
    CHECK(r.w("JawOpen") == doctest::Approx(0.1f).epsilon(0.01)); // left to animation and lip sync
    CHECK(r.w("mouthLeft") == 0.0f);
    c = r.scene.world().get<FacePerformanceComponent>(r.character);
    c->enabled = false;
    r.run(1.0f, kFeed, kValues);
    CHECK(r.w("eyeBlinkLeft") < 0.001f);
    CHECK_FALSE(face_performance_status(r.scene, r.character).active);
    // Bad input: non-finite and out-of-range weights are clamped, a dead entity is refused.
    const std::array<std::string_view, 2> names{"eyeBlinkLeft", "JawOpen"};
    const std::array<float, 2> bad{NAN, 7.0f};
    c = r.scene.world().get<FacePerformanceComponent>(r.character);
    c->enabled = true;
    c->mouth = true;
    r.run(1.0f, names, bad);
    CHECK(r.w("eyeBlinkLeft") < 0.001f);
    CHECK(r.w("JawOpen") == doctest::Approx(1.0f).epsilon(0.01));
    CHECK_FALSE(set_face_performance(r.scene, Entity{}, names, bad));
}

TEST_CASE("face performance: runs over Expression, so a captured face is not offset by the emotion") {
    register_components();
    Rig r;
    auto& e = r.scene.world().add<ExpressionComponent>(r.character);
    e.idle_motion = false;
    e.asymmetry = 0;
    e.emotion = "happy";
    r.run(1.0f);
    const float smile = r.w("mouthSmileLeft");
    CHECK(smile > 0.3f); // the emotion alone smiles
    r.run(1.0f, kFeed, kValues);
    CHECK(r.w("mouthSmileLeft") < 0.005f);           // the performer is not smiling
    CHECK(r.w("mouthSmileRight") == doctest::Approx(smile).epsilon(0.02)); // not in the feed: the emotion stays
}
