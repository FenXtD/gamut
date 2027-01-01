// SPDX-License-Identifier: Apache-2.0
// MIMIC heritage generator (ADR-0792): population-informed starting points blended by weight, with
// the full individual variation of random() kept on top.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <ostream>
#include <set>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {

mimic::HeritageMix one(std::string_view name, std::uint64_t seed, float sex = 0.0f) {
    mimic::HeritageMix m;
    const int h = mimic::heritage_index(name);
    REQUIRE(h >= 0);
    m.weight[std::size_t(h)] = 1.0f;
    m.seed = seed;
    m.sex = sex;
    return m;
}

float face(const mimic::Design& d, mimic::FaceShape s) { return d.raw.face[std::size_t(s)]; }

// Mean of one face control over many people of a heritage.
float mean_face(std::string_view name, mimic::FaceShape s, int n = 40) {
    float sum = 0;
    for (int i = 1; i <= n; ++i) sum += face(mimic::heritage_design(one(name, std::uint64_t(i))), s);
    return sum / float(n);
}

} // namespace

TEST_CASE("heritage table: unique names, labels, regions and plausible heights (ADR-0792)") {
    const auto list = mimic::heritages();
    REQUIRE(list.size() == mimic::kHeritageCount);
    std::set<std::string_view> names;
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto& h = list[i];
        CHECK(names.insert(h.name).second);
        CHECK(mimic::heritage_index(h.name) == int(i));
        CHECK_FALSE(h.label.empty());
        CHECK_FALSE(h.region.empty());
        CHECK(h.height_male_cm > 160.0f);
        CHECK(h.height_male_cm < 190.0f);
        CHECK(h.height_female_cm > 145.0f);
        CHECK(h.height_female_cm < h.height_male_cm);
    }
    CHECK(mimic::heritage_index("martian") == -1);
}

TEST_CASE("parse_heritage reads weights, bare names and reports errors (ADR-0792)") {
    mimic::HeritageMix m;
    m.seed = 9;
    CHECK(mimic::parse_heritage("west_african=0.6, east_asian=0.4", m).empty());
    CHECK(m.seed == 9);
    CHECK(m.weight[std::size_t(mimic::heritage_index("west_african"))] == doctest::Approx(0.6f));
    CHECK(m.weight[std::size_t(mimic::heritage_index("east_asian"))] == doctest::Approx(0.4f));
    CHECK(mimic::parse_heritage("south_asian", m).empty());
    CHECK(m.weight[std::size_t(mimic::heritage_index("south_asian"))] == 1.0f);
    CHECK(m.weight[std::size_t(mimic::heritage_index("west_african"))] == 0.0f);
    const mimic::HeritageMix before = m;
    CHECK_FALSE(mimic::parse_heritage("atlantean=1", m).empty());
    CHECK_FALSE(mimic::parse_heritage("east_asian=-1", m).empty());
    CHECK_FALSE(mimic::parse_heritage("east_asian=abc", m).empty());
    CHECK_FALSE(mimic::parse_heritage("east_asian=0", m).empty());
    CHECK(m == before); // a failed parse leaves the mix as it was
}

TEST_CASE("heritage designs are reproducible, varied and in range (ADR-0792)") {
    const auto a = mimic::heritage_design(one("east_african", 3));
    CHECK(a == mimic::heritage_design(one("east_african", 3)));
    CHECK_FALSE(a == mimic::heritage_design(one("east_african", 4)));
    for (const auto& h : mimic::heritages())
        for (std::uint64_t s = 1; s <= 6; ++s) {
            const auto d = mimic::heritage_design(one(h.name, s, s % 2 ? 1.0f : -1.0f));
            for (const float v : d.raw.face) {
                CHECK(v >= -1.0f);
                CHECK(v <= 1.0f);
            }
            // Stylisation shapes are art controls and stay at 0.
            CHECK(face(d, mimic::FaceShape::NoseSize) == 0.0f);
            CHECK(face(d, mimic::FaceShape::EyeScale) == 0.0f);
            CHECK(d.raw.height_cm > 135.0f);
            CHECK(d.raw.height_cm < 205.0f);
            CHECK(d.raw.asymmetry == 1.0f);
        }
}

TEST_CASE("heritage averages move the face controls the way the anthropometry does (ADR-0792)") {
    using F = mimic::FaceShape;
    // Farkas 2005: wider noses in West African and Aboriginal Australian samples, a higher, more
    // projecting dorsum in European and West Asian ones, an upper-lid fold in East Asian ones.
    CHECK(mean_face("west_african", F::NoseWidth) > mean_face("northern_european", F::NoseWidth) + 0.6f);
    CHECK(mean_face("middle_eastern", F::NoseBridge) > mean_face("east_asian", F::NoseBridge) + 0.6f);
    CHECK(mean_face("east_asian", F::LidFold) > mean_face("northern_european", F::LidFold) + 0.6f);
    CHECK(mean_face("west_african", F::LowerLip) > mean_face("northern_european", F::LowerLip) + 0.5f);
    CHECK(mean_face("australian_aboriginal", F::BrowRidge) > mean_face("east_asian", F::BrowRidge) + 0.6f);
    // Individual variation stays larger than nothing: people of one heritage differ.
    std::set<float> widths;
    for (std::uint64_t s = 1; s <= 10; ++s) widths.insert(face(mimic::heritage_design(one("west_african", s)), F::NoseWidth));
    CHECK(widths.size() >= 8);
}

TEST_CASE("a mixed heritage lands between its parents; strength and variation scale (ADR-0792)") {
    using F = mimic::FaceShape;
    mimic::HeritageMix a = one("east_asian", 5), b = one("west_african", 5), mix = a;
    mix.weight[std::size_t(mimic::heritage_index("west_african"))] = 1.0f;
    a.variation = b.variation = mix.variation = 0.0f; // the blended average face
    const float fa = face(mimic::heritage_design(a), F::NoseBridge), fb = face(mimic::heritage_design(b), F::NoseBridge);
    const float fm = face(mimic::heritage_design(mix), F::NoseBridge);
    CHECK(fm == doctest::Approx(0.5f * (fa + fb)).epsilon(0.02));
    mimic::HeritageMix off = a;
    off.strength = 0.0f;
    for (const float v : mimic::heritage_design(off).raw.face) CHECK(v == 0.0f);
    // Weights are relative: 2:2 is the same person as 1:1.
    mimic::HeritageMix twice = mix;
    for (float& w : twice.weight) w *= 2.0f;
    CHECK(mimic::heritage_design(twice) == mimic::heritage_design(mix));
}

TEST_CASE("heritage height follows the region and sex (ADR-0792)") {
    float north = 0, south_east = 0, women = 0, men = 0;
    for (std::uint64_t s = 1; s <= 40; ++s) {
        north += mimic::heritage_design(one("northern_european", s, 1)).raw.height_cm;
        south_east += mimic::heritage_design(one("southeast_asian", s, 1)).raw.height_cm;
        women += mimic::heritage_design(one("south_asian", s, -1)).raw.height_cm;
        men += mimic::heritage_design(one("south_asian", s, 1)).raw.height_cm;
    }
    CHECK(north / 40 > south_east / 40 + 10.0f);
    CHECK(men / 40 > women / 40 + 9.0f);
    CHECK(women / 40 == doctest::Approx(155.0f).epsilon(0.03));
}

TEST_CASE("heritage looks: tone ranges, hair texture, facial hair and round trip (ADR-0792)") {
    mimic::Look keep;
    keep.texture_size = 256;
    CHECK(mimic::heritage_look(one("south_asian", 2), keep) == mimic::heritage_look(one("south_asian", 2), keep));
    int coily = 0, straight = 0, women_beards = 0, men_beards = 0;
    float dark = 0, light = 0;
    for (std::uint64_t s = 1; s <= 60; ++s) {
        const auto wa = mimic::heritage_look(one("west_african", s, -1), keep);
        const auto ne = mimic::heritage_look(one("northern_european", s, 1), keep);
        const auto ea = mimic::heritage_look(one("east_asian", s, 1), keep);
        CHECK(wa.texture_size == 256);
        CHECK(wa.skin.tone >= 0.70f);
        CHECK(ne.skin.tone <= 0.22f);
        CHECK(wa.flat_color == mimic::skin_base_color(wa.skin));
        dark += wa.skin.tone, light += ne.skin.tone;
        // Tightly curled hair: an afro or curly style, or any style carrying a strong curl.
        coily += wa.hair_style == mimic::HairStyle::Afro || wa.hair_style == mimic::HairStyle::Curly || wa.hair.curl >= 0.8f;
        straight += ea.hair.curl == 0.0f && ea.hair_style != mimic::HairStyle::Curly && ea.hair_style != mimic::HairStyle::Afro;
        women_beards += wa.beard_style != mimic::BeardStyle::None || wa.skin.stubble > 0;
        men_beards += ne.beard_style != mimic::BeardStyle::None || ne.skin.stubble > 0;
        if (s % 15 == 0) {
            const auto back = mimic::parse_look(mimic::write_look(wa));
            CHECK(back.warnings.empty());
            CHECK(back.look == wa);
        }
    }
    CHECK(dark / 60 > light / 60 + 0.6f);
    CHECK(coily >= 45);
    CHECK(straight >= 45);
    CHECK(women_beards == 0);
    CHECK(men_beards >= 10);
}

TEST_CASE("a heritage person generates a valid body (ADR-0792)") {
    mimic::HeritageMix m = one("pacific_islander", 7, -0.6f);
    m.weight[std::size_t(mimic::heritage_index("east_asian"))] = 0.5f;
    const mimic::Design d = mimic::heritage_design(m);
    mimic::Look look = mimic::heritage_look(m);
    look.hair_style = mimic::HairStyle::None; // keep the test fast
    const Body b = mimic::generate(d, look, false);
    CHECK(b.model == Model::Mimic);
    CHECK(validate(b).empty());
    const auto text = mimic::write_text(d);
    CHECK(mimic::parse_text(text).design == d);
}

TEST_CASE("heritage weights near FLT_MAX blend like their ratio (ADR-1423)") {
    // Two weights of 3e38 overflowed the float total to infinity and the mix vanished.
    mimic::HeritageMix small = one("west_african", 7), huge = one("west_african", 7);
    const auto h = std::size_t(mimic::heritage_index("east_asian"));
    small.weight[h] = 1.0f;
    huge.weight[std::size_t(mimic::heritage_index("west_african"))] = 3.0e38f;
    huge.weight[h] = 3.0e38f;
    CHECK(mimic::write_text(mimic::heritage_design(huge)) == mimic::write_text(mimic::heritage_design(small)));
}
