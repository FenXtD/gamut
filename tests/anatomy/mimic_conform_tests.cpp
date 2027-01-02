// SPDX-License-Identifier: Apache-2.0
// MIMIC mesh conform (ADR-2401): fit MIMIC to meshes of other topologies, units and orientations.
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;

namespace {

// The skin of a body as a plain triangle soup with its own vertex order, a third of its
// triangles dropped (holes, as in a scan) and a similarity applied: a mesh that shares nothing
// with MIMIC's topology but its shape.
mimic::ConformMesh scan_of(const Body& b, math::Quat r, float scale, math::Vec3 t) {
    mimic::ConformMesh m;
    std::vector<std::uint32_t> remap(b.positions.size(), ~0u);
    std::uint32_t tri = 0;
    for (const BodyPart& p : b.parts) {
        if (p.name != "skin") continue;
        for (std::uint32_t i = p.first_index; i + 2 < p.first_index + p.index_count; i += 3, ++tri) {
            if (tri % 3 == 1) continue;
            for (int c = 0; c < 3; ++c) {
                const std::uint32_t v = b.indices[i + std::uint32_t(c)];
                if (remap[v] == ~0u) {
                    remap[v] = std::uint32_t(m.positions.size());
                    m.positions.push_back(r.rotate(b.positions[v]) * scale + t);
                }
                m.indices.push_back(remap[v]);
            }
        }
    }
    // Reverse the vertex order so no index lines up with MIMIC's.
    const std::uint32_t n = std::uint32_t(m.positions.size());
    std::reverse(m.positions.begin(), m.positions.end());
    for (std::uint32_t& i : m.indices) i = n - 1 - i;
    return m;
}

// Distance from q to triangle abc (Ericson, Real-Time Collision Detection, 5.1.5).
float point_triangle_m(math::Vec3 q, math::Vec3 a, math::Vec3 b, math::Vec3 c) {
    using math::dot;
    const math::Vec3 ab = b - a, ac = c - a, ap = q - a;
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return math::length(q - a);
    const math::Vec3 bp = q - b;
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return math::length(q - b);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return math::length(q - (a + ab * (d1 / (d1 - d3))));
    const math::Vec3 cp = q - c;
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return math::length(q - c);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return math::length(q - (a + ac * (d2 / (d2 - d6))));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return math::length(q - (b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)))));
    const float den = 1.0f / (va + vb + vc);
    return math::length(q - (a + ab * (vb * den) + ac * (vc * den)));
}

mimic::ConformMesh moved_back(const mimic::ConformMesh& m, const mimic::ConformResult& r) {
    mimic::ConformMesh out = m;
    for (math::Vec3& p : out.positions) p = r.rotation.rotate(p) * r.scale + r.offset;
    return out;
}

} // namespace

TEST_CASE("MIMIC conform: a body of another topology, in centimetres, Z-up and turned, is recovered") {
    mimic::Params truth = mimic::random(7).resolve();
    truth.asymmetry = 0;
    truth.height_cm = 186.0f;
    const Body want = mimic::generate(truth);
    const math::Quat turn =
        math::normalize(math::Quat::axis_angle({0, 0, 1}, 1.5707963f) * math::Quat::axis_angle({1, 0, 0}, 1.5707963f));
    const mimic::ConformMesh soup = scan_of(want, turn, 100.0f, {12.0f, -40.0f, 3.0f});
    // Through OBJ text, as `gamut body --conform` reads it, with slash and negative references.
    std::string obj;
    for (const math::Vec3& v : soup.positions) obj += std::format("v {:.4f} {:.4f} {:.4f}\n", v.x, v.y, v.z);
    for (std::size_t i = 0; i + 2 < soup.indices.size(); i += 3)
        obj += std::format("f {} {}/1 {}//1\n", soup.indices[i] + 1, soup.indices[i + 1] + 1,
                           int(soup.indices[i + 2]) - int(soup.positions.size()));
    mimic::ConformMesh scan;
    std::string why;
    REQUIRE(mimic::read_obj(obj, scan, why));
    REQUIRE(scan.indices == soup.indices);

    mimic::ConformOptions o;
    o.units_per_metre = mimic::guess_units_per_metre(scan);
    CHECK(o.units_per_metre == 100.0f);
    const mimic::ConformResult r = mimic::conform(scan, {}, o);
    INFO(r.error);
    REQUIRE(r.ok);
    for (const auto& s : r.stages) MESSAGE(std::string(s.name) << " vars " << s.variables << " rms " << s.rms_mm << " mm");
    MESSAGE("conform took " << r.milliseconds << " ms, height " << r.params.height_cm << " cm");
    CHECK(r.rms_start_mm > 2.0f * r.rms_mm);
    CHECK(r.rms_mm < 2.5f);
    CHECK(r.params.height_cm == doctest::Approx(186.0f).epsilon(0.01));
    // The conformed character, generated with the full pipeline, lies on the scan.
    const float d = mimic::conform_distance_mm(moved_back(scan, r), mimic::generate([&] {
                                                   mimic::Params p = r.params;
                                                   p.height_cm = 0;
                                                   return p;
                                               }()));
    MESSAGE("full-pipeline distance " << d << " mm");
    CHECK(d < 3.0f);
    // What `gamut body --conform --save-design` writes reads back as the same character.
    const auto back = mimic::parse_text(mimic::write_text(mimic::Design{r.params, {}}));
    CHECK(back.warnings.empty());
    mimic::Params q = back.design.resolve();
    q.height_cm = 0;
    const float d2 = mimic::conform_distance_mm(moved_back(scan, r), mimic::generate(q));
    MESSAGE(".gbody round trip distance " << d2 << " mm");
    CHECK(d2 < 3.0f);
}

TEST_CASE("MIMIC conform: Google's GNM head, a different mesh and model, conforms as a head") {
    gnm::Params gp;
    gp.identity.assign(gnm::kIdentityCount, 0.0f);
    for (std::size_t i = 0; i < 12; ++i) gp.identity[i] = (i % 2 ? -1.0f : 1.0f) * (1.5f - 0.1f * float(i));
    const gnm::Head head = gnm::generate(gp);
    mimic::ConformMesh scan;
    scan.positions = head.positions;
    for (const gnm::Component& c : head.components)
        if (c.name == "skin")
            scan.indices.insert(scan.indices.end(), head.indices.begin() + c.first_index,
                                head.indices.begin() + c.first_index + c.index_count);
    REQUIRE(scan.indices.size() > 3000);

    mimic::ConformOptions o;
    o.region = mimic::ConformRegion::Head;
    const mimic::ConformResult r = mimic::conform(scan, {}, o);
    INFO(r.error);
    REQUIRE(r.ok);
    for (const auto& s : r.stages) MESSAGE(std::string(s.name) << " vars " << s.variables << " rms " << s.rms_mm << " mm");
    MESSAGE("conform took " << r.milliseconds << " ms");
    CHECK(r.rms_mm < 0.6f * r.rms_start_mm);
    // A different model's head: MIMIC's plausible shapes (prior 1) leave about 3.6 mm; a weaker
    // prior fits closer (2.6 mm at 0.02) with less plausible shapes.
    CHECK(r.rms_mm < 4.0f);
}

TEST_CASE("MIMIC conform: bad meshes fail with an error instead of crashing") {
    mimic::ConformMesh empty;
    CHECK_FALSE(mimic::conform(empty).ok);
    mimic::ConformMesh bad;
    bad.positions = {{0, 0, 0}, {1, 0, 0}, {0, std::nanf(""), 0}};
    bad.indices = {0, 1, 2};
    const auto r = mimic::conform(bad);
    CHECK_FALSE(r.ok);
    CHECK_FALSE(r.error.empty());
    mimic::ConformMesh out_of_range;
    out_of_range.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    out_of_range.indices = {0, 1, 7};
    CHECK_FALSE(mimic::conform(out_of_range).ok);
}

TEST_CASE("MIMIC conform: OBJ files are read as triangles") {
    mimic::ConformMesh m;
    std::string e;
    // Polygons, v/vt/vn references, negative indices, comments, CRLF and a continued line.
    const char* obj = "# a quad and a triangle\r\n"
                      "v 0 0 0\r\nv 1 0 0\nv 1 1 0\nv 0 1 0 # corner\n"
                      "vt 0 0\nvn 0 0 1\n"
                      "o thing\ng part\nusemtl skin\ns 1\n"
                      "f 1/1/1 2/1/1 3/1/1 \\\n 4/1/1\n"
                      "f -4//1 -3//1 -1//1\n"
                      "l 1 2\n";
    REQUIRE(mimic::read_obj(obj, m, e));
    CHECK(e.empty());
    CHECK(m.positions.size() == 4);
    REQUIRE(m.indices.size() == 9);
    CHECK(m.indices == std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3, 0, 1, 3});
    CHECK(m.positions[2].x == 1.0f);
    CHECK(m.positions[2].y == 1.0f);

    for (const char* bad : {"v 0 0 0\nv 1 0 0\nf 1 2 3\n", "v 0 0\nf 1 1 1\n", "v 0 0 nan\nv 1 0 0\nv 0 1 0\nf 1 2 3\n",
                            "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2\n", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 0 1 2\n",
                            "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 x\n", "v 0 0 0\n", ""}) {
        INFO(bad);
        CHECK_FALSE(mimic::read_obj(bad, m, e));
        CHECK_FALSE(e.empty());
        CHECK(m.indices.empty());
    }
}

TEST_CASE("MIMIC conform: mesh units are guessed from the mesh's size") {
    const auto box = [](float size) {
        mimic::ConformMesh m;
        m.positions = {{0, 0, 0}, {0.3f * size, 0, 0}, {0, size, 0.2f * size}};
        m.indices = {0, 1, 2};
        return m;
    };
    CHECK(mimic::guess_units_per_metre(box(1.8f)) == 1.0f);
    CHECK(mimic::guess_units_per_metre(box(70.0f)) == doctest::Approx(39.37f));
    CHECK(mimic::guess_units_per_metre(box(175.0f)) == 100.0f);
    CHECK(mimic::guess_units_per_metre(box(1600.0f)) == 1000.0f);
    CHECK(mimic::guess_units_per_metre(box(28.0f), mimic::ConformRegion::Head) == 100.0f);
    CHECK(mimic::guess_units_per_metre(box(0.24f), mimic::ConformRegion::Head) == 1.0f);
    CHECK(mimic::guess_units_per_metre({}) == 0.0f);
}

TEST_CASE("MIMIC conform: the residual layer reaches a stylised head the spaces cannot (ADR-2403)") {
    gnm::Params gp;
    gp.identity.assign(gnm::kIdentityCount, 0.0f);
    for (std::size_t i = 0; i < 12; ++i) gp.identity[i] = (i % 2 ? -1.0f : 1.0f) * (1.5f - 0.1f * float(i));
    const gnm::Head head = gnm::generate(gp);
    mimic::ConformMesh scan;
    scan.positions = head.positions;
    for (const gnm::Component& c : head.components)
        if (c.name == "skin")
            scan.indices.insert(scan.indices.end(), head.indices.begin() + c.first_index,
                                head.indices.begin() + c.first_index + c.index_count);
    // A stylised feature no human space holds: a 25 mm horn on the crown (Gaussian, 2.5 cm wide).
    std::vector<std::uint8_t> used(scan.positions.size(), 0);
    for (const std::uint32_t i : scan.indices) used[i] = 1;
    std::size_t top = 0;
    for (std::size_t i = 0; i < scan.positions.size(); ++i)
        if (used[i] && (!used[top] || scan.positions[i].y > scan.positions[top].y)) top = i;
    const math::Vec3 crown = scan.positions[top];
    for (std::size_t i = 0; i < scan.positions.size(); ++i) {
        const float d = math::length(scan.positions[i] - crown);
        scan.positions[i].y += 0.025f * std::exp(-d * d / (2 * 0.025f * 0.025f));
    }
    const math::Vec3 tip = scan.positions[top];

    mimic::ConformOptions o;
    o.region = mimic::ConformRegion::Head;
    const mimic::ConformResult plain = mimic::conform(scan, {}, o);
    o.residual = true;
    const mimic::ConformResult r = mimic::conform(scan, {}, o);
    INFO(r.error);
    REQUIRE(plain.ok);
    REQUIRE(r.ok);
    for (const auto& s : r.stages) MESSAGE(std::string(s.name) << " vars " << s.variables << " rms " << s.rms_mm << " mm");
    MESSAGE("without residual " << plain.rms_mm << " mm, with " << r.rms_mm << " mm, " << r.milliseconds << " ms");
    REQUIRE(r.stages.back().name == "residual");
    CHECK(r.params.residual.size() == mimic::residual_size());
    // Measured 2.96 -> 0.90 mm before ADR-2635; with MIMIC's nose registered onto GNM's the spaces
    // alone reach 1.40 mm and the residual 0.74 mm. Both bounds are tighter than the old ratio's 1.48 mm.
    CHECK(plain.rms_mm < 2.0f);
    CHECK(r.rms_mm < 0.85f);
    CHECK(r.rms_mm < 0.6f * plain.rms_mm);

    // The horn's tip: MIMIC's surface reaches it with the residual, not without.
    const auto tip_gap_mm = [&](const mimic::ConformResult& c) {
        const Body b = mimic::generate(c.params);
        const math::Vec3 q = c.rotation.rotate(tip) * c.scale + c.offset;
        float best = 1e9f;
        for (const BodyPart& p : b.parts)
            if (p.name == "skin")
                for (std::uint32_t i = p.first_index; i + 2 < p.first_index + p.index_count; i += 3)
                    best = std::min(best, point_triangle_m(q, b.positions[b.indices[i]], b.positions[b.indices[i + 1]],
                                                           b.positions[b.indices[i + 2]]));
        return best * 1000.0f;
    };
    const float gap_plain = tip_gap_mm(plain), gap = tip_gap_mm(r);
    MESSAGE("horn tip gap: without " << gap_plain << " mm, with " << gap << " mm");
    // Measured: 17.3 mm without, 6.0 mm with (the smoothing rounds the very tip).
    CHECK(gap_plain > 10.0f);
    CHECK(gap < 0.4f * gap_plain);

    // The residual survives a .gbody round trip to 0.01 mm.
    const mimic::Design d{r.params, {}};
    const auto back = mimic::parse_text(mimic::write_text(d));
    CHECK(back.warnings.empty());
    REQUIRE(back.design.raw.residual.size() == r.params.residual.size());
    float worst = 0;
    for (std::size_t i = 0; i < r.params.residual.size(); ++i)
        for (std::size_t c = 0; c < 3; ++c)
            worst = std::max(worst, std::abs(back.design.raw.residual[i][c] - r.params.residual[i][c]));
    CHECK(worst <= 0.006f);
}

TEST_CASE("MIMIC residual: a wrong size is ignored and bad .gbody lines warn (ADR-2403)") {
    mimic::Params p;
    const Body base = mimic::generate(p);
    p.residual.assign(5, {10.0f, 10.0f, 10.0f});
    const Body same = mimic::generate(p);
    REQUIRE(same.positions.size() == base.positions.size());
    for (std::size_t i = 0; i < base.positions.size(); ++i) REQUIRE(math::length(same.positions[i] - base.positions[i]) == 0.0f);

    // One position moved 10 mm along X, clamped values and bad lines.
    p.residual.assign(mimic::residual_size(), {});
    p.residual[100] = {10.0f, 0, 0};
    const Body moved = mimic::generate(p);
    float most = 0;
    for (std::size_t i = 0; i < base.positions.size(); ++i) most = std::max(most, math::length(moved.positions[i] - base.positions[i]));
    CHECK(most == doctest::Approx(0.010f).epsilon(0.02));

    const auto r = mimic::parse_text("model mimic\nresidual.3 1 2 3\nresidual.4 999 0 0\nresidual.x 1 2 3\nresidual.99999999 1 2 3\nresidual.5 1 2\n");
    REQUIRE(r.design.raw.residual.size() == mimic::residual_size());
    CHECK(r.design.raw.residual[3][1] == 2.0f);
    CHECK(r.design.raw.residual[4][0] == mimic::kResidualLimitMm);
    CHECK(r.design.raw.residual[5][0] == 0.0f);
    CHECK(r.warnings.size() == 3); // residual.x, residual.99999999, residual.5
    CHECK(r.design.resolve().residual == r.design.raw.residual);
}

TEST_CASE("MIMIC conform: a body in another pose comes back with its pose and rest shape (ADR-2405)") {
    mimic::Params truth = mimic::random(11).resolve();
    truth.asymmetry = 0;
    truth.height_cm = 172.0f;
    const Body rest = mimic::generate(truth);
    // Arms down by the sides, one knee bent, the head turned and the chest twisted.
    std::vector<math::Quat> turns(rest.joints.size());
    const auto turn = [&](std::string_view joint, math::Vec3 axis, float deg) {
        for (std::size_t j = 0; j < rest.joints.size(); ++j)
            if (rest.joints[j].name == joint) turns[j] = math::Quat::axis_angle(math::normalize(axis), deg * 0.01745329f);
    };
    turn("UpperArm.L", {0, 0, 1}, -40.0f);
    turn("UpperArm.R", {0, 0, 1}, 40.0f);
    turn("LowerArm.L", {1, 0, 0}, -25.0f);
    turn("UpperLeg.R", {1, 0, 0}, -25.0f);
    turn("LowerLeg.R", {1, 0, 0}, 35.0f);
    turn("Head", {0, 1, 0}, 20.0f);
    turn("Chest", {0, 1, 0}, 12.0f);
    Body posed = rest;
    std::vector<math::Vec3> nrm;
    skin(rest, pose_from_turns(rest.joints, turns), posed.positions, nrm);
    const mimic::ConformMesh scan = scan_of(posed, math::Quat{}, 1.0f, {0.3f, 0.0f, -0.2f});

    mimic::ConformOptions o;
    const mimic::ConformResult plain = mimic::conform(scan, {}, o);
    o.pose = true;
    const mimic::ConformResult r = mimic::conform(scan, {}, o);
    INFO(r.error);
    REQUIRE(plain.ok);
    REQUIRE(r.ok);
    for (const auto& s : r.stages) MESSAGE(std::string(s.name) << " vars " << s.variables << " rms " << s.rms_mm << " mm");
    MESSAGE("A-pose fit " << plain.rms_mm << " mm, posed fit " << r.rms_mm << " mm in " << r.milliseconds << " ms, height "
                          << r.params.height_cm << " cm");
    REQUIRE(r.pose_turns.size() == rest.joints.size());
    CHECK(plain.pose_turns.empty());
    CHECK(r.rms_mm < 0.5f * plain.rms_mm);
    CHECK(r.rms_mm < 4.0f);
    CHECK(r.params.height_cm == doctest::Approx(172.0f).epsilon(0.02));

    // The rest shape: the conformed character in its rest pose against the true rest body.
    // Both at the true height, so the comparison is about shape, not the fit's scale.
    mimic::Params q = r.params;
    q.height_cm = truth.height_cm;
    const Body fitted = mimic::generate(q);
    const mimic::ConformMesh truth_rest = scan_of(mimic::generate(truth), math::Quat{}, 1.0f, {});
    const float d = mimic::conform_distance_mm(truth_rest, fitted);
    MESSAGE("rest shape distance " << d << " mm");
    CHECK(d < 6.0f);

    // The residual is measured on the posed body and carried back to the rest pose.
    o.residual = true;
    const mimic::ConformResult rr = mimic::conform(scan, {}, o);
    REQUIRE(rr.ok);
    MESSAGE("posed fit with residual " << rr.rms_mm << " mm");
    CHECK(rr.rms_mm < r.rms_mm);
    mimic::Params qr = rr.params;
    qr.height_cm = truth.height_cm;
    const float dr = mimic::conform_distance_mm(truth_rest, mimic::generate(qr));
    MESSAGE("rest shape distance with residual " << dr << " mm");
    // Measured 3.5 mm without and 6.5 mm with: the residual absorbs part of the pose error that
    // is left (a known limit, ADR-2405). It must stay far below the A-pose fit's error.
    CHECK(dr < 8.0f);
}
