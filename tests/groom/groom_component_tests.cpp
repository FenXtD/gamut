// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom component (ADR-0370): head masks, procedural head, component grooms,
// projected-size LOD and the parallel deform.
#include "gamut/core/jobs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/groom/behaviour.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;

namespace {
// Mean of the mask over vertices whose direction from the centre is within `cos_angle` of `dir`.
float mask_near(const Surface& s, const std::vector<float>& m, Vec3 dir, float cos_angle = 0.966f) {
    dir = math::normalize(dir);
    float sum = 0;
    int n = 0;
    for (std::size_t i = 0; i < s.positions.size(); ++i)
        if (math::dot(math::normalize(s.positions[i]), dir) > cos_angle) {
            sum += m[i];
            ++n;
        }
    return n ? sum / static_cast<float>(n) : -1.0f;
}
} // namespace

TEST_CASE("groom component: head surface is closed, outward and head sized") {
    const Surface s = make_head_surface(0.1f, 24);
    REQUIRE(s.positions.size() == s.normals.size());
    REQUIRE(s.indices.size() % 3 == 0);
    CHECK(s.indices.size() > 1000);
    for (std::size_t i = 0; i < s.positions.size(); ++i) {
        CHECK(math::dot(s.positions[i], s.normals[i]) > 0);
        CHECK(math::length(s.positions[i]) < 0.1f * 1.1f);
        CHECK(math::length(s.positions[i]) > 0.1f * 0.85f);
    }
    // Triangles wind outward (counter-clockwise seen from outside), as grow_layer expects.
    int outward = 0, total = 0;
    for (std::size_t t = 0; t < s.indices.size(); t += 3) {
        const Vec3 a = s.positions[s.indices[t]], b = s.positions[s.indices[t + 1]], c = s.positions[s.indices[t + 2]];
        const Vec3 n = math::cross(b - a, c - a);
        if (math::length(n) < 1e-12f) continue;
        outward += math::dot(n, a + b + c) > 0;
        ++total;
    }
    CHECK(outward == total);
}

TEST_CASE("groom component: region masks put each region where it belongs on the head") {
    const Surface s = make_head_surface(0.1f, 48);
    const Sphere head{{0, 0, 0}, 0.1f};
    const auto scalp = region_mask(s, Region::Scalp, head);
    CHECK(mask_near(s, scalp, {0, 1, 0}) > 0.95f);      // crown
    CHECK(mask_near(s, scalp, {0, 0.2f, -1}) > 0.9f);   // back of the head
    CHECK(mask_near(s, scalp, {0, 0, 1}) < 0.05f);      // face
    CHECK(mask_near(s, scalp, {0, -1, 0}) < 0.05f);     // under the chin
    const auto brows = region_mask(s, Region::Eyebrows, head);
    CHECK(mask_near(s, brows, {0.3f, 0.23f, 0.92f}, 0.998f) > 0.5f);
    CHECK(mask_near(s, brows, {0, 1, 0}) == doctest::Approx(0.0f));
    const auto beard = region_mask(s, Region::Beard, head);
    CHECK(mask_near(s, beard, {0, -0.75f, 0.65f}) > 0.5f); // chin
    CHECK(mask_near(s, beard, {0, 1, 0}) == doctest::Approx(0.0f));
    const auto moustache = region_mask(s, Region::Moustache, head);
    CHECK(mask_near(s, moustache, {0, -0.31f, 0.95f}, 0.998f) > 0.5f);
    const auto side = region_mask(s, Region::Sideburns, head);
    CHECK(mask_near(s, side, {1, -0.05f, 0.15f}) > 0.5f);
    CHECK(mask_near(s, side, {0, 0, 1}) == doctest::Approx(0.0f));
    const auto body = region_mask(s, Region::Body, head);
    CHECK(mask_near(s, body, {0, 0, 1}) == doctest::Approx(1.0f));
    // A head turned to face +X moves the face regions with it.
    const auto turned = region_mask(s, Region::Moustache, head, {1, 0, 0});
    CHECK(mask_near(s, turned, {0.95f, -0.31f, 0}, 0.998f) > 0.5f);
    CHECK(mask_near(s, turned, {0, -0.31f, 0.95f}) < 0.05f);
}

TEST_CASE("groom component: region lists, schema and the component groom") {
    CHECK(parse_regions("scalp, beard ,lashes, nonsense, scalp") ==
          std::vector<Region>{Region::Scalp, Region::Beard, Region::Eyelashes});
    CHECK(parse_regions("").empty());
    register_components();
    register_components();
    const auto* schema = scene::find_schema("Groom");
    REQUIRE(schema);
    CHECK(schema->field("regions"));
    CHECK(schema->field("quality"));
    CHECK(schema->field("scene_wind")); // ADR-0999

    GroomComponent c;
    c.regions = "scalp, eyebrows, eyelashes, moustache, beard, sideburns";
    c.density_scale = 0.25f;
    const Groom g = build_component_groom(c);
    REQUIRE(g.layers.size() == 6);
    for (const Layer& l : g.layers) {
        INFO(l.name);
        CHECK(!l.strands.empty());
        CHECK(!l.guides.empty());
    }
    CHECK(validate(g));
    // Deterministic, and the seed changes the growth.
    const Groom again = build_component_groom(c);
    CHECK(again.layers[0].guides[3].root.x == g.layers[0].guides[3].root.x);
    c.seed = 2;
    const Groom other = build_component_groom(c);
    CHECK(other.layers[0].guides[3].root.x != g.layers[0].guides[3].root.x);
    // Density scales the strand count; colour overrides apply only with alpha.
    GroomComponent dense = c;
    dense.regions = "scalp";
    GroomComponent sparse = dense;
    sparse.density_scale = 0.1f;
    sparse.root_color = {0.5f, 0.2f, 0.1f, 1.0f};
    const Groom d = build_component_groom(dense), sp = build_component_groom(sparse);
    CHECK(sp.layers[0].strands.size() < d.layers[0].strands.size());
    CHECK(sp.layers[0].style.root_color.x == doctest::Approx(0.5f));
    CHECK(d.layers[0].style.root_color.x == doctest::Approx(region_style(Region::Scalp).root_color.x));
}

TEST_CASE("groom component: LOD follows the projected head size") {
    const Lod near = select_lod(1200, 1, 16), mid = select_lod(300, 1, 16), far = select_lod(30, 1, 16);
    CHECK(near.strands == doctest::Approx(1.0f));
    CHECK(near.max_segments == 16);
    CHECK(mid.strands == doctest::Approx(0.25f));
    CHECK(mid.max_segments < 16);
    CHECK(far.strands < mid.strands);
    CHECK(far.strands >= 0.02f);
    CHECK(far.max_segments >= 3);
    // Quality is a distance bias.
    CHECK(select_lod(300, 2, 16).strands == doctest::Approx(1.0f));
    CHECK(select_lod(std::nanf(""), 1, 16).strands >= 0.02f);
}

TEST_CASE("groom component: render strands outresolve guides and keep visible curls (ADR-1120)") {
    Style st = region_style(Region::Scalp);
    st.length = 0.06f;
    st.segments = 16;
    apply_curl(st, CurlType::VI);
    CHECK(st.segments == 16);
    CHECK(st.render_segments > 64);
    CHECK(strand_segments(st) <= kMaxRenderSegments);
    const float turns = st.curl_frequency * st.length;
    // Close up, the curl gets its full render resolution; the plain size rule would cut it.
    const Lod plain = select_lod(300, 1, strand_segments(st)), curl = select_lod(300, 1, st);
    CHECK(curl.max_segments > plain.max_segments);
    CHECK(static_cast<float>(curl.max_segments) >= 6.0f * turns - 1.0f);
    // Far away the helix is sub-pixel and the size rule wins again.
    CHECK(select_lod(10, 1, st).max_segments == select_lod(10, 1, strand_segments(st)).max_segments);
    // Straight hair is unchanged.
    Style flat = region_style(Region::Scalp);
    flat.curl_radius = 0;
    CHECK(select_lod(300, 1, flat).max_segments == select_lod(300, 1, flat.segments).max_segments);
    // Round trip through the groom document.
    Groom g;
    g.layers.push_back({});
    g.layers[0].name = "curly";
    g.layers[0].style = st;
    auto back = from_json(to_json(g));
    REQUIRE(back);
    CHECK(back->layers[0].style.render_segments == st.render_segments);
    g.layers[0].style.render_segments = 300;
    CHECK_FALSE(validate(g));
}

TEST_CASE("groom component: simulation LOD tiers with hysteresis") {
    // From full detail down: Full, then Half below 100 px, Rest below sim_pixels.
    CHECK(select_sim_lod(400, 1, 24, SimLod::Full) == SimLod::Full);
    CHECK(select_sim_lod(99, 1, 24, SimLod::Full) == SimLod::Half);
    CHECK(select_sim_lod(23, 1, 24, SimLod::Half) == SimLod::Rest);
    // Leaving a tier needs 25 % more: no flicker at the boundary.
    CHECK(select_sim_lod(110, 1, 24, SimLod::Half) == SimLod::Half);
    CHECK(select_sim_lod(126, 1, 24, SimLod::Half) == SimLod::Full);
    CHECK(select_sim_lod(28, 1, 24, SimLod::Rest) == SimLod::Rest);
    CHECK(select_sim_lod(31, 1, 24, SimLod::Rest) == SimLod::Half);
    // Quality scales the distance; 0 keeps simulating however small; bad input is far away.
    CHECK(select_sim_lod(60, 2, 24, SimLod::Full) == SimLod::Full);
    CHECK(select_sim_lod(1, 1, 0, SimLod::Full) == SimLod::Half);
    CHECK(select_sim_lod(std::nanf(""), 1, 24, SimLod::Full) == SimLod::Rest);

    SimSettings s;
    s.substeps = 4, s.global_stiffness = 0.1f, s.local_stiffness = 0.5f;
    const SimSettings h = sim_lod_settings(s, SimLod::Half);
    CHECK(h.substeps == 2);
    // The pulls stay as authored: GuideSim::step compounds them for the longer substep (ADR-1000).
    CHECK(h.global_stiffness == doctest::Approx(0.1f));
    CHECK(h.local_stiffness == doctest::Approx(0.5f));
    CHECK_FALSE(h.kinematic);
    s.substeps = 3;
    CHECK(sim_lod_settings(s, SimLod::Half).substeps == 2);
    s.substeps = 1;
    CHECK(sim_lod_settings(s, SimLod::Half).substeps == 1);
    CHECK(sim_lod_settings(s, SimLod::Rest).kinematic);
    CHECK(sim_lod_settings(s, SimLod::Full).substeps == 1);
}

TEST_CASE("groom component: half-rate simulation drapes and swings like the full one") {
    GroomComponent c;
    c.regions = "scalp";
    c.density_scale = 0.25f;
    const Groom g = build_component_groom(c);
    REQUIRE(!g.layers.empty());
    const SimSettings full;
    const SimSettings half = sim_lod_settings(full, SimLod::Half);
    REQUIRE(half.substeps == 1);
    GuideSim a, b;
    a.reset(g.layers[0], Attachment{});
    b.reset(g.layers[0], Attachment{});
    const Sphere head{{0, 0, 0}, c.head_radius * 0.97f};
    float worst = 0, mean = 0, travel = 0;
    std::size_t count = 0;
    std::vector<Vec3> start(a.positions().begin(), a.positions().end());
    for (int f = 0; f < 180; ++f) {
        // Settle for a second, then turn the head back and forth for two.
        const float t = static_cast<float>(f) / 60.0f;
        const float yaw = t > 1 ? 0.6f * std::sin((t - 1) * 4.0f) : 0.0f;
        const Attachment at{{}, math::Quat::axis_angle({0, 1, 0}, yaw), 1.0f};
        a.step(1.0f / 60, at, full, std::span(&head, 1));
        b.step(1.0f / 60, at, half, std::span(&head, 1));
    }
    const auto pa = a.positions(), pb = b.positions();
    for (std::size_t i = 0; i < pa.size(); ++i) {
        const float d = math::length(pa[i] - pb[i]);
        worst = std::max(worst, d), mean += d, ++count;
        travel = std::max(travel, math::length(pa[i] - start[i]));
    }
    mean /= static_cast<float>(count);
    MESSAGE("half vs full: mean " << mean * 1000 << " mm, worst " << worst * 1000 << " mm, travel " << travel * 1000 << " mm");
    CHECK(travel > 0.02f);  // the head turn really moved the hair
    CHECK(mean < 0.05f * travel); // 3.5 mm of 102 mm; 7.7 mm without compounding the stiffness
}

TEST_CASE("groom component: parallel deform matches the serial result") {
    GroomComponent c;
    c.regions = "scalp";
    c.density_scale = 0.3f;
    const Groom g = build_component_groom(c);
    REQUIRE(!g.layers.empty());
    const Layer& l = g.layers[0];
    REQUIRE(l.strands.size() > 1000);
    const auto guides = guide_points(l);
    StrandBuffer serial, parallel;
    deform_strands(l, guides, {}, serial);
    jobs::JobSystem jobs(3);
    deform_strands(l, guides, {}, parallel, &jobs);
    REQUIRE(serial.points.size() == parallel.points.size());
    bool same = true;
    for (std::size_t i = 0; i < serial.points.size(); ++i)
        same &= serial.points[i].x == parallel.points[i].x && serial.points[i].y == parallel.points[i].y &&
                serial.points[i].z == parallel.points[i].z && serial.points[i].w == parallel.points[i].w;
    CHECK(same);
}

TEST_CASE("groom component: authored .vgroom grooms bind to the component's surface (ADR-1929)") {
    GroomComponent c;
    c.regions = "scalp, eyebrows";
    const Groom grown = build_component_groom(c);
    REQUIRE(grown.layers.size() == 2);
    // Ties and a leader survive the trip (a band near the scalp roots, one guide riding another).
    Groom authored = grown;
    authored.name = "authored";
    authored.layers[0].guides[5].tie = 2;
    authored.layers[0].guides[7].leader = 6;
    const std::string text = json::stringify(to_json(authored));
    auto parsed = parse_groom(text);
    REQUIRE(parsed);
    GroomComponent a = c;
    a.asset = "hair/authored.vgroom";
    auto bound = bind_authored_groom(a, *parsed);
    REQUIRE(bound);
    CHECK(bound->name == "authored");
    REQUIRE(bound->layers.size() == grown.layers.size());
    for (std::size_t i = 0; i < grown.layers.size(); ++i) {
        const Layer& g = grown.layers[i];
        const Layer& b = bound->layers[i];
        CHECK(b.region == g.region);
        CHECK(b.name == g.name);
        REQUIRE(b.guides.size() == g.guides.size());
        float worst = 0;
        for (std::size_t k = 0; k < g.guides.size(); ++k) worst = std::max(worst, math::length(b.guides[k].root - g.guides[k].root));
        MESSAGE(g.name << ": " << g.guides.size() << " guides, roots moved at most " << worst * 1e3f << " mm, strands "
                       << g.strands.size() << " grown vs " << b.strands.size() << " bound");
        CHECK(worst < 0.001f);
        CHECK(b.strands.size() == g.strands.size()); // the file records the authored count
        CHECK(parsed->layers[i].authored_strands == g.strands.size());
    }
    // A file without strand counts (written before ADR-1929) still binds from the style's density.
    {
        Groom legacy = *parsed;
        for (Layer& l : legacy.layers) l.authored_strands = 0;
        auto old = bind_authored_groom(a, legacy);
        REQUIRE(old);
        for (std::size_t i = 0; i < grown.layers.size(); ++i) {
            const double ratio = static_cast<double>(old->layers[i].strands.size()) / static_cast<double>(grown.layers[i].strands.size());
            MESSAGE(grown.layers[i].name << ": without a stored count " << old->layers[i].strands.size() << " strands (ratio " << ratio << ")");
            CHECK(ratio > 0.5);
            CHECK(ratio < 2.5);
        }
    }
    {
        GroomComponent half = a;
        half.density_scale = 0.5f;
        auto thin = bind_authored_groom(half, *parsed);
        REQUIRE(thin);
        CHECK(thin->layers[0].strands.size() == (grown.layers[0].strands.size() + 1) / 2);
    }
    CHECK(bound->layers[0].guides[5].tie == 2);
    CHECK(bound->layers[0].guides[7].leader == 6);
    CHECK(validate(*bound).ok());

    // A bigger head: the roots move onto its surface, the authored shape is kept.
    GroomComponent big = a;
    big.head_radius = 0.12f;
    auto moved = bind_authored_groom(big, *parsed);
    REQUIRE(moved);
    const Surface big_head = make_head_surface(0.12f);
    float off = 0, shift = 0;
    for (std::size_t k = 0; k < moved->layers[0].guides.size(); ++k) {
        const Guide& gd = moved->layers[0].guides[k];
        const std::uint32_t* t = &big_head.indices[3 * gd.triangle];
        const Vec3 on = big_head.positions[t[0]] * gd.bary.x + big_head.positions[t[1]] * gd.bary.y + big_head.positions[t[2]] * gd.bary.z;
        off = std::max(off, math::length(gd.root - on));
        shift = std::max(shift, math::length(gd.root - grown.layers[0].guides[k].root));
    }
    MESSAGE("bigger head: roots off its surface at most " << off * 1e3f << " mm, moved at most " << shift * 1e3f << " mm");
    CHECK(off < 1e-4f);
    CHECK(shift > 0.002f);
    CHECK(shift < 0.03f);

    // Width and colour still apply; regions, seed and length do not.
    GroomComponent look = a;
    look.width_scale = 2.0f;
    look.root_color = {0.5f, 0.1f, 0.1f, 1.0f};
    look.regions = "beard";
    look.length_scale = 3.0f;
    auto styled = bind_authored_groom(look, *parsed);
    REQUIRE(styled);
    CHECK(styled->layers.size() == 2);
    CHECK(styled->layers[0].style.root_width == doctest::Approx(2.0f * grown.layers[0].style.root_width));
    CHECK(styled->layers[0].style.root_color.x == doctest::Approx(0.5f));
    CHECK(styled->layers[0].guides[3].points.back().y == doctest::Approx(bound->layers[0].guides[3].points.back().y));

    // Errors: not a groom, no layers, nothing that binds.
    CHECK_FALSE(parse_groom("{\"format\": \"gamut.scene\"}").ok());
    CHECK_FALSE(parse_groom("not json").ok());
    CHECK_FALSE(bind_authored_groom(a, Groom{}).ok());
    Groom tiny = *parsed;
    for (Layer& l : tiny.layers)
        for (Guide& gd : l.guides)
            for (Vec3& p : gd.points) p = gd.points[0];
    CHECK_FALSE(bind_authored_groom(a, tiny).ok());
}

// ADR-2311: every region together on one head, each where it belongs and sized like its preset.
TEST_CASE("groom component: all seven regions on one head (ADR-2311)") {
    GroomComponent c;
    c.regions = "scalp, eyebrows, eyelashes, moustache, beard, sideburns, body";
    c.density_scale = 0.25f;
    const Groom g = build_component_groom(c);
    REQUIRE(g.layers.size() == 7);
    CHECK(validate(g));
    std::size_t strands = 0;
    for (const Layer& l : g.layers) {
        INFO(l.name);
        REQUIRE(!l.guides.empty());
        CHECK(!l.strands.empty());
        strands += l.strands.size();
        // Mean root direction from the head centre (the face looks down +Z).
        Vec3 dir{};
        double len = 0, side = 0;
        for (const Guide& gd : l.guides) {
            dir = dir + math::normalize(gd.root);
            side += std::abs(math::normalize(gd.root).x);
            for (std::size_t k = 1; k < gd.points.size(); ++k) len += math::length(gd.points[k] - gd.points[k - 1]);
        }
        dir = dir * (1.0f / static_cast<float>(l.guides.size()));
        len /= static_cast<double>(l.guides.size());
        side /= static_cast<double>(l.guides.size());
        MESSAGE(l.name << ": " << l.guides.size() << " guides, " << l.strands.size() << " strands, mean root dir (" << dir.x << ", "
                       << dir.y << ", " << dir.z << "), mean guide length " << len * 1000.0 << " mm, preset "
                       << l.style.length * 1000.0f << " mm");
        CHECK(len > l.style.length * 0.4);
        CHECK(len < l.style.length * 1.3);
        switch (l.region) {
        case Region::Scalp: CHECK(dir.y > 0.3f); CHECK(dir.z < 0.2f); break;
        case Region::Eyebrows: CHECK(dir.z > 0.6f); CHECK(dir.y > 0.05f); break;
        case Region::Eyelashes: CHECK(dir.z > 0.7f); CHECK(std::abs(dir.y) < 0.3f); break;
        case Region::Moustache: CHECK(dir.z > 0.6f); CHECK(dir.y < -0.1f); break;
        case Region::Beard: CHECK(dir.y < -0.2f); CHECK(dir.z > 0.2f); break;
        case Region::Sideburns: CHECK(side > 0.7); CHECK(std::abs(dir.z) < 0.6f); break;
        case Region::Body: break; // the whole head surface here
        case Region::Custom: FAIL("no custom layer was asked for"); break;
        }
    }
    MESSAGE(strands << " strands in all");
    // The scalp stays off the face: no scalp root is nearer than 5 mm to a brow, lash or moustache root.
    float nearest = 1e9f;
    for (const Guide& a : g.layers[0].guides)
        for (std::size_t li = 1; li <= 3; ++li)
            for (const Guide& b : g.layers[li].guides) nearest = std::min(nearest, math::length(a.root - b.root));
    MESSAGE("nearest scalp root to a face root: " << nearest * 1000.0f << " mm");
    CHECK(nearest > 0.005f); // 1.2 mm before ADR-2311
}

// ADR-2628: the Groom schema is the one description of every hair setting, drawn by both the
// Inspector and the Hair panel: each field has a human label and a section, and each bounded
// range holds its default, so neither editor can show a default it would clamp away.
TEST_CASE("groom component: every setting has the Hair panel's label and section, and a range holding its default (ADR-2628)") {
    register_components();
    const auto* schema = scene::find_schema("Groom");
    REQUIRE(schema);
    const GroomComponent defaults;
    const std::vector<std::string> sections{"Surface", "Shape", "Colour", "Motion", "Animation", "Guide cache", "Shading"};
    std::vector<std::string> labels;
    for (const scene::FieldInfo& f : schema->fields) {
        INFO(f.name);
        CHECK(!f.label.empty());
        CHECK(f.label != f.name);
        CHECK(std::find(labels.begin(), labels.end(), f.label) == labels.end()); // no two settings share a name
        labels.push_back(f.label);
        if (f.name != "enabled") CHECK(std::find(sections.begin(), sections.end(), f.section) != sections.end());
        if (f.bounded() && f.kind == scene::FieldKind::Float) {
            const float v = f.ref<float>(&defaults);
            CHECK(v >= f.min);
            CHECK(v <= f.max);
        }
    }
    CHECK(schema->fields.size() >= 44);
}
