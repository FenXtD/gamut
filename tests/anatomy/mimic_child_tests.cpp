// SPDX-License-Identifier: Apache-2.0
// MIMIC child proportions (issue #37, ADR-2490): age_years 4..18 retargets the rest skeleton and
// skin to paediatric head and leg ratios, turns adult-only detail off and dresses the body.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/tissue.hpp"

#include <doctest.h>

#include <cmath>
#include <cstring>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {

bool same_mesh(const Body& a, const Body& b) {
    return a.positions.size() == b.positions.size() && a.indices == b.indices &&
           std::memcmp(a.positions.data(), b.positions.data(), a.positions.size() * sizeof(math::Vec3)) == 0;
}

mimic::Params preset(const char* id) {
    const mimic::Preset* p = mimic::find_preset(id);
    REQUIRE(p);
    return p->design.resolve();
}

} // namespace

TEST_CASE("MIMIC child: head and leg ratios at 6, 9 and 12 are within 1 SD of the references (ADR-2490)") {
    for (const char* id : {"average_female", "average_male"}) {
        const mimic::Params adult_params = preset(id);
        const Body adult = mimic::generate(adult_params);
        float last_stature = 0;
        for (const float age : {6.0f, 9.0f, 12.0f}) {
            mimic::Params p = adult_params;
            p.age_years = age;
            const Body b = mimic::generate(p);
            CHECK(b.age_years == age);
            CHECK(validate(b).empty());
            const mimic::AgeProportions m = mimic::age_proportions(b);
            const mimic::AgeReference r = mimic::age_reference(age, b.landmark_fade.masculine);
            MESSAGE(std::string(id) << " " << age << ": stature " << m.stature_m << " m (ref " << r.stature_cm << " cm), head " << m.head << " (ref "
                       << r.head << " +- " << r.head_sd << "), leg " << m.leg << " (ref " << r.leg << " +- " << r.leg_sd << ")");
            CHECK(std::fabs(m.head - r.head) <= r.head_sd);
            CHECK(std::fabs(m.leg - r.leg) <= r.leg_sd);
            // Shorter than the adult in the reference's ratio, and growing with age.
            const float want = mimic::age_proportions(adult).stature_m * r.stature_cm / mimic::age_reference(18, b.landmark_fade.masculine).stature_cm;
            CHECK(m.stature_m == doctest::Approx(want).epsilon(0.01));
            CHECK(m.stature_m > last_stature);
            last_stature = m.stature_m;
            // The skeleton and sockets moved with the skin: the head joint sits inside the head.
            CHECK(b.head_scale > 1.0f);
            CHECK(b.joints.size() == adult.joints.size());
            CHECK(b.positions.size() == adult.positions.size());
        }
    }
}

TEST_CASE("MIMIC child: age 0 and 18 are the adult body, unchanged (ADR-2490)") {
    const Body adult = mimic::generate(mimic::Params{});
    mimic::Params p;
    p.age_years = 18;
    const Body at18 = mimic::generate(p);
    CHECK(same_mesh(adult, at18));
    CHECK(at18.age_years == 0);
    p.age_years = std::nanf("");
    CHECK(same_mesh(adult, mimic::generate(p)));
    CHECK(adult.age_years == 0);
}

TEST_CASE("MIMIC child: adult-only detail is zeroed below 18 whatever the design says (ADR-2490)") {
    mimic::Params plain = preset("average_female");
    plain.age_years = 9;
    mimic::Params explicit_ = plain;
    explicit_.genitals.vulva = 1;
    explicit_.genitals.labia_majora = 1;
    explicit_.genitals.clitoral_hood = 1;
    explicit_.detail.cleavage = 1;
    explicit_.detail.bust_height = 1;
    explicit_.detail.ptosis = 1;
    explicit_.detail.areola = 1;
    explicit_.detail.nipple = 1;
    explicit_.girth[std::size_t(mimic::Girth::Bust)] = 1;
    const Body a = mimic::generate(plain), b = mimic::generate(explicit_);
    CHECK(!b.genitals.ok);
    CHECK(same_mesh(a, b));
    // The same design as an adult does take the detail.
    explicit_.age_years = 0;
    plain.age_years = 0;
    CHECK(!same_mesh(mimic::generate(plain), mimic::generate(explicit_)));
}

TEST_CASE("MIMIC child: no breast or buttock soft tissue (ADR-2490)") {
    mimic::Params p = preset("average_female");
    p.age_years = 12;
    const tissue::CharacterTissue t = tissue::character_tissue(mimic::generate(p));
    CHECK(t.profile.quality == tissue::Quality::Off);
    CHECK(tissue::character_tissue(mimic::generate(preset("average_female"))).profile.quality != tissue::Quality::Off);
}

TEST_CASE("MIMIC child: a design with a look is always dressed (ADR-2490)") {
    mimic::Design d{preset("average_male"), {}};
    d.raw.age_years = 9;
    const mimic::Look bare; // no outfit
    const Body b = mimic::generate(d, bare, false);
    std::size_t open_parts = 0; // garment shells are open at their hems
    for (const BodyPart& part : b.parts) open_parts += part.open ? 1 : 0;
    CHECK(open_parts > 0);
    CHECK(b.parts.size() > mimic::generate(d.resolve()).parts.size());
    const mimic::ClothPenetration cp = mimic::cloth_penetration(b);
    MESSAGE("casual outfit on a 9-year-old: " << cp.inside << " of " << cp.checked << " garment vertices inside the skin");
    CHECK(cp.checked > 0);
    CHECK(cp.inside * 100 <= cp.checked); // under 1 % at rest
}

TEST_CASE("MIMIC child: age_years round-trips through the .gbody text (ADR-2490)") {
    mimic::Design d;
    d.raw.age_years = 7.5f;
    const std::string text = mimic::write_text(d);
    CHECK(text.find("age_years 7.5") != std::string::npos);
    const auto r = mimic::parse_text(text);
    CHECK(r.warnings.empty());
    CHECK(r.design.raw.age_years == doctest::Approx(7.5f));
    CHECK(mimic::write_text(mimic::Design{}).find("age_years") == std::string::npos);
}

TEST_CASE("MIMIC child: the Creator's age range stays a child and builds one (ADR-2670)") {
    CHECK_FALSE(mimic::is_child_age(0.0f));
    CHECK_FALSE(mimic::is_child_age(18.0f));
    CHECK_FALSE(mimic::is_child_age(-3.0f));
    CHECK_FALSE(mimic::is_child_age(std::nanf("")));
    CHECK(mimic::is_child_age(mimic::kChildAgeMin));
    CHECK(mimic::is_child_age(mimic::kChildAgeMax));
    CHECK(mimic::clamp_child_age(1.0f) == mimic::kChildAgeMin);
    CHECK(mimic::clamp_child_age(40.0f) == mimic::kChildAgeMax);
    CHECK(mimic::clamp_child_age(std::nanf("")) == mimic::kChildAgeMin);
    CHECK(mimic::clamp_child_age(9.5f) == doctest::Approx(9.5f));
    // Every value the Age row can hold is a child for generate(), and is written to .gbody.
    for (const float a : {mimic::kChildAgeMin, 9.0f, mimic::kChildAgeMax}) {
        mimic::Design d;
        d.raw.age_years = mimic::clamp_child_age(a);
        CHECK(mimic::is_child_age(d.resolve().age_years));
        CHECK(mimic::write_text(d).find("age_years") != std::string::npos);
    }
}
