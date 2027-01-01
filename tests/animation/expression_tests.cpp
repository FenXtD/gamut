// SPDX-License-Identifier: Apache-2.0
// Expression (ADR-0364) and the face channels it shares with Eyes and LipSync (ADR-0363).
#include "gamut/animation/animation.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/animation/eyes.hpp"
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

const std::vector<std::string> kNames{"browDown_L", "browDown_R", "browInnerUp_L", "browInnerUp_R", "browOuterUp_L", "browOuterUp_R",
                                      "eyeBlink_L", "eyeBlink_R", "eyeWide_L", "eyeWide_R", "eyeSquint_L", "eyeSquint_R",
                                      "cheekSquint_L", "cheekSquint_R", "noseSneer", "mouthSmile_L", "mouthSmile_R",
                                      "mouthFrown_L", "mouthFrown_R", "mouthPress_L", "mouthPress_R", "jawOpen", "mouthLeft", "mouthRight"};

struct Rig {
    Scene scene;
    Entity character, neck, head, eye_l, eye_r, face;
    Uuid model = Uuid::generate();
    AnimationSystem system;
    Rig() {
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Face", .parent = -1, .rest = {}});
        set->mesh_morphs.push_back({.names = kNames, .defaults = std::vector<float>(kNames.size(), 0.0f)});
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
    ExpressionComponent& expr() {
        if (auto* c = scene.world().get<ExpressionComponent>(character)) return *c;
        auto& c = scene.world().add<ExpressionComponent>(character);
        c.idle_motion = false;
        c.asymmetry = 0;
        return c;
    }
    EyesComponent& eyes() {
        if (auto* c = scene.world().get<EyesComponent>(character)) return *c;
        auto& c = scene.world().add<EyesComponent>(character);
        c.wander = 0;
        c.micro_saccades = false;
        c.blink = false;
        return c;
    }
    std::size_t index(std::string_view n) { return static_cast<std::size_t>(std::find(kNames.begin(), kNames.end(), n) - kNames.begin()); }
    // An Animator-like writer: sets the weight before each update.
    std::vector<std::pair<std::string, float>> animated;
    void run(float seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 60.0f); ++i) {
            if (auto* mw = scene.world().get<MorphWeightsComponent>(face))
                for (const auto& [n, v] : animated) mw->weights[index(n)] = v;
            system.update(scene, 1.0f / 60.0f);
        }
    }
    float w(std::string_view name) { return system.morph_weight(scene, face, name).value_or(-1.0f); }
    Vec3 forward(Entity e) {
        Vec3 t, s;
        Quat r;
        math::decompose(scene.world_matrix(e), t, r, s);
        return r.rotate(Vec3{0, 0, 1});
    }
};

} // namespace

TEST_CASE("expression: emotion names, synonyms, mixes and profiles") {
    CHECK(emotion_names().size() >= 17);
    CHECK(canonical_emotion("Joy") == "happy");
    CHECK(canonical_emotion("smirk") == "contempt");
    CHECK(canonical_emotion("ANGRY") == "angry");
    CHECK(canonical_emotion("banana").empty());
    const auto mix = parse_emotion("happy 0.6, surprised 0.3, banana");
    REQUIRE(mix.size() == 2);
    CHECK(mix[0].name == "happy");
    CHECK(mix[0].weight == doctest::Approx(0.6f));
    CHECK(mix[1].name == "surprised");
    CHECK(mix[1].weight == doctest::Approx(0.3f));
    CHECK(parse_emotion("angry+sad").size() == 2);
    CHECK(parse_emotion("sad: 0.5")[0].weight == doctest::Approx(0.5f));
    CHECK(parse_emotion("").empty());
    // FACS: a smile is AU12 (lip corner puller) with AU6 (cheek raiser); sadness is AU1 + AU15.
    CHECK(emotion_shape("happy", "mouthSmile_L") > 0.5f);
    CHECK(emotion_shape("happy", "cheekSquint_R") > 0.3f);
    CHECK(emotion_shape("sad", "browInnerUp_L") > 0.5f);
    CHECK(emotion_shape("sad", "mouthFrown_R") > 0.4f);
    CHECK(emotion_shape("angry", "browDown_L") > 0.6f);
    CHECK(emotion_shape("surprised", "eyeWide_L") > 0.5f);
    CHECK(emotion_shape("contempt", "mouthSmile_L") > emotion_shape("contempt", "mouthSmile_R")); // one-sided
    CHECK(emotion_shape("neutral", "mouthSmile_L") == 0.0f);
    CHECK(std::find(reaction_names().begin(), reaction_names().end(), "nod") != reaction_names().end());
}

TEST_CASE("expression: the face eases into an emotion over the animated pose without compounding") {
    register_components();
    Rig r;
    r.expr().emotion = "happy";
    r.animated = {{"mouthSmile_L", 0.1f}};
    r.run(1.0f);
    const float smile = r.w("mouthSmile_L");
    CHECK(smile == doctest::Approx(0.1f + emotion_shape("happy", "mouthSmile_L")).epsilon(0.02));
    CHECK(r.w("cheekSquint_L") > 0.3f);
    // At least the happy cheek raise; this ARKit-only rig also takes the nasolabial fallback (ADR-1366).
    const float squint = r.w("cheekSquint_R");
    CHECK(squint >= emotion_shape("happy", "cheekSquint_R") - 0.01f);
    r.run(2.0f); // stable: the expression is added to the animated value each frame, not stacked
    CHECK(r.w("mouthSmile_L") == doctest::Approx(smile).epsilon(0.001));
    // A weight the Animator does not rewrite holds steady too.
    CHECK(r.w("cheekSquint_R") == doctest::Approx(squint).epsilon(0.001));

    // Changing emotion blends over blend_time rather than snapping.
    r.expr().emotion = "sad";
    r.run(1.0f / 60.0f);
    CHECK(r.w("mouthSmile_L") > 0.4f);
    CHECK(expression_status(r.scene, r.character).settle < 0.5f);
    r.run(1.5f);
    CHECK(r.w("mouthSmile_L") == doctest::Approx(0.1f).epsilon(0.02));
    CHECK(r.w("mouthFrown_L") > 0.4f);
    CHECK(r.w("browInnerUp_R") > 0.5f);
    CHECK(expression_status(r.scene, r.character).dominant == "sad");

    // Removing the component hands every weight back to the animated value.
    r.scene.world().remove<ExpressionComponent>(r.character);
    r.run(0.1f);
    CHECK(r.w("mouthFrown_L") == doctest::Approx(0.0f));
    CHECK(r.w("mouthSmile_L") == doctest::Approx(0.1f));
}

TEST_CASE("expression: intensity, mixes, asymmetry and idle motion") {
    register_components();
    Rig r;
    r.expr().emotion = "happy 0.5";
    r.run(1.0f);
    const float half = r.w("mouthSmile_L");
    CHECK(half == doctest::Approx(0.5f * emotion_shape("happy", "mouthSmile_L")).epsilon(0.03));
    r.expr().intensity = 0;
    r.run(1.5f);
    CHECK(r.w("mouthSmile_L") < 0.02f);
    r.expr().intensity = 1;
    r.expr().emotion = "contempt";
    r.run(1.5f);
    CHECK(r.w("mouthSmile_L") > r.w("mouthSmile_R") + 0.2f);
    CHECK(r.w("mouthLeft") > 0.05f);

    // Asymmetry makes the two sides differ a little on a symmetric emotion.
    Rig a;
    a.expr().emotion = "happy";
    a.expr().asymmetry = 0.5f;
    a.run(1.0f);
    CHECK(std::abs(a.w("mouthSmile_L") - a.w("mouthSmile_R")) > 0.005f);

    // Idle motion keeps a neutral face moving slightly.
    Rig i;
    i.expr().emotion = "neutral";
    i.expr().idle_motion = true;
    float lo = 1, hi = 0;
    for (int k = 0; k < 300; ++k) {
        i.run(1.0f / 60.0f);
        lo = std::min(lo, i.w("browInnerUp_L"));
        hi = std::max(hi, i.w("browInnerUp_L"));
    }
    CHECK(hi - lo > 0.01f);
    CHECK(hi < 0.3f);
}

TEST_CASE("expression: emotions steer the eyes and head; reactions move the head") {
    register_components();
    Rig r;
    r.eyes();
    r.expr().emotion = "sad";
    r.run(2.0f);
    // Sad eyes rest low and the head drops.
    // The head drops too, so measure the eyes in the world, not in the head.
    CHECK(r.forward(r.eye_l).y < -0.1f);
    CHECK(r.forward(r.head).y < -0.05f);

    Rig t;
    t.eyes();
    t.expr().emotion = "tired";
    t.run(2.0f);
    CHECK(t.w("eyeBlink_L") > 0.2f); // heavy lids even with blinking off

    Rig n;
    n.eyes();
    n.expr().emotion = "neutral";
    n.run(0.5f);
    const float rest = n.forward(n.head).y;
    CHECK(react(n.scene, n.character, "nod"));
    CHECK_FALSE(react(n.scene, n.character, "cartwheel"));
    CHECK(expression_status(n.scene, n.character).reaction == "nod");
    float lowest = rest;
    for (int k = 0; k < 40; ++k) {
        n.run(1.0f / 60.0f);
        lowest = std::min(lowest, n.forward(n.head).y);
    }
    CHECK(lowest < rest - 0.08f);
    n.run(1.5f);
    CHECK(expression_status(n.scene, n.character).reaction.empty());
    CHECK(n.forward(n.head).y == doctest::Approx(rest).epsilon(0.02));

    // The shake turns the head side to side.
    CHECK(react(n.scene, n.character, "shake"));
    float left = 0, right = 0;
    for (int k = 0; k < 50; ++k) {
        n.run(1.0f / 60.0f);
        left = std::max(left, n.forward(n.head).x);
        right = std::min(right, n.forward(n.head).x);
    }
    CHECK(left > 0.1f);
    CHECK(right < -0.1f);
    CHECK(set_emotion(n.scene, n.character, "angry", 0.5f));
    CHECK(n.expr().intensity == doctest::Approx(0.5f));
}

TEST_CASE("expression: layers compose with lip sync, which keeps part of the smile") {
    register_components();
    Rig r;
    r.expr().emotion = "happy";
    r.expr().speech_mouth = 0.5f;
    auto& ls = r.scene.world().add<LipSyncComponent>(r.character);
    (void)ls;
    r.run(0.5f);
    const float smiling = r.w("mouthSmile_L");
    CHECK(smiling > 0.5f);
    speak(r.scene, r.character, "Well, isn't this a lovely morning for a walk", nullptr, 4.0f);
    r.run(1.0f);
    // Speaking: lip sync shapes the mouth, keeping roughly half the emotion's smile under it.
    const float during = r.w("mouthSmile_L");
    CHECK(during < smiling - 0.1f);
    CHECK(during > 0.1f);
    // Brows are not lip sync's: they keep the full expression.
    CHECK(r.w("cheekSquint_L") > 0.3f);
    stop_speaking(r.scene, r.character);
    r.run(1.5f);
    CHECK(r.w("mouthSmile_L") == doctest::Approx(smiling).epsilon(0.03));
}

TEST_CASE("expression: shy characters avert their gaze more than angry ones (ADR-0408)") {
    register_components();
    const auto away = [](const char* emotion) {
        Rig r;
        r.eyes();
        r.eyes().gaze_aversion = 0.25f;
        // A fixed seed: from the entity's random UUID the angry share varied around the 0.15
        // limit from run to run (0.153 in run 52092414239). Same seed for every emotion.
        r.eyes().seed = 7u;
        r.expr().emotion = emotion;
        const Entity partner = r.scene.create("Partner");
        r.place(partner, {0.0f, 1.68f, 1.5f});
        r.eyes().target = r.scene.uuid(partner);
        int n = 0;
        for (int i = 0; i < 60 * 90; ++i) {
            r.run(1.0f / 60.0f);
            if (eyes_status(r.scene, r.character).averted) ++n;
        }
        return static_cast<float>(n) / (60.0f * 90.0f);
    };
    const float shy = away("shy"), neutral = away("neutral"), angry = away("angry");
    CHECK(shy > neutral + 0.1f);
    CHECK(angry < neutral);
    CHECK(angry < 0.15f);
}
