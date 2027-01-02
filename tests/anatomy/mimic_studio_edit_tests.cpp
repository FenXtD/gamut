// SPDX-License-Identifier: Apache-2.0
// MIMIC editing support for the Character Creator (ADR-2662): the wardrobe control schema, slot-aware
// wear(), and the character edit history behind undo and redo.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
const BodyPart* part(const Body& b, std::string_view n) {
    for (const BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}
std::size_t count_type(const mimic::Outfit& o, mimic::Garment g) {
    return std::size_t(std::count_if(o.items.begin(), o.items.end(), [g](const mimic::GarmentOptions& x) { return x.type == g; }));
}
} // namespace

TEST_CASE("MIMIC wardrobe editing: every garment has a control schema whose ranges hold their neutrals (ADR-2662)") {
    for (std::size_t i = 0; i < mimic::kGarmentCount; ++i) {
        const auto g = mimic::Garment(i);
        const auto controls = mimic::garment_controls(g);
        INFO(mimic::garments()[i].name);
        CHECK(!controls.empty()); // gloss at least
        CHECK(!mimic::garment_slot(g).empty());
        std::vector<std::string_view> keys;
        for (const auto& c : controls) {
            INFO(c.key);
            REQUIRE(c.field != nullptr);
            CHECK(c.min < c.max);
            CHECK(c.neutral >= c.min);
            CHECK(c.neutral <= c.max);
            CHECK(!c.label.empty());
            CHECK(!c.tooltip.empty());
            CHECK(std::find(keys.begin(), keys.end(), c.key) == keys.end());
            keys.push_back(c.key);
            // The key is one the wear line understands: it round-trips.
            mimic::GarmentOptions o;
            o.type = g;
            mimic::set_control(o, c, c.neutral + 0.5f * (c.max - c.neutral) + (c.integer ? 0.5f : 0.0f));
            if (!(o.*(c.field))) mimic::set_control(o, c, c.min); // the upper half rounded back to the neutral
            REQUIRE(bool(o.*(c.field)));
            mimic::Outfit out;
            out.items.push_back(o);
            const std::string text = mimic::write_outfit(out);
            CHECK(text.find(std::string(" ") + std::string(c.key) + " ") != std::string::npos);
            const mimic::LookResult back = mimic::parse_look("model mimic\n" + text);
            REQUIRE(back.look.outfit.items.size() == 1);
            CHECK(std::abs(mimic::control_value(back.look.outfit.items[0], c) - mimic::control_value(o, c)) < 1e-3f);
        }
    }
    // A skirt is cut by its hem and waist, shoes by sole and laces, tops by their sleeves.
    const auto has = [](mimic::Garment g, std::string_view key) {
        const auto cs = mimic::garment_controls(g);
        return std::any_of(cs.begin(), cs.end(), [&](const mimic::GarmentControl& c) { return c.key == key; });
    };
    CHECK(has(mimic::Garment::Skirt, "hem"));
    CHECK(has(mimic::Garment::Skirt, "pleats"));
    CHECK(has(mimic::Garment::Sneakers, "sole"));
    CHECK(has(mimic::Garment::Sneakers, "laces"));
    CHECK(has(mimic::Garment::TShirt, "sleeve"));
    CHECK(!has(mimic::Garment::Jeans, "sleeve"));
    CHECK(!has(mimic::Garment::Camisole, "sleeve"));
    CHECK(mimic::garment_controls(mimic::Garment(200)).empty());
}

TEST_CASE("MIMIC wardrobe editing: set_control clamps, rounds and clears at the neutral (ADR-2662)") {
    mimic::GarmentOptions o;
    o.type = mimic::Garment::Skirt;
    const auto cs = mimic::garment_controls(o.type);
    const auto find = [&](std::string_view k) {
        for (const auto& c : cs)
            if (c.key == k) return c;
        FAIL("no control " << k);
        return cs.front();
    };
    const mimic::GarmentControl hem = find("hem"), pleats = find("pleats");
    mimic::set_control(o, hem, 5.0f);
    REQUIRE(o.hem);
    CHECK(*o.hem == doctest::Approx(1.0f));
    mimic::set_control(o, hem, hem.neutral);
    CHECK(!o.hem);
    CHECK(mimic::control_value(o, hem) == doctest::Approx(hem.neutral));
    mimic::set_control(o, pleats, 3.2f); // below dress()'s minimum of 8: 8 pleats, not a clamp to plain
    REQUIRE(o.pleats);
    CHECK(*o.pleats == doctest::Approx(8.0f));
    mimic::set_control(o, pleats, 20.6f);
    CHECK(*o.pleats == doctest::Approx(21.0f));
    mimic::set_control(o, pleats, 0.0f);
    CHECK(!o.pleats);
    mimic::set_control(o, hem, std::nanf(""));
    CHECK(!o.hem);
}

TEST_CASE("MIMIC wardrobe editing: each control's neutral builds exactly what the unset cut builds (ADR-2662)") {
    // If a neutral drifted from dress()'s own default, moving a slider to it (which clears the
    // override) would change the garment: compare a garment with every override set to its neutral
    // against the same garment with none.
    const Body base = mimic::generate();
    for (const mimic::Garment g : {mimic::Garment::TShirt, mimic::Garment::Jacket, mimic::Garment::Camisole, mimic::Garment::Jeans,
                                   mimic::Garment::Skirt, mimic::Garment::Dress, mimic::Garment::Robe, mimic::Garment::Sneakers,
                                   mimic::Garment::Boots, mimic::Garment::Belt}) {
        INFO(mimic::garments()[std::size_t(g)].name);
        mimic::Outfit plain;
        plain.texture_size = 0;
        plain.hide_skin = false;
        plain.items.push_back({});
        plain.items[0].type = g;
        mimic::Outfit explicit_neutral = plain;
        for (const auto& c : mimic::garment_controls(g))
            if (c.key != "open") explicit_neutral.items[0].*(c.field) = c.neutral; // open 0 is a slit, unset is closed
        Body a = base, b = base;
        REQUIRE(mimic::dress(a, plain));
        REQUIRE(mimic::dress(b, explicit_neutral));
        REQUIRE(a.positions.size() == b.positions.size());
        float worst = 0;
        for (std::size_t i = 0; i < a.positions.size(); ++i) worst = std::max(worst, math::length(a.positions[i] - b.positions[i]));
        CHECK(worst < 1e-5f);
    }
}

TEST_CASE("MIMIC wardrobe editing: wear replaces garments in the same slot and keeps layers (ADR-2662)") {
    mimic::Outfit o = mimic::outfit_preset("casual"); // t-shirt, jeans, socks, sneakers, briefs
    const std::size_t n = o.items.size();
    mimic::GarmentOptions boots;
    boots.type = mimic::Garment::Boots;
    CHECK(mimic::wear(o, boots) == 1); // the sneakers go
    CHECK(count_type(o, mimic::Garment::Sneakers) == 0);
    CHECK(count_type(o, mimic::Garment::Boots) == 1);
    CHECK(o.items.size() == n);
    mimic::GarmentOptions jacket;
    jacket.type = mimic::Garment::Jacket;
    CHECK(mimic::wear(o, jacket) == 0); // outerwear goes over the t-shirt
    CHECK(o.items.size() == n + 1);
    mimic::GarmentOptions dress;
    dress.type = mimic::Garment::Dress;
    CHECK(mimic::wear(o, dress) == 2); // replaces the t-shirt (top) and the jeans (bottom)
    CHECK(count_type(o, mimic::Garment::TShirt) == 0);
    CHECK(count_type(o, mimic::Garment::Jeans) == 0);
    mimic::GarmentOptions skirt;
    skirt.type = mimic::Garment::Skirt;
    CHECK(mimic::wear(o, skirt) == 1); // takes the dress off
    CHECK(count_type(o, mimic::Garment::Dress) == 0);
    mimic::GarmentOptions belt, strap;
    belt.type = mimic::Garment::Belt;
    strap.type = mimic::Garment::Strap;
    CHECK(mimic::wear(o, belt) == 0);
    CHECK(mimic::wear(o, strap) == 0); // the belt slot takes both
    CHECK(mimic::wear(o, belt) == 1);  // but only one belt
    // The worn order runs from the skin out: briefs and socks first, the jacket last.
    const auto order = mimic::worn_order(o);
    REQUIRE(order.size() == o.items.size());
    CHECK(o.items[order.front()].type == mimic::Garment::Briefs);
    int last_layer = -1;
    for (std::size_t i : order) {
        const int layer = mimic::garments()[std::size_t(o.items[i].type)].layer;
        CHECK(layer >= last_layer);
        last_layer = layer;
    }
    CHECK(mimic::take_off(o, 0));
    CHECK(!mimic::take_off(o, 99));
    // The edited outfit still dresses a body.
    mimic::Design d;
    mimic::Look look;
    look.outfit = o;
    look.outfit.texture_size = 0;
    const Body body = mimic::generate(d, look, false);
    CHECK(part(body, "cloth_skirt") != nullptr);
    CHECK(part(body, "cloth_boots") != nullptr);
    CHECK(part(body, "cloth_jacket") != nullptr);
}

TEST_CASE("MIMIC edit history: undo and redo walk whole character states (ADR-2662)") {
    mimic::CharacterState s0;
    mimic::EditHistory h(4);
    h.reset(s0);
    CHECK(!h.can_undo());
    CHECK(!h.can_redo());
    CHECK(!h.commit(s0, "Face")); // no change, nothing recorded
    mimic::CharacterState s1 = s0;
    s1.design.raw.face[0] = 0.5f;
    CHECK(h.commit(s1, mimic::describe_change(s0, s1)));
    CHECK(h.undo_label() == "Face");
    mimic::CharacterState s2 = s1;
    mimic::GarmentOptions shirt;
    shirt.type = mimic::Garment::TShirt;
    (void)mimic::wear(s2.look.outfit, shirt);
    CHECK(mimic::describe_change(s1, s2) == "Wardrobe");
    CHECK(h.commit(s2, "Wardrobe"));
    const mimic::CharacterState* u = h.undo();
    REQUIRE(u);
    CHECK(*u == s1);
    CHECK(h.redo_label() == "Wardrobe");
    u = h.undo();
    REQUIRE(u);
    CHECK(*u == s0);
    CHECK(h.undo() == nullptr);
    u = h.redo();
    REQUIRE(u);
    CHECK(*u == s1);
    // A new edit drops the redo branch.
    mimic::CharacterState s3 = s1;
    s3.look.hair_style = mimic::HairStyle::Bob;
    CHECK(mimic::describe_change(s1, s3) == "Hair");
    CHECK(h.commit(s3, "Hair"));
    CHECK(!h.can_redo());
    CHECK(*h.current() == s3);
    // Merged edits of the same label are one step; merging back to the start removes the step.
    mimic::CharacterState s4 = s3;
    s4.look.hair_length = 1.2f;
    CHECK(h.commit(s4, "Hair length", false));
    const std::size_t at = h.position();
    mimic::CharacterState s5 = s4;
    s5.look.hair_length = 1.4f;
    CHECK(h.commit(s5, "Hair length", true));
    CHECK(h.position() == at);
    CHECK(h.commit(s3, "Hair length", true)); // typed back to the value before the edit
    CHECK(h.position() == at - 1);
    CHECK(*h.current() == s3);
    // The limit keeps the newest states.
    for (int i = 0; i < 10; ++i) {
        mimic::CharacterState si = s3;
        si.design.raw.height_cm = 150.0f + float(i);
        CHECK(h.commit(si, "Body"));
    }
    CHECK(h.size() == 4);
    CHECK(h.current()->design.raw.height_cm == doctest::Approx(159.0f));
    int steps = 0;
    while (h.undo()) ++steps;
    CHECK(steps == 3);
    // describe_change names two areas, or "Edit" for more.
    mimic::CharacterState a, b;
    b.design.raw.face[1] = 0.2f;
    b.look.accessories.glasses = true;
    CHECK(mimic::describe_change(a, b) == "Face and Accessories");
    b.design.sliders.value[0] = 1.0f;
    CHECK(mimic::describe_change(a, b) == "Edit");
    CHECK(mimic::describe_change(a, a) == "Edit");
}

TEST_CASE("MIMIC look: hair.cut names a haircut, round-trips and rejects bad names (ADR-2671)") {
    CHECK(mimic::valid_haircut_name("high_ponytail"));
    CHECK(mimic::valid_haircut_name("a1"));
    CHECK_FALSE(mimic::valid_haircut_name(""));
    CHECK_FALSE(mimic::valid_haircut_name("Bob"));
    CHECK_FALSE(mimic::valid_haircut_name("bob cut"));
    CHECK_FALSE(mimic::valid_haircut_name("../bob"));
    CHECK_FALSE(mimic::valid_haircut_name(std::string(mimic::kHaircutNameMax + 1, 'a')));
    mimic::Look look;
    CHECK(mimic::write_look(look).find("hair.cut") == std::string::npos);
    look.haircut = "curtain_bangs";
    const std::string text = mimic::write_look(look);
    CHECK(text.find("hair.cut curtain_bangs\n") != std::string::npos);
    const auto back = mimic::parse_look(text);
    CHECK(back.warnings.empty());
    CHECK(back.look.haircut == "curtain_bangs");
    CHECK(back.look == look);
    const auto bad = mimic::parse_look("hair.cut Bad/Name\n");
    CHECK(bad.warnings.size() == 1);
    CHECK(bad.look.haircut.empty());
    // The Creator's undo history names the change.
    mimic::CharacterState a, b;
    b.look.haircut = "bob";
    CHECK(mimic::describe_change(a, b) == "Hair");
}
