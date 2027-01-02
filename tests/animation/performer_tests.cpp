// SPDX-License-Identifier: Apache-2.0
// Scene-free performers (ADR-2634): the Expression layer's motion and the Eyes layer's timing run
// without a scene, for tools such as the Creator preview.
#include "gamut/animation/expression.hpp"
#include "gamut/animation/eyes.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

using namespace gamut::animation;

namespace {
constexpr std::string_view kNames[] = {"mouthSmileLeft", "mouthSmileRight", "browInnerUpLeft", "browInnerUpRight",
                                       "jawOpen", "eyeWideLeft", "noseSneerLeft", "notAShape"};
std::size_t at(std::string_view n) { return std::size_t(std::find(std::begin(kNames), std::end(kNames), n) - std::begin(kNames)); }
} // namespace

TEST_CASE("performer: an emotion eases in and reads as ARKit weights") {
    ExpressionPerformer p(7);
    p.idle_motion = false;
    p.asymmetry = 0;
    ExpressionPerformerFrame f = p.step(0.0f, kNames);
    CHECK(f.weights.size() == std::size(kNames));
    CHECK(f.weights[at("mouthSmileLeft")] == 0.0f);
    p.emotion = "happy";
    f = p.step(0.05f, kNames);
    const float early = f.weights[at("mouthSmileLeft")];
    CHECK(early > 0.0f);
    CHECK(early < 0.5f);
    for (int i = 0; i < 60; ++i) f = p.step(1.0f / 30.0f, kNames);
    // "happy" profile: MouthSmile 0.7, settled after 2 s (blend time 0.35 s).
    CHECK(f.weights[at("mouthSmileLeft")] == doctest::Approx(0.7f).epsilon(0.01));
    CHECK(f.weights[at("mouthSmileRight")] == doctest::Approx(0.7f).epsilon(0.01));
    CHECK(f.weights[at("notAShape")] == 0.0f);
    CHECK(f.head_pitch == doctest::Approx(3.0f).epsilon(0.02));
}

TEST_CASE("performer: reactions play over the emotion and end") {
    ExpressionPerformer p(3);
    p.idle_motion = false;
    CHECK_FALSE(p.react("no_such_reaction"));
    REQUIRE(p.react("nod"));
    CHECK(p.reaction() == "nod");
    float lowest = 0;
    for (int i = 0; i < 30; ++i) lowest = std::min(lowest, p.step(1.0f / 30.0f, kNames).head_pitch);
    CHECK(lowest < -5.0f); // the nod dips the head about 9 degrees
    for (int i = 0; i < 30; ++i) (void)p.step(1.0f / 30.0f, kNames);
    CHECK(p.reaction().empty());
    REQUIRE(p.react("brow_flash"));
    ExpressionPerformerFrame f;
    for (int i = 0; i < 4; ++i) f = p.step(1.0f / 30.0f, kNames);
    CHECK(f.weights[at("browInnerUpLeft")] > 0.3f);
}

TEST_CASE("performer: idle motion breathes and is deterministic per seed") {
    ExpressionPerformer a(11), b(11);
    float lo = 1, hi = 0;
    for (int i = 0; i < 300; ++i) {
        const ExpressionPerformerFrame fa = a.step(1.0f / 30.0f, kNames), fb = b.step(1.0f / 30.0f, kNames);
        CHECK(fa.weights == fb.weights);
        lo = std::min(lo, fa.weights[at("browInnerUpLeft")]);
        hi = std::max(hi, fa.weights[at("browInnerUpLeft")]);
        for (const float w : fa.weights) CHECK((w >= 0.0f && w <= 1.0f));
    }
    CHECK(hi - lo > 0.01f); // breathing moves the brows a little over 10 s
    CHECK(hi < 0.35f);      // idle stays subtle
}

TEST_CASE("gaze performer: blinks at the configured rate and glances around") {
    GazePerformer g(5);
    float max_yaw = 0;
    for (int i = 0; i < 60 * 60; ++i) max_yaw = std::max(max_yaw, std::abs(g.step(1.0f / 60.0f).yaw));
    // 17 per minute on average (log-normal waits): one minute gives a broad but bounded count.
    CHECK(g.blinks() >= 8);
    CHECK(g.blinks() <= 30);
    CHECK(g.saccades() > 20); // glances and micro-saccades
    CHECK(max_yaw > 2.0f);
    CHECK(max_yaw <= 32.0f);
}

TEST_CASE("gaze performer: a held target is fixated, the head takes its share, look weights follow") {
    GazePerformer g(9);
    g.settings.micro_saccades = false;
    g.settings.blink = false;
    g.settings.wander = 0.0f;
    (void)g.step(1.0f / 60.0f); // the first frame starts where the eyes want to be
    g.look_at(20.0f, 0.0f);
    GazePerformerFrame f;
    bool saw_saccade = false;
    for (int i = 0; i < 120; ++i) saw_saccade |= (f = g.step(1.0f / 60.0f)).saccade;
    CHECK(saw_saccade);
    // head_follow 0.45: the head settles near 9 degrees, the eyes carry the remaining 11.
    CHECK(f.head_yaw == doctest::Approx(9.0f).epsilon(0.05));
    CHECK(f.yaw + f.head_yaw == doctest::Approx(20.0f).epsilon(0.02));
    CHECK(std::abs(f.pitch) < 0.5f);
    // + yaw is the character's left: the left eye turns out, the right eye in.
    CHECK(f.look[2] == doctest::Approx(f.yaw / 28.0f).epsilon(0.01)); // eyeLookOutLeft
    CHECK(f.look[5] == doctest::Approx(f.yaw / 28.0f).epsilon(0.01)); // eyeLookInRight
    CHECK(f.look[1] == 0.0f);
    g.look_at(0.0f, -20.0f);
    for (int i = 0; i < 120; ++i) f = g.step(1.0f / 60.0f);
    CHECK(f.look[0] > 0.3f); // eyeLookDownLeft
    CHECK(f.lid > 0.0f);     // upper lids follow the eyes down
    // An emotion's steer adds to the fixation (less so at a target).
    EyeBias b;
    b.yaw = 10.0f;
    g.look_at(0.0f, 0.0f);
    for (int i = 0; i < 120; ++i) f = g.step(1.0f / 60.0f, b);
    CHECK(f.yaw + f.head_yaw == doctest::Approx(4.0f).epsilon(0.05));
}
