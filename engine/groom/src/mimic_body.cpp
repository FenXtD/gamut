// SPDX-License-Identifier: Apache-2.0
// MIMIC body hair and peach fuzz as strand layers (ADR-1910).
//
// Each hair tract (upper arm, forearm, hand, thigh, shin, foot, trunk, underarm, face) is one
// layer grown on the skin skinned to its joints. Density is a per-vertex mask built from the
// skeleton (dorsal forearm denser than the flexor side, a chest that gathers over the sternum and
// round the areolae, a trail along the linea alba to the navel) and the direction is a per-vertex
// flow field (Surface::flow) after the classic hair-stream charts: limb hair points distally and
// toward the little-finger side or outward, trunk hair slopes down toward the midline, the hair
// under the navel points up to it, underarm hair radiates from the hollow of the axilla.
#include "gamut/groom/mimic.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace gamut::groom {

using math::Vec3;

namespace {

enum class Tract : std::uint8_t { UpperArm, Forearm, Hand, Thigh, Shin, Foot, Trunk, Head, Count };
constexpr std::size_t kTracts = std::size_t(Tract::Count);

bool starts(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

// Tract and side (0 = .L, the body's +x; 1 = .R; 2 = centre) of a skeleton joint.
std::pair<Tract, int> joint_tract(std::string_view n) {
    int side = 2;
    if (n.size() > 2 && n.substr(n.size() - 2) == ".L") side = 0;
    if (n.size() > 2 && n.substr(n.size() - 2) == ".R") side = 1;
    if (starts(n, "UpperArm")) return {Tract::UpperArm, side};
    if (starts(n, "LowerArm")) return {Tract::Forearm, side};
    if (starts(n, "Hand") || starts(n, "Thumb") || starts(n, "Index") || starts(n, "Middle") || starts(n, "Ring") ||
        starts(n, "Pinky"))
        return {Tract::Hand, side};
    if (starts(n, "UpperLeg")) return {Tract::Thigh, side};
    if (starts(n, "LowerLeg")) return {Tract::Shin, side};
    if (starts(n, "Foot") || starts(n, "Toe")) return {Tract::Foot, side};
    if (starts(n, "Hips") || starts(n, "Spine") || starts(n, "Chest") || starts(n, "Shoulder")) return {Tract::Trunk, 2};
    if (starts(n, "Neck") || starts(n, "Head") || starts(n, "Jaw") || starts(n, "Eye")) return {Tract::Head, 2};
    return {Tract::Count, 2};
}

float smooth(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

Vec3 unit(Vec3 v, Vec3 fallback) {
    const float l = math::length(v);
    return l > 1e-9f ? v * (1.0f / l) : fallback;
}
Vec3 ortho(Vec3 v, Vec3 axis) { return v - axis * math::dot(v, axis); }

const anatomy::BodyPart* part_named(const anatomy::Body& body, std::string_view name) {
    for (const anatomy::BodyPart& p : body.parts)
        if (p.name == name && p.index_count >= 3) return &p;
    return nullptr;
}

struct Skeleton {
    bool ok{true};
    Vec3 j(const anatomy::Body& b, std::string_view n) {
        for (const anatomy::Joint& jt : b.joints)
            if (jt.name == n) return jt.world_position;
        ok = false;
        return {};
    }
};

struct Limb {
    Vec3 a, b;      // joint at the top and the bottom of the segment
    Vec3 axis;      // a -> b, unit
    Vec3 side;      // the flow's sideways pull (ulnar for arms, lateral for legs), unit, across the axis
};

// Parameter of p along segment a->b, 0..1 unclamped.
float along(Vec3 p, const Limb& l) {
    const Vec3 ab = l.b - l.a;
    const float d = math::dot(ab, ab);
    return d > 0 ? math::dot(p - l.a, ab) / d : 0.0f;
}

double area_cm2(const Surface& s) {
    double a = 0;
    for (std::size_t i = 0; i + 2 < s.indices.size(); i += 3) {
        const std::uint32_t i0 = s.indices[i], i1 = s.indices[i + 1], i2 = s.indices[i + 2];
        const Vec3 p = s.positions[i0];
        const double m = s.mask.size() == s.positions.size() ? (double(s.mask[i0]) + s.mask[i1] + s.mask[i2]) / 3.0 : 1.0;
        a += 0.5 * double(math::length(math::cross(s.positions[i1] - p, s.positions[i2] - p))) * m;
    }
    return a * 1e4;
}

} // namespace

std::string_view body_hair_tract_name(BodyHairTract t) noexcept {
    switch (t) {
    case BodyHairTract::UpperArm: return "upper_arm";
    case BodyHairTract::Forearm: return "forearm";
    case BodyHairTract::Hand: return "hand";
    case BodyHairTract::Thigh: return "thigh";
    case BodyHairTract::Shin: return "shin";
    case BodyHairTract::Foot: return "foot";
    case BodyHairTract::Chest: return "chest";
    case BodyHairTract::Abdomen: return "abdomen";
    case BodyHairTract::Back: return "back";
    case BodyHairTract::Underarm: return "underarm";
    case BodyHairTract::PeachFuzz: return "peach_fuzz";
    }
    return "body";
}

MimicBodyHairOptions MimicBodyHairOptions::for_body(const anatomy::Body& body) {
    MimicBodyHairOptions o;
    const float m = std::clamp(body.params.sex, 0.0f, 1.0f);
    // Androgen-dependent terminal hair: men carry it on the chest, abdomen and limbs; most women
    // have fine, light limb hair and none on the trunk.
    o.amount = 0.12f + 0.43f * m;
    o.chest = m, o.abdomen = m, o.back = 0.25f * m;
    o.underarms = m; // shaved by default for the female profile, as it is most often worn
    return o;
}

Result<MimicBodyHair> mimic_body_groom(const anatomy::Body& body, const MimicBodyHairOptions& o) {
    if (body.model != anatomy::Model::Mimic)
        return make_error(ErrorCode::InvalidArgument, "mimic_body_groom: the body is not a MIMIC body");
    const anatomy::BodyPart* skin = part_named(body, "skin");
    if (!skin || body.skin_joints.size() != body.positions.size() || body.skin_weights.size() != body.positions.size() ||
        body.normals.size() != body.positions.size())
        return make_error(ErrorCode::InvalidArgument, "mimic_body_groom: the body has no skinned skin");
    Skeleton sk;
    const Vec3 hips = sk.j(body, "Hips"), spine = sk.j(body, "Spine"), chest = sk.j(body, "Chest"), neck = sk.j(body, "Neck");
    const Vec3 head = sk.j(body, "Head");
    std::array<Limb, 2> upper{}, fore{}, hand{}, thigh{}, shin{}, foot{};
    std::array<Vec3, 2> armpit{};
    std::array<Vec3, 2> dorsal{};
    for (int k = 0; k < 2; ++k) {
        const std::string s = k == 0 ? ".L" : ".R";
        const float sx = k == 0 ? 1.0f : -1.0f;
        const Vec3 sh = sk.j(body, "UpperArm" + s), el = sk.j(body, "LowerArm" + s), wr = sk.j(body, "Hand" + s);
        const Vec3 i1 = sk.j(body, "Index1" + s), p1 = sk.j(body, "Pinky1" + s), m1 = sk.j(body, "Middle1" + s);
        const Vec3 hp = sk.j(body, "UpperLeg" + s), kn = sk.j(body, "LowerLeg" + s), an = sk.j(body, "Foot" + s);
        const Vec3 to = sk.j(body, "Toe" + s);
        if (!sk.ok) break;
        const std::size_t K = std::size_t(k);
        const auto limb = [](Vec3 a, Vec3 b, Vec3 pull) {
            Limb l{a, b, unit(b - a, {0, -1, 0}), {}};
            l.side = unit(ortho(pull, l.axis), {0, 0, -1});
            return l;
        };
        const Vec3 ulnar = p1 - i1; // thumb side to little-finger side
        upper[K] = limb(sh, el, Vec3{0, 0, -1});  // upper arm: down and back
        fore[K] = limb(el, wr, ulnar);            // forearm: to the wrist and the ulnar border
        hand[K] = limb(wr, m1, ulnar);
        thigh[K] = limb(hp, kn, Vec3{sx, 0, 0});  // thigh: down and out
        shin[K] = limb(kn, an, Vec3{sx, 0, -0.6f}); // shin: down, out and round to the calf
        foot[K] = limb(an, to, Vec3{sx, 0, 0});
        // The back of the hand faces outward at rest (as mimic_creases' palm frame).
        Vec3 d = unit(math::cross(unit(ortho(i1 - p1, hand[K].axis), {1, 0, 0}), hand[K].axis), {sx, 0, 0});
        if (d.x * sx < 0) d = d * -1.0f;
        dorsal[K] = d;
        // The axilla's hollow: below the shoulder joint, toward the chest wall.
        armpit[K] = sh + Vec3{-sx * 0.028f, -0.075f, -0.012f} * (body.height_m > 0 ? body.height_m / 1.75f : 1.0f);
    }
    if (!sk.ok) return make_error(ErrorCode::InvalidArgument, "mimic_body_groom: the body's skeleton lacks a limb, hand or trunk joint");

    const float scale = body.height_m > 0 ? body.height_m / 1.75f : 1.0f;
    const std::size_t nv = body.positions.size();
    // Navel: the deepest pit on the front midline between the hips and the chest.
    Vec3 navel = hips + (spine - hips) * 0.75f;
    {
        float best = 0;
        for (std::size_t v = 0; v < nv; ++v) {
            const Vec3 p = body.positions[v];
            if (std::abs(p.x) > 0.006f * scale || p.y < hips.y + 0.02f * scale || p.y > chest.y || body.normals[v].z < 0.3f) continue;
            // Depth below the line joining the midline points 25 mm above and below (approximated by
            // the front of the trunk at this height: smaller z than its neighbours means a pit).
            float above = -1e9f, below = -1e9f;
            for (std::size_t w = 0; w < nv; ++w) {
                const Vec3 q = body.positions[w];
                if (std::abs(q.x) > 0.006f * scale || body.normals[w].z < 0.3f) continue;
                const float dy = q.y - p.y;
                if (std::abs(dy - 0.025f * scale) < 0.004f * scale) above = std::max(above, q.z);
                if (std::abs(dy + 0.025f * scale) < 0.004f * scale) below = std::max(below, q.z);
            }
            if (above < -1e8f || below < -1e8f) continue;
            const float depth = 0.5f * (above + below) - p.z;
            if (depth > best) best = depth, navel = p;
        }
    }

    // Lips and eyes stay bare of peach fuzz.
    Vec3 mouth{};
    {
        const anatomy::BodyPart* bag = part_named(body, "mouth_bag");
        float zmax = -1e9f;
        if (bag)
            for (std::uint32_t i = bag->first_index; i < bag->first_index + bag->index_count && i < body.indices.size(); ++i)
                zmax = std::max(zmax, body.positions[body.indices[i]].z);
        Vec3 acc{};
        float n = 0;
        if (bag)
            for (std::uint32_t i = bag->first_index; i < bag->first_index + bag->index_count && i < body.indices.size(); ++i) {
                const Vec3 p = body.positions[body.indices[i]];
                if (p.z > zmax - 0.006f) acc = acc + p, n += 1;
            }
        mouth = n > 0 ? acc * (1.0f / n) : head + Vec3{0, 0.0f, 0.1f} * scale;
    }
    const Vec3 eye_l = sk.j(body, "Eye.L"), eye_r = sk.j(body, "Eye.R");
    const bool eyes = sk.ok;

    // Per vertex: tract weights per side, density per output tract, flow.
    std::array<std::array<std::vector<float>, 3>, kTracts> weight;
    for (auto& t : weight)
        for (auto& s : t) s.assign(nv, 0.0f);
    for (std::size_t v = 0; v < nv; ++v)
        for (std::size_t k = 0; k < body.skin_joints[v].size(); ++k) {
            const float w = body.skin_weights[v][k];
            if (!(w > 0) || body.skin_joints[v][k] >= body.joints.size()) continue;
            const auto [t, s] = joint_tract(body.joints[body.skin_joints[v][k]].name);
            if (t != Tract::Count) weight[std::size_t(t)][std::size_t(s)][v] += w;
        }
    // Skin vertices only (the first part's range); other parts (eyes, teeth, cards) never grow hair.
    std::vector<std::uint8_t> on_skin(nv, 0);
    for (std::uint32_t i = skin->first_index; i < skin->first_index + skin->index_count && i < body.indices.size(); ++i)
        on_skin[body.indices[i]] = 1;

    // The axilla's apex: the highest downward-facing skin under each shoulder, between the arm and
    // the chest wall (the skeleton alone puts it inside the body).
    for (int k = 0; k < 2; ++k) {
        const float sx = k == 0 ? 1.0f : -1.0f;
        const Vec3 sh = sk.j(body, k == 0 ? "UpperArm.L" : "UpperArm.R");
        float best = -1e9f;
        for (std::size_t v = 0; v < nv; ++v) {
            if (!on_skin[v]) continue;
            const Vec3 p = body.positions[v], n = body.normals[v];
            if (p.x * sx < 0.06f * scale || p.x * sx > sh.x * sx + 0.02f * scale) continue;
            if (p.y > sh.y - 0.03f * scale || p.y < sh.y - 0.2f * scale || std::abs(p.z - sh.z) > 0.05f * scale) continue;
            if (n.y > -0.5f) continue;
            if (p.y > best) best = p.y, armpit[std::size_t(k)] = p;
        }
    }

    Vec3 color{0.09f, 0.06f, 0.045f};
    if (o.color[0] >= 0 && o.color[1] >= 0 && o.color[2] >= 0)
        color = {o.color[0], o.color[1], o.color[2]};
    else if (const anatomy::BodyPart* brows = part_named(body, "eye_brows"))
        color = {brows->base_color[0], brows->base_color[1], brows->base_color[2]};

    const float A = std::clamp(o.amount, 0.0f, 1.0f);
    const float L = std::clamp(o.length, 0.1f, 4.0f);
    MimicBodyHair out;
    out.groom.name = "mimic_body_hair";
    std::uint32_t seed = o.seed;

    struct Spec {
        BodyHairTract tract;
        Tract source;
        int side;
        float density;   // strands per cm^2 at amount 1 where the mask is 1
        float length_mm; // at amount 1
        float curl_mm;   // curl radius
        float lift;
    };
    std::vector<Spec> specs;
    const float arms = std::clamp(o.arms, 0.0f, 2.0f), legs = std::clamp(o.legs, 0.0f, 2.0f), hands = std::clamp(o.hands, 0.0f, 2.0f);
    const float feet = std::clamp(o.feet, 0.0f, 2.0f);
    for (int s = 0; s < 2; ++s) {
        specs.push_back({BodyHairTract::UpperArm, Tract::UpperArm, s, 12.0f * arms, 11.0f, 0.0f, 0.12f});
        specs.push_back({BodyHairTract::Forearm, Tract::Forearm, s, 28.0f * arms, 13.0f, 0.0f, 0.1f});
        specs.push_back({BodyHairTract::Hand, Tract::Hand, s, 10.0f * hands, 7.0f, 0.0f, 0.12f});
        specs.push_back({BodyHairTract::Thigh, Tract::Thigh, s, 18.0f * legs, 14.0f, 0.0f, 0.12f});
        specs.push_back({BodyHairTract::Shin, Tract::Shin, s, 26.0f * legs, 16.0f, 0.0f, 0.1f});
        specs.push_back({BodyHairTract::Foot, Tract::Foot, s, 9.0f * feet, 8.0f, 0.0f, 0.12f});
        specs.push_back({BodyHairTract::Underarm, Tract::Trunk, s, 70.0f * std::clamp(o.underarms, 0.0f, 2.0f), 28.0f, 2.0f, 0.35f});
    }
    specs.push_back({BodyHairTract::Chest, Tract::Trunk, 2, 24.0f * std::clamp(o.chest, 0.0f, 2.0f), 22.0f, 2.2f, 0.18f});
    specs.push_back({BodyHairTract::Abdomen, Tract::Trunk, 2, 22.0f * std::clamp(o.abdomen, 0.0f, 2.0f), 18.0f, 1.6f, 0.15f});
    specs.push_back({BodyHairTract::Back, Tract::Trunk, 2, 10.0f * std::clamp(o.back, 0.0f, 2.0f), 12.0f, 1.0f, 0.12f});
    if (o.peach_fuzz > 0) specs.push_back({BodyHairTract::PeachFuzz, Tract::Head, 2, o.peach_fuzz_density, 2.6f, 0.0f, 0.08f});

    for (const Spec& sp : specs) {
        const bool fuzz = sp.tract == BodyHairTract::PeachFuzz;
        const float amount = fuzz ? std::clamp(o.peach_fuzz, 0.0f, 1.0f) : A;
        if (!(sp.density > 0) || !(amount > 0)) continue;
        const std::size_t K = sp.side < 2 ? std::size_t(sp.side) : 0;
        const float sx = sp.side == 1 ? -1.0f : 1.0f;
        // Selection weight: the source tract's skin weight (both sides of the trunk and head).
        std::vector<float> sel(nv, 0.0f), mask(nv, 0.0f);
        std::vector<Vec3> flow(nv, Vec3{});
        for (std::size_t v = 0; v < nv; ++v) {
            if (!on_skin[v]) continue;
            const Vec3 p = body.positions[v], n = body.normals[v];
            float w = 0;
            if (sp.tract == BodyHairTract::Underarm) {
                // The hollow lies between the arm and the trunk: take both.
                const float side_ok = p.x * sx > 0 ? 1.0f : 0.0f;
                w = side_ok * (weight[std::size_t(Tract::Trunk)][2][v] + weight[std::size_t(Tract::UpperArm)][K][v]);
            } else {
                w = weight[std::size_t(sp.source)][std::size_t(sp.side)][v];
            }
            if (!(w > 0.2f)) continue;
            sel[v] = w;
            float m = 0;
            Vec3 f{};
            switch (sp.tract) {
            case BodyHairTract::UpperArm: {
                const Limb& l = upper[K];
                const float t = along(p, l);
                const float back = math::dot(n, l.side);
                // Lighter toward the shoulder and on the inner (medial) side facing the trunk.
                const Vec3 outward = unit(ortho(Vec3{sx, 0, 0}, l.axis), {sx, 0, 0});
                const float lateral = math::dot(n, outward);
                m = smooth(0.1f, 0.55f, t) * (0.45f + 0.35f * std::max(back, 0.0f) + 0.2f * std::max(lateral, 0.0f)) *
                    (1.0f - 0.7f * smooth(0.2f, 0.8f, -lateral));
                f = l.axis + l.side * 0.3f;
                break;
            }
            case BodyHairTract::Forearm: {
                const Limb& l = fore[K];
                const float t = along(p, l);
                // Dorsal (extensor) skin faces the way the back of the hand does.
                const float dors = math::dot(n, unit(ortho(dorsal[K], l.axis), dorsal[K]));
                m = (0.35f + 0.65f * smooth(-0.3f, 0.6f, dors)) * (1.0f - 0.35f * smooth(0.75f, 1.0f, t)) * smooth(-0.05f, 0.12f, t);
                f = l.axis + l.side * 0.45f;
                break;
            }
            case BodyHairTract::Hand: {
                const Limb& l = hand[K];
                const float t = along(p, l);
                const float dors = math::dot(n, dorsal[K]);
                // Back of the hand and the proximal phalanges only; none on the palm, the knuckles'
                // tops or past the middle joints.
                const float knuckle = 1.0f - 0.8f * std::exp(-std::pow((t - 1.0f) / 0.08f, 2.0f));
                m = smooth(0.25f, 0.6f, dors) * smooth(0.05f, 0.3f, t) * (1.0f - smooth(1.35f, 1.55f, t)) * knuckle;
                f = l.axis + l.side * 0.3f;
                break;
            }
            case BodyHairTract::Thigh: {
                const Limb& l = thigh[K];
                const float t = along(p, l);
                const Vec3 outward = unit(ortho(Vec3{sx, 0, 0}, l.axis), {sx, 0, 0});
                const float front = math::dot(n, unit(ortho(Vec3{0, 0, 1}, l.axis), {0, 0, 1}));
                const float inner = std::max(-math::dot(n, outward), 0.0f);
                m = smooth(0.08f, 0.35f, t) * (0.55f + 0.3f * std::max(front, 0.0f) + 0.15f * std::max(math::dot(n, outward), 0.0f)) *
                    (1.0f - 0.65f * inner);
                f = l.axis + l.side * 0.35f;
                break;
            }
            case BodyHairTract::Shin: {
                const Limb& l = shin[K];
                const float t = along(p, l);
                // Thinner on the back of the knee and the lowest few centimetres (socks wear it off).
                const float back = std::max(-math::dot(n, unit(ortho(Vec3{0, 0, 1}, l.axis), {0, 0, 1})), 0.0f);
                m = (1.0f - 0.6f * smooth(0.0f, 0.15f, 0.15f - t) * back) * (1.0f - 0.5f * smooth(0.82f, 0.97f, t));
                f = l.axis + l.side * 0.3f;
                break;
            }
            case BodyHairTract::Foot: {
                const Limb& l = foot[K];
                const float t = along(p, l);
                // The top of the foot near the toes and the big toe's first phalanx.
                m = smooth(0.35f, 0.7f, n.y) * smooth(0.45f, 0.75f, t) * (1.0f - smooth(1.02f, 1.12f, t));
                f = l.axis;
                break;
            }
            case BodyHairTract::Underarm: {
                const Vec3 c = armpit[K];
                const Vec3 d = p - c;
                const float r = math::length(Vec3{d.x, d.y * 0.75f, d.z * 1.1f});
                m = 1.0f - smooth(0.022f * scale, 0.042f * scale, r);
                f = unit(ortho(d, n), {0, -1, 0});
                break;
            }
            case BodyHairTract::Chest: {
                if (n.z < 0.15f) break;
                const float top = neck.y - 0.075f * scale; // below the collarbones
                const float lo = chest.y + 0.035f * scale;
                const float band = smooth(lo - 0.03f * scale, lo + 0.02f * scale, p.y) * (1.0f - smooth(top - 0.04f * scale, top, p.y));
                // Gathers over the sternum and in a halo round each areola.
                float halo = 0;
                for (int k = 0; k < 2; ++k) {
                    const std::uint32_t nip = body.nipples.vertex[std::size_t(k)];
                    if (nip >= nv) continue;
                    const Vec3 d = p - body.positions[nip];
                    const float r = math::length(d);
                    const float ar = std::max(body.nipples.across, 0.008f);
                    halo = std::max(halo, smooth(ar * 0.7f, ar * 1.3f, r) * (1.0f - smooth(0.035f * scale, 0.07f * scale, r)));
                }
                const float sternum = std::exp(-std::pow(p.x / (0.055f * scale), 2.0f));
                m = band * std::max(sternum, 0.75f * halo) * smooth(0.15f, 0.4f, n.z);
                // Down and toward the sternum over the pectorals, as the hair streams run.
                f = Vec3{-p.x * 6.0f, -1.0f, 0};
                break;
            }
            case BodyHairTract::Abdomen: {
                if (n.z < 0.1f) break;
                // The trail along the linea alba, widening below the navel, ending above the pubis.
                const float below = navel.y - p.y;
                const float halfw = (below > 0 ? 0.018f + 0.25f * below : 0.012f) * scale;
                const float trail = std::exp(-std::pow(p.x / halfw, 2.0f));
                const float y0 = hips.y - 0.015f * scale; // stops above the pubic hair line
                const float y1 = chest.y + 0.05f * scale;
                m = trail * smooth(y0, y0 + 0.02f * scale, p.y) * (1.0f - smooth(y1 - 0.04f * scale, y1, p.y));
                // Bare in the navel itself.
                m *= smooth(0.006f * scale, 0.012f * scale, math::length(p - navel));
                // Under the navel the hair points up to it; above, down to it.
                f = below > 0 ? Vec3{-p.x * 8.0f, 1.0f, 0} : Vec3{-p.x * 8.0f, -1.0f, 0};
                break;
            }
            case BodyHairTract::Back: {
                if (n.z > -0.15f) break;
                // Shoulders and upper back, and a little over the sacrum.
                const float upper_back = smooth(chest.y - 0.02f * scale, chest.y + 0.08f * scale, p.y) *
                                         (1.0f - smooth(neck.y - 0.05f * scale, neck.y - 0.01f * scale, p.y));
                const float sacral = std::exp(-std::pow((p.y - (hips.y + 0.04f * scale)) / (0.04f * scale), 2.0f)) *
                                     std::exp(-std::pow(p.x / (0.05f * scale), 2.0f));
                m = std::max(upper_back, 0.7f * sacral) * smooth(0.15f, 0.4f, -n.z);
                f = Vec3{p.x * 4.0f, -1.0f, 0}; // down and away from the spine
                break;
            }
            case BodyHairTract::PeachFuzz: {
                // The face: below the scalp hairline and in front of the ears, bare on the lips and
                // the lids. Vellus lies close and points down and out from the face's midline.
                if (n.z < -0.1f) break;
                const Vec3 dm = p - mouth;
                const float lips = std::sqrt(std::pow(dm.x / (0.027f * scale), 2.0f) + std::pow(dm.y / (0.012f * scale), 2.0f));
                float lids = 1.0f;
                if (eyes)
                    for (const Vec3 e : {eye_l, eye_r}) lids = std::min(lids, smooth(0.016f * scale, 0.022f * scale, math::length(p - e)));
                const float face = (1.0f - smooth(eyes ? eye_l.y + 0.045f * scale : head.y + 0.13f * scale,
                                                  eyes ? eye_l.y + 0.06f * scale : head.y + 0.15f * scale, p.y)) *
                                   smooth(neck.y + 0.02f * scale, neck.y + 0.06f * scale, p.y);
                m = face * smooth(0.9f, 1.3f, lips) * lids * smooth(-0.1f, 0.3f, n.z);
                f = Vec3{p.x * 5.0f, -1.0f, 0};
                break;
            }
            }
            mask[v] = std::clamp(m, 0.0f, 1.0f) * std::min(w, 1.0f);
            flow[v] = f;
        }
        auto selected = select_surface(body.positions, body.normals,
                                       std::span<const std::uint32_t>(body.indices.data() + skin->first_index, skin->index_count), sel,
                                       0.2f);
        if (!selected) continue;
        SurfaceSelection s = std::move(selected).value();
        s.surface.mask.resize(s.source_vertices.size());
        s.surface.flow.resize(s.source_vertices.size());
        float peak = 0;
        for (std::size_t i = 0; i < s.source_vertices.size(); ++i) {
            s.surface.mask[i] = mask[s.source_vertices[i]];
            s.surface.flow[i] = flow[s.source_vertices[i]];
            peak = std::max(peak, s.surface.mask[i]);
        }
        if (!(peak > 0.02f)) continue;
        const double cm2 = area_cm2(s.surface);
        if (!(cm2 > 0.05)) continue;

        Style st = region_style(Region::Body);
        const float len_scale = fuzz ? 1.0f : L * (0.45f + 0.55f * amount);
        st.length = sp.length_mm * 0.001f * scale * len_scale;
        st.length_variation = fuzz ? 0.4f : 0.45f;
        st.density = sp.density * (fuzz ? 1.0f : (0.25f + 0.75f * amount)) * std::max(o.density, 0.0f);
        // Terminal body hair is 40-80 um across, coarser on the chest and under the arms; vellus is
        // under 30 um, short and nearly unpigmented.
        const bool coarse = sp.tract == BodyHairTract::Chest || sp.tract == BodyHairTract::Underarm || sp.tract == BodyHairTract::Abdomen;
        st.root_width = fuzz ? 0.000022f : (coarse ? 0.00007f : 0.00005f) * (0.6f + 0.4f * amount);
        st.tip_width = fuzz ? 0.000006f : 0.000012f;
        st.guide_spacing = fuzz ? 0.006f : 0.01f;
        st.segments = fuzz ? 2u : (sp.curl_mm > 0 ? 8u : 4u);
        st.render_segments = sp.curl_mm > 0 ? 16u : 0u;
        st.comb = {0, -1, 0};
        st.lift = sp.lift, st.droop = 0.0f, st.sweep = 0.0f, st.collide = false;
        st.clump = 0.0f, st.sub_clump = 0.0f;
        st.frizz = fuzz ? 0.15f : (coarse ? 0.22f : 0.14f);
        if (sp.curl_mm > 0) {
            st.curl_radius = sp.curl_mm * 0.001f * scale;
            st.curl_frequency = 1.0f / (0.006f * scale); // about a turn every 6 mm
            st.curl_flatness = 0.3f;
        }
        Vec3 c = color;
        if (fuzz) c = color * 0.35f + Vec3{0.42f, 0.34f, 0.26f} * 0.65f; // little pigment, mostly keratin
        st.root_color = c, st.tip_color = c * (fuzz ? 1.1f : 1.25f);
        st.color_variation = 0.15f;
        const double want = double(st.density) * cm2;
        st.max_strands = static_cast<std::uint32_t>(std::clamp(want * 1.3 + 8.0, 1.0, double(std::max(o.max_strands_per_layer, 1u))));
        std::string name = std::string(body_hair_tract_name(sp.tract));
        if (sp.side == 0) name += ".L";
        if (sp.side == 1) name += ".R";
        auto layer = grow_layer(s.surface, Region::Body, st, seed++, name);
        if (!layer) continue;
        Layer l = std::move(layer).value();
        MimicBodyHairLayer info;
        info.tract = sp.tract;
        info.side = sp.side;
        info.area_cm2 = static_cast<float>(cm2);
        info.surface = std::move(s);
        out.layers.push_back(std::move(info));
        out.groom.layers.push_back(std::move(l));
    }
    if (out.groom.layers.empty())
        return make_error(ErrorCode::InvalidArgument, "mimic_body_groom: the options leave no body hair or peach fuzz to grow");
    return out;
}

} // namespace gamut::groom
