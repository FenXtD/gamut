// SPDX-License-Identifier: Apache-2.0
// MIMIC photo face fit (ADR-0670): the landmark table and the fitter on synthetic photos.
#include "gamut/anatomy/mimic_fit.hpp"
#include <doctest.h>
#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
// Projects the anchors of `b` through a scaled-orthographic camera, like a detector would see them.
mimic::PhotoLandmarks photo_of(const Body& b, math::Quat q, float scale, float u0, float v0) {
    mimic::PhotoLandmarks ph;
    for (const mimic::LandmarkAnchor& a : mimic::photo_landmarks()) {
        const math::Vec3 p = b.positions[a.vertex[0]] * a.weight[0] + b.positions[a.vertex[1]] * a.weight[1] +
                             b.positions[a.vertex[2]] * a.weight[2];
        const math::Vec3 r = q.rotate(p);
        ph.points.push_back({scale * r.x + u0, -scale * r.y + v0});
    }
    return ph;
}
} // namespace

TEST_CASE("MIMIC photo fit: the landmark table lies on the skin and keeps MediaPipe's layout") {
    const auto lm = mimic::photo_landmarks();
    REQUIRE(lm.size() == mimic::kPhotoLandmarkCount);
    const Body b = mimic::generate();
    std::uint32_t skin_vertices = 0;
    for (const BodyPart& p : b.parts)
        if (p.name == "skin")
            for (std::uint32_t i = 0; i < p.index_count; ++i) skin_vertices = std::max(skin_vertices, b.indices[p.first_index + i] + 1);
    for (const mimic::LandmarkAnchor& a : lm) {
        CHECK(a.vertex[0] < skin_vertices);
        CHECK(a.vertex[1] < skin_vertices);
        CHECK(a.vertex[2] < skin_vertices);
        CHECK(a.weight[0] + a.weight[1] + a.weight[2] == doctest::Approx(1.0f).epsilon(1e-3));
    }
    const auto at = [&](std::size_t k) {
        const auto& a = lm[k];
        return b.positions[a.vertex[0]] * a.weight[0] + b.positions[a.vertex[1]] * a.weight[1] + b.positions[a.vertex[2]] * a.weight[2];
    };
    // MediaPipe: 1 nose tip, 152 chin, 10 forehead top, 33 / 263 outer canthi (subject's right / left).
    CHECK(at(263).x > at(33).x); // MIMIC +X is the character's left
    const float eyes = math::length(at(263) - at(33));
    CHECK(eyes > 0.08f);
    CHECK(eyes < 0.11f);
    CHECK(at(1).z > at(33).z + 0.01f); // nose tip in front of the eyes
    CHECK(at(152).y < at(1).y - 0.04f);
    CHECK(at(10).y > at(33).y + 0.04f);
    CHECK(std::abs(at(1).x) < 0.004f); // midline points sit on the midline
    CHECK(std::abs(at(152).x) < 0.006f);
}

TEST_CASE("MIMIC photo fit: recovers a face and head pose from its own landmarks") {
    mimic::Params truth;
    truth.identity[20] = 1.2f;
    truth.identity[22] = -0.8f;
    truth.identity[25] = 0.6f;
    truth.face[std::size_t(mimic::FaceShape::NoseWidth)] = -0.6f;
    truth.face[std::size_t(mimic::FaceShape::JawWidth)] = 0.5f;
    const Body b = mimic::generate(truth);
    const math::Quat q = math::Quat::axis_angle({0.2f, 1.0f, 0.1f}, 0.25f);
    const mimic::PhotoLandmarks ph = photo_of(b, q, 4000.0f, 320.0f, 900.0f);
    mimic::PhotoFitOptions o;
    o.expression = false;
    o.iterations = 6;
    o.sliding_contour = false; // synthetic oval points are the anchors themselves, not the silhouette
    const mimic::PhotoFitResult r = mimic::fit_photo(ph, {}, o);
    CHECK(r.rms_start > 3.0f);
    CHECK(r.rms < 0.6f);              // % of eye spacing
    CHECK(r.rms < r.rms_start * 0.15f);
    CHECK(r.scale == doctest::Approx(4000.0f).epsilon(0.06));
    // The recovered head turns like the photo's.
    const math::Vec3 f = r.rotation.rotate({0, 0, 1}), g = q.rotate({0, 0, 1});
    CHECK(math::dot(f, g) > 0.995f);
    // The fitted face reproduces the true landmarks in 3D (up to scale) within a few millimetres.
    // The fit has converged by 6 iterations (8, 10 and 14 give the same 2.398 mm on Linux x86-64),
    // so this is the method's floor, and it moves with the platform's float rounding: 2.40 mm on
    // Linux and 2.51 mm on CI's macOS arm64 runner (2026-12-29), so the bar is 3 mm, not 2.5.
    const Body fb = mimic::generate(r.params);
    double err = 0;
    for (const mimic::LandmarkAnchor& a : mimic::photo_landmarks()) {
        const auto p = [&](const Body& x) {
            return x.positions[a.vertex[0]] * a.weight[0] + x.positions[a.vertex[1]] * a.weight[1] + x.positions[a.vertex[2]] * a.weight[2];
        };
        err += double(math::length(p(fb) - p(b)));
    }
    MESSAGE("photo fit: rms " << r.rms << " (start " << r.rms_start << "), mean 3D landmark error "
            << err / double(mimic::kPhotoLandmarkCount) * 1000.0 << " mm");
    CHECK(err / double(mimic::kPhotoLandmarkCount) < 0.003);
}

TEST_CASE("MIMIC photo fit: rejects too few landmarks and leaves the start untouched") {
    mimic::Params start;
    start.identity[21] = 0.4f;
    mimic::PhotoLandmarks ph;
    ph.points.resize(10);
    const mimic::PhotoFitResult r = mimic::fit_photo(ph, start);
    CHECK(r.params == start);
    CHECK(r.iterations == 0);
}
