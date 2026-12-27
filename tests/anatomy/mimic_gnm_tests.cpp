// SPDX-License-Identifier: Apache-2.0
// GNM head identity on MIMIC (ADR-1361): Google's GNM v4.0 head components carried onto the MIMIC
// head, with every face system fitted to the result.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

int joint(const Body& b, std::string_view name) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == name) return int(j);
    return -1;
}

int gnm_index(std::string_view name) {
    const auto names = mimic::gnm_identity_names();
    for (std::size_t i = 0; i < names.size(); ++i)
        if (names[i] == name) return int(i);
    return -1;
}

float head_weight(const Body& b, std::size_t v) {
    const int jh = joint(b, "Head"), jj = joint(b, "Jaw"), jl = joint(b, "Eye.L"), jr = joint(b, "Eye.R");
    float w = 0;
    for (std::size_t k = 0; k < std::size_t(kSkinInfluences); ++k) {
        const int j = int(b.skin_joints[v][k]);
        if (j == jh || j == jj || j == jl || j == jr) w += b.skin_weights[v][k];
    }
    return w;
}

} // namespace

TEST_CASE("MIMIC GNM: GNM's mean head registers onto MIMIC's (ADR-1361)") {
    const mimic::GnmFit& fit = mimic::gnm_fit();
    CHECK(fit.positions > 3000);
    CHECK(fit.coverage > 0.9f);     // measured 0.96
    CHECK(fit.rms_mm < 2.0f);       // measured 1.3 mm
    CHECK(fit.scale > 0.85f);       // both are adult heads in metres
    CHECK(fit.scale < 1.15f);
    CHECK(std::fabs(fit.pitch_deg) < 10.0f);
    REQUIRE(mimic::gnm_identity_names().size() == mimic::kGnmIdentityCount);
    CHECK(mimic::gnm_identity_names().size() == gnm::kIdentityCount);
}

TEST_CASE("MIMIC GNM: a GNM component reshapes the head only, and the body stays valid (ADR-1361)") {
    const Body base = mimic::generate(mimic::Params{});
    mimic::Params p;
    p.gnm[std::size_t(gnm_index("head_000"))] = 3.0f;
    const Body b = mimic::generate(p);
    REQUIRE(b.positions.size() == base.positions.size());
    CHECK(validate(b).empty());
    const int neck = joint(b, "Neck");
    REQUIRE(neck >= 0);
    const float neck_y = base.joints[std::size_t(neck)].world_position.y;
    float head_max = 0, body_max = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const float d = math::length(b.positions[v] - base.positions[v]);
        if (base.positions[v].y < neck_y - 0.05f) body_max = std::max(body_max, d);
        else if (v < base.skin_weights.size() && head_weight(base, v) > 0.99f) head_max = std::max(head_max, d);
    }
    CHECK(head_max > 0.008f);   // 3 sd of GNM's first head component moves the head by centimetres
    CHECK(body_max < 1e-6f);    // nothing below the neck moves
    // The shape follows GNM: opposite coefficients move the head in opposite directions.
    mimic::Params q;
    q.gnm[std::size_t(gnm_index("head_000"))] = -3.0f;
    const Body c = mimic::generate(q);
    double opp = 0, n = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        if (v >= base.skin_weights.size() || head_weight(base, v) < 0.99f) continue;
        const Vec3 dp = b.positions[v] - base.positions[v], dm = c.positions[v] - base.positions[v];
        if (math::length(dp) < 0.002f) continue;
        opp += math::dot(math::normalize(dp), math::normalize(dm));
        ++n;
    }
    REQUIRE(n > 100);
    CHECK(opp / n < -0.7);
}

TEST_CASE("MIMIC GNM: teeth and eye components shape GNM's own parts and leave MIMIC's alone (ADR-1361)") {
    // GNM's teeth_* and eyes_* components only move its teeth and eyeball meshes (the eyes ones by
    // about a millimetre, with no eye-joint motion); MIMIC builds its own teeth and eyes, so these
    // are carried in the design but do not change the MIMIC body.
    const Body base = mimic::generate(mimic::Params{});
    for (const char* name : {"teeth_000", "teeth_005", "eyes_000", "eyes_001"}) {
        CAPTURE(name);
        mimic::Params t;
        t.gnm[std::size_t(gnm_index(name))] = 3.0f;
        const Body bt = mimic::generate(t);
        float most = 0;
        for (std::size_t v = 0; v < bt.positions.size(); ++v) most = std::max(most, math::length(bt.positions[v] - base.positions[v]));
        CHECK(most < 1e-4f);
        CHECK(validate(bt).empty());
    }
}

TEST_CASE("MIMIC GNM: face systems and expressions work on a GNM-shaped head (ADR-1361)") {
    mimic::Params p;
    // A deterministic mixed head across the first 30 components, within 2 sd.
    for (std::size_t i = 0; i < 30; ++i) p.gnm[i] = 2.0f * std::sin(float(i) * 1.7f + 0.3f);
    Body b = mimic::generate(p);
    CHECK(validate(b).empty());
    bool eyes = false, lashes = false, mouth = false;
    for (const BodyPart& part : b.parts) {
        eyes |= part.name.find("eye") != std::string::npos;
        lashes |= part.name.find("lash") != std::string::npos;
        mouth |= part.name.find("teeth") != std::string::npos || part.name.find("tongue") != std::string::npos;
    }
    CHECK(eyes);
    CHECK(lashes);
    CHECK(mouth);
    const auto shapes = expressions(b);
    CHECK(shapes.size() >= 52);
    // Scalp hair grows on the GNM-shaped head.
    mimic::HairOptions ho;
    ho.style = mimic::HairStyle(1);
    CHECK(mimic::add_hair(b, ho));
    CHECK(validate(b).empty());
}

TEST_CASE("MIMIC GNM: .gbody text round-trips GNM values and design tools carry them (ADR-1361)") {
    mimic::Design d;
    d.raw.gnm[std::size_t(gnm_index("head_003"))] = -1.25f;
    d.raw.gnm[std::size_t(gnm_index("eyes_001"))] = 0.5f;
    const std::string text = mimic::write_text(d);
    CHECK(text.find("gnm.head_003 -1.25") != std::string::npos);
    const mimic::TextResult r = mimic::parse_text(text);
    CHECK(r.warnings.empty());
    CHECK(r.design.raw.gnm == d.raw.gnm);
    // Out-of-range values clamp with a warning; unknown names warn.
    const mimic::TextResult bad = mimic::parse_text("model mimic\ngnm.head_000 9\ngnm.nope 1\n");
    CHECK(bad.warnings.size() == 2);
    CHECK(bad.design.raw.gnm[std::size_t(gnm_index("head_000"))] == doctest::Approx(5.0f));
    // The head feature mixes and exaggerates them; random() leaves them at 0.
    mimic::Design z;
    const mimic::Design half = mimic::mix(z, d, 0.5f, mimic::feature_bit(mimic::Feature::Head));
    CHECK(half.raw.gnm[std::size_t(gnm_index("head_003"))] == doctest::Approx(-0.625f));
    const mimic::Design big = mimic::exaggerate(d, 2.0f, mimic::feature_bit(mimic::Feature::Head));
    CHECK(big.raw.gnm[std::size_t(gnm_index("head_003"))] == doctest::Approx(-2.5f));
    const mimic::Design rnd = mimic::random(7);
    for (float v : rnd.raw.gnm) CHECK(v == 0.0f);
}
