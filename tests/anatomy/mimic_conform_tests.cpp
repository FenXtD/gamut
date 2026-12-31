// SPDX-License-Identifier: Apache-2.0
// MIMIC mesh conform (ADR-2401): fit MIMIC to meshes of other topologies, units and orientations.
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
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
