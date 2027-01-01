// SPDX-License-Identifier: Apache-2.0
// MIMIC design tools (ADR-0794): blend, inherit, mirror, exaggerate, partial randomise and
// per-feature distance over creator designs.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <ostream>
#include <set>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using mimic::Feature;
using mimic::feature_bit;

namespace {

float face(const mimic::Design& d, mimic::FaceShape s) { return d.raw.face[std::size_t(s)]; }
float dist(const mimic::Design& a, const mimic::Design& b, Feature f) {
    return mimic::feature_distance(a, b)[std::size_t(f)];
}
float slider(const mimic::Design& d, mimic::Slider s) { return d.sliders.value[std::size_t(s)]; }

} // namespace

TEST_CASE("design tools: feature names, parsing and the face-shape table (ADR-0794)") {
    const auto names = mimic::feature_names();
    REQUIRE(names.size() == mimic::kFeatureCount);
    std::set<std::string_view> seen(names.begin(), names.end());
    CHECK(seen.size() == names.size());
    mimic::FeatureMask m = 0;
    CHECK(mimic::parse_features("nose, eyes", m).empty());
    CHECK(m == (feature_bit(Feature::Nose) | feature_bit(Feature::Eyes)));
    CHECK(mimic::parse_features("all", m).empty());
    CHECK(m == mimic::kAllFeatures);
    CHECK(mimic::parse_features("face", m).empty());
    CHECK((m & feature_bit(Feature::Body)) == 0);
    CHECK((m & feature_bit(Feature::Mouth)) != 0);
    CHECK(mimic::parse_features("none", m).empty());
    CHECK(m == 0);
    m = 7;
    CHECK_FALSE(mimic::parse_features("nose,tail", m).empty());
    CHECK(m == 7); // unchanged on error
    // Every face shape's feature matches its Creator group in spirit.
    const auto shapes = mimic::face_shapes();
    for (std::size_t i = 0; i < mimic::kFaceShapeCount; ++i) {
        const Feature f = mimic::face_shape_feature(i);
        if (shapes[i].group == "Nose" || shapes[i].group == "Nose detail") CHECK(f == Feature::Nose);
        if (shapes[i].group == "Eyes" || shapes[i].group == "Eyelids") CHECK(f == Feature::Eyes);
        if (shapes[i].group == "Mouth" || shapes[i].group == "Mouth detail") CHECK(f == Feature::Mouth);
        if (shapes[i].group == "Ears") CHECK(f == Feature::Ears);
        if (shapes[i].group == "Stylize") CHECK(f == Feature::Stylize);
        if (shapes[i].group == "Age") CHECK(f == Feature::Age);
    }
}

TEST_CASE("blend and mix: endpoints, linearity, feature masks and clamps (ADR-0794)") {
    const mimic::Design a = mimic::random(11), b = mimic::random(22);
    CHECK(mimic::mix(a, b, 0.0f) == a);
    const mimic::Design at1 = mimic::mix(a, b, 1.0f);
    for (std::size_t i = 0; i < mimic::kIdentityCount; ++i) CHECK(at1.raw.identity[i] == doctest::Approx(b.raw.identity[i]).epsilon(1e-5));
    CHECK(at1.raw.asymmetry_seed == b.raw.asymmetry_seed);
    const mimic::Design half = mimic::mix(a, b, 0.5f);
    for (std::size_t i = 0; i < mimic::kFaceShapeCount; ++i)
        CHECK(half.raw.face[i] == doctest::Approx(0.5f * (a.raw.face[i] + b.raw.face[i])).epsilon(1e-5));
    // Only the nose from b: every other feature stays a's exactly.
    const mimic::Design nose = mimic::mix(a, b, 1.0f, feature_bit(Feature::Nose));
    CHECK(face(nose, mimic::FaceShape::NoseWidth) == doctest::Approx(face(b, mimic::FaceShape::NoseWidth)));
    CHECK(face(nose, mimic::FaceShape::NoseHump) == doctest::Approx(face(b, mimic::FaceShape::NoseHump)));
    CHECK(face(nose, mimic::FaceShape::JawWidth) == face(a, mimic::FaceShape::JawWidth));
    CHECK(nose.raw.identity == a.raw.identity);
    CHECK(nose.raw.brows == a.raw.brows);
    CHECK(dist(nose, b, Feature::Nose) < 1e-5f);
    CHECK(dist(nose, a, Feature::Eyes) == 0.0f);
    // Extrapolation is clamped to each value's range.
    mimic::Design x = a, y = a;
    x.raw.face[0] = 0.9f, y.raw.face[0] = -0.9f;
    CHECK(face(mimic::mix(y, x, 2.0f), mimic::FaceShape::NoseWidth) == 1.0f);
    // Three-way blend with renormalised weights equals the two-step mix.
    const mimic::Design c = mimic::random(33);
    const std::array<mimic::Design, 3> ds{a, b, c};
    const std::array<float, 3> w{2.0f, 1.0f, 1.0f};
    const mimic::Design abc = mimic::blend(ds, w);
    const mimic::Design two = mimic::mix(a, mimic::mix(b, c, 0.5f), 0.5f);
    for (std::size_t i = 0; i < mimic::kIdentityCount; ++i) CHECK(abc.raw.identity[i] == doctest::Approx(two.raw.identity[i]).epsilon(1e-4));
    CHECK(abc.raw.asymmetry_seed == a.raw.asymmetry_seed); // heaviest
    // Degenerate inputs.
    CHECK(mimic::blend({}, {}) == mimic::Design{});
    const std::array<float, 2> zero{0.0f, 0.0f};
    const std::array<mimic::Design, 2> ab{a, b};
    CHECK(mimic::blend(ab, zero) == a);
    CHECK(mimic::blend(ab, std::span<const float>(w.data(), 1)) == a);
    // Explicit heights blend; natural heights stay natural.
    mimic::Design ha = a, hb = b;
    ha.raw.height_cm = 160.0f, hb.raw.height_cm = 180.0f;
    CHECK(mimic::mix(ha, hb, 0.25f).raw.height_cm == doctest::Approx(165.0f));
    CHECK(mimic::mix(a, b, 0.5f).raw.height_cm == 0.0f);
    // The result round-trips through .gbody and generates a valid body.
    const auto text = mimic::parse_text(mimic::write_text(half));
    CHECK(text.warnings.empty());
    CHECK(text.design == half);
}

TEST_CASE("mirror: symmetric removes every side difference, flip swaps sides (ADR-0794)") {
    mimic::Design d = mimic::random(5);
    d.raw.face_side[std::size_t(mimic::FaceShape::Cheekbones)] = 0.3f;
    d.raw.girth_side[std::size_t(mimic::Girth::UpperArm)] = 0.1f;
    d.sliders.value[std::size_t(mimic::Slider::ThighSide)] = 2.0f;
    const int l = mimic::proportion_index("l_index1_length"), r = mimic::proportion_index("r_index1_length");
    REQUIRE(l >= 0);
    REQUIRE(r >= 0);
    d.raw.proportions[std::size_t(l)] = 0.4f, d.raw.proportions[std::size_t(r)] = -0.2f;
    REQUIRE(d.raw.asymmetry > 0.0f);

    const mimic::Design s = mimic::mirror(d);
    CHECK(s.raw.asymmetry == 0.0f);
    for (float v : s.raw.face_side) CHECK(v == 0.0f);
    for (float v : s.raw.girth_side) CHECK(v == 0.0f);
    CHECK(slider(s, mimic::Slider::ThighSide) == 0.0f);
    CHECK(s.raw.proportions[std::size_t(l)] == doctest::Approx(0.1f));
    CHECK(s.raw.proportions[std::size_t(r)] == doctest::Approx(0.1f));
    CHECK(s.raw.identity == d.raw.identity);
    CHECK(dist(s, d, Feature::Nose) == 0.0f);
    // A symmetric body really is mirror-symmetric: the skin's x-mirror lands on itself.
    const Body body = mimic::generate(s.resolve());
    std::vector<math::Vec3> pts(body.positions.begin(), body.positions.end());
    double worst = 0;
    for (std::size_t i = 0; i < pts.size(); i += 97) {
        const math::Vec3 m{-pts[i].x, pts[i].y, pts[i].z};
        float best = 1e9f;
        for (const math::Vec3& q : pts) best = std::min(best, math::length(q - m));
        worst = std::max(worst, double(best));
    }
    CHECK(worst < 0.004); // within the template's own left-right mesh tolerance

    const mimic::Design f = mimic::mirror(d, mimic::MirrorMode::Flip);
    CHECK(f.raw.face_side[std::size_t(mimic::FaceShape::Cheekbones)] == doctest::Approx(-0.3f));
    CHECK(f.raw.girth_side[std::size_t(mimic::Girth::UpperArm)] == doctest::Approx(-0.1f));
    CHECK(slider(f, mimic::Slider::ThighSide) == doctest::Approx(-2.0f));
    CHECK(f.raw.proportions[std::size_t(l)] == doctest::Approx(-0.2f));
    CHECK(f.raw.proportions[std::size_t(r)] == doctest::Approx(0.4f));
    CHECK(mimic::mirror(f, mimic::MirrorMode::Flip) == d);
}

TEST_CASE("exaggerate: 0 is the mean, 1 unchanged, above 1 a caricature within range (ADR-0794)") {
    const mimic::Design d = mimic::random(77);
    CHECK(mimic::exaggerate(d, 1.0f) == d);
    const mimic::Design mean = mimic::exaggerate(d, 0.0f, feature_bit(Feature::Nose) | feature_bit(Feature::Head));
    CHECK(face(mean, mimic::FaceShape::NoseWidth) == 0.0f);
    for (std::size_t i = 20; i < 40; ++i) CHECK(mean.raw.identity[i] == 0.0f);
    for (std::size_t i = 0; i < 20; ++i) CHECK(mean.raw.identity[i] == d.raw.identity[i]); // body untouched
    const mimic::Design big = mimic::exaggerate(d, 1.8f, mimic::kAllFeatures);
    const mimic::Design avg = mimic::exaggerate(d, 0.0f, mimic::kAllFeatures);
    CHECK(dist(big, avg, Feature::Nose) > dist(d, avg, Feature::Nose));
    CHECK(big.raw.brows.density >= 0.2f);
    CHECK(big.raw.brows.density <= 1.6f);
    for (float v : big.raw.face) CHECK(std::abs(v) <= 1.0f);
    // A strong caricature still makes a valid body.
    const Body body = mimic::generate(mimic::exaggerate(d, 2.5f).resolve());
    CHECK(anatomy::validate(body).empty());
}

TEST_CASE("randomize: re-rolls only the chosen features, deterministically (ADR-0794)") {
    const mimic::Design d = mimic::random(3);
    const mimic::FeatureMask mouth = feature_bit(Feature::Mouth);
    const mimic::Design r = mimic::randomize(d, 99, mouth);
    CHECK(r == mimic::randomize(d, 99, mouth));
    CHECK(dist(r, d, Feature::Mouth) > 0.1f);
    CHECK(dist(r, mimic::random(99), Feature::Mouth) < 1e-6f);
    for (std::size_t f = 0; f < mimic::kFeatureCount; ++f)
        if (f != std::size_t(Feature::Mouth)) CHECK(mimic::feature_distance(r, d)[f] == 0.0f);
    CHECK(mimic::randomize(d, 99, mouth, 0.0f) == d);
    const mimic::Design part = mimic::randomize(d, 99, mouth, 0.3f);
    CHECK(dist(part, d, Feature::Mouth) == doctest::Approx(0.3f * dist(r, d, Feature::Mouth)).epsilon(1e-3));
    CHECK(mimic::randomize(d, 99, mimic::kAllFeatures).raw.height_cm == d.raw.height_cm);
}

TEST_CASE("feature_distance: zero for the same design, about 1.4 for strangers (ADR-0794)") {
    const mimic::Design a = mimic::random(1);
    for (float v : mimic::feature_distance(a, a)) CHECK(v == 0.0f);
    // Mean over pairs of random people, for the features random() varies.
    double head = 0, nose = 0;
    const int n = 30;
    for (int i = 0; i < n; ++i) {
        const auto e = mimic::feature_distance(mimic::random(std::uint64_t(100 + i)), mimic::random(std::uint64_t(200 + i)));
        head += e[std::size_t(Feature::Head)] / n, nose += e[std::size_t(Feature::Nose)] / n;
    }
    CHECK(head > 1.1);
    CHECK(head < 1.6);
    CHECK(nose > 1.0);
    CHECK(nose < 1.6);
}

TEST_CASE("inherit: children sit between their parents, follow sex and mid-parental height (ADR-0794)") {
    mimic::Design mum = mimic::random(41), dad = mimic::random(42);
    mum.sliders.value[std::size_t(mimic::Slider::Frame)] = -0.6f;
    mum.sliders.value[std::size_t(mimic::Slider::FaceCharacter)] = -0.5f;
    mum.raw.height_cm = 165.0f;
    dad.sliders.value[std::size_t(mimic::Slider::Frame)] = 0.6f;
    dad.sliders.value[std::size_t(mimic::Slider::FaceCharacter)] = 0.3f;
    dad.raw.height_cm = 180.0f;

    mimic::InheritOptions girl;
    girl.sex = -1.0f;
    const mimic::Design c = mimic::inherit(mum, dad, 7, girl);
    CHECK(c == mimic::inherit(mum, dad, 7, girl));
    CHECK(c != mimic::inherit(mum, dad, 8, girl)); // a sibling
    CHECK(slider(c, mimic::Slider::Frame) == doctest::Approx(-0.6f));
    CHECK(slider(c, mimic::Slider::FaceCharacter) == doctest::Approx(-0.5f));
    CHECK(c.raw.asymmetry_seed != mum.raw.asymmetry_seed);
    CHECK(c.raw.genitals == mimic::Genitals{});

    // Over many children: mid-parental heights (Tanner), and each child is closer to its parents
    // than strangers are.
    double h_girls = 0, h_boys = 0, to_parents = 0, to_strangers = 0;
    const int n = 24;
    mimic::InheritOptions boy;
    boy.sex = 1.0f;
    for (int i = 0; i < n; ++i) {
        const mimic::Design g = mimic::inherit(mum, dad, std::uint64_t(1000 + i), girl);
        const mimic::Design s = mimic::inherit(mum, dad, std::uint64_t(2000 + i), boy);
        h_girls += g.raw.height_cm / n, h_boys += s.raw.height_cm / n;
        const auto dm = mimic::feature_distance(g, mum), dd = mimic::feature_distance(g, dad);
        const auto ds = mimic::feature_distance(g, mimic::random(std::uint64_t(5000 + i)));
        to_parents += std::min(dm[std::size_t(Feature::Head)], dd[std::size_t(Feature::Head)]) / n;
        to_strangers += ds[std::size_t(Feature::Head)] / n;
    }
    CHECK(h_girls == doctest::Approx(166.0).epsilon(0.02)); // (165 + 180 - 13) / 2
    CHECK(h_boys == doctest::Approx(179.0).epsilon(0.02));  // (165 + 13 + 180) / 2
    CHECK(to_parents < 0.8 * to_strangers);

    // Likeness pulls the child towards one parent; no variation gives a pure blend.
    mimic::InheritOptions like_dad;
    like_dad.likeness = 1.0f;
    like_dad.variation = 0.0f;
    const mimic::Design ld = mimic::inherit(mum, dad, 3, like_dad);
    CHECK(dist(ld, dad, Feature::Head) < dist(ld, mum, Feature::Head));
    // Symmetric parents give a child with symmetric bones.
    const int l = mimic::proportion_index("l_hands"), r = mimic::proportion_index("r_hands");
    CHECK(c.raw.proportions[std::size_t(l)] == c.raw.proportions[std::size_t(r)]);
    // A valid body, and parents without explicit heights are measured.
    CHECK(anatomy::validate(mimic::generate(c.resolve())).empty());
    const mimic::Design natural = mimic::inherit(mimic::random(41), mimic::random(42), 7);
    CHECK(natural.raw.height_cm > 140.0f);
    CHECK(natural.raw.height_cm < 210.0f);
}

TEST_CASE("inherit_look: skin, eyes and hair between the parents, beards only for sons (ADR-0794)") {
    mimic::Look a, b;
    a.skin.tone = 0.2f, b.skin.tone = 0.8f;
    a.skin.iris_color = {0.30f, 0.40f, 0.55f}; // blue
    b.skin.iris_color = {0.20f, 0.10f, 0.04f}; // brown
    a.skin.hair_color = {0.40f, 0.30f, 0.15f};
    b.skin.hair_color = {0.02f, 0.015f, 0.012f};
    a.hair_style = mimic::HairStyle::Long;
    b.hair_style = mimic::HairStyle::Crop;
    b.hair.curl = 1.0f;
    b.beard_style = mimic::BeardStyle::Full;
    b.skin.stubble = 0.6f;
    mimic::Look keep;
    keep.texture_size = 512;
    int brown = 0;
    for (int i = 0; i < 40; ++i) {
        mimic::InheritOptions o;
        o.sex = (i % 2) ? 1.0f : -1.0f;
        const mimic::Look l = mimic::inherit_look(a, b, std::uint64_t(i + 1), o, keep);
        CHECK(l == mimic::inherit_look(a, b, std::uint64_t(i + 1), o, keep));
        CHECK(l.texture_size == 512);
        CHECK(l.skin.tone > 0.1f);
        CHECK(l.skin.tone < 0.9f);
        for (std::size_t c = 0; c < 3; ++c) {
            CHECK(l.skin.hair_color[c] >= b.skin.hair_color[c] - 1e-6f);
            CHECK(l.skin.hair_color[c] <= a.skin.hair_color[c] + 1e-6f);
        }
        CHECK(l.hair.curl > 0.0f);
        CHECK(l.hair.curl < 1.0f);
        CHECK((l.hair_style == mimic::HairStyle::Long || l.hair_style == mimic::HairStyle::Crop));
        if (o.sex < 0) {
            CHECK(l.beard_style == mimic::BeardStyle::None);
            CHECK(l.skin.stubble == 0.0f);
        } else {
            CHECK(l.beard_style == mimic::BeardStyle::Full);
        }
        brown += l.skin.iris_color[0] < 0.25f;
    }
    CHECK(brown > 22); // the darker iris about three times in four
    CHECK(brown < 38);
}

TEST_CASE("blend wheel: weights, clamping and per-region blending (ADR-1568)") {
    // The centre is the base alone, a corner is that corner alone, an edge midpoint is half of each.
    auto w = mimic::blend_wheel_weights(0.0f, 0.0f);
    CHECK(w[0] == doctest::Approx(1.0f));
    CHECK(w[1] + w[2] + w[3] == doctest::Approx(0.0f));
    for (std::size_t c = 0; c < 3; ++c) {
        w = mimic::blend_wheel_weights(mimic::kBlendCorners[c][0], mimic::kBlendCorners[c][1]);
        CHECK(w[c + 1] == doctest::Approx(1.0f));
        CHECK(w[0] == doctest::Approx(0.0f).epsilon(1e-5));
    }
    const auto& c0 = mimic::kBlendCorners[0];
    const auto& c1 = mimic::kBlendCorners[1];
    w = mimic::blend_wheel_weights(0.5f * (c0[0] + c1[0]), 0.5f * (c0[1] + c1[1]));
    CHECK(w[0] == doctest::Approx(0.0f).epsilon(1e-5));
    CHECK(w[1] == doctest::Approx(0.5f));
    CHECK(w[2] == doctest::Approx(0.5f));
    // Weights are non-negative and sum to one everywhere, including far outside the triangle.
    for (float y = -2.0f; y <= 2.0f; y += 0.25f)
        for (float x = -2.0f; x <= 2.0f; x += 0.25f) {
            w = mimic::blend_wheel_weights(x, y);
            CHECK(w[0] + w[1] + w[2] + w[3] == doctest::Approx(1.0f));
            for (const float v : w) CHECK(v >= -1e-6f);
        }
    // A point outside lands on the nearest edge; one inside is unchanged.
    const auto in = mimic::clamp_to_blend_wheel(0.1f, 0.1f);
    CHECK(in[0] == 0.1f);
    CHECK(in[1] == 0.1f);
    const auto out = mimic::clamp_to_blend_wheel(0.0f, 3.0f);
    CHECK(out[0] == doctest::Approx(0.0f));
    CHECK(out[1] == doctest::Approx(0.5f));
    CHECK(mimic::clamp_to_blend_wheel(NAN, 0.0f)[0] == 0.0f);

    // Region blending: only the dragged region moves, and it lands on the corner's values.
    const mimic::Design base = mimic::random(11);
    const std::array<mimic::Design, 3> corners{mimic::random(12), mimic::random(13), mimic::random(14)};
    mimic::BlendWheel wheel;
    CHECK(mimic::blend_wheel(base, corners, wheel) == base); // all handles at the centre
    wheel.handle[std::size_t(Feature::Nose)] = mimic::kBlendCorners[1];
    const mimic::Design r = mimic::blend_wheel(base, corners, wheel);
    CHECK(dist(r, corners[1], Feature::Nose) == doctest::Approx(0.0f).epsilon(1e-4));
    CHECK(dist(base, corners[1], Feature::Nose) > 0.1f);
    for (const Feature f : {Feature::Eyes, Feature::Mouth, Feature::Jaw, Feature::Body, Feature::Head})
        CHECK(dist(r, base, f) == doctest::Approx(0.0f));
    // Halfway from the centre to a corner is an even mix of the base and that corner.
    wheel = {};
    wheel.handle[std::size_t(Feature::Mouth)] = {0.5f * c0[0], 0.5f * c0[1]};
    const mimic::Design half = mimic::blend_wheel(base, corners, wheel);
    const mimic::Design ref = mimic::mix(base, corners[0], 0.5f, feature_bit(Feature::Mouth));
    CHECK(dist(half, ref, Feature::Mouth) == doctest::Approx(0.0f).epsilon(1e-4));
    // Fewer than three corners: a missing corner is the base.
    wheel = {};
    wheel.handle[std::size_t(Feature::Eyes)] = mimic::kBlendCorners[2];
    CHECK(mimic::blend_wheel(base, std::span(corners.data(), 1), wheel) == base);
    CHECK(mimic::blend_wheel(base, {}, wheel) == base);
}
