// SPDX-License-Identifier: Apache-2.0
// Per-limb cross-sections at deep flexion (M6, ADR-0731): with MHR's pose correctives (ADR-0621)
// the forearm, upper arm, calf and thigh keep their section at a 120 degree elbow or knee bend,
// where plain linear blend skinning collapses the thigh above the knee.
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>
#include <set>
#include <string_view>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Quat;
using math::Vec3;

namespace {

int joint(const Body& b, std::string_view n) {
    for (std::size_t i = 0; i < b.joints.size(); ++i)
        if (b.joints[i].name == n) return int(i);
    return -1;
}

// Area (cm^2) of the skin section through `o` with normal `n`, over triangles whose mean weight
// on `segment` is at least one half and whose centroid lies within 12 cm of the axis, so the
// segment on the other side of the bent joint is not cut. The section is summed as triangles
// fanned from the centroid of the cut segments (limb sections are close to convex).
double section_cm2(const Body& b, const std::vector<Vec3>& p, const std::set<int>& segment, Vec3 o, Vec3 n) {
    const BodyPart& skin = b.parts.front();
    const auto weight = [&](std::uint32_t v) {
        double s = 0;
        for (int k = 0; k < 4; ++k)
            if (segment.contains(b.skin_joints[v][k])) s += b.skin_weights[v][k];
        return s;
    };
    std::vector<std::pair<Vec3, Vec3>> cuts;
    for (std::uint32_t t = skin.first_index; t < skin.first_index + skin.index_count; t += 3) {
        const std::uint32_t i[3] = {b.indices[t], b.indices[t + 1], b.indices[t + 2]};
        if ((weight(i[0]) + weight(i[1]) + weight(i[2])) / 3.0 < 0.5) continue;
        Vec3 r = (p[i[0]] + p[i[1]] + p[i[2]]) * (1.0f / 3.0f) - o;
        r = r - n * math::dot(r, n);
        if (math::length(r) > 0.12f) continue;
        float d[3];
        for (int k = 0; k < 3; ++k) d[k] = math::dot(p[i[k]] - o, n);
        Vec3 x[3];
        int m = 0;
        for (int k = 0; k < 3; ++k) {
            const int l = (k + 1) % 3;
            if ((d[k] < 0) != (d[l] < 0) && m < 2) x[m++] = p[i[k]] + (p[i[l]] - p[i[k]]) * (d[k] / (d[k] - d[l]));
        }
        if (m == 2) cuts.emplace_back(x[0], x[1]);
    }
    if (cuts.empty()) return 0;
    Vec3 c{};
    for (const auto& [a, e] : cuts) c = c + a + e;
    c = c * (0.5f / float(cuts.size()));
    double area = 0;
    for (const auto& [a, e] : cuts) area += 0.5 * std::abs(math::dot(math::cross(a - c, e - c), n));
    return area * 1e4;
}

} // namespace

TEST_CASE("MIMIC: limbs keep their cross-sections at 120 degrees of elbow and knee flexion (ADR-0731)") {
    struct Limb {
        const char *joint, *parent, *child;
        std::vector<const char*> distal, proximal;
        Vec3 bend; // the direction the distal segment swings towards
    };
    const Limb limbs[] = {
        {"LowerArm.L", "UpperArm.L", "Hand.L", {"LowerArm.L", "LowerArmTwist.L"}, {"UpperArm.L", "UpperArmTwist.L"}, {0, 0, 1}},
        {"LowerArm.R", "UpperArm.R", "Hand.R", {"LowerArm.R", "LowerArmTwist.R"}, {"UpperArm.R", "UpperArmTwist.R"}, {0, 0, 1}},
        {"LowerLeg.L", "UpperLeg.L", "Foot.L", {"LowerLeg.L"}, {"UpperLeg.L", "UpperLegTwist.L"}, {0, 0, -1}},
        {"LowerLeg.R", "UpperLeg.R", "Foot.R", {"LowerLeg.R"}, {"UpperLeg.R", "UpperLegTwist.R"}, {0, 0, -1}},
    };
    for (const char* id : {"", "average_female", "heavy_female", "athletic_male"}) {
        mimic::Params params{};
        if (*id) {
            const mimic::Preset* preset = mimic::find_preset(id);
            REQUIRE(preset);
            params = preset->design.resolve();
        }
        const Body b = mimic::generate(params);
        for (const Limb& l : limbs) {
            const int j = joint(b, l.joint), jp = joint(b, l.parent), jc = joint(b, l.child);
            REQUIRE(j >= 0);
            std::set<int> distal, proximal;
            for (const char* n : l.distal) distal.insert(joint(b, n));
            for (const char* n : l.proximal) proximal.insert(joint(b, n));
            const Vec3 o0 = b.joints[std::size_t(j)].world_position;
            const Vec3 down0 = math::normalize(b.joints[std::size_t(jc)].world_position - o0);
            const Vec3 up0 = math::normalize(b.joints[std::size_t(jp)].world_position - o0);
            std::vector<Quat> turns(b.joints.size(), Quat{});
            turns[std::size_t(j)] = Quat::axis_angle(math::normalize(math::cross(down0, l.bend)), 120.0f * 3.14159265f / 180.0f);
            const Pose bent = pose_from_turns(b.joints, turns);
            std::vector<Vec3> lbs, corrected, normals;
            skin(b, bent, lbs, normals);
            mimic::skin_corrected(b, bent, corrected, normals);
            const Vec3 o = bent.world_position[std::size_t(j)];
            const Vec3 down = math::normalize(bent.world_position[std::size_t(jc)] - o);
            const Vec3 up = math::normalize(bent.world_position[std::size_t(jp)] - o);
            struct Cut {
                const std::set<int>* segment;
                Vec3 axis0, axis;
                float at;
            };
            const Cut cuts[] = {{&distal, down0, down, 0.06f}, {&distal, down0, down, 0.10f}, {&proximal, up0, up, 0.06f}};
            for (const Cut& c : cuts) {
                const double rest = section_cm2(b, b.positions, *c.segment, o0 + c.axis0 * c.at, c.axis0);
                const double plain = section_cm2(b, lbs, *c.segment, o + c.axis * c.at, c.axis);
                const double fixed = section_cm2(b, corrected, *c.segment, o + c.axis * c.at, c.axis);
                INFO(id << " " << l.joint << " " << (c.segment == &distal ? "distal " : "proximal ") << c.at * 100
                        << " cm: rest " << rest << " cm2, LBS " << plain << ", corrected " << fixed);
                REQUIRE(rest > 30.0);
                // Measured 2026-12-24: corrected sections are 1.06-1.28 of rest (the biceps and
                // the back of the forearm and calf bulge, as in MHR's scans); LBS 0.60-1.00.
                CHECK(fixed / rest > 0.95);
                CHECK(fixed / rest < 1.35);
                // Above the knee LBS collapses (0.60-0.70 of rest); the correctives hold it.
                if (c.segment == &proximal && l.bend.z < 0) {
                    CHECK(plain / rest < 0.8);
                    CHECK(std::abs(fixed / rest - 1.0) < std::abs(plain / rest - 1.0));
                }
            }
        }
    }
}
