// SPDX-License-Identifier: Apache-2.0
// MIMIC child proportions (ADR-2490). generate() builds the adult body of the design, then
// mimic_apply_age() retargets its rest skeleton and skin to the proportions of a child of
// Params::age_years: every vertex follows the joints it is skinned to through a per-region scale
// (legs, arms, pelvis, spine, neck and head), as linear blend skinning would with a changed rest
// skeleton, so the rig, skin weights, LODs, pose correctives and clips keep working. The scales are
// solved so that leg length, head height and stature reach the references below.
#include "age_internal.hpp"

#include "gamut/anatomy/mimic.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <string_view>
#include <vector>

namespace gamut::anatomy {

namespace {

using math::Vec3;
using mimic::AgeProportions;

constexpr float kAdultAge = 18.0f;
constexpr float kMinAge = 4.0f;

// Sitting height / stature, medians (M) and coefficients of variation (S) of the LMS tables,
// Fredriks et al. 2005, Arch Dis Child 90:807-812, table 1 (Dutch children, 1996-97), ages 4..18.
struct ShRow {
    float m_boys, s_boys, m_girls, s_girls;
};
constexpr std::array<ShRow, 15> kSittingHeight{{
    {0.555f, 0.033f, 0.553f, 0.034f}, // 4
    {0.546f, 0.031f, 0.546f, 0.032f}, // 5
    {0.541f, 0.030f, 0.541f, 0.031f}, // 6
    {0.536f, 0.029f, 0.536f, 0.029f}, // 7
    {0.531f, 0.028f, 0.531f, 0.028f}, // 8
    {0.525f, 0.027f, 0.526f, 0.027f}, // 9
    {0.520f, 0.026f, 0.522f, 0.028f}, // 10
    {0.516f, 0.025f, 0.519f, 0.027f}, // 11
    {0.513f, 0.025f, 0.516f, 0.027f}, // 12
    {0.509f, 0.025f, 0.516f, 0.027f}, // 13
    {0.508f, 0.026f, 0.518f, 0.027f}, // 14
    {0.510f, 0.026f, 0.522f, 0.027f}, // 15
    {0.512f, 0.027f, 0.524f, 0.027f}, // 16
    {0.513f, 0.027f, 0.524f, 0.027f}, // 17
    {0.515f, 0.028f, 0.524f, 0.027f}, // 18
}};
// Stature medians in cm, CDC 2000 growth charts (statage.csv, M at each whole year + 0.5 month).
constexpr std::array<std::array<float, 2>, 15> kStature{{
    {102.5f, 101.0f}, {109.2f, 108.0f}, {115.7f, 115.0f}, {122.0f, 121.8f}, {128.1f, 127.8f},
    {133.7f, 133.1f}, {138.8f, 138.2f}, {143.7f, 144.3f}, {149.3f, 151.5f}, {156.4f, 157.3f},
    {164.1f, 160.5f}, {170.1f, 161.9f}, {173.6f, 162.6f}, {175.3f, 162.9f}, {176.2f, 163.1f},
}};
// Stature / head height (vertex to gnathion) canons, mean and SD after outlier removal, Domljan
// et al. 2024, Appl. Sci. 14(16):7185, table 4 (Croatian, Bulgarian and North Macedonian children,
// sexes pooled), at the middle of each one-year age group; the 14-15 group's value holds to 18.
struct CanonRow {
    float age, mean, sd;
};
constexpr std::array<CanonRow, 12> kCanon{{
    {4.5f, 6.00f, 0.32f}, {5.5f, 6.17f, 0.34f}, {6.5f, 6.36f, 0.29f}, {7.5f, 6.36f, 0.42f},
    {8.5f, 6.40f, 0.39f}, {9.5f, 6.63f, 0.50f}, {10.5f, 6.86f, 0.51f}, {11.5f, 7.09f, 0.47f},
    {12.5f, 7.44f, 0.61f}, {13.5f, 7.49f, 0.43f}, {14.5f, 7.62f, 0.52f}, {18.0f, 7.62f, 0.52f},
}};
// Eye axial length as a fraction of the adult's (23.6 mm), Gordon and Donzis 1985 (Arch
// Ophthalmol 103:785-789): about 22.7 mm at 5-6, 22.9 at 6-7, 22.6 at 7-9, 23.8 at 10-15.
constexpr std::array<std::array<float, 2>, 5> kEye{{{4.0f, 0.955f}, {6.0f, 0.965f}, {9.0f, 0.96f}, {12.0f, 0.99f}, {18.0f, 1.0f}}};

float clamp_age(float age) { return std::clamp(std::isfinite(age) ? age : kAdultAge, kMinAge, kAdultAge); }

float year_table(float age, auto get) {
    const float a = clamp_age(age) - kMinAge;
    const std::size_t i = std::min(std::size_t(a), std::size_t(13));
    const float t = std::clamp(a - float(i), 0.0f, 1.0f);
    return get(i) * (1 - t) + get(i + 1) * t;
}

template <std::size_t N, class Row, class F, class G> float knots(const std::array<Row, N>& rows, float age, F get_age, G get_value) {
    if (age <= get_age(rows[0])) return get_value(rows[0]);
    for (std::size_t i = 0; i + 1 < N; ++i)
        if (age <= get_age(rows[i + 1])) {
            const float t = (age - get_age(rows[i])) / (get_age(rows[i + 1]) - get_age(rows[i]));
            return get_value(rows[i]) * (1 - t) + get_value(rows[i + 1]) * t;
        }
    return get_value(rows[N - 1]);
}

float canon_mean(float age) {
    return knots(kCanon, age, [](const CanonRow& r) { return r.age; }, [](const CanonRow& r) { return r.mean; });
}
float canon_sd(float age) {
    return knots(kCanon, age, [](const CanonRow& r) { return r.age; }, [](const CanonRow& r) { return r.sd; });
}
float eye_fraction(float age) {
    using R = std::array<float, 2>;
    return knots(kEye, age, [](const R& r) { return r[0]; }, [](const R& r) { return r[1]; });
}

float smooth01(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// How childlike the form is: 1 at 6 and younger, 0 at 18.
float childness(float age) { return smooth01(kAdultAge, 6.0f, clamp_age(age)); }
// Breast development: none before 10, adult form at 16 (Tanner stages, roughly).
float prepubertal(float age) { return smooth01(16.0f, 10.0f, clamp_age(age)); }

enum class Region : std::uint8_t { Pelvis, Spine, Neck, Head, Arm, Leg };

Region region_of(std::string_view n) {
    const auto starts = [&](std::string_view p) { return n.substr(0, p.size()) == p; };
    if (n == "Hips") return Region::Pelvis;
    if (n == "Spine" || n == "Chest" || starts("Shoulder.")) return Region::Spine;
    if (n == "Neck") return Region::Neck;
    if (n == "Head" || n == "Jaw" || starts("Eye.")) return Region::Head;
    if (starts("UpperLeg") || starts("LowerLeg") || starts("Foot") || starts("Toe")) return Region::Leg;
    return Region::Arm; // arms, hands and fingers (and any added joint)
}

struct Scales {
    float leg{1}, spine{1}, arm{1}, head{1}, pelvis_width{1}, chest_width{1};
};

std::vector<char> head_subtree(const Body& body) {
    std::vector<char> in(body.joints.size(), 0);
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        in[j] = body.joints[j].name == "Head" || (body.joints[j].parent >= 0 && in[std::size_t(body.joints[j].parent)]);
    return in;
}

float head_weight(const Body& body, std::span<const char> in, std::size_t v) {
    float w = 0;
    for (std::size_t i = 0; i < kSkinInfluences; ++i)
        if (body.skin_weights[v][i] > 0.0f && in[body.skin_joints[v][i]]) w += body.skin_weights[v][i];
    return w;
}

AgeProportions measure_age(const Body& body, std::span<const Vec3> P, std::span<const Vec3> J = {}) {
    AgeProportions m;
    if (P.empty()) return m;
    float top = -1e9f, bottom = 1e9f;
    for (const Vec3& p : P) top = std::max(top, p.y), bottom = std::min(bottom, p.y);
    const float H = top - bottom;
    if (!(H > 0)) return m;
    const std::vector<char> in = head_subtree(body);
    const BodyPart* skin = nullptr;
    for (const BodyPart& part : body.parts)
        if (part.name == "skin") skin = &part;
    if (skin == nullptr) return m;
    // The skin's midline profile: where its triangles cross the plane x = 0.
    float chin = top, crotch = top;
    std::vector<float> hw(P.size(), -1.0f);
    const auto weight = [&](std::uint32_t v) {
        if (hw[v] < 0) hw[v] = v < body.skin_weights.size() ? head_weight(body, in, v) : 0.0f;
        return hw[v];
    };
    float head_front = -1e9f, hip_y = 0; // the head joint's z and the hip joints' height in these positions
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        const Vec3 w = j < J.size() ? J[j] : body.joints[j].world_position;
        if (body.joints[j].name == "Head") head_front = w.z;
        if (body.joints[j].name == "UpperLeg.L") hip_y = w.y;
    }
    for (std::uint32_t t = 0; t + 2 < skin->index_count; t += 3) {
        const std::uint32_t idx[3] = {body.indices[skin->first_index + t], body.indices[skin->first_index + t + 1], body.indices[skin->first_index + t + 2]};
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t a = idx[e], b = idx[(e + 1) % 3];
            const Vec3 &pa = P[a], &pb = P[b];
            if ((pa.x > 0) == (pb.x > 0) || pa.x == pb.x) continue;
            const float k = pa.x / (pa.x - pb.x);
            const Vec3 q = pa + (pb - pa) * k;
            const float y = q.y - bottom;
            if (q.y > hip_y - 0.12f * H && q.y < hip_y) crotch = std::min(crotch, q.y);
            if (y > 0.6f * H && q.z > head_front && weight(a) * (1 - k) + weight(b) * k >= 0.5f) chin = std::min(chin, q.y);
        }
    }
    m.stature_m = H;
    m.head = (top - chin) / H;
    m.leg = (crotch - bottom) / H;
    return m;
}

// The retarget itself, from the adult rest (joints J0, positions P0, normals N0) into J, P, N.
void retarget(const Body& body, const Scales& s, std::span<const Vec3> J0, std::span<const Vec3> P0, std::span<const Vec3> N0,
              std::vector<Vec3>& J, std::vector<Vec3>& P, std::vector<Vec3>* N, std::vector<Vec3>& A) {
    const std::size_t nj = body.joints.size();
    A.assign(nj, Vec3{1, 1, 1});
    for (std::size_t j = 0; j < nj; ++j) {
        switch (region_of(body.joints[j].name)) {
        case Region::Pelvis: A[j] = {s.spine * s.pelvis_width, s.spine, s.spine * s.pelvis_width}; break;
        case Region::Spine: A[j] = {s.spine * s.chest_width, s.spine, s.spine}; break;
        case Region::Neck: A[j] = Vec3{1, 1, 1} * s.spine; break;
        case Region::Head: A[j] = Vec3{1, 1, 1} * (s.spine * s.head); break;
        case Region::Arm: A[j] = Vec3{1, 1, 1} * s.arm; break;
        case Region::Leg: A[j] = {1, s.leg, 1}; break; // longer, not thicker (the legs hang nearly upright at rest)
        }
    }
    const auto mul = [](Vec3 a, Vec3 b) { return Vec3{a.x * b.x, a.y * b.y, a.z * b.z}; };
    J.assign(nj, Vec3{});
    for (std::size_t j = 0; j < nj; ++j) {
        const int p = body.joints[j].parent;
        // The pelvis narrows its own skin but not the span between the hip joints, which would push
        // the thighs into each other.
        const Vec3 bone = p >= 0 && region_of(body.joints[std::size_t(p)].name) == Region::Pelvis ? Vec3{1, 1, 1} * s.spine : p >= 0 ? A[std::size_t(p)] : Vec3{1, 1, 1};
        J[j] = p < 0 ? J0[j] : J[std::size_t(p)] + mul(bone, J0[j] - J0[std::size_t(p)]);
    }
    P.assign(P0.size(), Vec3{});
    if (N != nullptr) N->assign(N0.size(), Vec3{});
    for (std::size_t v = 0; v < P0.size(); ++v) {
        Vec3 acc{}, nacc{};
        float wsum = 0;
        for (std::size_t i = 0; i < kSkinInfluences; ++i) {
            const float w = body.skin_weights[v][i];
            if (w <= 0.0f) continue;
            const std::size_t j = body.skin_joints[v][i];
            acc = acc + (J[j] + mul(A[j], P0[v] - J0[j])) * w;
            if (N != nullptr && v < N0.size()) nacc = nacc + Vec3{N0[v].x / A[j].x, N0[v].y / A[j].y, N0[v].z / A[j].z} * w;
            wsum += w;
        }
        P[v] = wsum > 0 ? acc * (1.0f / wsum) : P0[v];
        if (N != nullptr && v < N0.size()) {
            const float l = math::length(nacc);
            (*N)[v] = l > 1e-8f ? nacc * (1.0f / l) : N0[v];
        }
    }
    // Back on the floor.
    float bottom = 1e9f;
    for (const Vec3& p : P) bottom = std::min(bottom, p.y);
    for (Vec3& p : P) p.y -= bottom;
    for (Vec3& q : J) q.y -= bottom;
}

} // namespace

namespace mimic {

AgeProportions age_proportions(const Body& body) { return measure_age(body, body.positions); }

bool is_child_age(float age) { return detail::mimic_is_child(age); }
float clamp_child_age(float age) { return std::isfinite(age) ? std::clamp(age, kChildAgeMin, kChildAgeMax) : kChildAgeMin; }

AgeReference age_reference(float age, float masculine) {
    const float a = clamp_age(age), m = std::clamp(std::isfinite(masculine) ? masculine : 0.5f, 0.0f, 1.0f);
    AgeReference r;
    r.stature_cm = year_table(a, [&](std::size_t i) { return kStature[i][0] * m + kStature[i][1] * (1 - m); });
    const float sh = year_table(a, [&](std::size_t i) { return kSittingHeight[i].m_boys * m + kSittingHeight[i].m_girls * (1 - m); });
    const float cv = year_table(a, [&](std::size_t i) { return kSittingHeight[i].s_boys * m + kSittingHeight[i].s_girls * (1 - m); });
    r.leg = 1 - sh;
    r.leg_sd = sh * cv;
    const float c = canon_mean(a);
    r.head = 1 / c;
    r.head_sd = canon_sd(a) / (c * c);
    return r;
}

} // namespace mimic

namespace detail {

bool mimic_is_child(float age) { return std::isfinite(age) && age > 0.0f && age < kAdultAge; }

void mimic_child_params(mimic::Params& p) {
    if (!mimic_is_child(p.age_years)) {
        p.age_years = 0;
        return;
    }
    p.age_years = clamp_age(p.age_years);
    const float a = p.age_years, c = childness(a), b = prepubertal(a);
    // Adult-only detail is off below 18, whatever the design says (issue #37).
    p.genitals = {};
    p.detail.cleavage = 0;
    p.detail.ptosis = std::min(p.detail.ptosis, 0.0f) * (1 - b) - b;
    p.detail.bust_height = 0;
    const std::size_t bust = std::size_t(mimic::Girth::Bust);
    p.girth[bust] = std::min(std::isfinite(p.girth[bust]) ? p.girth[bust] : 0.0f, 0.0f) * (1 - b) - 0.3f * b;
    p.girth_side[bust] = 0;
    const auto lower = [&](float& v, float by) { v = std::clamp(std::min(std::isfinite(v) ? v : 0.0f, 0.0f) - by, -1.0f, 1.0f); };
    lower(p.detail.areola, 0.6f * c);
    lower(p.detail.nipple, 0.6f * c);
    lower(p.detail.muscle, 0.6f * c);
    lower(p.detail.landmarks, 0.5f * c);
    lower(p.detail.glutes, 0.5f * c);
    // A child's face: a smaller nose and lower face, fuller cheeks, a soft brow, a rounded forehead.
    using F = mimic::FaceShape;
    const auto add = [&](F f, float by) {
        float& v = p.face[std::size_t(f)];
        v = std::clamp((std::isfinite(v) ? v : 0.0f) + by * c, -1.0f, 1.0f);
    };
    add(F::NoseLength, -0.6f);
    add(F::NoseProjection, -0.5f);
    add(F::NoseBridge, -0.5f);
    add(F::NoseWidth, -0.2f);
    add(F::ChinHeight, -0.6f);
    add(F::ChinProjection, -0.4f);
    add(F::JawWidth, -0.4f);
    add(F::Cheekbones, -0.3f);
    add(F::CheekFullness, 0.6f);
    add(F::BrowRidge, -0.8f);
    add(F::Forehead, 0.5f);
    add(F::MouthWidth, -0.3f);
    // The eyeball is near its adult size while the head is smaller: EyeScale makes up the
    // difference, from the expected head scale (stature over canon, against the adult's).
    const mimic::AgeReference child = mimic::age_reference(a, 0.5f), adult = mimic::age_reference(kAdultAge, 0.5f);
    const float head_scale = (child.stature_cm * child.head) / (adult.stature_cm * adult.head);
    const float eye = eye_fraction(a) / std::max(head_scale, 0.5f);
    float& es = p.face[std::size_t(F::EyeScale)];
    es = std::clamp((std::isfinite(es) ? es : 0.0f) + (eye - 1.0f) / 0.20f, -1.0f, 1.0f);
}

void mimic_apply_age(Body& body, const mimic::Params& p) {
    if (!mimic_is_child(p.age_years) || body.positions.empty() || body.skin_weights.size() < body.positions.size()) return;
    const float a = clamp_age(p.age_years);
    const float masc = body.landmark_fade.ok ? std::clamp(body.landmark_fade.masculine, 0.0f, 1.0f) : 0.5f;
    const std::vector<Vec3> P0 = body.positions, N0 = body.normals;
    std::vector<Vec3> J0(body.joints.size());
    for (std::size_t j = 0; j < body.joints.size(); ++j) J0[j] = body.joints[j].world_position;
    const AgeProportions own = measure_age(body, P0);
    if (!(own.stature_m > 0) || !(own.head > 0) || !(own.leg > 0)) return;
    // Targets: the reference's change from adulthood, added to this body's own adult ratios.
    const mimic::AgeReference child = mimic::age_reference(a, masc), adult = mimic::age_reference(kAdultAge, masc);
    // Young children take the reference itself; towards 18 the body's own adult ratios show through
    // (at 18 the targets are the adult's own ratios, so the change is continuous).
    const float keep = 1 - childness(a);
    const float t_head = child.head + keep * (own.head - adult.head), t_leg = child.leg + keep * (own.leg - adult.leg);
    // height_cm (or the identity's natural height) is the adult's; the child is as much shorter as
    // the reference child is than the reference adult.
    const float stature = own.stature_m * child.stature_cm / adult.stature_cm;
    // Pelvis and chest breadth relative to the trunk's length (not fitted to a reference; see ADR).
    const float cw = smooth01(kAdultAge, 8.0f, a);
    Scales s;
    s.pelvis_width = 1 - cw * (0.08f + 0.06f * (1 - masc));
    s.chest_width = 1 - 0.03f * cw;
    std::vector<Vec3> J, P, A;
    for (int it = 0; it < 8; ++it) {
        retarget(body, s, J0, P0, N0, J, P, nullptr, A);
        const AgeProportions m = measure_age(body, P, J);
        if (!(m.stature_m > 0)) return;
        s.leg *= t_leg / std::max(m.leg, 1e-3f);
        s.head *= t_head / std::max(m.head, 1e-3f);
        s.spine *= (1 - t_leg - t_head) / std::max(1 - m.leg - m.head, 1e-3f);
        s.arm = m.stature_m / own.stature_m; // arm length keeps its share of the stature
    }
    std::vector<Vec3> N;
    retarget(body, s, J0, P0, N0, J, P, &N, A);
    // Uniform scale to the child's stature (the floor stays at y = 0).
    float top = 0;
    for (const Vec3& q : P) top = std::max(top, q.y);
    const float u = top > 0 ? stature / top : 1.0f;
    for (Vec3& q : P) q = q * u;
    for (Vec3& q : J) q = q * u;
    body.positions = std::move(P);
    if (N.size() == body.normals.size()) body.normals = std::move(N);
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        Joint& o = body.joints[j];
        o.world_position = J[j];
        if (o.parent < 0) {
            o.translation = o.world_position;
        } else {
            const Joint& par = body.joints[std::size_t(o.parent)];
            o.translation = par.world_rotation.conjugate().rotate(o.world_position - par.world_position);
        }
    }
    for (Socket& so : body.sockets) {
        const float k = so.parent >= 0 && std::size_t(so.parent) < A.size() ? A[std::size_t(so.parent)].y : 1.0f;
        so.translation = so.translation * (k * u);
    }
    // Expression deltas scale with model_scale and, inside the head, head_scale (ADR-0681).
    body.model_scale *= u;
    body.head_scale *= s.spine * s.head;
    body.height_m = stature;
    body.age_years = a;
}

} // namespace detail

} // namespace gamut::anatomy
