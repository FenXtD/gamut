// SPDX-License-Identifier: Apache-2.0
// GNM performance capture (ADR-2632): track I/O, streaming, FACS -> ARKit, gaze from the eye
// joints, tracking loss, identity consensus, and a real GMR take
// (tests/data/anatomy/gnm_capture_clip01.gnmcap, see tests/data/anatomy/README.md).
#include "gamut/anatomy/gnm_capture.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
namespace gnm = gamut::anatomy::gnm;
using math::Vec3;

namespace {

std::size_t arkit_index(std::string_view name) {
    const auto names = anatomy::expression_names();
    for (std::size_t i = 0; i < names.size(); ++i)
        if (names[i] == name) return i;
    return names.size();
}

std::size_t facs_index(std::string_view name) {
    const auto names = gnm::expression_names();
    for (std::size_t i = 0; i < names.size(); ++i)
        if (names[i] == name) return i;
    return names.size();
}

gnm::CaptureFrame tracked_frame(double t, std::span<const float> facs_pose) {
    gnm::CaptureFrame f;
    f.time = t;
    f.frame = std::int64_t(std::lround(t * 30));
    f.tracked = true;
    f.identity.assign(gnm::kIdentityCount, 0.0f);
    f.expression = gnm::pca_from_facs(facs_pose);
    return f;
}

std::string read_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

} // namespace

TEST_CASE("gnm capture: tracks round-trip through write and parse") {
    gnm::CaptureTrack t;
    t.header.model = "gmr_head_v4_0";
    t.header.fps = 10;
    t.header.width = 384;
    t.header.height = 480;
    std::vector<float> facs(gnm::kExpressionCount, 0.0f);
    facs[facs_index("jaw_drop")] = 0.6f;
    t.frames.push_back(tracked_frame(0.0, facs));
    t.frames.back().rotation[1] = {0.1f, -0.2f, 0.05f};
    t.frames.back().translation = {0.01f, 0.02f, 0.6f};
    t.frames.back().identity[7] = 1.25f;
    gnm::CaptureFrame lost;
    lost.frame = 1;
    lost.time = 0.1;
    t.frames.push_back(lost);

    const std::string text = gnm::write_capture_track(t);
    const gnm::CaptureParse p = gnm::parse_capture_track(text);
    REQUIRE_MESSAGE(p.track, p.error);
    CHECK(p.track->header.model == "gmr_head_v4_0");
    CHECK(p.track->header.fps == doctest::Approx(10));
    CHECK(p.track->header.width == 384);
    REQUIRE(p.track->frames.size() == 2);
    const gnm::CaptureFrame& a = p.track->frames[0];
    CHECK(a.tracked);
    CHECK(a.identity[7] == doctest::Approx(1.25f));
    CHECK(a.rotation[1].y == doctest::Approx(-0.2f));
    CHECK(a.translation.z == doctest::Approx(0.6f));
    for (std::size_t k = 0; k < gnm::kPcaExpressionCount; ++k)
        CHECK(a.expression[k] == doctest::Approx(t.frames[0].expression[k]).epsilon(1e-6));
    CHECK_FALSE(p.track->frames[1].tracked);
}

TEST_CASE("gnm capture: malformed tracks fail with the offending line") {
    CHECK_FALSE(gnm::parse_capture_track("{\"format\":\"other\"}\n").track);
    const std::string head = "{\"format\":\"gamut.gnm_capture\",\"version\":1}\n";
    const gnm::CaptureParse short_id = gnm::parse_capture_track(head + "{\"t\":0,\"tracked\":true,\"identity\":[1,2]}\n");
    CHECK_FALSE(short_id.track);
    CHECK(short_id.line == 2);
    CHECK(short_id.error.find("identity") != std::string::npos);
    const gnm::CaptureParse back =
        gnm::parse_capture_track(head + "{\"t\":1,\"tracked\":false}\n{\"t\":0.5,\"tracked\":false}\n");
    CHECK_FALSE(back.track);
    CHECK(back.line == 3);
    CHECK_FALSE(gnm::parse_capture_track(head + "{\"t\":0,\"tracked\":false}\n{oops\n").track);
    // A version this build does not know is refused, not guessed at.
    CHECK_FALSE(gnm::parse_capture_track("{\"format\":\"gamut.gnm_capture\",\"version\":2}\n").track);
}

TEST_CASE("gnm capture: the line reader takes a stream in arbitrary chunks") {
    gnm::CaptureTrack t;
    std::vector<float> facs(gnm::kExpressionCount, 0.0f);
    for (int i = 0; i < 5; ++i) t.frames.push_back(tracked_frame(i / 30.0, facs));
    const std::string text = gnm::write_capture_track(t);
    gnm::CaptureLineReader r;
    std::size_t got = 0;
    for (std::size_t at = 0; at < text.size(); at += 997) {
        REQUIRE(r.feed(std::string_view(text).substr(at, 997)));
        got += r.take_frames().size();
    }
    CHECK(r.header());
    CHECK(got == 5);
}

TEST_CASE("gnm capture: FACS -> ARKit recovers ARKit poses and never double-applies gaze") {
    // FACS pose built from known ARKit weights through the engine's own recipes.
    const auto names = anatomy::expression_names();
    std::vector<float> truth(names.size(), 0.0f);
    truth[arkit_index("jawOpen")] = 0.7f;
    truth[arkit_index("mouthSmileLeft")] = 0.5f;
    truth[arkit_index("mouthSmileRight")] = 0.4f;
    truth[arkit_index("browInnerUp")] = 0.6f;
    truth[arkit_index("eyeBlinkLeft")] = 0.9f;
    std::vector<std::string_view> nv(names.begin(), names.end());
    const std::vector<float> facs = gnm::expression_from_arkit(nv, truth);
    const gnm::ArkitFromFacs fit = gnm::arkit_from_facs(facs);
    REQUIRE(fit.weights.size() == names.size());
    // The recipes overlap, so different ARKit mixes can make the same FACS pose: judge the fit by
    // shape (residual), then check the dominant channels come back.
    CHECK(fit.residual_m < 1e-4);
    CHECK(fit.weights[arkit_index("jawOpen")] == doctest::Approx(0.7f).epsilon(0.1));
    CHECK(fit.weights[arkit_index("eyeBlinkLeft")] == doctest::Approx(0.9f).epsilon(0.1));
    CHECK(fit.weights[arkit_index("eyeBlinkRight")] < 0.1f);
    for (const float w : fit.weights) CHECK((w >= 0.0f && w <= 1.0f));

    // eyeLook channels are inputs, not fitted: with gaze given, they come back exactly as given.
    std::vector<float> look(8, 0.0f);
    look[3] = 0.5f; // eyeLookUpLeft
    const gnm::ArkitFromFacs g = gnm::arkit_from_facs(facs, look);
    CHECK(g.weights[arkit_index("eyeLookUpLeft")] == doctest::Approx(0.5f));
    CHECK(g.weights[arkit_index("eyeLookUpRight")] == 0.0f);
}

TEST_CASE("gnm capture: eye-joint turns give eyeLook weights at the arkit_expressions angles") {
    constexpr float deg = 3.14159265f / 180.0f;
    // Up 11 deg (half of 22): both eyes half up. Axis -X turns +Z toward +Y.
    std::array<float, 8> a = gnm::eye_look_from_rotations(Vec3{-11 * deg, 0, 0}, Vec3{-11 * deg, 0, 0});
    CHECK(a[3] == doctest::Approx(0.5f).epsilon(0.01)); // eyeLookUpLeft
    CHECK(a[7] == doctest::Approx(0.5f).epsilon(0.01)); // eyeLookUpRight
    CHECK(a[0] == 0.0f);
    // Both eyes turned toward the subject's left (+Y axis) by 14 deg: left eye out, right eye in.
    a = gnm::eye_look_from_rotations(Vec3{0, 14 * deg, 0}, Vec3{0, 14 * deg, 0});
    CHECK(a[2] == doctest::Approx(0.5f).epsilon(0.01)); // eyeLookOutLeft
    CHECK(a[5] == doctest::Approx(0.5f).epsilon(0.01)); // eyeLookInRight
    CHECK(a[1] == 0.0f);
    CHECK(a[6] == 0.0f);
    // Beyond the shape's angle the weight saturates rather than extrapolating.
    a = gnm::eye_look_from_rotations(Vec3{40 * deg, 0, 0}, Vec3{});
    CHECK(a[0] == 1.0f);
}

TEST_CASE("gnm capture: solving a synthetic take recovers its expression and calibrates the head") {
    std::vector<float> pose(gnm::kExpressionCount, 0.0f);
    pose[facs_index("jaw_drop")] = 0.5f;
    gnm::CaptureTrack t;
    for (int i = 0; i < 30; ++i) {
        t.frames.push_back(tracked_frame(i / 30.0, pose));
        t.frames.back().rotation[0] = {3.14159265f, 0, 0}; // camera-facing flip lives in the neck
        t.frames.back().rotation[1] = {0, i < 15 ? 0.0f : 0.3f, 0};
    }
    gnm::CaptureSolveOptions o;
    o.smooth = false;
    o.pca_to_facs = gnm::PcaToFacs::Fit; // the geometric fit inverts pca_from_facs; the mapper is checked below
    const gnm::SolvedCapture s = gnm::solve_capture(t, o);
    REQUIRE(s.frames.size() == 30);
    CHECK(s.stats.tracked == 30);
    const gnm::SolvedFrame& f = s.frames[5];
    CHECK(f.facs[facs_index("jaw_drop")] == doctest::Approx(0.5f).epsilon(0.05));
    // pca_from_facs is GNM's own regularised projection, so FACS -> PCA -> FACS is not exact:
    // 0.37 mm RMS measured for jaw_drop 0.5 (ADR-2630 measured 1.6-2.1 mm on mixed poses).
    CHECK(f.facs_residual_m < 1e-3);
    CHECK(f.arkit[arkit_index("jawOpen")] > 0.3f);
    // Neutral = the first frames' median, so the neck reads as no turn and the head turns 0.3 rad.
    CHECK(std::abs(s.frames[20].neck.w) == doctest::Approx(1.0f).epsilon(1e-4));
    CHECK(2.0f * std::acos(std::min(1.0f, std::abs(s.frames[20].head.w))) == doctest::Approx(0.3f).epsilon(0.01));
    const anatomy::capture::FaceTrack ft = gnm::face_track(s);
    CHECK(ft.times.size() == 30);
    CHECK(ft.weights.size() == 30 * anatomy::expression_names().size());
    CHECK(ft.format == "gnm_capture");
}

TEST_CASE("gnm capture: tracking loss holds, then eases to neutral, then reacquires") {
    std::vector<float> pose(gnm::kExpressionCount, 0.0f);
    pose[facs_index("jaw_drop")] = 0.8f;
    gnm::CaptureTrack t;
    const double fps = 30;
    for (int i = 0; i < 60; ++i) {
        const bool lost = i >= 10 && i < 50;
        if (lost) {
            gnm::CaptureFrame f;
            f.time = i / fps;
            t.frames.push_back(f);
        } else {
            t.frames.push_back(tracked_frame(i / fps, pose));
        }
    }
    gnm::CaptureSolveOptions o;
    o.smooth = false;
    o.hold_seconds = 0.2f;
    o.fade_seconds = 0.5f;
    const gnm::SolvedCapture s = gnm::solve_capture(t, o);
    const std::size_t jaw = facs_index("jaw_drop");
    const float tracked = s.frames[9].facs[jaw];
    CHECK(s.frames[12].state == gnm::CaptureState::Held);
    CHECK(s.frames[12].facs[jaw] == doctest::Approx(tracked));
    // 0.2 s hold + half the fade = frame 9 + 0.45 s = frame ~22.5.
    CHECK(s.frames[20].state == gnm::CaptureState::Fading);
    CHECK(s.frames[20].facs[jaw] < tracked);
    CHECK(s.frames[20].facs[jaw] > 0.0f);
    CHECK(s.frames[40].state == gnm::CaptureState::Neutral);
    CHECK(s.frames[40].facs[jaw] == 0.0f);
    CHECK(s.frames[50].state == gnm::CaptureState::Tracked);
    CHECK(s.frames[50].facs[jaw] == doctest::Approx(tracked).epsilon(0.02));
    // Fading is monotone: no pop back up while lost.
    for (int i = 13; i < 50; ++i) CHECK(s.frames[std::size_t(i)].facs[jaw] <= s.frames[std::size_t(i - 1)].facs[jaw] + 1e-6f);
    CHECK(s.stats.held + s.stats.fading + s.stats.neutral == 40);
}

TEST_CASE("gnm capture: the consensus identity is the per-coefficient median") {
    gnm::CaptureTrack t;
    std::vector<float> pose(gnm::kExpressionCount, 0.0f);
    for (int i = 0; i < 9; ++i) {
        t.frames.push_back(tracked_frame(i / 30.0, pose));
        t.frames.back().identity[0] = 1.0f + 0.01f * float(i);
    }
    t.frames[4].identity[0] = 50.0f; // one wild frame does not move a median
    t.frames.push_back(gnm::CaptureFrame{});
    t.frames.back().time = 1.0;
    double spread = 0;
    const std::vector<float> id = gnm::consensus_identity(t, &spread);
    REQUIRE(id.size() == gnm::kIdentityCount);
    const std::vector<float> head = gnm::identity_to_head_variant(id);
    CHECK(head[0] == doctest::Approx(1.05f).epsilon(0.01));
    CHECK(spread >= 0.0);
}

TEST_CASE("gnm capture: a real GMR take solves with bounded error and less jitter") {
    const std::string text = read_text(std::string(GAMUT_SOURCE_DIR) + "/tests/data/anatomy/gnm_capture_clip01.gnmcap");
    REQUIRE_FALSE(text.empty());
    const gnm::CaptureParse p = gnm::parse_capture_track(text);
    REQUIRE_MESSAGE(p.track, p.error);
    const gnm::CaptureTrack& t = *p.track;
    CHECK(t.header.source == "gmr");
    REQUIRE(t.frames.size() >= 30);
    const auto t0 = std::chrono::steady_clock::now();
    gnm::CaptureSolveOptions o;
    o.pca_to_facs = gnm::PcaToFacs::Fit; // these bounds are the fit's; the mapper's are in gnm_expression_mapper_tests
    const gnm::SolvedCapture s = gnm::solve_capture(t, o);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("GMR take: " << s.stats.frames << " frames, " << s.stats.tracked << " tracked; PCA->FACS residual mean "
                         << s.stats.mean_facs_residual_m * 1e3 << " mm max " << s.stats.max_facs_residual_m * 1e3
                         << " mm; FACS->ARKit mean " << s.stats.mean_arkit_residual_m * 1e3 << " mm max "
                         << s.stats.max_arkit_residual_m * 1e3 << " mm; jitter raw " << s.stats.jitter_raw
                         << " smoothed " << s.stats.jitter_smoothed << "; identity spread " << s.stats.identity_spread
                         << "; solve " << s.stats.solve_ms_per_frame << " ms/frame (" << ms << " ms total incl. raw pass)");
    CHECK(s.stats.tracked > s.stats.frames / 2);
    CHECK(s.identity.size() == gnm::kIdentityCount);
    CHECK(s.stats.max_facs_residual_m < 3e-3);
    CHECK(s.stats.jitter_smoothed < s.stats.jitter_raw);
    for (const gnm::SolvedFrame& f : s.frames)
        for (const float w : f.arkit) CHECK((std::isfinite(w) && w >= 0.0f && w <= 1.0f));
}

TEST_CASE("gnm capture: parse_face reads GNM tracks, so every face-capture import accepts them") {
    const std::string text = read_text(std::string(GAMUT_SOURCE_DIR) + "/tests/data/anatomy/gnm_capture_clip01.gnmcap");
    const anatomy::capture::FaceResult r = anatomy::capture::parse_face(text);
    REQUIRE_MESSAGE(r.track, r.error);
    CHECK(r.track->format == "gnm_capture");
    CHECK(r.track->times.size() == 90);
    CHECK(r.track->times[10] == doctest::Approx(1.0f));
    CHECK(r.track->matched == anatomy::expression_names().size());
    const anatomy::capture::FaceResult bad = anatomy::capture::parse_face("{\"format\":\"gamut.gnm_capture\",\"version\":9}\n");
    CHECK_FALSE(bad.track);
    CHECK_FALSE(bad.error.empty());
}
