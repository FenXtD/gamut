// SPDX-License-Identifier: Apache-2.0
// MIMIC accessories (ADR-0673): glasses, earring, choker, necklace.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::anatomy;

namespace {
const BodyPart* part(const Body& b, std::string_view n) {
    for (const BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}
math::Vec3 joint(const Body& b, std::string_view n) {
    for (const Joint& j : b.joints)
        if (j.name == n) return j.world_position;
    return {};
}
struct Box {
    math::Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
};
Box box(const Body& b, const BodyPart& p) {
    Box r;
    for (std::uint32_t i = 0; i < p.index_count; ++i) {
        const math::Vec3 v = b.positions[b.indices[p.first_index + i]];
        r.lo = {std::min(r.lo.x, v.x), std::min(r.lo.y, v.y), std::min(r.lo.z, v.z)};
        r.hi = {std::max(r.hi.x, v.x), std::max(r.hi.y, v.y), std::max(r.hi.z, v.z)};
    }
    return r;
}
// Fraction of a part's vertices closer than `gap` to any skin vertex (a crude interpenetration
// measure: accessories are laid at least ~0.6 mm off the skin).
double touching(const Body& b, const BodyPart& p, float gap) {
    const BodyPart& skin = b.parts[0];
    std::vector<math::Vec3> sk;
    for (std::uint32_t i = 0; i < skin.index_count; i += 3) sk.push_back(b.positions[b.indices[skin.first_index + i]]);
    int n = 0, hit = 0;
    for (std::uint32_t i = 0; i < p.index_count; i += 7, ++n) {
        const math::Vec3 v = b.positions[b.indices[p.first_index + i]];
        for (const math::Vec3& s : sk)
            if (math::length(s - v) < gap) {
                ++hit;
                break;
            }
    }
    return n ? double(hit) / n : 0.0;
}
} // namespace

TEST_CASE("MIMIC accessories: glasses sit in front of the eyes, the earring at the left ear, the choker and chain round the neck") {
    Body b = mimic::generate();
    const std::size_t parts0 = b.parts.size(), verts0 = b.positions.size();
    mimic::Accessories a;
    a.glasses = a.earring = a.choker = a.necklace = true;
    REQUIRE(mimic::add_accessories(b, a));
    CHECK(b.positions.size() > verts0);
    CHECK(b.skin_joints.size() == b.positions.size());
    CHECK(b.skin_weights.size() == b.positions.size());
    CHECK(b.uvs.size() == b.positions.size());
    for (const char* n : {"acc_glasses_frame", "acc_glasses_lens", "acc_glasses_pads", "acc_earring_l", "acc_choker", "acc_choker_buckle", "acc_necklace",
                          "acc_necklace_pendant"})
        CHECK_MESSAGE(part(b, n) != nullptr, n);
    CHECK(b.parts.size() == parts0 + 8);
    const math::Vec3 el = joint(b, "Eye.L"), er = joint(b, "Eye.R");
    const Box lens = box(b, *part(b, "acc_glasses_lens"));
    CHECK(lens.lo.z > el.z + 0.012f);            // in front of the corneas
    CHECK(lens.lo.x < er.x - 0.015f);            // each lens covers its eye
    CHECK(lens.hi.x > el.x + 0.015f);
    CHECK(std::abs(lens.lo.x + lens.hi.x) < 0.003f); // centred
    CHECK(part(b, "acc_glasses_frame")->metallic == doctest::Approx(1.0f));
    CHECK(part(b, "acc_glasses_lens")->base_color[3] < 0.5f);
    CHECK(part(b, "acc_glasses_pads")->base_color[3] < 0.5f); // clear silicone (ADR-0691)
    const Box frame = box(b, *part(b, "acc_glasses_frame"));
    CHECK(frame.lo.z < el.z - 0.06f); // temples reach back to the ears
    const Box ear = box(b, *part(b, "acc_earring_l"));
    CHECK(ear.lo.x > 0.05f); // character's left = +x
    CHECK(ear.hi.y < el.y - 0.03f);
    const math::Vec3 neck = joint(b, "Neck"), head = joint(b, "Head");
    const Box ch = box(b, *part(b, "acc_choker"));
    CHECK(ch.lo.y > neck.y);
    CHECK(ch.hi.y < head.y);
    CHECK(ch.hi.x - ch.lo.x < 0.2f); // round the neck, not the shoulders
    const Box nk = box(b, *part(b, "acc_necklace_pendant"));
    CHECK(nk.hi.y < ch.lo.y - 0.04f); // hangs on the chest below the choker
    for (const char* n : {"acc_glasses_frame", "acc_choker", "acc_necklace"}) {
        const double t = touching(b, *part(b, n), 0.0004f);
        MESSAGE(std::string(n) << ": " << t * 100 << " % of vertices within 0.4 mm of a skin vertex");
        CHECK(t < 0.02);
    }
    // Once only.
    CHECK_FALSE(mimic::add_glasses(b));
    CHECK_FALSE(mimic::add_choker(b));
    mimic::EarringOptions right;
    right.side = -1;
    CHECK(mimic::add_earring(b, right)); // the other ear is free
    // Exported with metal materials.
    const auto glb = write_glb(b, "acc");
    const std::string s(glb.begin(), glb.begin() + std::min<std::size_t>(glb.size(), 400000));
    CHECK(s.find("\"metallicFactor\":1") != std::string::npos);
}

TEST_CASE("MIMIC accessories: .gbody lines round-trip through the look") {
    mimic::Look l;
    l.accessories.glasses = true;
    l.accessories.glasses_options.lens_width_mm = 53;
    l.accessories.glasses_options.frame_color = {0.4f, 0.4f, 0.42f};
    l.accessories.choker = true;
    l.accessories.choker_options.buckle = false;
    l.accessories.earring = true;
    l.accessories.earring_options.side = -1;
    const std::string text = mimic::write_look(l);
    CHECK(text.find("accessory.glasses 1") != std::string::npos);
    CHECK(text.find("accessory.glasses.lens_width_mm 53") != std::string::npos);
    const mimic::LookResult r = mimic::parse_look(text);
    CHECK(r.warnings.empty());
    CHECK(r.look.accessories == l.accessories);
    CHECK(mimic::parse_look("accessory.glasses.nope 1\n").warnings.size() == 1);
    CHECK(mimic::parse_look("accessory.glasses.frame_color 1 2\n").warnings.size() == 1);
    // generate(Design, Look) wears them.
    const Body b = mimic::generate(mimic::Design{}, r.look, false);
    CHECK(part(b, "acc_glasses_frame") != nullptr);
    CHECK(part(b, "acc_choker_buckle") == nullptr);
    CHECK(part(b, "acc_earring_r") != nullptr);
}
