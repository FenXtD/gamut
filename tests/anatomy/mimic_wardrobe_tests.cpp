// SPDX-License-Identifier: Apache-2.0
// MIMIC wardrobe (ADR-0770): garments cut from the body's own surface.
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <cstring>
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
} // namespace

TEST_CASE("MIMIC wardrobe: an outfit adds one shell per garment outside the skin and hides the covered skin (ADR-0770)") {
    Body b = mimic::generate();
    mimic::Outfit o = mimic::outfit_preset("casual");
    o.texture_size = 0;
    REQUIRE(o.items.size() == 5);
    mimic::DressStats st;
    REQUIRE(mimic::dress(b, o, &st));
    CHECK(st.garments == 5);
    for (const char* n : {"cloth_t_shirt", "cloth_jeans", "cloth_socks", "cloth_sneakers", "cloth_briefs"}) {
        const BodyPart* p = part(b, n);
        REQUIRE_MESSAGE(p != nullptr, n);
        CHECK(p->open);
        CHECK(p->index_count > 300);
    }
    const BodyPart* hidden = part(b, "skin_hidden");
    REQUIRE(hidden != nullptr);
    CHECK(hidden->hidden);
    CHECK(st.hidden_skin > 1000);
    // Shell vertices end inside the skin only in deep folds (armpit, crotch).
    CHECK(st.checked > 10000);
    CHECK(double(st.inside) < 0.01 * double(st.checked));
    CHECK(anatomy::validate(b).empty());
    CHECK_FALSE(mimic::dress(b, o)); // already dressed
}

TEST_CASE("MIMIC wardrobe: wear lines round-trip through the look text and dress the generated body (ADR-0770)") {
    mimic::Look l;
    std::vector<std::string_view> f{"t_shirt", "color", "0.5", "0.1", "0.1", "fabric", "rib", "fit", "1.5", "length", "0.8"};
    CHECK(mimic::parse_outfit_line(l.outfit, "wear", f).empty());
    CHECK_FALSE(mimic::parse_outfit_line(l.outfit, "wear", std::vector<std::string_view>{"cape"}).empty());
    CHECK(l.outfit.items.size() == 1);
    l.outfit.texture_size = 0;
    const std::string text = mimic::write_look(l);
    CHECK(text.find("wear t_shirt color 0.5 ") != std::string::npos);
    CHECK(text.find(" fabric rib fit 1.5 length ") != std::string::npos);
    const mimic::LookResult r = mimic::parse_look(text);
    CHECK(r.warnings.empty());
    CHECK(r.look.outfit == l.outfit);
    const Body b = mimic::generate(mimic::Design{}, r.look, false);
    CHECK(part(b, "cloth_t_shirt") != nullptr);
}

TEST_CASE("MIMIC wardrobe: cut overrides and the jacket, crop top, belt, strap and glove kinds (ADR-0771)") {
    Body b = mimic::generate();
    const auto joint_y = [&](std::string_view n) {
        for (const Joint& j : b.joints)
            if (j.name == n) return j.world_position.y;
        return 0.0f;
    };
    const float hips = joint_y("Hips"), U = joint_y("Neck") - hips;
    mimic::Outfit o;
    o.texture_size = 0;
    const auto add = [&](mimic::Garment g) -> mimic::GarmentOptions& {
        o.items.push_back({});
        o.items.back().type = g;
        return o.items.back();
    };
    add(mimic::Garment::CropTop).plunge = 0.3f;
    mimic::GarmentOptions& b1 = add(mimic::Garment::Belt);
    b1.at = 0.40f, b1.width = 0.03f;
    add(mimic::Garment::Belt).at = 0.48f;
    add(mimic::Garment::Strap);
    add(mimic::Garment::Gloves);
    mimic::GarmentOptions& jk = add(mimic::Garment::Jacket);
    jk.open = 0.05f, jk.hem = -0.1f, jk.gloss = 0.6f;
    REQUIRE(mimic::dress(b, o));
    for (const char* n : {"cloth_crop_top", "cloth_belt", "cloth_belt_2", "cloth_strap", "cloth_gloves", "cloth_jacket"})
        CHECK_MESSAGE(part(b, n) != nullptr, n);
    const auto span = [&](const BodyPart& p, auto&& keep) {
        float lo = 1e9f, hi = -1e9f;
        for (std::uint32_t i = 0; i < p.index_count; ++i) {
            const math::Vec3 v = b.positions[b.indices[p.first_index + i]];
            if (keep(v)) lo = std::min(lo, v.y), hi = std::max(hi, v.y);
        }
        return std::pair{lo, hi};
    };
    const auto all = [](math::Vec3) { return true; };
    // The belt is a band about 3 cm tall round the body at 0.4 U.
    const auto [blo, bhi] = span(*part(b, "cloth_belt"), all);
    CHECK(bhi - blo < 0.05f);
    CHECK((blo + bhi) * 0.5f == doctest::Approx(hips + 0.40f * U).epsilon(0.02));
    // The cropped jacket and top end above the hips.
    CHECK(span(*part(b, "cloth_jacket"), all).first > hips);
    CHECK(span(*part(b, "cloth_crop_top"), all).first > hips + 0.2f * U);
    // The open jacket leaves the centre front bare; its back is whole.
    const auto centre_front = [&](math::Vec3 v) { return std::abs(v.x) < 0.02f && v.z > 0.05f; };
    const auto centre_back = [&](math::Vec3 v) { return std::abs(v.x) < 0.02f && v.z < -0.0f; };
    CHECK(span(*part(b, "cloth_jacket"), centre_front).first > 1e8f);
    CHECK(span(*part(b, "cloth_jacket"), centre_back).first < 1e8f);
    // The plunge opens the top's centre front well below the collarbones.
    CHECK(span(*part(b, "cloth_crop_top"), centre_front).second < joint_y("Neck") - 0.3f * U);
    CHECK(part(b, "cloth_jacket")->roughness < 0.6f);
    CHECK(anatomy::validate(b).empty());

    // Overrides round-trip through the look text.
    mimic::Look l;
    l.outfit = o;
    const mimic::LookResult r = mimic::parse_look(mimic::write_look(l));
    CHECK(r.warnings.empty());
    CHECK(r.look.outfit == o);
}

TEST_CASE("MIMIC wardrobe: a collar folds the neckline back into lapels lying on the garment (ADR-0773)") {
    const auto dressed = [](float collar, mimic::DressStats& st) {
        Body b = mimic::generate();
        mimic::Outfit o;
        o.texture_size = 0;
        o.items.push_back({});
        mimic::GarmentOptions& jk = o.items.back();
        jk.type = mimic::Garment::Jacket;
        jk.open = 0.08f, jk.plunge = 0.4f, jk.hem = -0.1f;
        if (collar > 0) jk.collar = collar;
        REQUIRE(mimic::dress(b, o, &st));
        return b;
    };
    mimic::DressStats plain, lapel;
    const Body a = dressed(0, plain);
    const Body b = dressed(0.07f, lapel);
    CHECK(plain.collar_edges == 0);
    CHECK(lapel.collar_edges > 20);
    CHECK(part(b, "cloth_jacket")->index_count > part(a, "cloth_jacket")->index_count);
    // The lapels stay on the garment: no new vertex strays far from the plain jacket's bounds.
    const auto bounds = [](const Body& body) {
        const BodyPart* p = part(body, "cloth_jacket");
        math::Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
        for (std::uint32_t i = 0; i < p->index_count; ++i) {
            const math::Vec3 v = body.positions[body.indices[p->first_index + i]];
            lo = math::min(lo, v), hi = math::max(hi, v);
        }
        return std::pair{lo, hi};
    };
    const auto [alo, ahi] = bounds(a);
    const auto [blo, bhi] = bounds(b);
    CHECK(bhi.y < ahi.y + 0.03f);
    CHECK(bhi.z < ahi.z + 0.02f);
    CHECK(blo.x > alo.x - 0.02f);
    CHECK(anatomy::validate(b).empty());
    mimic::Look l;
    l.outfit.items.push_back({});
    l.outfit.items.back().type = mimic::Garment::Jacket;
    l.outfit.items.back().collar = 0.07f;
    CHECK(mimic::parse_look(mimic::write_look(l)).look.outfit == l.outfit);
}

TEST_CASE("MIMIC wardrobe: a halter top leaves the shoulders and back bare and rises to the neck in two straps (ADR-0774)") {
    Body b = mimic::generate();
    const auto joint_y = [&](std::string_view n) {
        for (const Joint& j : b.joints)
            if (j.name == n) return j.world_position.y;
        return 0.0f;
    };
    const float hips = joint_y("Hips"), neck = joint_y("Neck"), U = neck - hips;
    mimic::Outfit o;
    o.texture_size = 0;
    o.items.push_back({});
    mimic::GarmentOptions& top = o.items.back();
    top.type = mimic::Garment::CropTop;
    top.neck = 0.2f, top.plunge = 0.2f, top.halter = 0.028f;
    REQUIRE(mimic::dress(b, o));
    const BodyPart* p = part(b, "cloth_crop_top");
    REQUIRE(p != nullptr);
    const float edge = neck + 0.02f * U / 0.59f - 0.2f * U;
    int back_above = 0, strap_front = 0, shoulder = 0;
    for (std::uint32_t i = 0; i < p->index_count; ++i) {
        const math::Vec3 v = b.positions[b.indices[p->first_index + i]];
        if (v.z < -0.03f && v.y > edge + 0.03f) ++back_above;                      // nothing up the back
        if (v.z > 0.0f && v.y > edge + 0.06f && std::abs(v.x) < 0.09f) ++strap_front; // straps in front
        if (std::abs(v.x) > 0.13f && v.y > edge + 0.05f) ++shoulder;                // bare shoulders
    }
    CHECK(back_above == 0);
    CHECK(shoulder == 0);
    CHECK(strap_front > 20);
    CHECK(anatomy::validate(b).empty());
    mimic::Look l;
    l.outfit = o;
    const std::string text = mimic::write_look(l);
    CHECK(text.find(" halter 0.028") != std::string::npos);
    const mimic::LookResult r = mimic::parse_look(text);
    CHECK(r.warnings.empty());
    CHECK(r.look.outfit == o);
}

TEST_CASE("MIMIC wardrobe: belts and straps carry metal buckles on the front (ADR-0776)") {
    Body b = mimic::generate();
    mimic::Outfit o;
    o.texture_size = 0;
    mimic::GarmentOptions belt;
    belt.type = mimic::Garment::Belt;
    belt.at = 0.4f, belt.width = 0.035f, belt.buckle = 0.04f, belt.offset = 0.06f;
    mimic::GarmentOptions strap;
    strap.type = mimic::Garment::Strap;
    strap.at = 0.4f, strap.width = 0.022f, strap.buckle = 0.03f;
    o.items = {belt, strap};
    REQUIRE(mimic::dress(b, o));
    const BodyPart* bb = part(b, "cloth_belt_buckle");
    const BodyPart* sb = part(b, "cloth_strap_buckle");
    REQUIRE(bb != nullptr);
    REQUIRE(sb != nullptr);
    CHECK(bb->metallic == doctest::Approx(1.0f));
    float bx = 0, bz = 0, lo = 1e9f, hi = -1e9f;
    for (std::uint32_t i = 0; i < bb->index_count; ++i) {
        const math::Vec3 v = b.positions[b.indices[bb->first_index + i]];
        bx += v.x, bz += v.z, lo = std::min(lo, v.y), hi = std::max(hi, v.y);
    }
    bx /= float(bb->index_count), bz /= float(bb->index_count);
    CHECK(bx == doctest::Approx(0.06f).epsilon(0.5)); // at the offset, on the front
    CHECK(bz > 0.05f);
    CHECK(hi - lo == doctest::Approx(0.04f).epsilon(0.2));
    int left = 0, right = 0; // one slider on each strap
    for (std::uint32_t i = 0; i < sb->index_count; ++i) (b.positions[b.indices[sb->first_index + i]].x > 0 ? right : left)++;
    CHECK(left == right);
    CHECK(anatomy::validate(b).empty());
    mimic::Look l;
    l.outfit = o;
    const std::string text = mimic::write_look(l);
    CHECK(text.find(" buckle 0.0") != std::string::npos);
    CHECK(mimic::parse_look(text).look.outfit == o);
    // Without the key nothing is added.
    Body c = mimic::generate();
    o.items[0].buckle.reset(), o.items[1].buckle.reset();
    REQUIRE(mimic::dress(c, o));
    CHECK(part(c, "cloth_belt_buckle") == nullptr);
}

TEST_CASE("MIMIC wardrobe: tops and bottoms settle into a drape that stays outside the skin (ADR-1700)") {
    const Body base = mimic::generate();
    CHECK(mimic::cloth_penetration(base).checked == 0); // nothing to test on a bare body
    mimic::Outfit o = mimic::outfit_preset("office");
    o.texture_size = 0;
    Body fitted = base, draped = base;
    mimic::Outfit flat = o;
    for (auto& it : flat.items) it.drape = 0.0f;
    mimic::DressStats sf, sd;
    REQUIRE(mimic::dress(fitted, flat, &sf));
    REQUIRE(mimic::dress(draped, o, &sd));
    CHECK(sf.draped == 0);
    CHECK(sd.draped == 2); // the long-sleeve top and the trousers
    CHECK(sd.drape_max_mm > 5.0f);  // sleeves and legs hang and fold
    CHECK(sd.drape_max_mm < 60.0f); // tethered: nothing flies off
    const mimic::ClothPenetration pf = mimic::cloth_penetration(fitted), pd = mimic::cloth_penetration(draped);
    CHECK(pf.checked > 20000);
    CHECK(pd.inside <= pf.inside + pf.checked / 1000); // settling adds no real penetration
    CHECK(double(pd.inside) < 0.005 * double(pd.checked));
    CHECK(pd.where.size() <= 256);
    CHECK(anatomy::validate(draped).empty());
}

TEST_CASE("MIMIC wardrobe: the drape amount round-trips through wear lines (ADR-1700)") {
    mimic::Outfit o;
    CHECK(mimic::parse_outfit_line(o, "wear", std::vector<std::string_view>{"jeans", "drape", "0.5"}).empty());
    REQUIRE(o.items.size() == 1);
    REQUIRE(o.items[0].drape.has_value());
    CHECK(*o.items[0].drape == doctest::Approx(0.5f));
    const std::string text = mimic::write_outfit(o);
    CHECK(text.find(" drape 0.5") != std::string::npos);
}

TEST_CASE("MIMIC wardrobe: garments follow the skin's pose correctives (ADR-1701)") {
    Body b = mimic::generate();
    mimic::Outfit o = mimic::outfit_preset("office");
    o.texture_size = 0;
    const std::size_t template_vertices = b.positions.size();
    REQUIRE(mimic::dress(b, o));
    REQUIRE(b.corrective_source.size() == b.positions.size());
    std::size_t cloth = 0, mapped = 0;
    for (std::size_t v = template_vertices; v < b.positions.size(); ++v)
        ++cloth, mapped += b.corrective_source[v] < template_vertices ? 1 : 0;
    CHECK(mapped == cloth); // every garment vertex has a skin vertex to follow
    Body unmapped = b;
    unmapped.corrective_source.clear();
    for (const char* name : {"t_pose", "squat"}) {
        const std::string pose_name = name;
        CAPTURE(pose_name);
        const auto pose = anatomy::pose(b, name);
        REQUIRE(pose);
        std::vector<math::Vec3> X, N;
        anatomy::skin(b, *pose, X, N);
        const std::uint32_t lbs = mimic::cloth_penetration(b, X).inside;
        mimic::skin_corrected(unmapped, *pose, X, N);
        const std::uint32_t before = mimic::cloth_penetration(b, X).inside;
        mimic::skin_corrected(b, *pose, X, N);
        const std::uint32_t after = mimic::cloth_penetration(b, X).inside;
        MESSAGE(pose_name << ": skinned " << lbs << ", corrected skin under uncorrected cloth " << before << ", cloth follows " << after);
        CHECK(before > 2 * lbs);             // the corrected skin pushes through cloth that does not follow
        CHECK(after * 2 < before);           // following it removes most of that
        CHECK(after <= lbs + lbs / 10);      // and is no worse than skinning alone
    }
    // The run-time network maps garment vertices to their skin's welded positions.
    const std::vector<std::uint8_t> blob = mimic::pose_network_blob(b);
    REQUIRE(blob.size() > 4 + 4 * b.positions.size());
    const std::uint8_t* table = blob.data() + blob.size() - 4 - 4 * b.positions.size();
    std::size_t follow = 0;
    for (std::size_t v = template_vertices; v < b.positions.size(); ++v) {
        std::uint32_t at;
        std::memcpy(&at, table + 4 * v, 4);
        follow += at != ~0u ? 1 : 0;
    }
    CHECK(follow == cloth);
    CHECK(anatomy::validate(b).empty());
}

TEST_CASE("MIMIC wardrobe: tops raise their arms without armpit spikes (ADR-1702)") {
    // A spike is fabric pulled out of the armpit when the arm is raised: in the T pose it hangs
    // far from any skin. Measured over the upper body, the farthest garment vertex may sit no
    // more than a little farther from the skin than it did at rest.
    for (const char* preset : {"casual", "winter"}) {
        const std::string name = preset;
        CAPTURE(name);
        Body b = mimic::generate();
        mimic::Outfit o = mimic::outfit_preset(preset);
        o.texture_size = 0;
        REQUIRE(mimic::dress(b, o));
        const auto pose = anatomy::pose(b, "t_pose");
        REQUIRE(pose);
        std::vector<math::Vec3> X, N;
        mimic::skin_corrected(b, *pose, X, N);
        std::vector<std::uint32_t> skin;
        for (const BodyPart& p : b.parts)
            if (p.name.starts_with("skin"))
                for (std::uint32_t i = 0; i < p.index_count; ++i) skin.push_back(b.indices[p.first_index + i]);
        std::sort(skin.begin(), skin.end());
        skin.erase(std::unique(skin.begin(), skin.end()), skin.end());
        for (const char* top : {"cloth_t_shirt", "cloth_long_sleeve", "cloth_sweatshirt"}) {
            const BodyPart* p = part(b, top);
            if (!p) continue;
            const std::string garment = top;
            CAPTURE(garment);
            std::vector<std::uint32_t> verts(b.indices.begin() + p->first_index, b.indices.begin() + p->first_index + p->index_count);
            std::sort(verts.begin(), verts.end());
            verts.erase(std::unique(verts.begin(), verts.end()), verts.end());
            const auto farthest = [&](const std::vector<math::Vec3>& at) {
                float worst = 0;
                for (const std::uint32_t v : verts) {
                    if (at[v].y < 1.0f) continue; // the shoulders and armpits, not the hem
                    float best = 1e9f;
                    for (const std::uint32_t s : skin) best = std::min(best, math::length(at[s] - at[v]));
                    worst = std::max(worst, best);
                }
                return worst;
            };
            const float rest = farthest(b.positions), raised = farthest(X);
            MESSAGE(garment << ": farthest from the skin at rest " << rest * 1000 << " mm, arms raised " << raised * 1000 << " mm");
            CHECK(raised < rest + 0.035f); // before ADR-1702: +61 mm (t-shirt), +83 mm (sweatshirt)
        }
        CHECK(mimic::cloth_penetration(b, X).inside < 40); // before ADR-1702: 89 (casual), 99 (winter)
    }
}

TEST_CASE("MIMIC wardrobe: skirts, dresses and robes hang as one closed tube that follows walking, sitting and a T-pose (ADR-2430)") {
    // The poses the issue names: walking, seated on a chair (thighs forward), arms out.
    anatomy::PoseEdit seated;
    for (const char* j : {"UpperLeg.L", "UpperLeg.R"}) seated.turns.push_back({j, {1, 0, 0}, -86.0f});
    const auto check_garment = [&](std::string_view preset, mimic::Garment g, std::string_view part_name) {
        const mimic::Preset* p = mimic::find_preset(preset);
        REQUIRE(p != nullptr);
        Body b = mimic::generate(p->design, mimic::Look{}, false);
        const std::size_t template_vertices = b.positions.size();
        mimic::Outfit o;
        o.texture_size = 0;
        o.items.push_back({});
        o.items.back().type = g;
        mimic::DressStats st;
        REQUIRE(mimic::dress(b, o, &st));
        CHECK(st.long_hems == 1);
        const BodyPart* cl = part(b, part_name);
        REQUIRE(cl != nullptr);
        float hips = 0, ankle = 0;
        for (const Joint& j : b.joints) {
            if (j.name == "Hips") hips = j.world_position.y;
            if (j.name == "Foot.L") ankle = j.world_position.y;
        }
        // No gap between the legs: on the centre line, front and back, the tube reaches below the knee.
        float front_lo = 1e9f, back_lo = 1e9f;
        for (std::uint32_t i = 0; i < cl->index_count; ++i) {
            const math::Vec3 v = b.positions[b.indices[cl->first_index + i]];
            if (std::abs(v.x) > 0.02f) continue;
            if (v.z > 0) front_lo = std::min(front_lo, v.y);
            else back_lo = std::min(back_lo, v.y);
        }
        const float knee = hips - 0.5f * (hips - ankle);
        CHECK(front_lo < knee);
        CHECK(back_lo < knee);
        // Penetration: none at rest. Posed, measured on the 2-core build machine: in a stride the forward
        // thigh touches the front of a skirt (0.4 % of its vertices on the heavy presets, 4 % on the slim
        // ones); seated, the waistband front passes into the raised thigh at the hip crease, as skin-cut
        // trousers do, so there only the part hanging below the crease is counted. Bodices count too
        // (a sleeveless armhole touches the arm in a stride, as a tank top does).
        const mimic::ClothPenetration rest = mimic::cloth_penetration(b);
        REQUIRE(rest.checked > 1000);
        CHECK(double(rest.inside) < 0.002 * double(rest.checked));
        const auto pen = [&](const anatomy::Pose& pose) {
            std::vector<math::Vec3> X, N;
            mimic::skin_corrected(b, pose, X, N);
            return std::pair{mimic::cloth_penetration(b, X), X};
        };
        for (const char* name : {"stride", "t_pose"}) {
            CAPTURE(name);
            const auto pose = anatomy::pose(b, name);
            REQUIRE(pose);
            const auto [pc, X] = pen(*pose);
            MESSAGE(preset << " " << part_name << " " << name << ": " << pc.inside << " of " << pc.checked);
            CHECK(double(pc.inside) < (g == mimic::Garment::Skirt ? 0.05 : 0.03) * double(pc.checked));
            if (std::string_view(name) == "stride") {
                // The hem opens over the striding legs without tearing. The tube stretches rather than folds:
                // about 1.4x at the front hem between the legs on average and heavy bodies, up to 1.85x
                // over the back of the thigh on the slim ones. Only the part below the hips is measured.
                float worst = 1;
                for (std::uint32_t i = 0; i + 2 < cl->index_count; i += 3)
                    for (int e = 0; e < 3; ++e) {
                        const std::uint32_t a = b.indices[cl->first_index + i + std::uint32_t(e)];
                        const std::uint32_t c = b.indices[cl->first_index + i + std::uint32_t((e + 1) % 3)];
                        if (a < template_vertices || c < template_vertices) continue;
                        if (b.positions[a].y > hips - 0.15f || b.positions[c].y > hips - 0.15f) continue;
                        const float r0 = math::length(b.positions[a] - b.positions[c]);
                        if (r0 > 1e-4f) worst = std::max(worst, math::length(X[a] - X[c]) / r0);
                    }
                MESSAGE(preset << " " << part_name << " stride stretch " << worst);
                CHECK(worst < 1.9f);
            }
        }
        const auto sit = anatomy::pose(b, seated);
        REQUIRE(sit);
        const mimic::ClothPenetration ps = pen(*sit).first;
        MESSAGE(preset << " " << part_name << " seated: " << ps.inside << " of " << ps.checked);
        int hanging = 0; // `where` lists at most 256
        for (const std::uint32_t v : ps.where)
            if (b.positions[v].y < hips - 0.06f) ++hanging;
        CHECK(double(hanging) < 0.03 * double(ps.checked));
        CHECK(double(ps.inside) < 0.11 * double(ps.checked));
        CHECK(anatomy::validate(b).empty());
    };
    for (const char* preset : {"average_female", "average_male", "slim_female", "slim_male", "heavy_female", "heavy_male"}) {
        CAPTURE(preset);
        check_garment(preset, mimic::Garment::Skirt, "cloth_skirt");
    }
    check_garment("average_female", mimic::Garment::Dress, "cloth_dress");
    check_garment("average_male", mimic::Garment::Robe, "cloth_robe");
}

TEST_CASE("MIMIC wardrobe: an open robe shows what is under it and a belt ties it closed (ADR-2430)") {
    const auto centre_front_lo = [](const Body& b, std::string_view n, float y_min) {
        int count = 0;
        const BodyPart* p = part(b, n);
        REQUIRE(p != nullptr);
        for (std::uint32_t i = 0; i < p->index_count; ++i) {
            const math::Vec3 v = b.positions[b.indices[p->first_index + i]];
            if (std::abs(v.x) < 0.015f && v.z > 0.03f && v.y < y_min) ++count;
        }
        return count;
    };
    const auto robe = [](bool belt) {
        Body b = mimic::generate();
        mimic::Outfit o;
        o.texture_size = 0;
        o.items.push_back({});
        o.items.back().type = mimic::Garment::Dress;
        o.items.push_back({});
        o.items.back().type = mimic::Garment::Robe;
        o.items.back().open = 0.06f;
        if (belt) {
            o.items.push_back({});
            o.items.back().type = mimic::Garment::Belt;
            o.items.back().width = 0.05f;
        }
        REQUIRE(mimic::dress(b, o));
        return b;
    };
    const Body open = robe(false), tied = robe(true);
    float hips = 0;
    for (const Joint& j : open.joints)
        if (j.name == "Hips") hips = j.world_position.y;
    // Open: no robe on the centre front below the hips; the dress under it is there.
    CHECK(centre_front_lo(open, "cloth_robe", hips) == 0);
    CHECK(centre_front_lo(open, "cloth_dress", hips) > 0);
    // Tied: the robe closes round the belt (worn over it), and opens again below.
    const BodyPart* rp = part(tied, "cloth_robe");
    REQUIRE(rp != nullptr);
    int at_belt = 0;
    for (std::uint32_t i = 0; i < rp->index_count; ++i) {
        const math::Vec3 v = tied.positions[tied.indices[rp->first_index + i]];
        if (std::abs(v.x) < 0.015f && v.z > 0.03f && std::abs(v.y - hips) < 0.02f) ++at_belt;
    }
    CHECK(at_belt > 0);
    CHECK(part(tied, "cloth_belt") != nullptr);
    // Wear lines round-trip, including the new hem fraction and flare.
    mimic::Outfit w;
    CHECK(mimic::parse_outfit_line(w, "wear", std::vector<std::string_view>{"skirt", "hem", "0.9", "flare", "0.3"}).empty());
    CHECK(mimic::parse_outfit_line(w, "wear", std::vector<std::string_view>{"robe", "open", "0.05"}).empty());
    const std::string text = mimic::write_outfit(w);
    CHECK(text.find("wear skirt") != std::string::npos);
    CHECK(text.find(" flare 0.3") != std::string::npos);
    mimic::Look l;
    l.outfit = w;
    CHECK(mimic::parse_look(mimic::write_look(l)).look.outfit == w);
}

TEST_CASE("MIMIC wardrobe: the reference-sheet outfit builds straps, a bow, pleats and laces without NaNs (ADR-2631)") {
    const mimic::Preset* p = mimic::find_preset("average_female");
    REQUIRE(p != nullptr);
    Body b = mimic::generate(p->design, mimic::Look{}, false);
    mimic::Outfit o = mimic::outfit_preset("summer");
    REQUIRE(o.items.size() == 5);
    o.texture_size = 0;
    mimic::DressStats st;
    REQUIRE(mimic::dress(b, o, &st));
    CHECK(st.straps == 2);
    CHECK(st.bows == 1);
    CHECK(st.pleats == 28);
    CHECK(st.lace_rows > 0);
    for (const char* n : {"cloth_camisole", "cloth_camisole_straps", "cloth_camisole_bow", "cloth_skirt", "cloth_sneakers", "cloth_sneakers_sole",
                          "cloth_sneakers_laces"})
        CHECK_MESSAGE(part(b, n) != nullptr, n);
    for (const math::Vec3& v : b.positions) REQUIRE((std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)));
    // The straps run from the front edge over the shoulder to the back edge: each spans the body's depth.
    const BodyPart* sp = part(b, "cloth_camisole_straps");
    REQUIRE(sp != nullptr);
    float zmin = 1e9f, zmax = -1e9f;
    for (std::uint32_t i = 0; i < sp->index_count; ++i) {
        const math::Vec3 v = b.positions[b.indices[sp->first_index + i]];
        zmin = std::min(zmin, v.z), zmax = std::max(zmax, v.z);
    }
    CHECK(zmax - zmin > 0.12f);
    const mimic::ClothPenetration rest = mimic::cloth_penetration(b);
    REQUIRE(rest.checked > 20000);
    CHECK(double(rest.inside) < 0.001 * double(rest.checked));
}

TEST_CASE("MIMIC wardrobe: a shoe upper is a smooth last over the foot, not a flap off it (ADR-2631)") {
    const mimic::Preset* p = mimic::find_preset("average_female");
    REQUIRE(p != nullptr);
    Body b = mimic::generate(p->design, mimic::Look{}, false);
    mimic::Outfit o;
    o.texture_size = 0;
    o.items.push_back({});
    o.items.back().type = mimic::Garment::Sneakers;
    REQUIRE(mimic::dress(b, o));
    // Bare foot width, from the undressed skin of the same body.
    const Body bare = mimic::generate(p->design, mimic::Look{}, false);
    float foot_x = 0;
    for (const math::Vec3& v : bare.positions)
        if (v.y < 0.08f) foot_x = std::max(foot_x, std::abs(v.x));
    const BodyPart* up = part(b, "cloth_sneakers");
    REQUIRE(up != nullptr);
    float shoe_x = 0;
    for (std::uint32_t i = 0; i < up->index_count; ++i) shoe_x = std::max(shoe_x, std::abs(b.positions[b.indices[up->first_index + i]].x));
    // The rolling-ball lift threw the inside of each forefoot out as a 3 cm flap; a last adds millimetres.
    CHECK(shoe_x < foot_x + 0.015f);
}

TEST_CASE("MIMIC wardrobe: tartan and the pleat options round-trip through the wear lines (ADR-2631)") {
    mimic::GarmentOptions g;
    g.type = mimic::Garment::Skirt;
    g.fabric = int(mimic::Fabric::Tartan);
    g.pleats = 24.0f;
    g.pleat_depth = 0.012f;
    mimic::Outfit o;
    o.items.push_back(g);
    const std::string text = mimic::write_outfit(o);
    CHECK(text.find("tartan") != std::string::npos);
    CHECK(text.find("pleats") != std::string::npos);
}
