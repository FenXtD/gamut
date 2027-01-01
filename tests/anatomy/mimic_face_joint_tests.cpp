// SPDX-License-Identifier: Apache-2.0
// MIMIC face joints (ADR-1122): a joint face rig carved out of the Head and Jaw weights.
#include "gamut/anatomy/mimic.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Quat;
using math::Vec3;

namespace {

int find(const Body& b, std::string_view n) {
    for (std::size_t i = 0; i < b.joints.size(); ++i)
        if (b.joints[i].name == n) return int(i);
    return -1;
}

// The rest pose with joint `j` turned by `q` about itself and moved by `move` (world).
Pose posed(const Body& b, int j = -1, Quat q = {}, Vec3 move = {}) {
    Pose p;
    const std::size_t n = b.joints.size();
    p.rotation.resize(n);
    p.translation.resize(n);
    p.world_position.resize(n);
    std::vector<Quat> wr(n);
    for (std::size_t i = 0; i < n; ++i) {
        const Joint& J = b.joints[i];
        p.rotation[i] = int(i) == j ? math::normalize(J.rotation * q) : J.rotation;
        p.translation[i] = J.translation;
        if (J.parent < 0) {
            wr[i] = p.rotation[i];
            p.world_position[i] = J.translation;
        } else {
            const auto par = std::size_t(J.parent);
            wr[i] = wr[par] * p.rotation[i];
            p.world_position[i] = p.world_position[par] + wr[par].rotate(J.translation);
        }
        if (int(i) == j) p.world_position[i] = p.world_position[i] + move;
    }
    // Children of a moved joint move with it.
    if (j >= 0 && (move.x != 0 || move.y != 0 || move.z != 0))
        for (std::size_t i = std::size_t(j) + 1; i < n; ++i)
            for (int a = b.joints[i].parent; a >= 0; a = b.joints[std::size_t(a)].parent)
                if (a == j) {
                    p.world_position[i] = p.world_position[i] + move;
                    break;
                }
    return p;
}

std::vector<Vec3> skinned(const Body& b, const Pose& p) {
    std::vector<Vec3> pos, nrm;
    skin(b, p, pos, nrm);
    return pos;
}

std::size_t nearest(const Body& b, Vec3 at, std::size_t limit) {
    std::size_t best = 0;
    float bd = 1e9f;
    for (std::size_t v = 0; v < limit; ++v) {
        const float d = math::length(b.positions[v] - at);
        if (d < bd) bd = d, best = v;
    }
    return best;
}

} // namespace

TEST_CASE("MIMIC face joints: 52 joints on the face's own landmarks (ADR-1122)") {
    const Body base = mimic::generate({});
    Body b = base;
    const auto r = mimic::add_face_joints(b);
    REQUIRE(r.ok());
    CHECK(r.joints == 52);
    CHECK(mimic::face_joint_names().size() == 52);
    CHECK(b.joints.size() == base.joints.size() + 52);
    CHECK(mimic::has_face_joints(b));
    CHECK_FALSE(mimic::has_face_joints(base));
    CHECK(validate(b).empty());
    CHECK(r.face_width > 0.07f);
    CHECK(r.face_width < 0.13f);
    MESSAGE("face width " << r.face_width * 1000 << " mm, vertices bound " << r.vertices << ", largest folded weight "
                          << r.folded_weight << ", dropped " << r.dropped_weight);
    CHECK(r.vertices > 1000);
    // Twice, on a mannequin, or with a strength of 0 changes nothing.
    Body again = b;
    CHECK_FALSE(mimic::add_face_joints(again).ok());
    CHECK(again.joints.size() == b.joints.size());
    Body man = generate(BodyParams{});
    CHECK_FALSE(mimic::add_face_joints(man).ok());

    // Sides mirror, and features stack in their anatomical order.
    const auto at = [&](std::string_view n) {
        const int j = find(b, n);
        REQUIRE(j >= 0);
        return b.joints[std::size_t(j)].world_position;
    };
    for (const std::string_view n : mimic::face_joint_names()) {
        if (!n.ends_with(".L")) continue;
        const std::string base_name(n.substr(0, n.size() - 2));
        const Vec3 l = at(n), rr = at(base_name + ".R");
        CHECK(l.x > 0.004f);
        CHECK(rr.x < -0.004f);
        CHECK(std::fabs(l.x + rr.x) < 0.004f);
        CHECK(std::fabs(l.y - rr.y) < 0.004f);
    }
    CHECK(at("BrowMid.L").y > at("UpperLid.L").y);
    CHECK(at("UpperLid.L").y > at("LowerLid.L").y);
    CHECK(at("LowerLid.L").y > at("Nostril.L").y);
    CHECK(at("Forehead").y > at("NoseBridge").y);
    CHECK(at("NoseBridge").y > at("NoseTip").y);
    CHECK(at("NoseTip").y > at("UpperLip").y);
    CHECK(at("UpperLip").y > at("LowerLip").y);
    CHECK(at("LowerLip").y > at("Chin").y);
    CHECK(at("NoseTip").z > at("UpperLip").z);
    CHECK(std::fabs(at("EyeOuter.L").x) > std::fabs(at("EyeInner.L").x));
    CHECK(std::fabs(at("LipCorner.L").x) > std::fabs(at("UpperLipSide.L").x));
    CHECK(b.joints[std::size_t(find(b, "LowerLip"))].parent == find(b, "Jaw"));
    CHECK(b.joints[std::size_t(find(b, "UpperLip"))].parent == find(b, "Head"));
}

TEST_CASE("MIMIC face joints: rest is unchanged, body poses match and joints move only their region (ADR-1122)") {
    const Body base = mimic::generate({});
    Body b = base;
    REQUIRE(mimic::add_face_joints(b).ok());
    const std::size_t nv = b.positions.size();
    // Rest pose: no vertex moves.
    const std::vector<Vec3> rest = skinned(b, posed(b));
    float worst = 0;
    for (std::size_t v = 0; v < nv; ++v) worst = std::max(worst, math::length(rest[v] - b.positions[v]));
    CHECK(worst < 1e-4f); // float rounding of the skin transforms
    // Opening the jaw and turning the head: the face joints follow, so the skin matches the body
    // without them up to the four-influence limit.
    for (const std::string_view jn : {std::string_view("Jaw"), std::string_view("Head"), std::string_view("Neck")}) {
        const Quat q = Quat::axis_angle(Vec3{1, 0, 0}, 0.3f);
        const std::vector<Vec3> a = skinned(base, posed(base, find(base, jn), q));
        const std::vector<Vec3> c = skinned(b, posed(b, find(b, jn), q));
        float d = 0;
        for (std::size_t v = 0; v < nv; ++v) d = std::max(d, math::length(a[v] - c[v]));
        MESSAGE(jn << ": worst difference " << d * 1000 << " mm");
        CHECK(d < 1e-4f);
    }
    // Raising the left mid brow 5 mm lifts the skin over it and leaves the other side, the nose and
    // the teeth alone.
    const std::size_t skin_end = b.parts.empty() ? nv : std::size_t(*std::max_element(
        b.indices.begin(), b.indices.begin() + std::ptrdiff_t(b.parts[0].index_count))) + 1;
    const int brow = find(b, "BrowMid.L");
    const std::vector<Vec3> up = skinned(b, posed(b, brow, {}, Vec3{0, 0.005f, 0}));
    const auto moved = [&](const std::vector<Vec3>& p, Vec3 near) {
        const std::size_t v = nearest(b, near, skin_end);
        return math::length(p[v] - b.positions[v]);
    };
    const Vec3 bl = b.joints[std::size_t(brow)].world_position;
    CHECK(moved(up, bl) > 0.002f); // neighbouring brow joints share the skin
    CHECK(moved(up, Vec3{-bl.x, bl.y, bl.z}) < 1e-4f);
    CHECK(moved(up, b.joints[std::size_t(find(b, "NoseTip"))].world_position) < 1e-4f);
    float most = 0;
    for (std::size_t v = 0; v < nv; ++v) most = std::max(most, math::length(up[v] - b.positions[v]));
    CHECK(most < 0.0051f);
    // Pulling the lips apart moves the lips but not the teeth.
    const std::vector<Vec3> lip = skinned(b, posed(b, find(b, "LowerLip"), {}, Vec3{0, -0.004f, 0}));
    CHECK(moved(lip, b.joints[std::size_t(find(b, "LowerLip"))].world_position) > 0.0012f);
    float teeth = 0;
    for (const BodyPart& part : b.parts) {
        if (!part.name.starts_with("teeth") && !part.name.starts_with("gum")) continue;
        for (std::uint32_t i = part.first_index; i < part.first_index + part.index_count; ++i)
            teeth = std::max(teeth, math::length(lip[b.indices[i]] - b.positions[b.indices[i]]));
    }
    CHECK(teeth < 1e-5f);
    // Neighbouring skin moves smoothly: no edge stretches by more than 1.2 mm under a 5 mm brow lift.
    float stretch = 0;
    for (std::uint32_t i = 0; i + 2 < b.parts[0].index_count; i += 3)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t p = b.indices[i + std::uint32_t(e)], q = b.indices[i + std::uint32_t((e + 1) % 3)];
            stretch = std::max(stretch, std::fabs(math::length(up[p] - up[q]) - math::length(b.positions[p] - b.positions[q])));
        }
    MESSAGE("largest edge change under a 5 mm brow lift: " << stretch * 1000 << " mm");
    CHECK(stretch < 0.0012f);
}

TEST_CASE("MIMIC face joints: ARKit expressions as joint poses (ADR-1123)") {
    Body b = mimic::generate({});
    REQUIRE(mimic::add_face_joints(b).ok());
    const std::vector<Expression> ex = expressions(b);
    const std::vector<mimic::FaceJointShape> fj = mimic::face_joint_shapes(b, ex);
    REQUIRE(fj.size() == ex.size());
    float mean = 0;
    for (const auto& s : fj) mean += s.captured / float(fj.size());
    const auto shape = [&](std::string_view n) -> const mimic::FaceJointShape& {
        for (const auto& s : fj)
            if (s.name == n) return s;
        FAIL("missing " << n);
        return fj.front();
    };
    for (const std::string_view n : {std::string_view("jawOpen"), std::string_view("mouthSmileLeft"), std::string_view("browInnerUp"),
                                     std::string_view("eyeBlinkLeft"), std::string_view("mouthPucker"), std::string_view("eyeLookInLeft")})
        MESSAGE(n << ": captured " << shape(n).captured << ", worst " << shape(n).max_error * 1000 << " mm");
    MESSAGE("mean captured over " << fj.size() << " shapes: " << mean);
    // The jaw opens by turning (about the x axis, chin down), not by sliding the lip joints.
    const auto& jo = shape("jawOpen");
    CHECK(std::fabs(jo.jaw_rotation.x) > 0.05f);
    CHECK(std::fabs(jo.jaw_rotation.x) > 3.0f * std::fabs(jo.jaw_rotation.y));
    CHECK(jo.captured > 0.4f);
    CHECK(shape("browInnerUp").captured > 0.5f);
    CHECK(shape("mouthSmileLeft").captured > 0.4f);
    CHECK(shape("eyeBlinkLeft").captured > 0.4f);
    CHECK(mean > 0.5f);
    // A smile on the left lifts the left lip corner and leaves the right one nearly still.
    const auto names = mimic::face_joint_names();
    const auto idx = [&](std::string_view n) {
        return std::size_t(std::find(names.begin(), names.end(), n) - names.begin());
    };
    const auto& sm = shape("mouthSmileLeft");
    CHECK(sm.translation[idx("LipCorner.L")].y > 0.001f);
    CHECK(math::length(sm.translation[idx("LipCorner.R")]) < 0.5f * math::length(sm.translation[idx("LipCorner.L")]));
    // Skinning the joint pose reproduces the shape's deltas to the fit's accuracy.
    std::vector<float> w(fj.size(), 0.0f);
    const std::size_t smile = std::size_t(&sm - fj.data());
    w[smile] = 1;
    const std::vector<Vec3> p = skinned(b, mimic::face_joint_pose(b, fj, w));
    const Expression& e = ex[smile];
    double err = 0, tot = 0;
    for (std::size_t i = 0; i < e.indices.size(); ++i) {
        const Vec3 d = p[e.indices[i]] - b.positions[e.indices[i]] - e.position_deltas[i];
        err += double(math::dot(d, d));
        tot += double(math::dot(e.position_deltas[i], e.position_deltas[i]));
    }
    MESSAGE("skinned smile captured " << 1.0 - std::sqrt(err / tot) << " (linear fit " << sm.captured << ")");
    CHECK(1.0 - std::sqrt(err / tot) > double(sm.captured) - 0.1);
    // No weights: the rest pose.
    std::fill(w.begin(), w.end(), 0.0f);
    const std::vector<Vec3> r0 = skinned(b, mimic::face_joint_pose(b, fj, w));
    float worst = 0;
    for (std::size_t v = 0; v < r0.size(); ++v) worst = std::max(worst, math::length(r0[v] - b.positions[v]));
    CHECK(worst < 1e-4f);
    // Without face joints there is nothing to fit.
    CHECK(mimic::face_joint_shapes(mimic::generate({}), ex).empty());
}

TEST_CASE("MIMIC tongue joints: a four-joint chain under Jaw curls the tongue and nothing else (ADR-1131)") {
    const Body base = mimic::generate({});
    Body b = base;
    const mimic::TongueJointResult r = mimic::add_tongue_joints(b);
    REQUIRE(r.ok());
    CHECK_FALSE(mimic::add_tongue_joints(b).ok()); // once
    CHECK(r.joints == 4);
    const int root = find(b, "TongueRoot"), t1 = find(b, "Tongue1"), tip = find(b, "TongueTip");
    REQUIRE(root >= 0);
    REQUIRE(tip >= 0);
    CHECK(b.joints[std::size_t(root)].parent == find(b, "Jaw"));
    CHECK(b.joints[std::size_t(tip)].world_position.z > b.joints[std::size_t(root)].world_position.z); // the tip is in front
    MESSAGE("tongue chain " << r.length * 1000 << " mm over " << r.vertices << " vertices");
    CHECK(r.length > 0.02f);
    CHECK(r.length < 0.06f);
    std::vector<char> tongue(b.positions.size(), 0);
    for (const BodyPart& part : b.parts)
        if (part.name == "tongue")
            for (std::uint32_t i = part.first_index; i < part.first_index + part.index_count; ++i) tongue[b.indices[i]] = 1;
    CHECK(r.vertices == std::size_t(std::count(tongue.begin(), tongue.end(), 1)));
    // Rest unchanged; the jaw still carries the whole tongue.
    const std::vector<Vec3> rest = skinned(b, posed(b));
    float worst = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) worst = std::max(worst, math::length(rest[v] - b.positions[v]));
    CHECK(worst < 1e-4f);
    const Quat open = Quat::axis_angle(Vec3{1, 0, 0}, 0.3f);
    const std::vector<Vec3> a = skinned(base, posed(base, find(base, "Jaw"), open)), c = skinned(b, posed(b, find(b, "Jaw"), open));
    float d = 0;
    for (std::size_t v = 0; v < b.positions.size(); ++v) d = std::max(d, math::length(a[v] - c[v]));
    CHECK(d < 1e-4f);
    // Curling from Tongue1 lifts the front of the tongue, leaves its back and the rest of the body.
    const std::vector<Vec3> curl = skinned(b, posed(b, t1, Quat::axis_angle(Vec3{1, 0, 0}, -0.6f)));
    float front = 0, back = 0, other = 0;
    const float z1 = b.joints[std::size_t(t1)].world_position.z, z0 = b.joints[std::size_t(root)].world_position.z;
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const float m = math::length(curl[v] - b.positions[v]);
        if (!tongue[v]) other = std::max(other, m);
        else if (b.positions[v].z > z1 + 0.6f * r.length) front = std::max(front, curl[v].y - b.positions[v].y);
        else if (b.positions[v].z < z0) back = std::max(back, m);
    }
    MESSAGE("curl: front lifts " << front * 1000 << " mm, back moves " << back * 1000 << " mm");
    CHECK(front > 0.005f);
    CHECK(back < 1e-4f);
    CHECK(other < 1e-4f); // float rounding of the skin transforms
}

TEST_CASE("MIMIC tongue joints: tongueOut is a bone pose too (ADR-1134)") {
    Body face = mimic::generate({});
    REQUIRE(mimic::add_face_joints(face).ok());
    Body both = face;
    REQUIRE(mimic::add_tongue_joints(both).ok());
    const std::vector<Expression> ex = expressions(both);
    const std::vector<mimic::FaceJointShape> a = mimic::face_joint_shapes(face, ex), b = mimic::face_joint_shapes(both, ex);
    REQUIRE(a.size() == ex.size());
    REQUIRE(b.size() == ex.size());
    std::size_t out = ex.size();
    float mean_a = 0, mean_b = 0;
    for (std::size_t i = 0; i < ex.size(); ++i) {
        mean_a += a[i].captured / float(ex.size()), mean_b += b[i].captured / float(ex.size());
        if (ex[i].name == "tongueOut") out = i;
        CHECK(a[i].tongue_translation.empty());
        CHECK(b[i].tongue_translation.size() == 4);
    }
    REQUIRE(out < ex.size());
    MESSAGE("tongueOut captured: " << a[out].captured << " with face joints, " << b[out].captured << " with the tongue chain (worst "
                                   << a[out].max_error * 1000 << " -> " << b[out].max_error * 1000 << " mm); mean " << mean_a << " -> " << mean_b);
    CHECK(b[out].captured > a[out].captured + 0.2f);
    CHECK(b[out].captured > 0.7f);
    CHECK(mean_b >= mean_a - 1e-3f);
    // The tip moves forward most.
    CHECK(b[out].tongue_translation[3].z > 0.005f);
    CHECK(b[out].tongue_translation[3].z > b[out].tongue_translation[0].z);
    // Skinning the pose reproduces the shape about as well as the linear fit.
    std::vector<float> w(b.size(), 0.0f);
    w[out] = 1;
    const std::vector<Vec3> p = skinned(both, mimic::face_joint_pose(both, b, w));
    const Expression& e = ex[out];
    double err = 0, tot = 0;
    for (std::size_t i = 0; i < e.indices.size(); ++i) {
        const Vec3 d = p[e.indices[i]] - both.positions[e.indices[i]] - e.position_deltas[i];
        err += double(math::dot(d, d));
        tot += double(math::dot(e.position_deltas[i], e.position_deltas[i]));
    }
    MESSAGE("skinned tongueOut captured " << 1.0 - std::sqrt(err / tot));
    CHECK(1.0 - std::sqrt(err / tot) > double(b[out].captured) - 0.15);
    std::fill(w.begin(), w.end(), 0.0f);
    const std::vector<Vec3> r0 = skinned(both, mimic::face_joint_pose(both, b, w));
    float worst = 0;
    for (std::size_t v = 0; v < r0.size(); ++v) worst = std::max(worst, math::length(r0[v] - both.positions[v]));
    CHECK(worst < 1e-4f);
}

TEST_CASE("MIMIC detail face joints: 79 joints capture more of each ARKit shape (ADR-1135)") {
    const auto detail = mimic::detail_face_joint_names();
    CHECK(detail.size() == 27);
    std::vector<std::string_view> all(mimic::face_joint_names().begin(), mimic::face_joint_names().end());
    all.insert(all.end(), detail.begin(), detail.end());
    std::sort(all.begin(), all.end());
    CHECK(std::adjacent_find(all.begin(), all.end()) == all.end());

    Body base = mimic::generate({});
    Body std_rig = base, det = base;
    REQUIRE(mimic::add_face_joints(std_rig).ok());
    mimic::FaceJointOptions o;
    o.detail = true;
    const auto r = mimic::add_face_joints(det, o);
    REQUIRE(r.ok());
    CHECK(r.joints == 79);
    CHECK(det.joints.size() == base.joints.size() + 79);
    CHECK(validate(det).empty());
    MESSAGE("detail rig: " << r.vertices << " vertices bound, folded " << r.folded_weight << ", dropped " << r.dropped_weight);
    CHECK(r.dropped_weight == 0.0f);
    for (const std::string_view n : detail) {
        const int j = find(det, n);
        REQUIRE(j >= 0);
        CHECK(math::length(det.joints[std::size_t(j)].world_position - det.joints[std::size_t(find(det, "Head"))].world_position) < 0.2f);
    }
    // Rest pose unchanged.
    {
        const std::vector<Vec3> p = skinned(det, posed(det));
        float worst = 0;
        for (std::size_t v = 0; v < p.size(); ++v) worst = std::max(worst, math::length(p[v] - det.positions[v]));
        CHECK(worst < 1e-4f);
    }
    const std::vector<Expression> ex = expressions(det);
    const auto a = mimic::face_joint_shapes(std_rig, ex), b = mimic::face_joint_shapes(det, ex);
    REQUIRE(a.size() == ex.size());
    REQUIRE(b.size() == ex.size());
    float mean_a = 0, mean_b = 0;
    std::size_t better = 0;
    for (std::size_t i = 0; i < ex.size(); ++i) {
        mean_a += a[i].captured / float(ex.size()), mean_b += b[i].captured / float(ex.size());
        better += b[i].captured >= a[i].captured - 1e-3f ? 1u : 0u;
        CHECK(b[i].translation.size() == 79);
    }
    MESSAGE("mean captured: 52 joints " << mean_a << ", 79 joints " << mean_b << "; " << better << "/" << ex.size() << " shapes no worse");
    CHECK(mean_b > mean_a + 0.02f);
    CHECK(better >= ex.size() - 2);
    // A detail pose skins: smile through bones.
    std::size_t smile = 0;
    while (smile < ex.size() && ex[smile].name != "mouthSmileLeft") ++smile;
    REQUIRE(smile < ex.size());
    std::vector<float> w(b.size(), 0.0f);
    w[smile] = 1;
    const std::vector<Vec3> p = skinned(det, mimic::face_joint_pose(det, b, w));
    double err = 0, tot = 0;
    for (std::size_t i = 0; i < ex[smile].indices.size(); ++i) {
        const Vec3 d = p[ex[smile].indices[i]] - det.positions[ex[smile].indices[i]] - ex[smile].position_deltas[i];
        err += double(math::dot(d, d));
        tot += double(math::dot(ex[smile].position_deltas[i], ex[smile].position_deltas[i]));
    }
    MESSAGE("skinned smile captured " << 1.0 - std::sqrt(err / tot) << " (linear " << b[smile].captured << ")");
    CHECK(1.0 - std::sqrt(err / tot) > double(b[smile].captured) - 0.15);
}
