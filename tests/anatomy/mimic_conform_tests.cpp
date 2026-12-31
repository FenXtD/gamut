// SPDX-License-Identifier: Apache-2.0
// MIMIC mesh conform (ADR-2401): fit MIMIC to meshes of other topologies, units and orientations.
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include <doctest.h>

#include <algorithm>
#include <cmath>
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
    const mimic::ConformMesh scan = scan_of(want, turn, 100.0f, {12.0f, -40.0f, 3.0f});

    mimic::ConformOptions o;
    o.units_per_metre = 100.0f;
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
