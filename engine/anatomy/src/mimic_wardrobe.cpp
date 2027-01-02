// SPDX-License-Identifier: Apache-2.0
// MIMIC wardrobe (ADR-0770): garments made for each body from its own surface and landmarks.
//
// Pipeline per garment:
//  1. Body coordinates per welded skin point: height, the limb arc length s along each arm and
//     leg axis (UpperArm -> LowerArm -> Hand -> fingertip, UpperLeg -> LowerLeg -> Foot -> Toe),
//     the azimuth about the neck and ankles, and the summed skin weight of each limb, hand, foot
//     and the head. All landmarks are this body's joints, so every cut line scales with it.
//  2. A garment is a signed coverage field built from those coordinates with min/max (inside
//     where > 0): e.g. a T-shirt is (left arm and s < sleeve) or (right arm and s < sleeve) or
//     (not an arm, above the hem, below the neckline). Skin-weight gates overlap by 0.2 so the
//     union has no interior zero line.
//  3. The skin triangles are clipped at the field's zero line (marching triangles with shared
//     edge points), so hems, cuffs, necklines and leg openings are clean curves. Further zero
//     lines split the result into UV charts (torso / each arm / each leg) and materials (shoe
//     sole), so chart seams are curves too.
//  4. Each vertex is offset along the skin normal by the ease, then inflated (outward-only
//     normal smoothing, capped by the drape distance): cloth spans concavities instead of
//     following them. Boundary vertices smooth only along the hem. The shell is pushed outside
//     the skin and every garment worn under it (exact point-triangle distances in a hash grid).
//  5. Thickness: a hem facing (the shell copied inward by the fabric thickness within 15 mm of
//     an opening, reversed) and a rim joining it to the outer hem.
//  6. Cylindrical UVs in metres per chart (torso about the vertical axis, limbs about their
//     bones) with the wrap seam on the right side seam, the underarm and the inseam.
//  7. Skin weights are interpolated from the skin points under each vertex.
// Fabrics are procedural tiles (5 cm square): knit wales, plain weave, 3/1 twill, brushed
// fleece, ribbing, grained leather, rubber and canvas, each as colour / normal / ORM maps.
#include "gamut/anatomy/mimic.hpp"

#include "drape_internal.hpp"

#include <algorithm>
#include <span>
#include <string>
#include <cstdio>
#include <charconv>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace gamut::anatomy::mimic {
namespace {

using math::Vec3;
using detail::DrapeParams;
using detail::DrapeProblem;
using detail::DrapeStats;
constexpr float kPi = 3.14159265358979f;
constexpr std::size_t kJ = 60; // joint layout size

float smooth01(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
Vec3 unit_or(Vec3 v, Vec3 fb) {
    const float l = math::length(v);
    return l > 1e-9f ? v * (1.0f / l) : fb;
}
Vec3 closest_on_tri(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    // Ericson, Real-Time Collision Detection 5.1.5.
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = math::dot(ab, ap), d2 = math::dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return a;
    const Vec3 bp = p - b;
    const float d3 = math::dot(ab, bp), d4 = math::dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return a + ab * (d1 / (d1 - d3));
    const Vec3 cp = p - c;
    const float d5 = math::dot(ab, cp), d6 = math::dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return a + ac * (d2 / (d2 - d6));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const float den = 1.0f / (va + vb + vc);
    return a + ab * (vb * den) + ac * (vc * den);
}

// ---- Garment table ----------------------------------------------------------------------

enum class Kind : std::uint8_t { Briefs, Socks, Leggings, Top, Bottom, Shoes, Band, Strap, Gloves, Skirt };

struct Cut {
    Kind kind;
    float hem{0};    // tops: hem height below the hip joint (torso units); bottoms: leg hem
    float sleeve{0}; // tops: sleeve end as a fraction of arm length (0 = sleeveless)
    float neck{0};   // tops: front neckline drop (torso units); bottoms: waist rise
    float top{0};    // socks / shoes: top height above the ankle joint (fraction of the shin)
};

// Units: torso U = Neck.y - Hips.y (about 0.59 m on the mean body).
constexpr Cut kCuts[kGarmentCount] = {
    {Kind::Briefs, 0, 0, 0.03f, 0},          // Briefs
    {Kind::Socks, 0, 0, 0, 0.38f},           // Socks (crew, mid-calf)
    {Kind::Socks, 0, 0, 0, 0.06f},           // AnkleSocks
    {Kind::Leggings, -0.02f, 0, 0.08f, 0},   // Leggings (to the ankle)
    {Kind::Top, 0.07f, 0, 0.13f, 0},         // Tank
    {Kind::Top, 0.08f, 0.20f, 0.09f, 0},     // TShirt
    {Kind::Top, 0.08f, 0.985f, 0.08f, 0},    // LongSleeve
    {Kind::Top, 0.11f, 1.0f, 0.06f, 0},      // Sweatshirt
    {Kind::Bottom, 0.55f, 0, 0.07f, 0},      // Shorts (hem fraction from knee to hip)
    {Kind::Bottom, -0.025f, 0, 0.09f, 0},    // Trousers (hem metres above the ankle joint)
    {Kind::Bottom, -0.03f, 0, 0.06f, 0},     // Jeans
    {Kind::Shoes, 0, 0, 0, 0.0f},            // Sneakers
    {Kind::Shoes, 0, 0, 0, 0.42f},           // Boots
    {Kind::Top, 0.04f, 0.975f, 0.10f, 0},    // Jacket
    {Kind::Top, -0.30f, 0, 0.12f, 0},        // CropTop (hem under the bust)
    {Kind::Band, 0, 0, 0, 0},                // Belt (at / width from the options)
    {Kind::Strap, 0, 0, 0, 0},               // Strap (a pair over the shoulders)
    {Kind::Gloves, 0, 0, 0, 0},              // Gloves (fingerless)
    {Kind::Skirt, 0, 0, 0.09f, 0},           // Skirt (the tube alone, from the waist)
    {Kind::Top, 0.04f, 0, 0.12f, 0},         // Dress (sleeveless bodice + tube)
    {Kind::Top, 0.05f, 0.95f, 0.10f, 0},     // Robe (long-sleeve bodice + tube)
    {Kind::Top, 0.07f, 0, 0.19f, 0},         // Camisole (ADR-2631: level front edge `neck` below the neck, straps built)
};

// Skirts, dresses and robes (ADR-2430): the hanging tube under the waist. `hem` is a fraction of
// the way from the hip joint down to the ankle (about 0.5 at the knee), `flare` the widening of
// the radius per metre of drop, `top` the tube's upper edge above the hip joint (torso units).
struct TubeCut {
    bool on{false};
    float hem{0}, flare{0}, top{0};
};
constexpr TubeCut tube_cut(Garment g) {
    switch (g) {
    case Garment::Skirt: return {true, 0.62f, 0.12f, 0.09f};
    case Garment::Dress: return {true, 0.62f, 0.15f, 0.12f};
    case Garment::Robe: return {true, 0.80f, 0.08f, 0.12f};
    default: return {};
    }
}

constexpr GarmentInfo kGarments[kGarmentCount] = {
    {"briefs", "Briefs", "under", Fabric::Jersey, {0.05f, 0.05f, 0.06f}, 0, 0.7f, 0.6f, 3},
    {"socks", "Crew socks", "feet", Fabric::Rib, {0.80f, 0.80f, 0.78f}, 0, 0.9f, 0.9f, 2},
    {"ankle_socks", "Ankle socks", "feet", Fabric::Rib, {0.80f, 0.80f, 0.78f}, 0, 0.9f, 0.9f, 2},
    {"leggings", "Leggings", "legs", Fabric::Jersey, {0.03f, 0.03f, 0.035f}, 1, 1.3f, 0.8f, 3},
    {"tank", "Tank top", "top", Fabric::Rib, {0.75f, 0.75f, 0.74f}, 3, 2.5f, 0.9f, 12},
    {"t_shirt", "T-shirt", "top", Fabric::Jersey, {0.55f, 0.56f, 0.58f}, 3, 3.5f, 1.0f, 18},
    {"long_sleeve", "Long-sleeve top", "top", Fabric::Jersey, {0.10f, 0.13f, 0.20f}, 3, 3.0f, 1.0f, 16},
    {"sweatshirt", "Sweatshirt", "top", Fabric::Fleece, {0.30f, 0.32f, 0.33f}, 4, 7.0f, 2.4f, 26},
    {"shorts", "Shorts", "bottom", Fabric::Cotton, {0.32f, 0.29f, 0.22f}, 2, 4.5f, 1.2f, 14},
    {"trousers", "Trousers", "bottom", Fabric::Cotton, {0.06f, 0.06f, 0.07f}, 2, 5.0f, 1.2f, 15},
    {"jeans", "Jeans", "bottom", Fabric::Denim, {0.06f, 0.10f, 0.22f}, 2, 4.0f, 1.4f, 12},
    {"sneakers", "Sneakers", "shoes", Fabric::Canvas, {0.85f, 0.85f, 0.84f}, 1, 3.5f, 2.5f, 4},
    {"boots", "Boots", "shoes", Fabric::Leather, {0.16f, 0.09f, 0.05f}, 1, 4.0f, 3.0f, 5},
    {"jacket", "Jacket", "outer", Fabric::Leather, {0.02f, 0.02f, 0.022f}, 6, 9.0f, 1.6f, 24},
    {"crop_top", "Crop top", "top", Fabric::Leather, {0.015f, 0.015f, 0.017f}, 3, 2.0f, 1.0f, 8},
    {"belt", "Belt", "belt", Fabric::Leather, {0.02f, 0.018f, 0.018f}, 4, 2.5f, 2.5f, 6},
    {"strap", "Straps", "belt", Fabric::Leather, {0.02f, 0.018f, 0.018f}, 4, 2.0f, 2.0f, 4},
    {"gloves", "Fingerless gloves", "hands", Fabric::Leather, {0.02f, 0.02f, 0.022f}, 1, 1.2f, 1.0f, 3},
    {"skirt", "Skirt", "bottom", Fabric::Cotton, {0.10f, 0.11f, 0.16f}, 2, 6.0f, 1.0f, 20},
    {"dress", "Dress", "top", Fabric::Jersey, {0.42f, 0.10f, 0.14f}, 3, 4.0f, 0.9f, 18},
    {"robe", "Robe", "outer", Fabric::Fleece, {0.55f, 0.50f, 0.62f}, 6, 8.0f, 1.6f, 24},
    {"camisole", "Camisole", "top", Fabric::Jersey, {0.80f, 0.78f, 0.76f}, 2, 2.0f, 0.7f, 10},
};

// Drape (ADR-1700): which garments settle under gravity and how much slack their pattern has
// beyond the fitted shell. Slack is a share of the shell's length along the grain (sleeves, legs,
// the body above a hem) or across it (girth); bands are rib hems and cuffs that hold.
struct DrapeSpec {
    bool on{false};
    float bend{2}, friction{0.5f}, tether{0.03f};
    float girth{0}, sleeve_girth{0}, sleeve_slack{0}, elbow_slack{0}, body_slack{0}, leg_slack{0}, knee_slack{0};
    bool rib_hem{false}, rib_cuff{false};
};
DrapeSpec drape_spec(Garment g, Fabric fab) {
    DrapeSpec d;
    switch (g) {
    case Garment::Tank: d = {true, 0, 0.5f, 0.025f, 0, 0, 0, 0, 0, 0, 0, false, false}; break;
    case Garment::Camisole: d = {true, 0, 0.5f, 0.02f, 0, 0, 0, 0, 0, 0, 0, false, false}; break;
    case Garment::TShirt: d = {true, 0, 0.5f, 0.03f, 0, 0.10f, 0, 0, 0, 0, 0, false, false}; break;
    case Garment::LongSleeve: d = {true, 0, 0.5f, 0.03f, 0, 0.06f, 0.10f, 0.04f, 0, 0, 0, false, true}; break;
    case Garment::Sweatshirt: d = {true, 0, 0.5f, 0.04f, 0.05f, 0.08f, 0.14f, 0.05f, 0.12f, 0, 0, true, true}; break;
    case Garment::Jacket: d = {true, 0, 0.5f, 0.03f, 0, 0.04f, 0.06f, 0.05f, 0, 0, 0, false, true}; break;
    case Garment::Shorts: d = {true, 0, 0.5f, 0.02f, 0.03f, 0, 0, 0, 0, 0, 0, false, false}; break;
    case Garment::Trousers: d = {true, 0, 0.5f, 0.03f, 0.02f, 0, 0, 0, 0, 0.06f, 0.03f, false, false}; break;
    case Garment::Jeans: d = {true, 0, 0.5f, 0.03f, 0.01f, 0, 0, 0, 0, 0.09f, 0.04f, false, false}; break;
    default: break;
    }
    // Bending compliance (XPBD, per unit mass and substep squared): higher folds more easily.
    constexpr float kBend[kFabricCount] = {3.0f, 1.2f, 0.5f, 1.0f, 2.5f, 0.2f, 0.2f, 0.4f, 0.7f};
    d.bend = kBend[std::size_t(fab)];
    return d;
}
float sq(float x) { return x * x; }

// Rolling-ball bridging radius per cut and fabric (ADR-1700), at the reference torso size: the
// narrowest hollow the cloth still follows is about twice this. Stiff and heavy cloth bridges
// wider; underwear, socks and gloves follow the body closely.
float bridge_radius(Kind kind, Fabric fab) {
    float r = 0;
    switch (kind) {
    case Kind::Briefs: r = 0.015f; break;
    case Kind::Leggings: r = 0.015f; break;
    case Kind::Socks: r = 0.008f; break;
    case Kind::Gloves: r = 0.004f; break;
    case Kind::Top: r = 0.04f; break;
    case Kind::Bottom: r = 0.035f; break;
    case Kind::Shoes: r = 0.03f; break;
    default: return 0;
    }
    constexpr float kStiff[kFabricCount] = {1.0f, 1.1f, 1.25f, 1.15f, 0.8f, 1.4f, 1.0f, 1.3f, 1.2f};
    return r * kStiff[std::size_t(fab)];
}

constexpr std::string_view kFabricNames[kFabricCount] = {"jersey", "cotton", "denim", "fleece", "rib", "leather", "rubber", "canvas", "tartan"};

// ---- Per-point body coordinates -----------------------------------------------------------

struct Coords {
    float y{0};
    std::array<float, 2> s_arm{}, s_leg{};      // arc length from the shoulder / hip joint (m)
    std::array<float, 2> w_arm{}, w_hand{}, w_leg{}, w_foot{};
    float w_head{0};
    std::array<float, 2> w_tips{};              // distal finger joints (X2, X3, Thumb3): fingerless cut
    float x{0}, z{0};                           // across (from the neck) and forward (from the chest)
    float neck_r{0};                            // horizontal distance from the neck joint
    float neck_front{0};                        // cos of the azimuth about the neck from the front
    std::array<float, 2> ankle_front{};         // cos of the azimuth about each ankle from the toes
};

Coords lerp(const Coords& a, const Coords& b, float t) {
    Coords c;
    const auto L = [t](float x, float y) { return x + (y - x) * t; };
    c.y = L(a.y, b.y);
    for (int k = 0; k < 2; ++k) {
        c.s_arm[k] = L(a.s_arm[k], b.s_arm[k]);
        c.s_leg[k] = L(a.s_leg[k], b.s_leg[k]);
        c.w_arm[k] = L(a.w_arm[k], b.w_arm[k]);
        c.w_hand[k] = L(a.w_hand[k], b.w_hand[k]);
        c.w_leg[k] = L(a.w_leg[k], b.w_leg[k]);
        c.w_foot[k] = L(a.w_foot[k], b.w_foot[k]);
        c.ankle_front[k] = L(a.ankle_front[k], b.ankle_front[k]);
    }
    c.w_head = L(a.w_head, b.w_head);
    c.w_tips = {L(a.w_tips[0], b.w_tips[0]), L(a.w_tips[1], b.w_tips[1])};
    c.x = L(a.x, b.x), c.z = L(a.z, b.z), c.neck_r = L(a.neck_r, b.neck_r);
    c.neck_front = L(a.neck_front, b.neck_front);
    return c;
}

struct Chain {
    std::vector<Vec3> p;        // joint positions along the limb
    std::vector<float> start;   // arc length at each joint
};
// Arc length of q's projection onto the polyline (the first segment extends backwards, the last
// forwards), and the segment it lands on.
float project(const Chain& c, Vec3 q, int* seg = nullptr) {
    float best = 1e30f, s = 0;
    const int n = int(c.p.size()) - 1;
    for (int i = 0; i < n; ++i) {
        const Vec3 a = c.p[std::size_t(i)], d = c.p[std::size_t(i + 1)] - a;
        const float L2 = std::max(math::dot(d, d), 1e-12f);
        float t = math::dot(q - a, d) / L2;
        if (i > 0) t = std::max(t, 0.0f);
        if (i < n - 1) t = std::min(t, 1.0f);
        const float dist = math::length(q - (a + d * t));
        if (dist < best) {
            best = dist;
            s = c.start[std::size_t(i)] + t * std::sqrt(L2);
            if (seg) *seg = i;
        }
    }
    return s;
}

struct Landmarks {
    float hips_y{0}, spine_y{0}, neck_y{0}, U{0.59f};
    Vec3 neck{}, hips{}, chest{};
    std::array<Chain, 2> arm, leg;
    std::array<float, 2> arm_len{}, thigh{}, shin{};
    std::array<Vec3, 2> knee{}, ankle{}, toe{};
    float floor_y{0}; // lowest foot skin point
};

int jindex(const Body& b, std::string_view n) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == n) return int(j);
    return -1;
}

bool landmarks(const Body& b, Landmarks& L) {
    const auto P = [&](std::string_view n, Vec3& out) {
        const int j = jindex(b, n);
        if (j < 0) return false;
        out = b.joints[std::size_t(j)].world_position;
        return true;
    };
    Vec3 spine{};
    if (!P("Hips", L.hips) || !P("Spine", spine) || !P("Chest", L.chest) || !P("Neck", L.neck)) return false;
    L.hips_y = L.hips.y, L.spine_y = spine.y, L.neck_y = L.neck.y;
    L.U = std::max(L.neck_y - L.hips_y, 0.2f);
    const char* side[2] = {".L", ".R"};
    for (int k = 0; k < 2; ++k) {
        const std::string sd = side[k];
        Vec3 ua{}, la{}, hand{}, mid{}, ul{}, ll{}, ft{}, toe{};
        if (!P("UpperArm" + sd, ua) || !P("LowerArm" + sd, la) || !P("Hand" + sd, hand) || !P("Middle3" + sd, mid) ||
            !P("UpperLeg" + sd, ul) || !P("LowerLeg" + sd, ll) || !P("Foot" + sd, ft) || !P("Toe" + sd, toe))
            return false;
        const Vec3 tip = mid + unit_or(mid - hand, Vec3{0, -1, 0}) * 0.03f;
        L.arm[std::size_t(k)].p = {ua, la, hand, tip};
        L.leg[std::size_t(k)].p = {ul, ll, ft, toe + unit_or(toe - ft, Vec3{0, 0, 1}) * 0.06f};
        for (Chain* c : {&L.arm[std::size_t(k)], &L.leg[std::size_t(k)]}) {
            c->start = {0};
            for (std::size_t i = 1; i < c->p.size(); ++i) c->start.push_back(c->start.back() + math::length(c->p[i] - c->p[i - 1]));
        }
        L.arm_len[std::size_t(k)] = L.arm[std::size_t(k)].start[2];
        L.thigh[std::size_t(k)] = L.leg[std::size_t(k)].start[1];
        L.shin[std::size_t(k)] = L.leg[std::size_t(k)].start[2] - L.leg[std::size_t(k)].start[1];
        L.knee[std::size_t(k)] = ll, L.ankle[std::size_t(k)] = ft, L.toe[std::size_t(k)] = toe;
    }
    return true;
}

// Joint groups by name.
struct Groups {
    std::array<std::array<char, kJ>, 2> arm{}, hand{}, leg{}, foot{}, tips{};
    std::array<char, kJ> head{};
};
Groups groups(const Body& b) {
    Groups g{};
    for (std::size_t j = 0; j < b.joints.size() && j < kJ; ++j) {
        const std::string& n = b.joints[j].name;
        const int side = n.ends_with(".L") ? 0 : n.ends_with(".R") ? 1 : -1;
        const auto starts = [&](std::string_view p) { return n.starts_with(p); };
        const bool finger = starts("Thumb") || starts("Index") || starts("Middle") || starts("Ring") || starts("Pinky");
        if (side >= 0) {
            const auto s = std::size_t(side);
            if (starts("UpperArm") || starts("LowerArm") || starts("Hand") || finger) g.arm[s][j] = 1;
            if (starts("Hand") || finger) g.hand[s][j] = 1;
            if (finger && (n[n.size() - 3] == '3' || (n[n.size() - 3] == '2' && !starts("Thumb")))) g.tips[s][j] = 1;
            if (starts("UpperLeg") || starts("LowerLeg") || starts("Foot") || starts("Toe")) g.leg[s][j] = 1;
            if (starts("Foot") || starts("Toe")) g.foot[s][j] = 1;
        }
        if (n == "Head" || n == "Jaw" || starts("Eye")) g.head[j] = 1;
    }
    return g;
}

// ---- The skin as a welded surface -----------------------------------------------------------

struct Point {
    Vec3 p{}, n{};
    std::array<float, kJ> w{};
    Coords c;
};

struct Skin {
    std::vector<Point> pts;
    std::vector<std::array<std::uint32_t, 3>> tris; // welded point ids
    std::vector<std::uint32_t> tri_of;              // skin triangle (index / 3 into parts[0]) per tri
    std::vector<std::uint32_t> render_of;           // a render vertex per point
};

Skin weld_skin(const Body& b, const Landmarks& L, const Groups& G) {
    Skin S;
    const BodyPart& skin = b.parts[0];
    std::unordered_map<std::uint64_t, std::uint32_t> ids;
    std::vector<std::uint32_t> id_of(b.positions.size(), ~0u);
    const auto key = [](Vec3 p) {
        const auto q = [](float x) { return std::uint64_t(std::int64_t(std::lround(x * 1e5f)) & 0x1fffff); };
        return q(p.x) << 42 | q(p.y) << 21 | q(p.z);
    };
    std::vector<Vec3> nsum;
    const auto point_of = [&](std::uint32_t v) {
        if (id_of[v] != ~0u) return id_of[v];
        const auto [it, fresh] = ids.try_emplace(key(b.positions[v]), std::uint32_t(S.pts.size()));
        if (fresh) {
            Point pt;
            pt.p = b.positions[v];
            for (int k = 0; k < kSkinInfluences; ++k)
                if (b.skin_joints[v][std::size_t(k)] < kJ) pt.w[b.skin_joints[v][std::size_t(k)]] += b.skin_weights[v][std::size_t(k)];
            S.pts.push_back(pt);
            S.render_of.push_back(v);
            nsum.push_back({});
        }
        nsum[it->second] = nsum[it->second] + b.normals[v];
        return id_of[v] = it->second;
    };
    for (std::uint32_t t = 0; t + 2 < skin.index_count; t += 3) {
        const std::uint32_t* ix = &b.indices[skin.first_index + t];
        S.tris.push_back({point_of(ix[0]), point_of(ix[1]), point_of(ix[2])});
        S.tri_of.push_back(t / 3);
    }
    for (std::size_t i = 0; i < S.pts.size(); ++i) {
        Point& pt = S.pts[i];
        pt.n = unit_or(nsum[i], Vec3{0, 0, 1});
        Coords& c = pt.c;
        c.y = pt.p.y;
        for (std::size_t k = 0; k < 2; ++k) {
            c.s_arm[k] = project(L.arm[k], pt.p);
            c.s_leg[k] = project(L.leg[k], pt.p);
            for (std::size_t j = 0; j < kJ; ++j) {
                c.w_arm[k] += G.arm[k][j] ? pt.w[j] : 0.0f;
                c.w_hand[k] += G.hand[k][j] ? pt.w[j] : 0.0f;
                c.w_leg[k] += G.leg[k][j] ? pt.w[j] : 0.0f;
                c.w_foot[k] += G.foot[k][j] ? pt.w[j] : 0.0f;
                c.w_tips[k] += G.tips[k][j] ? pt.w[j] : 0.0f;
            }
            const Vec3 d = pt.p - L.ankle[k], fwd = unit_or(Vec3{L.toe[k].x - L.ankle[k].x, 0, L.toe[k].z - L.ankle[k].z}, Vec3{0, 0, 1});
            c.ankle_front[k] = math::dot(unit_or(Vec3{d.x, 0, d.z}, fwd), fwd);
        }
        for (std::size_t j = 0; j < kJ; ++j) c.w_head += G.head[j] ? pt.w[j] : 0.0f;
        const Vec3 dn = pt.p - L.neck;
        c.neck_front = unit_or(Vec3{dn.x, 0, dn.z}, Vec3{0, 0, 1}).z;
        c.x = dn.x, c.z = pt.p.z - L.chest.z, c.neck_r = std::hypot(dn.x, dn.z);
    }
    return S;
}

// ---- Coverage fields --------------------------------------------------------------------------

// Gate for "this point belongs to the group" with its zero at weight `at`, in metres-like units
// (0.1 per unit weight) so it composes with distances.
float gate(float w, float at) { return (w - at) * 0.1f; }

struct Fit {
    Kind kind;
    float hem_y{0}, sleeve{0}, neck_drop{0}, waist_y{0}, front_dip{0};
    std::array<float, 2> sleeve_s{}, top_y{};
    std::array<float, 2> leg_hem_y{};
    float plunge{0}, open{-1}, band_y{0}, band_w{0}, strap_x{0}, cuff_s{0}, collar{0}, halter{0};
    bool cami{false};         // camisole (ADR-2631): a level upper edge, front and back, no shoulders
    float cami_back_drop{0};  // the back edge's drop below the neck joint (the front's is neck_drop)
};

Fit fit_for(Garment g, const GarmentOptions& o, const Landmarks& L) {
    Cut c = kCuts[std::size_t(g)];
    const bool top = c.kind == Kind::Top;
    if (o.hem && top && !tube_cut(g).on) c.hem = std::clamp(*o.hem, -0.8f, 0.6f);
    if (o.sleeve && top) c.sleeve = std::clamp(*o.sleeve, 0.0f, 1.0f);
    if (o.neck) c.neck = std::clamp(*o.neck, top ? 0.0f : -0.25f, top ? 0.6f : 0.3f);
    const float len = std::clamp(o.length, 0.5f, 1.5f);
    Fit f{c.kind};
    const float U = L.U, k = U / 0.59f;
    switch (c.kind) {
    case Kind::Top:
        // `length` scales a hem below the hips; a cropped hem (above them) stays where it is set.
        f.hem_y = L.hips_y - c.hem * U * (c.hem > 0 ? len : 1.0f);
        for (int s = 0; s < 2; ++s) f.sleeve_s[std::size_t(s)] = c.sleeve > 0 ? std::min(c.sleeve * len, 1.0f) * L.arm_len[std::size_t(s)] : -1.0f;
        f.neck_drop = c.neck * U;
        f.plunge = std::clamp(o.plunge.value_or(g == Garment::Robe ? 0.30f : 0.0f), 0.0f, 0.8f) * U; // robes cross over in a V
        f.open = o.open ? std::clamp(*o.open, 0.0f, 0.25f) : -1.0f;
        f.collar = std::clamp(o.collar.value_or(0.0f), 0.0f, 0.15f);
        f.halter = std::clamp(o.halter.value_or(0.0f), 0.0f, 0.06f);
        if (g == Garment::Camisole) {
            f.cami = true;
            f.halter = 0;
            f.cami_back_drop = std::max(f.neck_drop + 0.06f * U, 0.34f * U);
            f.strap_x = 0.072f * k;
        }
        break;
    case Kind::Band:
        f.band_y = L.hips_y + std::clamp(o.at.value_or(0.0f), -0.5f, 1.2f) * U;
        f.band_w = std::clamp(o.width.value_or(0.035f), 0.005f, 0.3f);
        break;
    case Kind::Strap:
        f.band_y = L.hips_y + std::clamp(o.at.value_or(0.55f), -0.5f, 1.2f) * U;
        f.band_w = std::clamp(o.width.value_or(0.022f), 0.005f, 0.1f);
        f.strap_x = std::clamp(o.offset.value_or(0.085f * k), 0.0f, 0.25f);
        break;
    case Kind::Gloves:
        f.cuff_s = 0.05f * k * len;
        break;
    case Kind::Skirt: // the tube alone: nothing is cut from the skin (built in dress())
        f.waist_y = L.hips_y + c.neck * U;
        break;
    case Kind::Bottom:
    case Kind::Leggings:
    case Kind::Briefs:
        f.waist_y = L.hips_y + c.neck * U;
        f.front_dip = 0.025f * k;
        for (std::size_t s = 0; s < 2; ++s) {
            if (c.kind == Kind::Bottom && c.hem > 0) // shorts: a fraction of the way from knee to hip
                f.leg_hem_y[s] = L.knee[s].y + (L.hips_y - L.knee[s].y) * std::clamp(1.0f - (1.0f - c.hem) * len, 0.05f, 0.95f);
            else if (c.kind == Kind::Briefs)
                f.leg_hem_y[s] = L.hips_y - 0.115f * U;
            else // ankle length: metres above (or below) the ankle joint, shortened by `length` < 1
                f.leg_hem_y[s] = L.ankle[s].y - c.hem + (1.0f - std::min(len, 1.0f)) * (L.knee[s].y - L.ankle[s].y);
        }
        break;
    case Kind::Socks:
    case Kind::Shoes:
        for (std::size_t s = 0; s < 2; ++s) f.top_y[s] = L.ankle[s].y + c.top * len * (L.knee[s].y - L.ankle[s].y);
        break;
    }
    return f;
}

// Neckline height about the neck: high at the back, dropping `drop` at the front.
// A plunge adds a V at the centre front (ADR-0771).
float neckline(const Fit& f, const Landmarks& L, const Coords& c) {
    const float k = L.U / 0.59f;
    const float front = c.neck_front, fr = std::max(front, 0.0f);
    float y = L.neck_y + 0.02f * k - f.neck_drop * std::pow(fr, 1.6f) - 0.012f * k * (1.0f - std::abs(front));
    // The V widens with its depth: 5 cm half-width at the top plus 40 % of the depth.
    if (f.plunge > 0) y -= f.plunge * std::max(0.0f, 1.0f - std::abs(c.x) / (0.05f * k + 0.4f * f.plunge)) * smooth01(0.2f, 0.6f, front);
    return y;
}
// The neckline term of a top's coverage: below the neckline height, or (at the sides and back)
// outside a collar ring round the neck, so the shoulders stay covered on bodies whose shoulder
// line rises near the neck joint's height.
// Camisole upper edge (ADR-2631): level across the front at the neckline drop with a shallow scoop at
// the centre (where the bow sits), falling to a lower level across the back.
float cami_edge(const Fit& f, const Landmarks& L, const Coords& c) {
    const float k = L.U / 0.59f;
    const float wf = smooth01(-0.55f, 0.55f, c.neck_front);
    const float scoop = 0.018f * k * std::max(0.0f, 1.0f - std::abs(c.x) / (0.07f * k)) * smooth01(0.3f, 0.8f, c.neck_front);
    return L.neck_y - (f.neck_drop * wf + f.cami_back_drop * (1 - wf)) - scoop;
}
float neck_term(const Fit& f, const Landmarks& L, const Coords& c) {
    const float k = L.U / 0.59f;
    if (f.cami) return cami_edge(f, L, c) - c.y;
    if (f.halter > 0) {
        // Halter (ADR-0774): the upper edge is level all round at the neckline drop, dipping into the
        // plunge's V at the centre front; above it only two straps remain on the front, running from
        // the cups (beside the V) in to the sides of the neck.
        float edge = L.neck_y + 0.02f * k - f.neck_drop;
        const float fr = smooth01(0.2f, 0.6f, c.neck_front);
        const float v_half = 0.05f * k + 0.4f * f.plunge;
        if (f.plunge > 0) edge -= f.plunge * std::max(0.0f, 1.0f - std::abs(c.x) / v_half) * fr;
        const float top = L.neck_y + 0.05f * k, base = edge; // ADR-1619: up to the choker line (was + 1 cm, at the collarbones)
        const float t = std::clamp((c.y - base) / std::max(top - base, 1e-3f), 0.0f, 1.0f);
        const float x0 = v_half + 0.5f * f.halter, x1 = 0.045f * k;
        const float strap = std::min({0.5f * f.halter - std::abs(std::abs(c.x) - (x0 + (x1 - x0) * t)), top - c.y,
                                      0.1f * (c.neck_front + 0.25f)}); // ADR-1619: up the side of the neck (was > 0.3, cut the straps off as wings)
        return std::max(edge - c.y, strap);
    }
    const float ring = 0.068f * k + 0.4f * smooth01(0.15f, 0.6f, c.neck_front);
    return std::max(neckline(f, L, c) - c.y, c.neck_r - ring);
}

float coverage(const Fit& f, const Landmarks& L, const Coords& c) {
    const float not_arms = std::min(-gate(c.w_arm[0], 0.6f), -gate(c.w_arm[1], 0.6f));
    switch (f.kind) {
    case Kind::Top: {
        float torso = std::min({neck_term(f, L, c), c.y - f.hem_y, not_arms, -gate(c.w_head, 0.5f)});
        // An open front: a gap of half-width `open` down the centre front (the back stays whole).
        if (f.open >= 0) torso = std::min(torso, std::max(std::abs(c.x) - f.open, -0.1f * c.neck_front));
        float v = torso;
        for (std::size_t s = 0; s < 2; ++s)
            if (f.sleeve_s[s] > 0)
                v = std::max(v, std::min({f.sleeve_s[s] - c.s_arm[s], gate(c.w_arm[s], 0.4f), -gate(c.w_hand[s], 0.5f) + 0.05f,
                                          neck_term(f, L, c)}));
        return v;
    }
    case Kind::Skirt: return -1.0f; // no skin is cut: the tube is built (ADR-2430)
    case Kind::Band: // a band round the body at one height (arms excluded)
        return std::min({0.5f * f.band_w - std::abs(c.y - f.band_y), not_arms, -gate(c.w_head, 0.5f)});
    case Kind::Strap: // a pair of bands up the front, over the shoulders and down the back
        return std::min({0.5f * f.band_w - std::abs(std::abs(c.x) - f.strap_x), c.y - f.band_y, not_arms, -gate(c.w_head, 0.3f)});
    case Kind::Gloves: {
        float v = -1.0f;
        for (std::size_t s = 0; s < 2; ++s)
            v = std::max(v, std::min({c.s_arm[s] - (L.arm_len[s] - f.cuff_s), gate(c.w_arm[s], 0.5f), -gate(c.w_tips[s], 0.5f)}));
        return v;
    }
    case Kind::Bottom:
    case Kind::Leggings:
    case Kind::Briefs: {
        const float waist = f.waist_y - f.front_dip * std::max(c.neck_front, 0.0f) - c.y;
        float legs = 1.0f;
        for (std::size_t s = 0; s < 2; ++s) {
            // Below the leg hem only leg skin is cut away; briefs keep the seat (low leg weight).
            const float at = f.kind == Kind::Briefs ? 0.8f : 0.5f;
            legs = std::min(legs, std::max(c.y - f.leg_hem_y[s], -gate(c.w_leg[s], at)));
        }
        return std::min({waist, legs, not_arms});
    }
    case Kind::Socks: {
        float v = -1.0f;
        for (std::size_t s = 0; s < 2; ++s) v = std::max(v, std::min(f.top_y[s] - c.y, gate(c.w_leg[s], 0.5f)));
        return v;
    }
    case Kind::Shoes: {
        float v = -1.0f;
        const float k = L.U / 0.59f;
        for (std::size_t s = 0; s < 2; ++s) {
            // Collar: low at the ankle bones, heel tab at the back, the tongue rising over the instep.
            const float fr = c.ankle_front[s];
            const float collar = f.top_y[s] - 0.012f * k + 0.045f * k * smooth01(0.2f, 0.9f, fr) + 0.012f * k * smooth01(-0.6f, -1.0f, fr);
            v = std::max(v, std::min(collar - c.y, gate(c.w_leg[s], 0.5f)));
        }
        return v;
    }
    }
    return -1.0f;
}

// ---- Clipping a surface at a field's zero line ---------------------------------------------

struct GVert {
    Vec3 p{}, n{};
    std::array<float, kJ> w{};
    Coords c;
    std::array<std::uint32_t, 3> src{}; // skin points this vertex lies between (barycentric)
    std::array<float, 3> bw{1, 0, 0};
};
struct GTri {
    std::array<std::uint32_t, 3> v;
    int label{0};
};
struct Mesh {
    std::vector<GVert> v;
    std::vector<GTri> t;
};

GVert mix(const GVert& a, const GVert& b, float t) {
    GVert r;
    r.p = a.p + (b.p - a.p) * t;
    r.n = unit_or(a.n + (b.n - a.n) * t, a.n);
    for (std::size_t j = 0; j < kJ; ++j) r.w[j] = a.w[j] + (b.w[j] - a.w[j]) * t;
    r.c = lerp(a.c, b.c, t);
    // Merge the barycentric sources, keeping the three heaviest.
    std::array<std::pair<std::uint32_t, float>, 6> m{};
    int n = 0;
    const auto add = [&](std::uint32_t id, float w) {
        if (w <= 0) return;
        for (int i = 0; i < n; ++i)
            if (m[std::size_t(i)].first == id) return void(m[std::size_t(i)].second += w);
        m[std::size_t(n++)] = {id, w};
    };
    for (int k = 0; k < 3; ++k) add(a.src[std::size_t(k)], a.bw[std::size_t(k)] * (1 - t)), add(b.src[std::size_t(k)], b.bw[std::size_t(k)] * t);
    for (int i = 1; i < n; ++i) // insertion sort, heaviest first (n <= 6)
        for (int j = i; j > 0 && m[std::size_t(j)].second > m[std::size_t(j - 1)].second; --j)
            std::swap(m[std::size_t(j)], m[std::size_t(j - 1)]);
    float sum = 0;
    for (int k = 0; k < std::min(n, 3); ++k) sum += m[std::size_t(k)].second;
    for (int k = 0; k < 3; ++k) {
        r.src[std::size_t(k)] = k < n ? m[std::size_t(k)].first : m[0].first;
        r.bw[std::size_t(k)] = k < n && sum > 0 ? m[std::size_t(k)].second / sum : 0.0f;
    }
    return r;
}

// Splits every triangle at value(v) = 0. keep: 1 keeps the positive side only; 0 keeps both,
// adding `bit` to the label of positive-side triangles.
template <class F>
void clip(Mesh& m, F&& value, bool keep_positive_only, int bit = 0) {
    std::vector<float> val(m.v.size());
    for (std::size_t i = 0; i < m.v.size(); ++i) {
        float x = value(m.v[i]);
        if (std::abs(x) < 1e-5f) x = 1e-5f; // never cut through a vertex
        val[i] = x;
    }
    std::unordered_map<std::uint64_t, std::uint32_t> cut;
    const auto edge_point = [&](std::uint32_t a, std::uint32_t b) {
        const std::uint64_t k = std::uint64_t(std::min(a, b)) << 32 | std::max(a, b);
        const auto it = cut.find(k);
        if (it != cut.end()) return it->second;
        const float t = val[a] / (val[a] - val[b]);
        m.v.push_back(mix(m.v[a], m.v[b], t));
        val.push_back(0.0f);
        const auto id = std::uint32_t(m.v.size() - 1);
        cut.emplace(k, id);
        return id;
    };
    std::vector<GTri> out;
    out.reserve(m.t.size() + m.t.size() / 8);
    const auto emit = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c, int label, bool positive) {
        if (keep_positive_only && !positive) return;
        out.push_back({{a, b, c}, label | (positive ? bit : 0)});
    };
    for (const GTri& t : m.t) {
        const std::array<bool, 3> pos{val[t.v[0]] > 0, val[t.v[1]] > 0, val[t.v[2]] > 0};
        const int np = int(pos[0]) + int(pos[1]) + int(pos[2]);
        if (np == 3 || np == 0) {
            emit(t.v[0], t.v[1], t.v[2], t.label, np == 3);
            continue;
        }
        // Rotate so vertex 0 is the lone one.
        int lone = 0;
        for (int k = 0; k < 3; ++k)
            if ((pos[std::size_t(k)] ? 1 : 0) == (np == 1 ? 1 : 0)) lone = k;
        const std::uint32_t a = t.v[std::size_t(lone)], b = t.v[std::size_t((lone + 1) % 3)], c = t.v[std::size_t((lone + 2) % 3)];
        const std::uint32_t ab = edge_point(a, b), ac = edge_point(a, c);
        const bool lone_pos = np == 1;
        emit(a, ab, ac, t.label, lone_pos);
        emit(ab, b, c, t.label, !lone_pos);
        emit(ab, c, ac, t.label, !lone_pos);
    }
    m.t = std::move(out);
    // Drop unused vertices.
    std::vector<std::uint32_t> remap(m.v.size(), ~0u);
    std::vector<GVert> nv;
    for (GTri& t : m.t)
        for (std::uint32_t& i : t.v) {
            if (remap[i] == ~0u) remap[i] = std::uint32_t(nv.size()), nv.push_back(m.v[i]);
            i = remap[i];
        }
    m.v = std::move(nv);
}

// ---- Collision against the skin and earlier garments -----------------------------------------

class TriGrid {
public:
    explicit TriGrid(float cell) : cell_(cell) {}
    void add(Vec3 a, Vec3 b, Vec3 c) {
        const auto id = std::uint32_t(tri_.size());
        tri_.push_back({a, b, c});
        const Vec3 mn = math::min(a, math::min(b, c)), mx = math::max(a, math::max(b, c));
        for (int x = cellf(mn.x); x <= cellf(mx.x); ++x)
            for (int y = cellf(mn.y); y <= cellf(mx.y); ++y)
                for (int z = cellf(mn.z); z <= cellf(mx.z); ++z) grid_[key(x, y, z)].push_back(id);
    }
    // Nearest point and outward face normal within one cell; false if none.
    bool nearest(Vec3 p, Vec3& q, Vec3& n, float& d) const {
        const int cx = cellf(p.x), cy = cellf(p.y), cz = cellf(p.z);
        d = 1e30f;
        bool any = false;
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const auto it = grid_.find(key(cx + dx, cy + dy, cz + dz));
                    if (it == grid_.end()) continue;
                    for (const std::uint32_t t : it->second) {
                        const auto& T = tri_[t];
                        const Vec3 c = closest_on_tri(p, T[0], T[1], T[2]);
                        const float dd = math::length(p - c);
                        if (dd < d) d = dd, q = c, n = unit_or(math::cross(T[1] - T[0], T[2] - T[0]), Vec3{0, 1, 0}), any = true;
                    }
                }
        return any && d <= cell_;
    }
    // Signed distance above the nearest surface (positive outside), or +cell if none is near.
    // `facing` (optional): |cos| between the direction to the point and the face normal; near 0
    // when the point lies beside an open edge of the surface (beyond a hem) rather than over it.
    float side(Vec3 p, Vec3* normal = nullptr, float* facing = nullptr) const {
        Vec3 q{}, n{};
        float d = 0;
        if (facing) *facing = 1;
        if (!nearest(p, q, n, d)) return cell_;
        if (facing && d > 1e-6f) *facing = std::abs(math::dot(unit_or(p - q, n), n));
        // On an edge or corner the face normal is ambiguous; the direction to the point decides.
        const Vec3 to = p - q;
        const float s = math::length(to) > 1e-7f && std::abs(math::dot(unit_or(to, n), n)) < 0.999f
                            ? (math::dot(to, n) >= 0 ? d : -d)
                            : math::dot(to, n);
        if (normal) *normal = s >= 0 && d > 1e-6f ? unit_or(to, n) : n;
        return s;
    }

    // Triangles in the 27 cells about p (candidates for side_among), nearest first, at most `cap`
    // and none further than the nearest plus `slack` (ADR-1700: the drape solver caches them).
    void gather(Vec3 p, std::vector<std::uint32_t>& out, std::size_t cap = 24, float slack = 0.008f) const {
        out.clear();
        std::vector<std::pair<float, std::uint32_t>> found;
        const int cx = cellf(p.x), cy = cellf(p.y), cz = cellf(p.z);
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const auto it = grid_.find(key(cx + dx, cy + dy, cz + dz));
                    if (it == grid_.end()) continue;
                    for (const std::uint32_t t : it->second) {
                        const auto& T = tri_[t];
                        found.push_back({math::length(p - closest_on_tri(p, T[0], T[1], T[2])), t});
                    }
                }
        std::sort(found.begin(), found.end());
        found.erase(std::unique(found.begin(), found.end(), [](auto a, auto b) { return a.second == b.second; }), found.end());
        for (const auto& [d, t] : found) {
            if (out.size() >= cap || d > found.front().first + slack) break;
            out.push_back(t);
        }
    }
    // side() restricted to the triangles `ids` (+cell when the list is empty).
    float side_among(Vec3 p, const std::vector<std::uint32_t>& ids, Vec3* normal = nullptr) const {
        float d = 1e30f;
        Vec3 q{}, n{};
        for (const std::uint32_t t : ids) {
            const auto& T = tri_[t];
            const Vec3 c = closest_on_tri(p, T[0], T[1], T[2]);
            const float dd = math::length(p - c);
            if (dd < d) d = dd, q = c, n = unit_or(math::cross(T[1] - T[0], T[2] - T[0]), Vec3{0, 1, 0});
        }
        if (d > 1e29f) return cell_;
        const Vec3 to = p - q;
        const float s = math::length(to) > 1e-7f && std::abs(math::dot(unit_or(to, n), n)) < 0.999f
                            ? (math::dot(to, n) >= 0 ? d : -d)
                            : math::dot(to, n);
        if (normal) *normal = s >= 0 && d > 1e-6f ? unit_or(to, n) : n;
        return s;
    }
    [[nodiscard]] bool empty() const { return tri_.empty(); }
    [[nodiscard]] Vec3 normal(std::uint32_t t) const {
        const auto& T = tri_[t];
        return unit_or(math::cross(T[1] - T[0], T[2] - T[0]), Vec3{0, 1, 0});
    }

private:
    int cellf(float x) const { return int(std::floor(x / cell_)); }
    static std::int64_t key(int x, int y, int z) { return (std::int64_t(x) * 73856093) ^ (std::int64_t(y) * 19349663) ^ (std::int64_t(z) * 83492791); }
    float cell_;
    std::vector<std::array<Vec3, 3>> tri_;
    std::unordered_map<std::int64_t, std::vector<std::uint32_t>> grid_;
};

// ---- Fabric maps ------------------------------------------------------------------------------

std::uint32_t hash3(std::int32_t x, std::int32_t y, std::uint32_t s) {
    std::uint32_t h = std::uint32_t(x) * 374761393u + std::uint32_t(y) * 668265263u + s * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}
float rnd(std::int32_t x, std::int32_t y, std::uint32_t s) { return float(hash3(x, y, s) & 0xffffff) / float(0xffffff); }
// Periodic value noise over [0,1)^2 with `cells` lattice cells per side.
float vnoise(float u, float v, int cells, std::uint32_t seed) {
    const float x = u * float(cells), y = v * float(cells);
    const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
    const float fx = x - float(x0), fy = y - float(y0);
    const auto at = [&](int i, int j) { return rnd(((i % cells) + cells) % cells, ((j % cells) + cells) % cells, seed); };
    const float sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
    const float a = at(x0, y0) + (at(x0 + 1, y0) - at(x0, y0)) * sx;
    const float b = at(x0, y0 + 1) + (at(x0 + 1, y0 + 1) - at(x0, y0 + 1)) * sx;
    return a + (b - a) * sy;
}
float fbm(float u, float v, int cells, std::uint32_t seed, int oct = 4) {
    float s = 0, a = 0.5f, n = 0;
    for (int o = 0; o < oct; ++o, cells *= 2, a *= 0.5f) s += a * vnoise(u, v, cells, seed + std::uint32_t(o)), n += a;
    return s / n;
}

struct FabricMaps {
    std::vector<std::uint8_t> color, normal, orm;
};

// Height (0..1), albedo multiplier and roughness at tile coordinate (u, v) in [0,1): one tile is
// 5 cm of fabric; v runs along the garment's length (the warp / wales).
struct Sample {
    float h, a, r;
};
Sample fabric_sample(Fabric f, float u, float v) {
    const auto tri = [](float x) { return 1.0f - 2.0f * std::abs(x - std::floor(x) - 0.5f); }; // 0..1 triangle wave
    switch (f) {
    case Fabric::Jersey: { // knit: V-shaped loops in wales (about 1.25 mm) and courses (1 mm)
        const float W = 40, C = 50;
        const float x = u * W, y = v * C;
        const float fx = x - std::floor(x), fy = y - std::floor(y);
        const float leg = fx < 0.5f ? fx * 2 : (1 - fx) * 2;            // 0 at the wale edge, 1 in the middle
        const float slope = std::abs((fx - 0.5f) * 2) - (fy - 0.5f);    // V lean
        const float loop = std::exp(-slope * slope * 6.0f) * std::sqrt(std::max(leg, 0.0f));
        const float h = 0.25f + 0.75f * loop;
        const float heather = 0.06f * (fbm(u, v, 16, 3) - 0.5f);
        return {h, 0.88f + 0.12f * h + heather, 0.86f};
    }
    case Fabric::Cotton: { // plain weave, about 0.6 mm threads
        const float N = 80;
        const float x = u * N, y = v * N;
        const int i = int(std::floor(x)), j = int(std::floor(y));
        const float fx = x - float(i), fy = y - float(j);
        const bool warp_over = ((i + j) & 1) == 0;
        const float warp = std::sin(fx * kPi), weft = std::sin(fy * kPi);
        const float h = warp_over ? 0.5f + 0.5f * warp * std::sin(fy * kPi) : 0.5f + 0.5f * weft * std::sin(fx * kPi);
        return {h, 0.9f + 0.1f * h + 0.05f * (fbm(u, v, 8, 5) - 0.5f), 0.82f};
    }
    case Fabric::Denim: { // 3/1 right-hand twill: indigo warp floats over three wefts, white weft shows
        const float N = 70;
        const float x = u * N, y = v * N;
        const int i = int(std::floor(x)), j = int(std::floor(y));
        const float fx = x - float(i), fy = y - float(j);
        const bool warp_over = ((i - j) % 4 + 4) % 4 != 0;
        const float thread = warp_over ? std::sin(fx * kPi) : std::sin(fy * kPi);
        const float slub = fbm(u * 0.2f + 0.37f * float(i % 7), v, 32, 11, 2); // uneven ring-spun yarn along the warp
        const float fade = fbm(u, v, 4, 17, 3);
        const float h = 0.35f + 0.65f * thread;
        const float a = warp_over ? 0.72f + 0.20f * slub + 0.10f * fade : 1.0f; // weft is undyed: lighter
        return {h, std::min(a * (0.85f + 0.15f * h), 1.0f), 0.8f};
    }
    case Fabric::Fleece: { // brushed face: soft noise, faint knit under it
        const float n = fbm(u, v, 64, 21, 4);
        const float knit = 0.15f * tri(u * 30) * tri(v * 40);
        return {0.4f * n + knit, 0.92f + 0.08f * n, 0.95f};
    }
    case Fabric::Rib: { // 1x1 rib: raised knit columns (about 1.7 mm)
        const float x = u * 30;
        const float col = std::pow(std::abs(std::sin(x * kPi)), 0.7f);
        const float loops = 0.15f * tri(v * 55);
        return {0.15f + 0.7f * col + loops * col, 0.82f + 0.18f * col, 0.88f};
    }
    case Fabric::Leather: { // grain: cells and fine creases
        const float n = fbm(u, v, 24, 31, 5);
        const float crease = std::pow(1.0f - std::abs(fbm(u, v, 6, 37, 4) - 0.5f) * 2.0f, 8.0f);
        const float h = 0.6f * n - 0.4f * crease;
        return {0.5f + h * 0.5f, 0.85f + 0.15f * n - 0.12f * crease, 0.45f + 0.2f * n};
    }
    case Fabric::Rubber: {
        const float n = fbm(u, v, 32, 41, 3);
        const float tread = tri(v * 12); // sole tread bars
        return {0.6f * tread + 0.2f * n, 0.95f + 0.05f * n, 0.75f};
    }
    case Fabric::Canvas: { // coarse plain weave, about 1 mm
        const float N = 50;
        const float x = u * N, y = v * N;
        const int i = int(std::floor(x)), j = int(std::floor(y));
        const float fx = x - float(i), fy = y - float(j);
        const bool over = ((i + j) & 1) == 0;
        const float h = over ? std::sin(fx * kPi) * (0.6f + 0.4f * std::sin(fy * kPi)) : std::sin(fy * kPi) * (0.6f + 0.4f * std::sin(fx * kPi));
        return {h, 0.88f + 0.12f * h + 0.04f * (fbm(u, v, 16, 45) - 0.5f), 0.85f};
    }
    case Fabric::Tartan: { // ADR-2631: 2/2 twill woven in a sett of light and dark stripes, the same in warp and weft
        const float N = 64;
        const float x = u * N, y = v * N;
        const int i = int(std::floor(x)), j = int(std::floor(y));
        const float fx = x - float(i), fy = y - float(j);
        const bool warp_over = ((i - j) % 4 + 4) % 4 < 2;
        // The sett over one 5 cm tile: ground, a wide dark band with a light over-check, a pin line.
        const auto sett = [](float t) {
            t -= std::floor(t);
            if (t < 0.30f) return 0.78f;
            if (t < 0.52f) return 0.50f;
            if (t < 0.56f) return 1.00f;
            if (t < 0.78f) return 0.50f;
            if (t < 0.80f) return 0.95f;
            return 0.78f;
        };
        // Threads are dyed whole: each thread takes the stripe at its own centre.
        const float warp_c = sett((float(i) + 0.5f) / N), weft_c = sett((float(j) + 0.5f) / N);
        const float thread = warp_over ? std::sin(fx * kPi) : std::sin(fy * kPi);
        const float h = 0.35f + 0.65f * thread;
        const float a = (warp_over ? warp_c : weft_c) * (0.86f + 0.14f * h) + 0.04f * (fbm(u, v, 16, 53) - 0.5f);
        return {h, std::min(a, 1.0f), 0.84f};
    }
    }
    return {0.5f, 1.0f, 0.8f};
}

std::uint8_t to8(float x) { return std::uint8_t(std::lround(std::clamp(x, 0.0f, 1.0f) * 255.0f)); }
std::uint8_t srgb8(float lin) {
    lin = std::clamp(lin, 0.0f, 1.0f);
    const float s = lin <= 0.0031308f ? lin * 12.92f : 1.055f * std::pow(lin, 1.0f / 2.4f) - 0.055f;
    return to8(s);
}

FabricMaps bake_fabric(Fabric f, std::uint32_t N) {
    FabricMaps m;
    m.color.resize(std::size_t(N) * N * 4);
    m.normal.resize(std::size_t(N) * N * 4);
    m.orm.resize(std::size_t(N) * N * 4);
    std::vector<Sample> s(std::size_t(N) * N);
    for (std::uint32_t y = 0; y < N; ++y)
        for (std::uint32_t x = 0; x < N; ++x) s[std::size_t(y) * N + x] = fabric_sample(f, (float(x) + 0.5f) / float(N), (float(y) + 0.5f) / float(N));
    // Relief depth in texels: a 5 cm tile, threads about 0.3 mm high.
    const float depth = (f == Fabric::Leather || f == Fabric::Fleece ? 0.25f : 0.35f) / 50.0f * float(N);
    for (std::uint32_t y = 0; y < N; ++y)
        for (std::uint32_t x = 0; x < N; ++x) {
            const auto H = [&](int dx, int dy) {
                return s[std::size_t((y + std::uint32_t(dy + int(N))) % N) * N + (x + std::uint32_t(dx + int(N))) % N].h;
            };
            const float gx = (H(1, 0) - H(-1, 0)) * 0.5f * depth, gy = (H(0, 1) - H(0, -1)) * 0.5f * depth;
            const Vec3 n = unit_or(Vec3{-gx, -gy, 1.0f}, Vec3{0, 0, 1});
            const Sample& q = s[std::size_t(y) * N + x];
            const std::size_t o = (std::size_t(y) * N + x) * 4;
            // Albedo is a multiplier the part's dye colour scales (it stays below 1 on average).
            const std::uint8_t a = srgb8(q.a * 0.94f);
            m.color[o] = a, m.color[o + 1] = a, m.color[o + 2] = a, m.color[o + 3] = 255;
            m.normal[o] = to8(n.x * 0.5f + 0.5f), m.normal[o + 1] = to8(n.y * 0.5f + 0.5f), m.normal[o + 2] = to8(n.z * 0.5f + 0.5f), m.normal[o + 3] = 255;
            const float ao = 0.72f + 0.28f * std::clamp(q.h, 0.0f, 1.0f);
            m.orm[o] = to8(ao), m.orm[o + 1] = to8(q.r), m.orm[o + 2] = 0, m.orm[o + 3] = 255;
        }
    return m;
}

constexpr float kTile = 0.05f; // metres of fabric per texture tile

} // namespace

// ---- Public tables ------------------------------------------------------------------------

std::span<const GarmentInfo> garments() noexcept { return kGarments; }
int garment_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kGarmentCount; ++i)
        if (kGarments[i].name == name) return int(i);
    return -1;
}
std::span<const std::string_view> fabric_names() noexcept { return kFabricNames; }

namespace {
constexpr OutfitPreset kOutfits[] = {
    {"casual", "Casual"}, {"athletic", "Athletic"}, {"winter", "Winter"}, {"office", "Office"}, {"base", "Base layer"},
    {"summer", "Summer (camisole, pleated skirt)"},
};
GarmentOptions item(Garment g, std::array<float, 3> color = {-1, -1, -1}) {
    GarmentOptions o;
    o.type = g;
    o.color = color;
    return o;
}
} // namespace

std::span<const OutfitPreset> outfit_presets() noexcept { return kOutfits; }

Outfit outfit_preset(std::string_view id) {
    Outfit o;
    if (id == "casual")
        o.items = {item(Garment::Briefs), item(Garment::Socks), item(Garment::Sneakers), item(Garment::Jeans), item(Garment::TShirt)};
    else if (id == "athletic")
        o.items = {item(Garment::Briefs), item(Garment::AnkleSocks), item(Garment::Sneakers, {0.08f, 0.08f, 0.09f}),
                   item(Garment::Shorts, {0.04f, 0.04f, 0.05f}), item(Garment::Tank, {0.60f, 0.10f, 0.08f})};
    else if (id == "winter")
        o.items = {item(Garment::Briefs), item(Garment::Socks, {0.25f, 0.22f, 0.20f}), item(Garment::Boots), item(Garment::Trousers, {0.12f, 0.12f, 0.10f}),
                   item(Garment::LongSleeve), item(Garment::Sweatshirt, {0.35f, 0.08f, 0.07f})};
    else if (id == "office")
        o.items = {item(Garment::Briefs), item(Garment::Socks, {0.03f, 0.03f, 0.04f}), item(Garment::Boots, {0.04f, 0.03f, 0.025f}),
                   item(Garment::Trousers, {0.07f, 0.075f, 0.09f}), item(Garment::LongSleeve, {0.72f, 0.76f, 0.80f})};
    else if (id == "base")
        o.items = {item(Garment::Briefs), item(Garment::Tank)};
    else if (id == "summer") { // ADR-2631: the MIMIC reference-sheet outfit
        GarmentOptions skirt = item(Garment::Skirt, {0.13f, 0.13f, 0.14f});
        skirt.fabric = int(Fabric::Tartan), skirt.hem = 0.30f, skirt.flare = 0.32f, skirt.pleats = 28.0f, skirt.pleat_depth = 0.016f;
        o.items = {item(Garment::Briefs), item(Garment::AnkleSocks, {0.85f, 0.85f, 0.84f}), item(Garment::Sneakers, {0.86f, 0.86f, 0.85f}),
                   item(Garment::Camisole), skirt}; // tucked in: the waistband covers the camisole hem
    }
    return o;
}

// ---- .gbody text ------------------------------------------------------------------------------

namespace {
std::string num(float v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.9g", double(v));
    return b;
}
bool to_float(std::string_view s, float& out) {
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(out);
}
} // namespace

// The cut overrides of ADR-0771, by .gbody key.
constexpr std::pair<std::string_view, std::optional<float> GarmentOptions::*> kCutKeys[] = {
    {"hem", &GarmentOptions::hem},       {"sleeve", &GarmentOptions::sleeve}, {"neck", &GarmentOptions::neck},
    {"plunge", &GarmentOptions::plunge}, {"open", &GarmentOptions::open},     {"at", &GarmentOptions::at},
    {"width", &GarmentOptions::width},   {"offset", &GarmentOptions::offset}, {"gloss", &GarmentOptions::gloss},
    {"collar", &GarmentOptions::collar}, {"halter", &GarmentOptions::halter}, {"buckle", &GarmentOptions::buckle},
    {"drape", &GarmentOptions::drape},   {"flare", &GarmentOptions::flare},
    {"pleats", &GarmentOptions::pleats}, {"pleat_depth", &GarmentOptions::pleat_depth}, {"box", &GarmentOptions::box},
    {"strap", &GarmentOptions::strap},   {"bow", &GarmentOptions::bow},       {"sole", &GarmentOptions::sole},
    {"laces", &GarmentOptions::laces},
};

std::string write_outfit(const Outfit& outfit) {
    std::string out;
    for (const GarmentOptions& g : outfit.items) {
        if (std::size_t(g.type) >= kGarmentCount) continue;
        out += "wear ";
        out += kGarments[std::size_t(g.type)].name;
        if (g.color[0] >= 0) out += " color " + num(g.color[0]) + " " + num(g.color[1]) + " " + num(g.color[2]);
        if (g.fabric >= 0 && std::size_t(g.fabric) < kFabricCount) out += " fabric " + std::string(kFabricNames[std::size_t(g.fabric)]);
        if (g.fit != 1.0f) out += " fit " + num(g.fit);
        if (g.length != 1.0f) out += " length " + num(g.length);
        for (const auto& [k, m] : kCutKeys)
            if (g.*m) out += " " + std::string(k) + " " + num(*(g.*m));
        out += '\n';
    }
    const Outfit d;
    if (outfit.hide_skin != d.hide_skin) out += std::string("outfit.hide_skin ") + (outfit.hide_skin ? "1" : "0") + "\n";
    if (outfit.texture_size != d.texture_size) out += "outfit.textures " + std::to_string(outfit.texture_size) + "\n";
    return out;
}

std::string parse_outfit_line(Outfit& outfit, std::string_view key, std::span<const std::string_view> f) {
    if (key == "wear") {
        // wear <garment> [color r g b] [fabric name] [fit x] [length x]
        const int gi = f.empty() ? -1 : garment_index(f[0]);
        if (gi < 0) return "'wear' needs a garment name (" + std::string(f.empty() ? "none given" : f[0]) + ")";
        GarmentOptions g;
        g.type = Garment(gi);
        std::string warning;
        for (std::size_t i = 1; i < f.size();) {
            float v = 0;
            if (f[i] == "color" && i + 3 < f.size()) {
                std::array<float, 3> c{};
                if (!to_float(f[i + 1], c[0]) || !to_float(f[i + 2], c[1]) || !to_float(f[i + 3], c[2])) {
                    warning = "'wear ... color' needs three numbers (linear RGB)";
                    break;
                }
                for (float& x : c) x = std::clamp(x, 0.0f, 1.0f);
                g.color = c;
                i += 4;
            } else if (f[i] == "fabric" && i + 1 < f.size()) {
                const auto it = std::find(std::begin(kFabricNames), std::end(kFabricNames), f[i + 1]);
                if (it == std::end(kFabricNames)) warning = "unknown fabric '" + std::string(f[i + 1]) + "'";
                else g.fabric = int(it - std::begin(kFabricNames));
                i += 2;
            } else if ((f[i] == "fit" || f[i] == "length") && i + 1 < f.size() && to_float(f[i + 1], v)) {
                const float lo = 0.5f, hi = f[i] == "fit" ? 2.0f : 1.5f;
                if (v < lo || v > hi) warning = "'" + std::string(f[i]) + "' clamped";
                (f[i] == "fit" ? g.fit : g.length) = std::clamp(v, lo, hi);
                i += 2;
            } else if (const auto ck = std::find_if(std::begin(kCutKeys), std::end(kCutKeys), [&](const auto& kv) { return kv.first == f[i]; });
                       ck != std::end(kCutKeys) && i + 1 < f.size() && to_float(f[i + 1], v)) {
                g.*(ck->second) = v;
                i += 2;
            } else {
                warning = "'wear' does not understand '" + std::string(f[i]) + "'";
                break;
            }
        }
        outfit.items.push_back(g);
        return warning;
    }
    if (key == "outfit") {
        const Outfit o = f.size() == 1 ? outfit_preset(f[0]) : Outfit{};
        if (o.items.empty()) return "'outfit' needs a preset (casual, athletic, winter, office, base)";
        outfit.items.insert(outfit.items.end(), o.items.begin(), o.items.end());
        return {};
    }
    float v = 0;
    if (f.size() != 1 || !to_float(f[0], v)) return "'" + std::string(key) + "' needs a number";
    if (key == "outfit.hide_skin") {
        outfit.hide_skin = v != 0;
        return {};
    }
    if (key == "outfit.textures") {
        const auto n = std::uint32_t(std::clamp(v, 0.0f, 4096.0f));
        if (n != 0 && (n < 64 || (n & (n - 1)) != 0)) return "'outfit.textures' needs 0 or a power of two 64 .. 4096";
        outfit.texture_size = n;
        return {};
    }
    return "unknown outfit line '" + std::string(key) + "'";
}

// ---- Wardrobe editing (ADR-2662) ---------------------------------------------------------------
// The ranges and neutrals below are the clamps and defaults fit_for() and dress() apply, so a
// control at its neutral builds exactly what the unset override builds.

std::vector<GarmentControl> garment_controls(Garment type) {
    std::vector<GarmentControl> c;
    if (std::size_t(type) >= kGarmentCount) return c;
    const Cut cut = kCuts[std::size_t(type)];
    const TubeCut tube = tube_cut(type);
    const auto add = [&](std::string_view key, std::string_view label, std::string_view tip, std::optional<float> GarmentOptions::* f,
                         float lo, float hi, float neutral, bool integer = false) {
        c.push_back({key, label, tip, f, lo, hi, neutral, integer});
    };
    using G = GarmentOptions;
    switch (cut.kind) {
    case Kind::Top:
        if (tube.on) add("hem", "Hem", "Where the hem falls, from the hips (0.1) to the ankles (1)", &G::hem, 0.1f, 1.0f, tube.hem);
        else add("hem", "Hem", "Hem below the hips in torso lengths; negative crops it above them", &G::hem, -0.8f, 0.6f, cut.hem);
        if (type != Garment::Camisole)
            add("sleeve", "Sleeve length", "Sleeve end as a share of the arm; 0 is sleeveless", &G::sleeve, 0.0f, 1.0f, cut.sleeve);
        add("neck", "Neckline drop", "How far the front neckline drops, in torso lengths", &G::neck, 0.0f, 0.6f, cut.neck);
        add("plunge", "V-neck", "Extra depth of a V at the centre front", &G::plunge, 0.0f, 0.8f, type == Garment::Robe ? 0.30f : 0.0f);
        if (type == Garment::Jacket || type == Garment::Robe || type == Garment::LongSleeve || type == Garment::Sweatshirt)
            add("open", "Open front", "Half-width of an open front in metres; 0 is closed", &G::open, 0.0f, 0.25f, 0.0f);
        if (type != Garment::Camisole && type != Garment::CropTop) {
            add("collar", "Collar", "Collar stand and lapel width along the neckline, metres", &G::collar, 0.0f, 0.15f, 0.0f);
            if (!tube.on) add("halter", "Halter strap", "Halter strap width in metres: bare shoulders and back", &G::halter, 0.0f, 0.06f, 0.0f);
        }
        if (type == Garment::Camisole) {
            add("strap", "Strap width", "Spaghetti strap width, metres", &G::strap, 0.003f, 0.03f, 0.006f);
            add("bow", "Bow", "Ribbon bow span at the centre front, metres; 0 is none", &G::bow, 0.0f, 0.08f, 0.028f);
        }
        break;
    case Kind::Skirt:
        add("hem", "Hem", "Where the hem falls, from the hips (0.1) to the ankles (1)", &G::hem, 0.1f, 1.0f, tube.hem);
        add("neck", "Waist rise", "Waistband above the hip joint in torso lengths; negative is low-rise", &G::neck, -0.25f, 0.3f, tube.top);
        break;
    case Kind::Bottom:
    case Kind::Leggings:
    case Kind::Briefs:
        add("neck", "Waist rise", "Waistband above the hip joint in torso lengths; negative is low-rise", &G::neck, -0.25f, 0.3f, cut.neck);
        break;
    case Kind::Band:
        add("at", "Height", "Band centre above the hip joint, torso lengths", &G::at, -0.5f, 1.2f, 0.0f);
        add("width", "Width", "Band width, metres", &G::width, 0.005f, 0.3f, 0.035f);
        add("buckle", "Buckle", "Metal buckle height on the centre front, metres; 0 is none", &G::buckle, 0.0f, 0.08f, 0.0f);
        add("offset", "Buckle offset", "Buckle position across the front, metres", &G::offset, -0.3f, 0.3f, 0.0f);
        break;
    case Kind::Strap:
        add("at", "Lowest point", "Lowest point of the straps above the hip joint, torso lengths", &G::at, -0.5f, 1.2f, 0.55f);
        add("width", "Width", "Strap width, metres", &G::width, 0.005f, 0.1f, 0.022f);
        add("offset", "Spacing", "Distance of each strap from the midline, metres (0.085 on an average torso)", &G::offset, 0.0f,
            0.25f, 0.085f);
        add("buckle", "Sliders", "A metal slider on each strap, height in metres; 0 is none", &G::buckle, 0.0f, 0.08f, 0.0f);
        break;
    case Kind::Shoes:
        add("sole", "Sole height", "Sole thickness under the foot, metres; lifts the character", &G::sole, 0.008f, 0.06f, 0.016f);
        add("laces", "Laces", "Laces over the instep", &G::laces, 0.0f, 1.0f, type == Garment::Sneakers ? 1.0f : 0.0f, true);
        break;
    case Kind::Socks:
    case Kind::Gloves: break;
    }
    if (tube.on) {
        add("flare", "Flare", "How much the hem widens per metre of drop", &G::flare, 0.0f, 0.6f, tube.flare);
        add("pleats", "Pleats", "Pleats folded round the skirt; 0 is plain", &G::pleats, 0.0f, 64.0f, 0.0f, true);
        add("pleat_depth", "Pleat depth", "Pleat fold depth, metres", &G::pleat_depth, 0.004f, 0.04f, 0.014f);
        add("box", "Box pleats", "Box pleats (both ways) instead of knife pleats (one way)", &G::box, 0.0f, 1.0f, 0.0f, true);
    }
    if (drape_spec(type, kGarments[std::size_t(type)].fabric).on)
        add("drape", "Drape", "Slack that settles into folds: 0 is the fitted shell, 1 the default", &G::drape, 0.0f, 2.0f, 1.0f);
    add("gloss", "Gloss", "0 is matte, 1 patent", &G::gloss, 0.0f, 1.0f, 0.0f);
    return c;
}

float control_value(const GarmentOptions& o, const GarmentControl& c) noexcept {
    if (!c.field) return c.neutral;
    const std::optional<float>& v = o.*(c.field);
    return v && std::isfinite(*v) ? std::clamp(*v, c.min, c.max) : c.neutral;
}

void set_control(GarmentOptions& o, const GarmentControl& c, float value) noexcept {
    if (!c.field) return;
    if (!std::isfinite(value)) value = c.neutral;
    value = std::clamp(value, c.min, c.max);
    if (c.integer) value = std::round(value);
    // Pleats below dress()'s minimum of 8 mean "plain".
    if (c.field == &GarmentOptions::pleats && value > 0.0f && value < 8.0f) value = 8.0f;
    if (std::abs(value - c.neutral) <= 1e-4f) o.*(c.field) = std::nullopt;
    else o.*(c.field) = value;
}

std::string_view garment_slot(Garment type) noexcept {
    return std::size_t(type) < kGarmentCount ? kGarments[std::size_t(type)].slot : std::string_view{};
}

std::size_t wear(Outfit& outfit, const GarmentOptions& garment) {
    if (std::size_t(garment.type) >= kGarmentCount) return 0;
    const std::string_view slot = garment_slot(garment.type);
    const bool is_dress = garment.type == Garment::Dress;
    const bool is_bottom = slot == "bottom";
    const auto clashes = [&](const GarmentOptions& x) {
        if (x.type == garment.type) return true;
        const std::string_view s = garment_slot(x.type);
        if (s == slot && slot != "belt") return true;
        if (is_dress && s == "bottom") return true;          // a dress replaces the skirt or trousers
        if (is_bottom && x.type == Garment::Dress) return true; // and they take it off
        return false;
    };
    const std::size_t before = outfit.items.size();
    std::erase_if(outfit.items, clashes);
    const std::size_t replaced = before - outfit.items.size();
    outfit.items.push_back(garment);
    return replaced;
}

bool take_off(Outfit& outfit, std::size_t index) {
    if (index >= outfit.items.size()) return false;
    outfit.items.erase(outfit.items.begin() + std::ptrdiff_t(index));
    return true;
}

std::vector<std::size_t> worn_order(const Outfit& outfit) {
    const bool robe = std::any_of(outfit.items.begin(), outfit.items.end(), [](const GarmentOptions& x) { return x.type == Garment::Robe; });
    const auto layer_of = [robe](const GarmentOptions& x) {
        if (std::size_t(x.type) >= kGarmentCount) return 99;
        return robe && x.type == Garment::Belt ? 7 : int(kGarments[std::size_t(x.type)].layer);
    };
    std::vector<std::size_t> order(outfit.items.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return layer_of(outfit.items[a]) < layer_of(outfit.items[b]); });
    return order;
}

// ---- Penetration test (ADR-1700) ---------------------------------------------------------------

ClothPenetration cloth_penetration(const Body& body, std::span<const Vec3> positions) {
    ClothPenetration r;
    const std::span<const Vec3> X = positions.size() == body.positions.size() ? positions : std::span<const Vec3>(body.positions);
    std::vector<std::array<Vec3, 3>> tris;
    for (const BodyPart& p : body.parts) {
        if (p.name != "skin" && p.name != "skin_hidden" && !(&p == &body.parts.front())) continue;
        for (std::uint32_t t = 0; t + 2 < p.index_count; t += 3) {
            const std::uint32_t* ix = &body.indices[p.first_index + t];
            tris.push_back({X[ix[0]], X[ix[1]], X[ix[2]]});
        }
    }
    if (tris.empty()) return r;
    // One 2D grid per ray axis over the two other coordinates; a ray from q along +axis counts
    // the triangles whose projection holds q and whose crossing lies beyond q.
    constexpr float kCell = 0.01f;
    struct Axis {
        int a, u, v;
        std::unordered_map<std::int64_t, std::vector<std::uint32_t>> grid;
    };
    std::array<Axis, 3> axes{Axis{0, 1, 2, {}}, Axis{2, 0, 1, {}}, Axis{1, 0, 2, {}}};
    const auto comp = [](Vec3 p, int i) { return i == 0 ? p.x : i == 1 ? p.y : p.z; };
    const auto key = [](int i, int j) { return std::int64_t(i) * 1000003 + std::int64_t(j); };
    for (Axis& A : axes)
        for (std::uint32_t t = 0; t < tris.size(); ++t) {
            const auto& T = tris[t];
            float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
            for (const Vec3 q : T) u0 = std::min(u0, comp(q, A.u)), u1 = std::max(u1, comp(q, A.u)), v0 = std::min(v0, comp(q, A.v)), v1 = std::max(v1, comp(q, A.v));
            for (int i = int(std::floor(u0 / kCell)); i <= int(std::floor(u1 / kCell)); ++i)
                for (int j = int(std::floor(v0 / kCell)); j <= int(std::floor(v1 / kCell)); ++j) A.grid[key(i, j)].push_back(t);
        }
    const auto crossings = [&](const Axis& A, Vec3 q, bool forward) {
        const auto it = A.grid.find(key(int(std::floor(comp(q, A.u) / kCell)), int(std::floor(comp(q, A.v) / kCell))));
        if (it == A.grid.end()) return 0;
        int n = 0;
        const float qu = comp(q, A.u), qv = comp(q, A.v), qa = comp(q, A.a);
        for (const std::uint32_t t : it->second) {
            const auto& T = tris[t];
            float u[3], v[3], a[3];
            for (int k = 0; k < 3; ++k) u[k] = comp(T[std::size_t(k)], A.u) - qu, v[k] = comp(T[std::size_t(k)], A.v) - qv, a[k] = comp(T[std::size_t(k)], A.a);
            // Signed areas with a half-open tie rule, so a ray through a shared edge counts once.
            const auto edge = [&](int i, int j) {
                const float e = u[i] * v[j] - u[j] * v[i];
                if (e != 0) return e;
                return (v[j] > v[i] || (v[j] == v[i] && u[j] < u[i])) ? 1e-30f : -1e-30f;
            };
            const float w0 = edge(1, 2), w1 = edge(2, 0), w2 = edge(0, 1);
            if (!((w0 > 0 && w1 > 0 && w2 > 0) || (w0 < 0 && w1 < 0 && w2 < 0))) continue;
            const float s = w0 + w1 + w2;
            const float at = (w0 * a[0] + w1 * a[1] + w2 * a[2]) / s;
            if (forward ? at > qa : at < qa) ++n;
        }
        return n;
    };
    for (const BodyPart& p : body.parts) {
        if (!p.name.starts_with("cloth_")) continue;
        std::unordered_set<std::uint32_t> seen;
        for (std::uint32_t i = 0; i < p.index_count; ++i) {
            const std::uint32_t v = body.indices[p.first_index + i];
            if (!seen.insert(v).second) continue;
            const Vec3 q = X[v];
            int votes = 0;
            votes += crossings(axes[0], q, true) & 1;
            votes += crossings(axes[0], q, false) & 1;
            votes += crossings(axes[1], q, true) & 1;
            ++r.checked;
            if (votes >= 2) {
                ++r.inside;
                if (r.where.size() < 256) r.where.push_back(v);
            }
        }
    }
    return r;
}

// ---- dress() -----------------------------------------------------------------------------------

bool dress(Body& body, const Outfit& outfit, DressStats* stats) {
    const auto t0 = std::chrono::steady_clock::now();
    if (body.model != Model::Mimic || body.parts.empty() || outfit.items.empty() || body.joints.size() > kJ) return false;
    for (const BodyPart& p : body.parts)
        if (p.name.starts_with("cloth_") || p.hidden) return false;
    Landmarks L;
    if (!landmarks(body, L)) return false;
    const Groups G = groups(body);
    const Skin S = weld_skin(body, L, G);
    // Garment vertices take the pose correctives of the skin vertex they were cut from (ADR-1701).
    body.corrective_source.resize(body.positions.size(), ~0u);
    const auto source_of = [&S](const GVert& g) {
        std::size_t k = 0;
        for (std::size_t q = 1; q < 3; ++q)
            if (g.bw[q] > g.bw[k]) k = q;
        return g.src[k] < S.render_of.size() ? S.render_of[g.src[k]] : ~0u;
    };
    L.floor_y = 1e9f;
    for (const Point& p : S.pts)
        if (p.c.w_foot[0] + p.c.w_foot[1] > 0.5f) L.floor_y = std::min(L.floor_y, p.p.y);
    if (L.floor_y > 1e8f) L.floor_y = 0;

    // Worn order: by layer, then as listed. One garment per type.
    std::vector<GarmentOptions> items;
    for (const GarmentOptions& o : outfit.items)
        if (std::size_t(o.type) < kGarmentCount &&
            (kCuts[std::size_t(o.type)].kind == Kind::Band || kCuts[std::size_t(o.type)].kind == Kind::Strap ||
             std::none_of(items.begin(), items.end(), [&](const GarmentOptions& x) { return x.type == o.type; })))
            items.push_back(o);
    // A belt worn with a robe ties it closed, over it (ADR-2430).
    const bool robe = std::any_of(items.begin(), items.end(), [](const GarmentOptions& x) { return x.type == Garment::Robe; });
    const auto layer_of = [robe](const GarmentOptions& x) {
        return robe && x.type == Garment::Belt ? 7 : int(kGarments[std::size_t(x.type)].layer);
    };
    std::stable_sort(items.begin(), items.end(), [&](const GarmentOptions& a, const GarmentOptions& b) { return layer_of(a) < layer_of(b); });

    TriGrid skin_grid(0.012f);
    for (const auto& t : S.tris) skin_grid.add(S.pts[t[0]].p, S.pts[t[1]].p, S.pts[t[2]].p);
    TriGrid worn(0.012f); // outer shells of garments already on
    std::vector<Vec3> worn_pts; // their vertices (skirt hulls wrap them)
    bool any_worn = false;

    // Per skin point: how far inside some garment it is (coverage field), for hiding skin.
    std::vector<float> inside(S.pts.size(), -1.0f);
    DressStats st;
    st.min_clearance_mm = 1e9f;
    std::vector<std::pair<int, Fabric>> part_fabric; // new part index -> fabric (for maps)
    const std::size_t first_new_part = body.parts.size();

    for (const GarmentOptions& o : items) {
        const GarmentInfo& gi = kGarments[std::size_t(o.type)];
        const Cut& cut = kCuts[std::size_t(o.type)];
        const Fit f = fit_for(o.type, o, L);
        const float fit = std::clamp(o.fit, 0.5f, 2.0f);
        const float ease = gi.ease_mm * 0.001f * (cut.kind == Kind::Socks || cut.kind == Kind::Briefs || cut.kind == Kind::Leggings ? 1.0f : fit);
        const float drape = gi.drape_mm * 0.001f * fit;
        const float thick = std::min(gi.thickness_mm * 0.001f, ease * 0.85f);
        const Fabric fabric = o.fabric >= 0 && std::size_t(o.fabric) < kFabricCount ? Fabric(o.fabric) : gi.fabric;
        std::array<float, 3> color = gi.color;
        if (o.color[0] >= 0 && o.color[1] >= 0 && o.color[2] >= 0)
            for (int k = 0; k < 3; ++k) color[std::size_t(k)] = std::clamp(o.color[std::size_t(k)], 0.0f, 1.0f);

        // 1-3. Coverage, clean cut, charts.
        Mesh m;
        m.v.resize(S.pts.size());
        for (std::size_t i = 0; i < S.pts.size(); ++i) {
            GVert& g = m.v[i];
            g.p = S.pts[i].p, g.n = S.pts[i].n, g.w = S.pts[i].w, g.c = S.pts[i].c;
            g.src = {std::uint32_t(i), std::uint32_t(i), std::uint32_t(i)};
        }
        for (std::size_t i = 0; i < S.pts.size(); ++i) inside[i] = std::max(inside[i], coverage(f, L, S.pts[i].c));
        // Only triangles near the coverage go in (a cheap pre-filter: any vertex within 5 cm).
        for (const auto& t : S.tris) {
            bool near = false;
            for (const std::uint32_t v : t) near = near || coverage(f, L, S.pts[v].c) > -0.05f;
            if (near) m.t.push_back({t, 0});
        }
        clip(m, [&](const GVert& g) { return coverage(f, L, g.c); }, true);
        const TubeCut tc = tube_cut(o.type);
        if (m.t.empty() && !tc.on) continue;
        // Charts: bit 1/2 left/right arm, 4/8 left/right leg, 16 sole.
        clip(m, [](const GVert& g) { return g.c.w_arm[0] - 0.5f; }, false, 1);
        clip(m, [](const GVert& g) { return g.c.w_arm[1] - 0.5f; }, false, 2);
        clip(m, [](const GVert& g) { return g.c.w_leg[0] - 0.5f; }, false, 4);
        clip(m, [](const GVert& g) { return g.c.w_leg[1] - 0.5f; }, false, 8);
        const float sole_top = L.floor_y + std::clamp(o.sole.value_or(0.016f), 0.008f, 0.06f) * L.U / 0.59f; // ADR-2631: `sole`
        if (cut.kind == Kind::Shoes) clip(m, [&](const GVert& g) { return sole_top - g.c.y; }, false, 16);
        // Keep only the vertices the garment's triangles use (the mesh started as every skin point).
        {
            std::vector<std::uint32_t> remap(m.v.size(), ~0u);
            std::vector<GVert> used;
            for (GTri& t : m.t)
                for (std::uint32_t& v : t.v) {
                    if (remap[v] == ~0u) remap[v] = std::uint32_t(used.size()), used.push_back(m.v[v]);
                    v = remap[v];
                }
            m.v = std::move(used);
        }
        // Shoes: the foot's underside is replaced by a built outsole (below), leaving the upper
        // open along the sole line.
        if (cut.kind == Kind::Shoes) std::erase_if(m.t, [](const GTri& t) { return (t.label & 16) != 0; });

        // 4. Offset, inflate, collide.
        std::size_t nv = m.v.size();
        std::vector<std::vector<std::uint32_t>> adj(nv);
        std::unordered_map<std::uint64_t, int> edge_use;
        for (const GTri& t : m.t)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                ++edge_use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
            }
        std::vector<char> boundary(nv, 0);
        for (const auto& [k, n] : edge_use) {
            const auto a = std::uint32_t(k >> 32), b = std::uint32_t(k & 0xffffffffu);
            if (n == 1) boundary[a] = boundary[b] = 1;
        }
        for (const auto& [k, n] : edge_use) {
            const auto a = std::uint32_t(k >> 32), b = std::uint32_t(k & 0xffffffffu);
            // Boundary vertices smooth only along the hem.
            if (!boundary[a] || n == 1) adj[a].push_back(b);
            if (!boundary[b] || n == 1) adj[b].push_back(a);
        }
        std::vector<Vec3> P(nv), N0(nv);
        for (std::size_t i = 0; i < nv; ++i) N0[i] = m.v[i].n, P[i] = m.v[i].p + m.v[i].n * ease;
        // Inflate: outward-only normal smoothing, capped at `drape` beyond the ease.
        std::vector<float> lift(nv, 0.0f);
        const int iters = std::clamp(int(drape / 0.0006f), 2, 60);
        std::vector<Vec3> next(nv);
        const float sole_top_c = sole_top;
        const auto inflate = [&](int count, float cap) {
        for (int it = 0; it < count; ++it) {
            for (std::size_t i = 0; i < nv; ++i) {
                next[i] = P[i];
                if (adj[i].empty()) continue;
                Vec3 avg{};
                for (const std::uint32_t j : adj[i]) avg = avg + P[j];
                avg = avg * (1.0f / float(adj[i].size()));
                if (cut.kind == Kind::Shoes && m.v[i].c.y < sole_top_c) continue; // flat sole
                const float out = math::dot(avg - P[i], N0[i]);
                if (out <= 0) continue;
                const float add = std::min(out * 0.6f, cap - lift[i]);
                if (add <= 0) continue;
                lift[i] += add;
                next[i] = P[i] + N0[i] * add;
            }
            std::swap(P, next);
        }
        };
        inflate(iters, drape);
        // Trousers and jeans hang straight: below the upper thigh each leg's cross-section is
        // widened to a profile that may only narrow slowly (the taper) from the widest girth above,
        // so the fabric falls past the knee and calf instead of hugging them, down to a minimum
        // leg opening at the hem.
        if (cut.kind == Kind::Bottom && f.leg_hem_y[0] < L.knee[0].y) {
            const float k = L.U / 0.59f;
            const float taper = (o.type == Garment::Jeans ? 0.07f : 0.045f) / fit;
            const float opening = (o.type == Garment::Jeans ? 0.056f : 0.064f) * k * fit;
            constexpr float kBin = 0.015f;
            for (std::size_t sd = 0; sd < 2; ++sd) {
                const Chain& ch = L.leg[sd];
                const float s_end = ch.start[2] + 0.02f;
                const int nb = int(s_end / kBin) + 2;
                const auto axis = [&](float sv, Vec3& d) { // point and direction on the hip-knee-ankle chain
                    const int i = sv < ch.start[1] ? 0 : 1;
                    const Vec3 a = ch.p[std::size_t(i)], b = ch.p[std::size_t(i + 1)];
                    d = unit_or(b - a, Vec3{0, -1, 0});
                    return a + d * (sv - ch.start[std::size_t(i)]);
                };
                std::vector<Vec3> co(std::size_t(nb), Vec3{});
                std::vector<float> rs(std::size_t(nb), 0.0f), cnt(std::size_t(nb), 0.0f);
                std::vector<int> bin(nv, -1);
                std::vector<Vec3> rad(nv);
                for (std::size_t i = 0; i < nv; ++i) {
                    const Coords& c = m.v[i].c;
                    if (c.w_leg[sd] < 0.5f || c.s_leg[sd] > s_end) continue;
                    Vec3 d{};
                    const Vec3 q = P[i] - axis(c.s_leg[sd], d);
                    rad[i] = q - d * math::dot(q, d);
                    bin[i] = std::clamp(int(c.s_leg[sd] / kBin), 0, nb - 1);
                    co[std::size_t(bin[i])] = co[std::size_t(bin[i])] + rad[i], cnt[std::size_t(bin[i])] += 1;
                }
                for (int b = 0; b < nb; ++b)
                    if (cnt[std::size_t(b)] > 0) co[std::size_t(b)] = co[std::size_t(b)] * (1.0f / cnt[std::size_t(b)]);
                for (std::size_t i = 0; i < nv; ++i)
                    if (bin[i] >= 0) rs[std::size_t(bin[i])] += math::length(rad[i] - co[std::size_t(bin[i])]);
                std::vector<float> rm(std::size_t(nb), 0.0f), T(std::size_t(nb), 0.0f);
                for (int b = 0; b < nb; ++b)
                    if (cnt[std::size_t(b)] > 0) rm[std::size_t(b)] = rs[std::size_t(b)] / cnt[std::size_t(b)];
                const int b0 = int(0.3f * L.thigh[sd] / kBin); // the profile starts at the upper thigh
                float run = 0;
                for (int b = b0; b < nb; ++b) {
                    run = std::max(rm[std::size_t(b)], run - taper * kBin);
                    T[std::size_t(b)] = std::max(run, opening);
                }
                // Smooth the measured sections over 5 bins (a 7.5 cm window), then sample
                // centre, mean radius and target linearly between bin centres, so the widening
                // has no steps.
                const auto smooth5 = [&](auto& a) {
                    auto b = a;
                    for (int i = 0; i < nb; ++i) {
                        float wsum = 0;
                        auto acc = a[std::size_t(i)] * 0.0f;
                        for (int j = std::max(0, i - 2); j <= std::min(nb - 1, i + 2); ++j)
                            if (cnt[std::size_t(j)] > 0) acc = acc + a[std::size_t(j)], wsum += 1;
                        if (wsum > 0) b[std::size_t(i)] = acc * (1.0f / wsum);
                    }
                    a = b;
                };
                smooth5(co), smooth5(rm), smooth5(T);
                for (std::size_t i = 0; i < nv; ++i) {
                    if (bin[i] < 0) continue;
                    const float x = std::clamp(m.v[i].c.s_leg[sd] / kBin - 0.5f, 0.0f, float(nb - 1));
                    const auto b = std::size_t(std::min(int(x), nb - 2));
                    const float t = std::clamp(x - float(b), 0.0f, 1.0f);
                    const auto at = [&](const auto& a) { return a[b] + (a[b + 1] - a[b]) * t; };
                    const float Ti = at(T), ri = at(rm);
                    if (ri <= 0 || Ti <= ri) continue;
                    const float w = smooth01(0.3f * L.thigh[sd], 0.55f * L.thigh[sd], m.v[i].c.s_leg[sd]) *
                                    std::clamp((m.v[i].c.w_leg[sd] - 0.5f) * 4.0f, 0.0f, 1.0f);
                    const Vec3 rr = rad[i] - at(co);
                    const float r = math::length(rr);
                    if (r < 1e-5f) continue;
                    // Scale the section up and round it halfway towards a circle of the target radius.
                    const float nr = 0.5f * r * (Ti / ri) + 0.5f * std::max(Ti, r);
                    P[i] = P[i] + rr * ((nr - r) / r * w);
                }
            }
        }
        // Collide: stay `clear` outside the skin and `thick + 0.6 mm` outside garments worn under.
        const float clear = std::max(ease * 0.6f, 0.0005f);
        // Stiff edges stand off (ADR-0775): leather near an open edge does not dip into the skin's
        // own curvature between the shell's vertices, so the edge rings get up to 1.5 mm more
        // clearance (fading over three rings) and the skin cannot show through along the cut.
        std::vector<float> edge_clear(nv, 0.0f);
        if (fabric == Fabric::Leather) {
            std::vector<int> ring(nv, -1);
            std::vector<std::uint32_t> front;
            for (std::size_t i = 0; i < nv; ++i)
                if (boundary[i]) ring[i] = 0, front.push_back(std::uint32_t(i));
            std::vector<std::vector<std::uint32_t>> full(nv);
            for (const auto& [key, n] : edge_use) {
                const auto a = std::uint32_t(key >> 32), b = std::uint32_t(key & 0xffffffffu);
                full[a].push_back(b), full[b].push_back(a);
            }
            for (int r = 1; r < 3 && !front.empty(); ++r) {
                std::vector<std::uint32_t> nxt;
                for (const std::uint32_t v : front)
                    for (const std::uint32_t w : full[v])
                        if (ring[w] < 0) ring[w] = r, nxt.push_back(w);
                front = std::move(nxt);
            }
            for (std::size_t i = 0; i < nv; ++i)
                if (ring[i] >= 0) edge_clear[i] = 0.0015f * (1.0f - float(ring[i]) / 3.0f);
        }
        // A layer is pushed off the one beneath along its own outward normal, at most this far
        // per pass (ADR-1702). Where the garment beneath is crumpled (its armpit) its inside is
        // not a volume, and an unbounded push along that garment's near-tangent normal walked the
        // vertex across the chest, its arm weights with it.
        constexpr float kLayerStep = 0.006f;
        const auto collide = [&] {
        for (int pass = 0; pass < 3; ++pass)
            for (std::size_t i = 0; i < nv; ++i) {
                if (cut.kind == Kind::Shoes && m.v[i].c.y < sole_top) continue; // the sole is flat by design
                Vec3 n{};
                // In a deep fold (under a belly, the groin crease) the nearest surface can face
                // the other way; pushing along it would fold the fabric, so push along the
                // garment's own outward normal instead.
                const auto dir = [&](Vec3 nn) { return math::dot(nn, N0[i]) < 0.3f ? N0[i] : nn; };
                const float d = skin_grid.side(P[i], &n);
                // Skin facing against the fabric (the chest wall beside the inside of the arm) is
                // the far side of a pinched gap, not the surface this fabric lies on: a push along
                // the fabric's own normal only drives it into that skin, deeper every pass, and it
                // walked a sleeve vertex 21 cm across the chest (ADR-1702).
                if (d < clear + edge_clear[i] && math::dot(n, N0[i]) > 0.0f) P[i] = P[i] + dir(n) * (clear + edge_clear[i] - d);
                if (any_worn) {
                    float facing = 1;
                    const float dw = worn.side(P[i], &n, &facing);
                    const float need = thick + 0.0006f;
                    // Beside an under-garment's open hem (facing < 0.5) there is no inside to leave.
                    if (dw < need && dw > -0.05f && (facing > 0.5f || dw > -0.006f)) if (math::dot(n, N0[i]) > 0.0f) P[i] = P[i] + N0[i] * std::min(need - dw, kLayerStep);
                }
            }
        };
        // Stiff fabrics (leather) and the torso of tops do not follow small skin detail (nipples,
        // ribs, the navel): a few rounds of full Laplacian smoothing, then the collision pushes
        // the shell back out over the bumps as a smooth tent (ADR-0771).
        if (cut.kind == Kind::Top || fabric == Fabric::Leather) {
            const int rounds = fabric == Fabric::Leather ? 12 : 4;
            for (int it = 0; it < rounds; ++it) {
                for (std::size_t i = 0; i < nv; ++i) {
                    next[i] = P[i];
                    if (adj[i].empty()) continue;
                    Vec3 avg{};
                    for (const std::uint32_t j : adj[i]) avg = avg + P[j];
                    // Open edges (necklines, a plunge, an open front, hems) are faired along their own
                    // chain (adj holds only the boundary neighbours there), so the cut's zigzag across
                    // the skin's triangles straightens into a clean line (ADR-0775).
                    const float rate = boundary[i] ? (adj[i].size() == 2 ? 0.35f : 0.0f) : 0.5f;
                    next[i] = P[i] + (avg * (1.0f / float(adj[i].size())) - P[i]) * rate;
                }
                std::swap(P, next);
            }
        }
        // Bridging (ADR-1619): a top is pulled taut across the front of the chest, so it spans the
        // cleavage instead of following the skin down into it. Per 1 cm horizontal slice of the
        // front, the shell is lifted forward onto the slice's upper convex hull in (x, z). A slice
        // is split where the fabric has a gap (a plunge), so each side of a V neckline keeps
        // hugging its own breast and only continuous fabric bridges.
        if (cut.kind == Kind::Top) {
            const float strength = fabric == Fabric::Leather ? 1.0f : (fabric == Fabric::Rib || fabric == Fabric::Jersey ? 0.85f : 0.7f);
            std::unordered_map<int, std::vector<std::uint32_t>> slices;
            for (std::size_t i = 0; i < nv; ++i) {
                const float y = P[i].y;
                if (y < L.spine_y || y > L.neck_y || N0[i].z < 0.25f || std::fabs(P[i].x - L.neck.x) > 0.2f) continue;
                if (m.v[i].c.w_arm[0] + m.v[i].c.w_arm[1] > 0.3f) continue;
                slices[int(std::floor(y / 0.01f))].push_back(std::uint32_t(i));
            }
            std::vector<std::uint32_t> hull;
            for (auto& [bin, ids] : slices) {
                std::sort(ids.begin(), ids.end(), [&](std::uint32_t a, std::uint32_t b) { return P[a].x < P[b].x; });
                std::size_t run0 = 0;
                for (std::size_t k = 1; k <= ids.size(); ++k) {
                    if (k < ids.size() && P[ids[k]].x - P[ids[k - 1]].x < 0.025f) continue;
                    // Upper hull (largest z) of ids[run0, k) by the monotone chain.
                    hull.clear();
                    for (std::size_t q = run0; q < k; ++q) {
                        const Vec3 c = P[ids[q]];
                        while (hull.size() >= 2) {
                            const Vec3 a = P[hull[hull.size() - 2]], b = P[hull.back()];
                            if ((b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x) >= 0) hull.pop_back();
                            else break;
                        }
                        hull.push_back(ids[q]);
                    }
                    std::size_t h = 0;
                    for (std::size_t q = run0; q < k; ++q) {
                        Vec3& pq = P[ids[q]];
                        while (h + 1 < hull.size() && P[hull[h + 1]].x < pq.x) ++h;
                        if (h + 1 >= hull.size()) continue;
                        const Vec3 a = P[hull[h]], b = P[hull[h + 1]];
                        const float t = (pq.x - a.x) / std::max(b.x - a.x, 1e-6f);
                        const float hz = a.z + (b.z - a.z) * std::clamp(t, 0.0f, 1.0f);
                        if (hz > pq.z) pq.z += (hz - pq.z) * strength;
                    }
                    run0 = k;
                }
            }
        }
        // Hang from the bust (ADR-2631): the same bridging in vertical columns. Per 1 cm column of the
        // front, the shell is lifted forward onto the column's upper convex hull in (y, z), so below
        // the bust it falls straight to the waist instead of following the skin into the
        // inframammary fold (where the drape then creased it into pointed flaps).
        if (cut.kind == Kind::Top) {
            const float strength = fabric == Fabric::Rib ? 0.75f : 0.9f;
            std::unordered_map<int, std::vector<std::uint32_t>> cols;
            for (std::size_t i = 0; i < nv; ++i) {
                const float y = P[i].y;
                if (y < L.spine_y || y > L.neck_y || N0[i].z < 0.3f || std::fabs(P[i].x - L.neck.x) > 0.2f) continue;
                if (m.v[i].c.w_arm[0] + m.v[i].c.w_arm[1] > 0.3f) continue;
                cols[int(std::floor(P[i].x / 0.01f))].push_back(std::uint32_t(i));
            }
            std::vector<std::uint32_t> hull;
            std::vector<float> dz(nv, 0.0f), dz2(nv);
            for (auto& [bin, ids] : cols) {
                std::sort(ids.begin(), ids.end(), [&](std::uint32_t a, std::uint32_t b) { return P[a].y < P[b].y; });
                hull.clear();
                for (const std::uint32_t c : ids) {
                    while (hull.size() >= 2) {
                        const Vec3 a = P[hull[hull.size() - 2]], b = P[hull.back()], q = P[c];
                        if ((b.y - a.y) * (q.z - a.z) - (b.z - a.z) * (q.y - a.y) >= 0) hull.pop_back();
                        else break;
                    }
                    hull.push_back(c);
                }
                std::size_t h = 0;
                for (const std::uint32_t i : ids) {
                    Vec3& pq = P[i];
                    while (h + 1 < hull.size() && P[hull[h + 1]].y < pq.y) ++h;
                    if (h + 1 >= hull.size()) continue;
                    const Vec3 a = P[hull[h]], b = P[hull[h + 1]];
                    const float t = std::clamp((pq.y - a.y) / std::max(b.y - a.y, 1e-6f), 0.0f, 1.0f);
                    const float hz = a.z + (b.z - a.z) * t;
                    if (hz > pq.z) dz[i] = std::min((hz - pq.z) * strength, 0.06f);
                }
            }
            // Adjacent columns lift by different amounts; spread the lift over the surface (the
            // result stays outward, and the collision below restores clearance where it shrank).
            for (int it = 0; it < 4; ++it) {
                for (std::size_t i = 0; i < nv; ++i) {
                    float sum = dz[i];
                    for (const std::uint32_t j : adj[i]) sum += dz[j];
                    dz2[i] = sum / float(adj[i].size() + 1);
                }
                std::swap(dz, dz2);
            }
            for (std::size_t i = 0; i < nv; ++i) P[i].z += dz[i];
        }
        // Shoe last (ADR-2631): a shoe upper is a smooth convex shell over the foot, not a skin that
        // follows the toes. Three slicings push the upper outwards onto convex hulls: horizontal
        // slices (x, z) over the side-facing fabric bridge the gaps between the toes and the arch;
        // sagittal (z, y) and coronal (x, y) slices over the top-facing fabric lift it onto the
        // upper hull of the toe ridges. Each push is outward only and capped, then the shell is
        // faired and collided as before. (The rolling ball used before lifted the upper along
        // smoothed normals that turn sideways at the sole line and threw a 3 cm flap off the
        // inside of each forefoot.)
        if (cut.kind == Kind::Shoes) {
            const float k = L.U / 0.59f, cap = 0.025f * k, bin = 0.006f * k;
            const auto upper = [&](std::size_t i) { return m.v[i].c.y >= sole_top + 0.002f * k; };
            using Key = std::int64_t;
            const auto key = [](int side, int b) { return Key(side) << 32 | Key(std::uint32_t(b)); };
            // Full 2D hull (Andrew's monotone chain), counter-clockwise.
            const auto hull2 = [](std::vector<std::array<float, 2>> p) {
                std::sort(p.begin(), p.end());
                if (p.size() < 3) return p;
                std::vector<std::array<float, 2>> h(2 * p.size());
                std::size_t n = 0;
                const auto cr = [](const auto& z, const auto& a, const auto& b) { return (a[0] - z[0]) * (b[1] - z[1]) - (a[1] - z[1]) * (b[0] - z[0]); };
                for (std::size_t i = 0; i < p.size(); ++i) {
                    while (n >= 2 && cr(h[n - 2], h[n - 1], p[i]) <= 0) --n;
                    h[n++] = p[i];
                }
                for (std::size_t i = p.size() - 1, t = n + 1; i-- > 0;) {
                    while (n >= t && cr(h[n - 2], h[n - 1], p[i]) <= 0) --n;
                    h[n++] = p[i];
                }
                h.resize(n - 1);
                return h;
            };
            // Horizontal slices: radial push from the hull's centroid onto the hull.
            {
                std::unordered_map<Key, std::vector<std::uint32_t>> slices;
                for (std::size_t i = 0; i < nv; ++i)
                    if (upper(i) && std::abs(N0[i].y) < 0.6f)
                        slices[key(P[i].x > L.neck.x ? 1 : 0, int(std::floor(P[i].y / bin)))].push_back(std::uint32_t(i));
                for (const auto& [kk, ids] : slices) {
                    if (ids.size() < 6) continue;
                    std::vector<std::array<float, 2>> q;
                    for (const std::uint32_t i : ids) q.push_back({P[i].x, P[i].z});
                    const auto h = hull2(q);
                    if (h.size() < 3) continue;
                    float cx = 0, cz = 0;
                    for (const auto& v : h) cx += v[0], cz += v[1];
                    cx /= float(h.size()), cz /= float(h.size());
                    for (const std::uint32_t i : ids) {
                        const float dx = P[i].x - cx, dz = P[i].z - cz;
                        float best = 1e30f;
                        for (std::size_t e = 0; e < h.size(); ++e) { // ray (c + t d) against edge a-b
                            const auto& a = h[e];
                            const auto& b = h[(e + 1) % h.size()];
                            const float ex = b[0] - a[0], ez = b[1] - a[1];
                            const float den = dx * ez - dz * ex;
                            if (std::abs(den) < 1e-12f) continue;
                            const float t = ((a[0] - cx) * ez - (a[1] - cz) * ex) / den;
                            const float u = ((a[0] - cx) * dz - (a[1] - cz) * dx) / den;
                            if (t > 0 && u >= -1e-4f && u <= 1 + 1e-4f) best = std::min(best, t);
                        }
                        if (best <= 1 || best > 1e29f) continue;
                        const float push = std::min(std::hypot(dx, dz) * (best - 1), cap);
                        const float len = std::max(std::hypot(dx, dz), 1e-6f);
                        P[i].x += dx / len * push, P[i].z += dz / len * push;
                    }
                }
            }
            // Vertical slices over the top-facing fabric: lift onto the upper hull of (u, y).
            for (int axis = 0; axis < 2; ++axis) { // 0: sagittal (bins in x, u = z); 1: coronal (bins in z, u = x)
                std::unordered_map<Key, std::vector<std::uint32_t>> slices;
                for (std::size_t i = 0; i < nv; ++i)
                    if (upper(i) && N0[i].y > 0.3f)
                        slices[key(P[i].x > L.neck.x ? 1 : 0, int(std::floor((axis == 0 ? P[i].x : P[i].z) / bin)))].push_back(std::uint32_t(i));
                const auto U = [&](std::uint32_t i) { return axis == 0 ? P[i].z : P[i].x; };
                for (auto& [kk, ids] : slices) {
                    if (ids.size() < 3) continue;
                    std::sort(ids.begin(), ids.end(), [&](std::uint32_t a, std::uint32_t b) { return U(a) < U(b); });
                    std::vector<std::uint32_t> h;
                    for (const std::uint32_t c : ids) {
                        while (h.size() >= 2) {
                            const std::uint32_t a = h[h.size() - 2], b = h.back();
                            if ((U(b) - U(a)) * (P[c].y - P[a].y) - (P[b].y - P[a].y) * (U(c) - U(a)) >= 0) h.pop_back();
                            else break;
                        }
                        h.push_back(c);
                    }
                    std::size_t s = 0;
                    for (const std::uint32_t i : ids) {
                        while (s + 1 < h.size() && U(h[s + 1]) < U(i)) ++s;
                        if (s + 1 >= h.size()) continue;
                        const std::uint32_t a = h[s], b = h[s + 1];
                        const float t = std::clamp((U(i) - U(a)) / std::max(U(b) - U(a), 1e-6f), 0.0f, 1.0f);
                        const float hy = P[a].y + (P[b].y - P[a].y) * t;
                        if (hy > P[i].y) P[i].y += std::min(hy - P[i].y, cap);
                    }
                }
            }
            // Fair the pushed shell (full Laplacian over the upper, which the collision undoes
            // wherever it would cut into the foot).
            for (int it = 0; it < 6; ++it) {
                for (std::size_t i = 0; i < nv; ++i) {
                    next[i] = P[i];
                    if (!upper(i) || boundary[i] || adj[i].empty()) continue;
                    Vec3 avg{};
                    for (const std::uint32_t j : adj[i]) avg = avg + P[j];
                    next[i] = P[i] + (avg * (1.0f / float(adj[i].size())) - P[i]) * 0.5f;
                }
                std::swap(P, next);
            }
        }
        // Rolling-ball bridging (ADR-1700): cloth spans any hollow of the body narrower than the
        // fabric can follow (the navel, the cleavage, the gluteal cleft, the groin crease, the
        // small of the back, the gaps between toes). The shell is lifted along its smoothed normal
        // until a ball of radius R resting on it there touches no skin: the morphological closing
        // of the body at the garment's scale. R grows with the fabric's stiffness and looseness.
        if (const float R = cut.kind == Kind::Shoes ? 0.0f : bridge_radius(cut.kind, fabric) * (L.U / 0.59f); R > 0) {
            std::vector<Vec3> nb(N0), nb_next(nv);
            for (int it = 0; it < 4; ++it) {
                for (std::size_t i = 0; i < nv; ++i) {
                    Vec3 sum = nb[i];
                    for (const std::uint32_t j : adj[i]) sum = sum + nb[j];
                    nb_next[i] = unit_or(sum, nb[i]);
                }
                std::swap(nb, nb_next);
            }
            std::unordered_map<std::int64_t, std::vector<std::uint32_t>> cells;
            const auto cell_of = [&](float v) { return int(std::floor(v / R)); };
            const auto ckey = [](int x, int y, int z) { return (std::int64_t(x) * 73856093) ^ (std::int64_t(y) * 19349663) ^ (std::int64_t(z) * 83492791); };
            for (std::uint32_t q = 0; q < S.pts.size(); ++q) {
                const Vec3 sp = S.pts[q].p;
                cells[ckey(cell_of(sp.x), cell_of(sp.y), cell_of(sp.z))].push_back(q);
            }
            std::vector<float> up(nv, 0.0f);
            for (std::size_t i = 0; i < nv; ++i) {
                if (cut.kind == Kind::Shoes && m.v[i].c.y < sole_top) continue;
                const Vec3 n = nb[i], p0 = P[i];
                const int cx = cell_of(p0.x), cy = cell_of(p0.y), cz = cell_of(p0.z);
                float t = 0;
                for (int dx = -1; dx <= 1; ++dx)
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dz = -1; dz <= 1; ++dz) {
                            const auto it = cells.find(ckey(cx + dx, cy + dy, cz + dz));
                            if (it == cells.end()) continue;
                            for (const std::uint32_t q : it->second) {
                                const Point& sp = S.pts[q];
                                // Skin facing the fabric (the other thigh, the far side of the
                                // arm) is not a hollow of this surface.
                                if (math::dot(sp.n, n) < -0.3f) continue;
                                const Vec3 d = sp.p - p0;
                                const float h = math::dot(d, n);
                                if (h < -R) continue;
                                const float r2 = math::dot(d, d) - h * h;
                                if (r2 >= R * R) continue;
                                t = std::max(t, h + clear - R + std::sqrt(R * R - r2));
                            }
                        }
                up[i] = std::min(t, R);
            }
            // The ball closes hollows of this surface only: a lift that would carry the shell into
            // other skin (the arm beside the chest in the armpit) is shortened to stop at it, or the
            // collision would later shoot the vertex out through the far side of the arm (ADR-1702).
            for (std::size_t i = 0; i < nv; ++i) {
                if (up[i] <= 0) continue;
                const auto in_skin = [&](float t) { return skin_grid.side(P[i] + nb[i] * t, nullptr) < clear * 0.5f; };
                if (in_skin(up[i]) && !in_skin(0)) {
                    float lo = 0, hi = up[i];
                    for (int b = 0; b < 8; ++b) (in_skin(0.5f * (lo + hi)) ? hi : lo) = 0.5f * (lo + hi);
                    up[i] = lo;
                }
            }
            for (std::size_t i = 0; i < nv; ++i) P[i] = P[i] + nb[i] * up[i];
        }
        collide();
        // Steps left by the push (a waistband under a shirt hem, a sock top under a trouser leg)
        // are bridged the way cloth bridges them: outward-only smoothing again, then collide.
        inflate(10, drape + 0.004f);
        collide();
        // Untangle: where pushes in a fold flipped a triangle against the skin it came from,
        // relax its vertices (and their neighbours) to the neighbour average and collide again.
        for (int round = 0; round < 4; ++round) {
            std::vector<char> bad(nv, 0);
            int nbad = 0;
            for (const GTri& t : m.t) {
                const Vec3 fn = math::cross(P[t.v[1]] - P[t.v[0]], P[t.v[2]] - P[t.v[0]]);
                const Vec3 f0 = math::cross(m.v[t.v[1]].p - m.v[t.v[0]].p, m.v[t.v[2]].p - m.v[t.v[0]].p);
                if (math::dot(fn, f0) <= 0)
                    for (const std::uint32_t v : t.v) bad[v] = 1, ++nbad;
            }
            if (nbad == 0) break;
            for (int grow = 0; grow < 1; ++grow) {
                std::vector<char> b2 = bad;
                for (std::size_t i = 0; i < nv; ++i)
                    if (bad[i])
                        for (const std::uint32_t j : adj[i]) b2[j] = 1;
                bad = std::move(b2);
            }
            for (int it = 0; it < 3; ++it)
                for (std::size_t i = 0; i < nv; ++i) {
                    if (!bad[i] || adj[i].empty()) continue;
                    Vec3 avg{};
                    for (const std::uint32_t j : adj[i]) avg = avg + P[j];
                    Vec3 step = (avg * (1.0f / float(adj[i].size())) - P[i]) * 0.5f;
                    const float len = math::length(step);
                    if (len > 0.0015f) step = step * (0.0015f / len); // damped: at most 1.5 mm a step
                    P[i] = P[i] + step;
                }
            collide();
        }
        // Drape (ADR-1700): the fitted shell is only where the garment starts. An XPBD settle
        // under gravity with the garment's pattern lengths makes it hang and fold: sleeves sag off
        // the arm, long sleeves and trouser legs carry extra length that stacks into folds above
        // the cuff and the shoe, a sweatshirt blouses over its rib hem, and stiff fabrics fold in
        // wide, soft waves where jersey folds in narrow ones. Bands (necklines, waistbands, rib
        // hems and cuffs) are tethered to the shell; loose cloth may move a few centimetres.
        if (const DrapeSpec ds = drape_spec(o.type, fabric); ds.on && o.drape.value_or(1.0f) > 0.0f) {
            const float amount = std::clamp(o.drape.value_or(1.0f), 0.0f, 2.0f);
            const float k = L.U / 0.59f;
            // Geodesic distance to the nearest opening, and which opening it is.
            enum Edge : std::uint8_t { None, Neck, Hem, Cuff, Waist, LegHem };
            std::vector<float> ed(nv, 1e9f);
            std::vector<std::uint8_t> et(nv, None);
            {
                std::vector<std::vector<std::uint32_t>> full(nv);
                for (const auto& [key, cnt] : edge_use) {
                    const auto a = std::uint32_t(key >> 32), b = std::uint32_t(key & 0xffffffffu);
                    full[a].push_back(b), full[b].push_back(a);
                }
                using Q = std::pair<float, std::uint32_t>;
                std::priority_queue<Q, std::vector<Q>, std::greater<>> q;
                for (std::uint32_t i = 0; i < nv; ++i) {
                    if (!boundary[i]) continue;
                    const Coords& c = m.v[i].c;
                    Edge e = None;
                    if (cut.kind == Kind::Top) e = std::max(c.w_arm[0], c.w_arm[1]) > 0.5f ? Cuff : c.y < f.hem_y + 0.04f * k ? Hem : Neck;
                    else e = c.y > f.waist_y - 0.06f * k ? Waist : LegHem;
                    ed[i] = 0, et[i] = e, q.push({0.0f, i});
                }
                while (!q.empty()) {
                    const auto [d, i] = q.top();
                    q.pop();
                    if (d > ed[i] || d > 0.08f) continue;
                    for (const std::uint32_t j : full[i]) {
                        const float nd = d + math::length(m.v[j].p - m.v[i].p);
                        if (nd < ed[j]) ed[j] = nd, et[j] = et[i], q.push({nd, j});
                    }
                }
            }
            // Per vertex: the garment's grain axis (vertical on the torso, along the bone on a limb)
            // and the pattern's slack along it (axial) and across it (girth).
            std::vector<Vec3> axis(nv, Vec3{0, 1, 0});
            std::vector<float> ax(nv, 1.0f), gr(nv, 1.0f), teth(nv, ds.tether * k);
            for (std::size_t i = 0; i < nv; ++i) {
                const Coords& c = m.v[i].c;
                int limb = -1;
                const Chain* ch = nullptr;
                float s_rel = 0, s_abs = 0;
                for (std::size_t sd = 0; sd < 2 && !ch; ++sd) {
                    if (cut.kind == Kind::Top && c.w_arm[sd] > 0.5f) ch = &L.arm[sd], limb = 0, s_abs = c.s_arm[sd], s_rel = s_abs / std::max(L.arm_len[sd], 0.1f);
                    if (cut.kind == Kind::Bottom && c.w_leg[sd] > 0.5f) ch = &L.leg[sd], limb = 1, s_abs = c.s_leg[sd], s_rel = (s_abs - L.thigh[sd]) / std::max(L.shin[sd], 0.1f);
                }
                if (ch) {
                    int seg = 0;
                    (void)project(*ch, m.v[i].p, &seg);
                    axis[i] = unit_or(ch->p[std::size_t(seg + 1)] - ch->p[std::size_t(seg)], Vec3{0, -1, 0});
                }
                float a = 0, g = ds.girth;
                if (limb == 0) { // sleeve: sags round the arm, stacks over the forearm towards the cuff
                    g = ds.sleeve_girth;
                    a = ds.sleeve_slack * smooth01(0.40f, 0.80f, s_rel) + ds.elbow_slack * std::exp(-sq((s_rel - 0.47f) / 0.08f));
                } else if (limb == 1) { // trouser leg: the break over the shoe and slack behind the knee
                    a = ds.leg_slack * smooth01(0.35f, 0.85f, s_rel) + ds.knee_slack * std::exp(-sq(s_rel / 0.12f));
                } else if (cut.kind == Kind::Top) { // the body blouses just above its hem
                    const float above = (c.y - f.hem_y) / std::max(L.U, 0.2f);
                    a = ds.body_slack * smooth01(0.06f, 0.14f, above) * (1.0f - smooth01(0.22f, 0.40f, above));
                }
                // Bands hold their length and stay on the shell.
                float band = 0, band_teth = teth[i];
                switch (et[i]) {
                case Neck: band = 0.025f, band_teth = 0.002f; break;
                case Hem: band = ds.rib_hem ? 0.045f : 0.0f, band_teth = ds.rib_hem ? 0.002f : teth[i]; break;
                case Cuff: band = ds.rib_cuff ? 0.035f : 0.0f, band_teth = ds.rib_cuff ? 0.002f : teth[i]; break;
                case Waist: band = 0.045f, band_teth = 0.0015f; break;
                case LegHem: band = 0.012f, band_teth = 0.002f; break; // the hem rests on the shoe
                default: break;
                }
                // The torso of a garment without a rib hem stays on the shell: it is held taut
                // over the bust, the belly and the seat, and a gravity settle there only buckles
                // it into lumps under the chest. Sleeves and legs hang and fold.
                if (limb < 0 && !(cut.kind == Kind::Top && ds.rib_hem)) teth[i] = std::min(teth[i], 0.002f * k);
                const float in_band = band > 0 ? 1.0f - smooth01(band * 0.8f, band * 1.6f, ed[i] * (0.59f / L.U)) : 0.0f;
                a *= 1.0f - in_band, g *= 1.0f - in_band;
                teth[i] = band_teth + (teth[i] - band_teth) * (1.0f - in_band);
                ax[i] = 1.0f + a * amount, gr[i] = 1.0f + g * amount;
            }
            // Fabric over a bridged hollow does not sink back into it: each particle keeps to the
            // outer side of the shell's tangent plane (tops and bottoms; elsewhere nothing to span).
            std::vector<Vec3> N0f(nv, Vec3{});
            if (cut.kind == Kind::Top || cut.kind == Kind::Bottom)
                for (std::size_t i = 0; i < nv; ++i) N0f[i] = N0[i];
            // Contact: cached nearest skin and under-garment triangles per particle.
            struct Cache { Vec3 at{1e9f, 1e9f, 1e9f}; std::vector<std::uint32_t> skin, worn; };
            std::vector<Cache> cache(nv);
            DrapeProblem dp;
            dp.x = P;
            dp.anchor = P;
            dp.tether = teth;
            dp.floor = N0f;
            dp.tris.reserve(m.t.size());
            for (const GTri& t : m.t) dp.tris.push_back(t.v);
            dp.seed.resize(nv);
            for (std::size_t i = 0; i < nv; ++i) {
                const Vec3 q = P[i];
                const float nz = vnoise(q.x * 0.5f + 0.5f, q.y * 0.5f, 48, 17u) + vnoise(q.z * 0.5f + 0.5f, q.y * 0.5f + 0.25f, 48, 29u);
                dp.seed[i] = N0[i] * nz;
            }
            // The pattern's base lengths come from a faired copy of the shell: the creases the
            // collision and bridging passes leave are not part of the pattern, and the slight
            // shortening of the fairing puts the cloth under the light tension that carries it
            // across hollows (the navel, the small of the back) rather than into them.
            std::vector<Vec3> fair = P, fair_next(nv);
            for (int it = 0; it < 8; ++it) {
                for (std::size_t i = 0; i < nv; ++i) {
                    fair_next[i] = fair[i];
                    if (adj[i].empty()) continue;
                    Vec3 avg{};
                    for (const std::uint32_t j : adj[i]) avg = avg + fair[j];
                    fair_next[i] = fair[i] + (avg * (1.0f / float(adj[i].size())) - fair[i]) * (boundary[i] ? 0.3f : 0.5f);
                }
                std::swap(fair, fair_next);
            }
            dp.rest = [&](std::uint32_t a, std::uint32_t b, float) {
                const float len = math::length(fair[a] - fair[b]);
                const Vec3 d = m.v[b].p - m.v[a].p;
                const float l0 = math::length(d);
                if (l0 < 1e-7f) return len;
                const Vec3 A = unit_or(axis[a] + axis[b], axis[a]);
                const float along = math::dot(d, A) / l0;
                const float sa = 0.5f * (ax[a] + ax[b]), sg = 0.5f * (gr[a] + gr[b]);
                const float perp = std::sqrt(std::max(0.0f, 1.0f - along * along));
                return len * std::hypot(along * sa, perp * sg);
            };
            const float need_worn = thick + 0.0006f;
            dp.distance = [&](std::uint32_t i, Vec3 q, Vec3& nrm) {
                Cache& c = cache[i];
                if (math::length(q - c.at) > 0.004f) {
                    c.at = q;
                    skin_grid.gather(q, c.skin);
                    if (any_worn) worn.gather(q, c.worn);
                    // Only surfaces facing the way this patch of fabric faces can hold it: the
                    // other thigh or the far wall of a fold would push it deeper every substep.
                    const auto facing = [&](const TriGrid& g, std::vector<std::uint32_t>& ids) {
                        std::erase_if(ids, [&](std::uint32_t t) { return math::dot(g.normal(t), N0[i]) < 0.0f; });
                    };
                    facing(skin_grid, c.skin);
                    if (any_worn) facing(worn, c.worn);
                }
                Vec3 ns{};
                float best = skin_grid.side_among(q, c.skin, &ns) - (clear + edge_clear[i]);
                nrm = math::dot(ns, N0[i]) < 0.3f ? N0[i] : ns;
                if (any_worn && !c.worn.empty()) {
                    Vec3 nw{};
                    const float dw = worn.side_among(q, c.worn, &nw);
                    if (dw > -0.01f && dw - need_worn < best) best = dw - need_worn, nrm = math::dot(nw, N0[i]) < 0.3f ? N0[i] : nw;
                }
                return best;
            };
            DrapeParams prm;
            prm.bend_compliance = ds.bend;
            prm.clearance = 0;
            prm.friction = ds.friction;
            const DrapeStats dst = detail::drape(dp, prm);
            P = std::move(dp.x);
            st.draped += 1;
            st.drape_max_mm = std::max(st.drape_max_mm, dst.max_move_mm);
            collide();
        }
        // Shoes: the outsole. The upper's open sole line gets a welt (a 3 mm ledge outwards), a
        // vertical sidewall down to a flat tread 4 mm under the floor and a fan-triangulated
        // bottom (the foot outline is star-shaped about its centroid). Shared corner positions
        // with split normals give the sole a crisp edge.
        if (cut.kind == Kind::Shoes) {
            const float k = L.U / 0.59f;
            const float floor_y = L.floor_y - 0.004f, welt = 0.003f * k;
            std::unordered_map<std::uint64_t, int> use;
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    ++use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
                }
            // Directed boundary edges on the sole line, a -> b as the upper's triangles run.
            std::unordered_map<std::uint32_t, std::uint32_t> next_of;
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    if (use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)] != 1) continue;
                    if (m.v[a].c.y > sole_top + 1e-4f || m.v[b].c.y > sole_top + 1e-4f) continue;
                    next_of[a] = b;
                }
            std::unordered_set<std::uint32_t> done;
            const auto add_vertex = [&](const GVert& like, Vec3 p, Vec3 n) {
                GVert g = like;
                g.p = p, g.n = n;
                m.v.push_back(g);
                P.push_back(p), N0.push_back(n), lift.push_back(0), boundary.push_back(0);
                return std::uint32_t(m.v.size() - 1);
            };
            for (const auto& [start, unused] : next_of) {
                if (done.contains(start)) continue;
                std::vector<std::uint32_t> loop;
                for (std::uint32_t v = start; !done.contains(v);) {
                    done.insert(v), loop.push_back(v);
                    const auto it = next_of.find(v);
                    if (it == next_of.end()) break;
                    v = it->second;
                }
                if (loop.size() < 3) continue;
                Vec3 c{};
                for (const std::uint32_t v : loop) c = c + P[v];
                c = c * (1.0f / float(loop.size()));
                const std::size_t n = loop.size();
                std::vector<std::uint32_t> W(n), Bw(n), Bc(n);
                for (std::size_t i = 0; i < n; ++i) {
                    const std::uint32_t v = loop[i];
                    const Vec3 out = unit_or(Vec3{P[v].x - c.x, 0, P[v].z - c.z}, Vec3{0, 0, 1});
                    const Vec3 w{P[v].x + out.x * welt, P[v].y, P[v].z + out.z * welt};
                    W[i] = add_vertex(m.v[v], w, Vec3{0, 1, 0});
                    Bw[i] = add_vertex(m.v[v], Vec3{w.x, floor_y, w.z}, out);
                    Bc[i] = add_vertex(m.v[v], Vec3{w.x, floor_y, w.z}, Vec3{0, -1, 0});
                }
                const std::uint32_t C = add_vertex(m.v[loop[0]], Vec3{c.x, floor_y, c.z}, Vec3{0, -1, 0});
                for (std::size_t i = 0; i < n; ++i) {
                    const std::size_t j = (i + 1) % n;
                    const std::uint32_t a = loop[i], b = loop[j];
                    m.t.push_back({{b, a, W[i]}, 16}), m.t.push_back({{b, W[i], W[j]}, 16});           // welt
                    m.t.push_back({{W[j], W[i], Bw[i]}, 16}), m.t.push_back({{W[j], Bw[i], Bw[j]}, 16}); // sidewall
                    m.t.push_back({{Bc[j], Bc[i], C}, 16});                                            // tread
                }
            }
            nv = m.v.size();
            st.ground_mm = std::max(st.ground_mm, -floor_y * 1000.0f);
            // The sole line is no longer an opening.
            edge_use.clear();
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    ++edge_use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
                }
            std::fill(boundary.begin(), boundary.end(), 0);
            for (const auto& [kk, cnt] : edge_use)
                if (cnt == 1) boundary[std::size_t(kk >> 32)] = boundary[std::size_t(kk & 0xffffffffu)] = 1;
        }
        // Tops: a collar and lapels (ADR-0773). Along the neckline and the open front, above the
        // lapel break (the bottom of the V), the edge rises in a short stand, then folds back and
        // lies on the garment as a band `collar` metres wide (narrowing to nothing at the break).
        // The folded band is its own sheet with reversed winding, so its visible side faces out,
        // and it is pushed out of the garment it lies on.
        if (cut.kind == Kind::Top && f.collar > 0.004f) {
            const float k = L.U / 0.59f;
            const float break_y = L.neck_y + 0.02f * k - f.neck_drop - f.plunge;
            std::unordered_map<std::uint64_t, int> use;
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    ++use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
                }
            const auto edge_wanted = [&](std::uint32_t v) {
                const Coords& c = m.v[v].c;
                return std::max(c.w_arm[0], c.w_arm[1]) < 0.5f && c.y > f.hem_y + 0.03f * k && c.y > break_y - 0.01f * k;
            };
            struct DirEdge { std::uint32_t a, b; int label; };
            std::vector<DirEdge> edges;
            std::vector<Vec3> ring(nv, Vec3{});
            std::vector<int> ring_n(nv, 0);
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    ring[a] = ring[a] + P[b], ++ring_n[a];
                    if (use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)] != 1) continue;
                    if (edge_wanted(a) && edge_wanted(b)) edges.push_back({a, b, t.label});
                }
            TriGrid shell(0.012f);
            for (const GTri& t : m.t) shell.add(P[t.v[0]], P[t.v[1]], P[t.v[2]]);
            const auto add_vertex = [&](const GVert& like, Vec3 p, Vec3 n) {
                GVert g = like;
                g.p = p, g.n = n;
                m.v.push_back(g);
                P.push_back(p), N0.push_back(n), lift.push_back(0), boundary.push_back(0);
                return std::uint32_t(m.v.size() - 1);
            };
            constexpr int kRows = 5; // stand mid, stand top | fold copy, lapel 1/2, lapel 2/2... (kRows - 2 lapel rows)
            std::unordered_map<std::uint32_t, std::array<std::uint32_t, kRows + 1>> rows;
            const float gap = 0.003f * k;
            // A per-vertex frame along the edge chain (base point, outward direction in the
            // surface, normal, band width), smoothed along the chain: the cut edge zigzags across
            // the triangles, and the collar must not.
            std::unordered_map<std::uint32_t, std::uint32_t> slot;
            std::vector<std::uint32_t> verts;
            for (const DirEdge& e : edges)
                for (const std::uint32_t v : {e.a, e.b})
                    if (slot.emplace(v, std::uint32_t(verts.size())).second) verts.push_back(v);
            const std::size_t ne = verts.size();
            std::vector<std::vector<std::uint32_t>> nb(ne);
            for (const DirEdge& e : edges) nb[slot[e.a]].push_back(slot[e.b]), nb[slot[e.b]].push_back(slot[e.a]);
            std::vector<Vec3> B(ne), D(ne), Nn(ne);
            std::vector<float> Wd(ne);
            for (std::size_t i = 0; i < ne; ++i) {
                const std::uint32_t v = verts[i];
                const Vec3 n = unit_or(N0[v], Vec3{0, 0, 1});
                Vec3 d = P[v] - ring[v] * (1.0f / float(std::max(ring_n[v], 1)));
                B[i] = P[v], Nn[i] = n, D[i] = unit_or(d - n * math::dot(d, n), Vec3{0, 1, 0});
                Wd[i] = f.collar * smooth01(break_y, break_y + 0.10f * k, m.v[v].c.y);
            }
            for (int it = 0; it < 12; ++it) {
                std::vector<Vec3> B2 = B, D2 = D, N2 = Nn;
                std::vector<float> W2 = Wd;
                for (std::size_t i = 0; i < ne; ++i) {
                    if (nb[i].empty()) continue;
                    Vec3 b{}, d{}, n{};
                    float w = 0;
                    for (const std::uint32_t j : nb[i]) b = b + B[j], d = d + D[j], n = n + Nn[j], w += Wd[j];
                    const float inv = 1.0f / float(nb[i].size());
                    B2[i] = B[i] * 0.5f + b * (0.5f * inv), D2[i] = D[i] + d * inv, N2[i] = Nn[i] + n * inv;
                    W2[i] = Wd[i] * 0.5f + w * (0.5f * inv);
                }
                B = B2, Wd = W2;
                for (std::size_t i = 0; i < ne; ++i) {
                    Nn[i] = unit_or(N2[i], Nn[i]);
                    D[i] = unit_or(D2[i] - Nn[i] * math::dot(D2[i], Nn[i]), D[i]);
                }
            }
            for (std::size_t i = 0; i < ne; ++i) {
                const std::uint32_t v = verts[i];
                const Vec3 n = Nn[i], d = D[i];
                const float w = Wd[i];
                const float stand = std::min(0.35f * w, 0.02f * k);
                std::array<std::uint32_t, kRows + 1> r{};
                r[0] = add_vertex(m.v[v], B[i] + d * (0.4f * stand) + n * (0.3f * gap), n);
                const Vec3 top = B[i] + d * stand + n * (0.6f * gap);
                r[1] = add_vertex(m.v[v], top, d);
                r[2] = add_vertex(m.v[v], top + n * (0.4f * gap), d);
                for (int j = 3; j <= kRows; ++j) {
                    const float t = float(j - 2) / float(kRows - 2);
                    Vec3 q = top + n * gap - d * (t * w);
                    Vec3 nn{};
                    const float sd = shell.side(q, &nn);
                    if (sd < gap) q = q + nn * (gap - sd);
                    r[std::size_t(j)] = add_vertex(m.v[v], q, n);
                }
                rows.emplace(v, r);
            }
            for (const DirEdge& e : edges) {
                const auto& ra = rows.at(e.a);
                const auto& rb = rows.at(e.b);
                const auto quad = [&](std::uint32_t a0, std::uint32_t b0, std::uint32_t a1, std::uint32_t b1, bool flip) {
                    if (!flip) m.t.push_back({{b0, a0, a1}, e.label}), m.t.push_back({{b0, a1, b1}, e.label});
                    else m.t.push_back({{a0, b0, a1}, e.label}), m.t.push_back({{a1, b0, b1}, e.label});
                };
                quad(e.a, e.b, ra[0], rb[0], false);
                quad(ra[0], rb[0], ra[1], rb[1], false);
                for (int i = 2; i < kRows; ++i) quad(ra[std::size_t(i)], rb[std::size_t(i)], ra[std::size_t(i + 1)], rb[std::size_t(i + 1)], true);
            }
            nv = m.v.size();
            st.collar_edges += std::uint32_t(edges.size());
            edge_use.clear();
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    ++edge_use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
                }
            std::fill(boundary.begin(), boundary.end(), 0);
            for (const auto& [kk, cnt] : edge_use)
                if (cnt == 1) boundary[std::size_t(kk >> 32)] = boundary[std::size_t(kk & 0xffffffffu)] = 1;
        }
        // Skirts, dresses and robes: the hanging tube (ADR-2430). Rings from the waist (or, over
        // a bodice, from just above the hip joint) down to the hem, each round the 2D convex hull
        // of the body (and the garments worn under it) at that height, so it bridges the gap
        // between the legs; the radius never shrinks going down and widens by `flare`. The front
        // follows the thighs (lying over the lap when seated), the back stays with the pelvis,
        // and the sides blend, so walking opens the hem without tearing it.
        if (tc.on) {
            const float k = L.U / 0.59f, U = L.U;
            const float len = std::clamp(o.length, 0.5f, 1.5f);
            const float ankle_y = 0.5f * (L.ankle[0].y + L.ankle[1].y);
            const float t_hem = o.hem ? std::clamp(*o.hem, 0.1f, 1.0f) : std::clamp(tc.hem * len, 0.1f, 1.0f);
            const float flare = std::clamp(o.flare.value_or(tc.flare), 0.0f, 0.6f) * std::clamp(o.fit, 0.5f, 2.0f);
            const float y_top = L.hips_y + (cut.kind == Kind::Skirt && o.neck ? std::clamp(*o.neck, -0.25f, 0.3f) : tc.top) * U;
            const float y_hem = L.hips_y - t_hem * (L.hips_y - ankle_y);
            const float cx = L.hips.x, cz = L.hips.z;
            const int side_l = L.knee[0].x >= L.hips.x ? 1 : -1; // +x side of the left leg
            // Pleats (ADR-2631): eight columns per pleat, so each fold has a sloped face and a sharp return.
            const int n_pleats = o.pleats && *o.pleats >= 0.5f ? int(std::lround(std::clamp(*o.pleats, 8.0f, 64.0f))) : 0; // ADR-2662: 0 is plain
            const int M = n_pleats > 0 ? std::max(72, n_pleats * 8) : 72;
            const int R = std::max(3, int(std::ceil((y_top - y_hem) / (0.015f * k))) + 1);
            // Points to wrap: skin (not arms or hands) and garments already on, binned by height.
            const float band = 0.6f * (y_top - y_hem) / float(R - 1) + 0.004f;
            std::vector<std::vector<std::array<float, 2>>> slab(static_cast<std::size_t>(R));
            const auto bin = [&](Vec3 p) {
                if (p.y > y_top + band || p.y < y_hem - band) return;
                for (int r = 0; r < R; ++r) {
                    const float y = y_top - (y_top - y_hem) * float(r) / float(R - 1);
                    if (std::abs(p.y - y) <= band) slab[std::size_t(r)].push_back({p.x - cx, p.z - cz});
                }
            };
            for (const Point& p : S.pts)
                if (p.c.w_arm[0] + p.c.w_arm[1] + p.c.w_hand[0] + p.c.w_hand[1] < 0.3f) bin(p.p);
            for (const Vec3& p : worn_pts) bin(p);
            for (std::size_t i = 0; i < nv; ++i)
                if (m.v[i].c.w_arm[0] + m.v[i].c.w_arm[1] < 0.3f) bin(P[i]);
            // Radius of each ring's hull along M directions about the hip axis.
            std::vector<std::vector<float>> rad(static_cast<std::size_t>(R), std::vector<float>(std::size_t(M), 0.0f));
            for (int r = 0; r < R; ++r) {
                auto pts = slab[std::size_t(r)];
                std::sort(pts.begin(), pts.end());
                std::vector<std::array<float, 2>> h; // Andrew's monotone chain, CCW
                const auto cr = [](const std::array<float, 2>& o2, const std::array<float, 2>& a, const std::array<float, 2>& b) {
                    return (a[0] - o2[0]) * (b[1] - o2[1]) - (a[1] - o2[1]) * (b[0] - o2[0]);
                };
                for (int pass = 0; pass < 2; ++pass) {
                    const std::size_t base = h.size();
                    for (std::size_t q = 0; q < pts.size(); ++q) {
                        const auto& pt = pts[pass == 0 ? q : pts.size() - 1 - q];
                        while (h.size() >= base + 2 && cr(h[h.size() - 2], h.back(), pt) <= 0) h.pop_back();
                        h.push_back(pt);
                    }
                    if (!h.empty()) h.pop_back();
                }
                for (int j = 0; j < M; ++j) {
                    const float th = 2 * kPi * float(j) / float(M);
                    const float dx = std::cos(th), dz = std::sin(th);
                    float best = -1;
                    for (std::size_t e = 0; e < h.size(); ++e) {
                        const auto& a = h[e];
                        const auto& b = h[(e + 1) % h.size()];
                        const float ex = b[0] - a[0], ez = b[1] - a[1];
                        const float den = dx * ez - dz * ex;
                        if (std::abs(den) < 1e-9f) continue;
                        const float tt = (a[0] * ez - a[1] * ex) / den, ss = (a[0] * dz - a[1] * dx) / den;
                        if (tt > 0 && ss >= -1e-4f && ss <= 1 + 1e-4f) best = std::max(best, tt);
                    }
                    rad[std::size_t(r)][std::size_t(j)] = best;
                }
            }
            const float dy = (y_top - y_hem) / float(R - 1);
            for (int r = 0; r < R; ++r)
                for (int j = 0; j < M; ++j) {
                    float& v = rad[std::size_t(r)][std::size_t(j)];
                    if (v > 0) v += ease;
                    if (r > 0) v = std::max(v, rad[std::size_t(r - 1)][std::size_t(j)] + flare * dy);
                    if (v <= 0) v = 0.12f * k;
                }
            for (int pass = 0; pass < 6; ++pass) // round the hull's corners, never moving inward
                for (int r = 0; r < R; ++r) {
                    std::vector<float> nx(std::size_t(M), 0.0f);
                    for (int j = 0; j < M; ++j)
                        nx[std::size_t(j)] = std::max(rad[std::size_t(r)][std::size_t(j)],
                                                      0.25f * rad[std::size_t(r)][std::size_t((j + M - 1) % M)] + 0.5f * rad[std::size_t(r)][std::size_t(j)] +
                                                          0.25f * rad[std::size_t(r)][std::size_t((j + 1) % M)]);
                    rad[std::size_t(r)] = nx;
                }
            // Fold the pleats in: every radius only grows, so the inner folds still clear the body.
            // Knife pleats are a sawtooth (a sloped face out to the fold, then a sharp return under
            // the next pleat); box pleats a symmetric trapezoid. The top is stitched down (no fold
            // at the waistband), opening over the first 9 cm, and the pleats deepen a little
            // towards the hem as the flare gives them room.
            if (n_pleats > 0) {
                const float depth = std::clamp(o.pleat_depth.value_or(0.014f), 0.004f, 0.04f) * k;
                const bool box_p = o.box.value_or(0.0f) > 0.5f;
                const int per = M / n_pleats;
                for (int r = 0; r < R; ++r) {
                    const float drop = dy * float(r);
                    const float open = smooth01(0.0f, 0.09f * k, drop) * (1.0f + 0.4f * drop / std::max(y_top - y_hem, 1e-3f));
                    for (int j = 0; j < M; ++j) {
                        const int q = j % per;
                        float prof;
                        if (box_p) {
                            const float t = float(q) / float(per);
                            prof = std::clamp(std::min(t, 1.0f - t) * 5.0f, 0.0f, 1.0f);
                        } else {
                            prof = float(q) / float(per - 1);
                        }
                        rad[std::size_t(r)][std::size_t(j)] += depth * open * prof;
                    }
                }
                st.pleats += std::uint32_t(n_pleats);
            }
            const auto radius_at = [&](int r, float th) {
                float u = th / (2 * kPi) * float(M);
                u -= std::floor(u / float(M)) * float(M);
                const int j0 = int(u) % M, j1 = (j0 + 1) % M;
                const float t = u - std::floor(u);
                return rad[std::size_t(r)][std::size_t(j0)] * (1 - t) + rad[std::size_t(r)][std::size_t(j1)] * t;
            };
            // Robes: an open front of half-width `open` at the waist, wider towards the hem,
            // closed round a belt worn with it.
            float belt_y = 1e9f;
            for (const GarmentOptions& b : items)
                if (b.type == Garment::Belt) belt_y = L.hips_y + std::clamp(b.at.value_or(0.0f), -0.5f, 1.2f) * U;
            const float open_w = o.type == Garment::Robe && o.open ? std::clamp(*o.open, 0.0f, 0.25f) : 0.0f;
            const auto gap_at = [&](float y) {
                if (open_w <= 0) return 0.0f;
                const float t = (y_top - y) / std::max(y_top - y_hem, 1e-3f);
                return open_w * (1 + t) * (belt_y < 1e8f ? smooth01(0.03f * U, 0.25f * U, std::abs(y - belt_y)) : 1.0f);
            };
            bool closed = open_w <= 0;
            const int cols = closed ? M : M + 1;
            // Joint weights: the skin nearest the top ring (the waistband), and for the rest a blend
            // of the nearest skin of each leg, split left/right across the front and back.
            const auto nearest_skin = [&](Vec3 q, int leg) {
                std::size_t best = 0;
                float bd = 1e30f;
                for (std::size_t i = 0; i < S.pts.size(); ++i) {
                    if (leg >= 0 && S.pts[i].c.w_leg[std::size_t(leg)] < 0.5f) continue;
                    const float d = math::dot(S.pts[i].p - q, S.pts[i].p - q);
                    if (d < bd) bd = d, best = i;
                }
                return std::pair{best, std::sqrt(bd)};
            };
            const int jul[2] = {jindex(body, "UpperLeg.L"), jindex(body, "UpperLeg.R")};
            std::vector<std::size_t> top_src(std::size_t(M), 0);
            for (int j = 0; j < M; ++j) {
                const float th = 2 * kPi * float(j) / float(M), r0 = rad[0][std::size_t(j)];
                top_src[std::size_t(j)] = nearest_skin({cx + r0 * std::cos(th), y_top, cz + r0 * std::sin(th)}, -1).first;
            }
            const std::uint32_t first = std::uint32_t(m.v.size());
            std::vector<char> pinned; // on the skin: keeps its weights in the solve below
            for (int r = 0; r < R; ++r) {
                const float y = y_top - dy * float(r);
                const float g = gap_at(y);
                const float r_front = radius_at(r, 0.5f * kPi);
                const float alpha = g > 0 ? std::asin(std::clamp(g / std::max(r_front, 1e-3f), 0.0f, 0.95f)) : 0.0f;
                for (int j = 0; j < cols; ++j) {
                    const float th = closed ? 2 * kPi * float(j) / float(M) : 0.5f * kPi + alpha + (2 * kPi - 2 * alpha) * float(j) / float(M);
                    const float rr = radius_at(r, th);
                    const Vec3 dir{std::cos(th), 0, std::sin(th)};
                    const Vec3 q{cx + rr * dir.x, y, cz + rr * dir.z};
                    int jt = int(std::lround(th / (2 * kPi) * float(M))) % M;
                    if (jt < 0) jt += M;
                    const Point& top = S.pts[top_src[std::size_t(jt)]];
                    const auto [ns, nd] = nearest_skin(q, -1);
                    GVert gv;
                    gv.p = q, gv.n = dir, gv.c = S.pts[ns].c, gv.c.y = y;
                    // Leg share, the same all the way down each column below a long ramp from the
                    // waistband (LBS stretches cloth wherever weights change far from the hip joint):
                    // nearly all of it at the front (lying over the lap when seated), half at the back
                    // (the legs swing through it in a stride). Left and right split across the whole
                    // front and back, so a stride opens the hem gradually instead of tearing it.
                    const float fr = dir.z;
                    const float a = 0.50f + 0.45f * smooth01(-0.5f, 0.6f, fr);
                    // Near the waist the tube lies on the skin and takes its weights; from the hip joint
                    // down it fades to the column's weight over a quarter of the torso.
                    const float sl = std::clamp(0.5f + 0.5f * float(side_l) * dir.x, 0.0f, 1.0f);
                    // Wherever it hangs within a few centimetres of a leg (the thigh fronts, the calves at a
                    // long hem) it follows that skin too.
                    const float ramp = smooth01(L.hips_y, L.hips_y - 0.25f * U, y) * smooth01(0.035f * k, 0.07f * k, nd);
                    // Below the crotch the skin followed is both legs' nearest skin, split like the legs,
                    // so the centre front and back do not jump from one leg to the other.
                    std::array<float, kJ> wn = S.pts[ns].w;
                    if (const float below = smooth01(L.hips_y - 0.10f * U, L.hips_y - 0.20f * U, y); below > 0) {
                        const Point& pl = S.pts[nearest_skin(q, 0).first];
                        const Point& pr = S.pts[nearest_skin(q, 1).first];
                        for (std::size_t q2 = 0; q2 < kJ; ++q2) wn[q2] += below * (sl * pl.w[q2] + (1 - sl) * pr.w[q2] - wn[q2]);
                    }
                    for (std::size_t q2 = 0; q2 < kJ; ++q2) gv.w[q2] = wn[q2] * (1 - ramp) + top.w[q2] * (1 - a) * ramp;
                    for (int sd = 0; sd < 2; ++sd)
                        if (jul[sd] >= 0 && std::size_t(jul[sd]) < kJ) gv.w[std::size_t(jul[sd])] += a * ramp * (sd == 0 ? sl : 1 - sl);
                    // Pose correctives (ADR-1701) only where the tube lies on the skin it follows (the
                    // waistband): elsewhere a knee or hip corrective would pull the hanging cloth.
                    gv.src = nd < 0.03f * k && ramp < 0.3f ? std::array<std::uint32_t, 3>{std::uint32_t(ns), std::uint32_t(ns), std::uint32_t(ns)}
                                                        : std::array<std::uint32_t, 3>{~0u, ~0u, ~0u};
                    pinned.push_back(r == 0 || nd < 0.035f * k ? 1 : 0);
                    m.v.push_back(gv);
                    P.push_back(q), N0.push_back(dir), lift.push_back(0), boundary.push_back(0);
                }
            }
            // Harmonic weights: where the tube touches the skin (the waistband, thigh fronts, calves
            // under a long hem) it keeps the weights above; everywhere else they relax to the
            // smoothest field between those, which is what keeps LBS from stretching the cloth.
            {
                const auto id = [&](int r, int j) { return first + std::size_t(r * cols + j); };
                constexpr float kPrior = 0.12f; // pull towards each vertex's own weights (a screened solve)
                std::vector<std::array<float, kJ>> nw(std::size_t(R * cols)), w0(std::size_t(R * cols));
                for (int r = 0; r < R; ++r)
                    for (int j = 0; j < cols; ++j) w0[std::size_t(r * cols + j)] = m.v[id(r, j)].w;
                for (int it = 0; it < 300; ++it) {
                    for (int r = 0; r < R; ++r)
                        for (int j = 0; j < cols; ++j) {
                            const std::size_t i = std::size_t(r * cols + j);
                            if (pinned[i]) {
                                nw[i] = m.v[id(r, j)].w;
                                continue;
                            }
                            const int jl = closed ? (j + M - 1) % M : std::max(j - 1, 0), jr = closed ? (j + 1) % M : std::min(j + 1, cols - 1);
                            const std::size_t n4[4] = {id(std::max(r - 1, 0), j), id(std::min(r + 1, R - 1), j), id(r, jl), id(r, jr)};
                            for (std::size_t q2 = 0; q2 < kJ; ++q2)
                                nw[i][q2] = (1 - kPrior) * 0.25f * (m.v[n4[0]].w[q2] + m.v[n4[1]].w[q2] + m.v[n4[2]].w[q2] + m.v[n4[3]].w[q2]) + kPrior * w0[i][q2];
                        }
                    for (int r = 0; r < R; ++r)
                        for (int j = 0; j < cols; ++j) m.v[id(r, j)].w = nw[std::size_t(r * cols + j)];
                }
            }
            for (int r = 0; r + 1 < R; ++r)
                for (int j = 0; j < M; ++j) {
                    const int j1 = closed ? (j + 1) % M : j + 1;
                    const std::uint32_t a = first + std::uint32_t(r * cols + j), b = first + std::uint32_t(r * cols + j1);
                    const std::uint32_t c = first + std::uint32_t((r + 1) * cols + j), d = first + std::uint32_t((r + 1) * cols + j1);
                    m.t.push_back({{a, b, c}, 0}), m.t.push_back({{b, d, c}, 0});
                }
            nv = m.v.size();
            edge_use.clear();
            for (const GTri& t : m.t)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    ++edge_use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)];
                }
            boundary.assign(nv, 0);
            for (const auto& [kk, cnt] : edge_use)
                if (cnt == 1) boundary[std::size_t(kk >> 32)] = boundary[std::size_t(kk & 0xffffffffu)] = 1;
            st.long_hems += 1;
        }
        for (std::size_t i = 0; i < nv; ++i) {
            if (cut.kind == Kind::Shoes && m.v[i].c.y < sole_top) continue;
            const float d = skin_grid.side(P[i]);
            st.min_clearance_mm = std::min(st.min_clearance_mm, d * 1000.0f);
            ++st.checked;
            if (d < 0) ++st.inside; // in a skin fold (armpit, crotch), where skin is hidden anyway
        }

        // Normals of the final shell.
        std::vector<Vec3> N(nv, Vec3{});
        for (const GTri& t : m.t) {
            const Vec3 fn = math::cross(P[t.v[1]] - P[t.v[0]], P[t.v[2]] - P[t.v[0]]);
            for (const std::uint32_t v : t.v) N[v] = N[v] + fn;
        }
        for (std::size_t i = 0; i < nv; ++i) N[i] = unit_or(N[i], N0[i]);

        // Armpit weights (ADR-1702). The fit lifts fabric off the skin it was cut from to bridge
        // the armpit, so neighbouring vertices of the bridge carry the weights of different sides
        // of the crease (the chest wall, the inside of the arm) and tear apart into spikes when the
        // arm is raised. Around each armpit the weights are diffused over the garment's own mesh,
        // fading out within a hand's breadth, so the bridge deforms as one piece of cloth.
        {
            const float k = L.U / 0.59f, reach = 0.10f * k;
            const std::array<Vec3, 2> pit = {L.arm[0].p[0] - Vec3{0, 0.13f * k, 0}, L.arm[1].p[0] - Vec3{0, 0.13f * k, 0}};
            std::vector<float> gate(nv, 0.0f);
            bool any = false;
            for (std::size_t i = 0; i < nv; ++i) {
                for (const Vec3& c : pit) gate[i] = std::max(gate[i], 1.0f - smooth01(0.6f * reach, reach, math::length(P[i] - c)));
                any = any || gate[i] > 0;
            }
            if (any) {
                std::vector<std::vector<std::uint32_t>> nbr(nv);
                for (const GTri& t : m.t)
                    for (int e = 0; e < 3; ++e) {
                        const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                        nbr[a].push_back(b), nbr[b].push_back(a);
                    }
                std::vector<std::array<float, kJ>> nw(nv);
                for (int it = 0; it < 40; ++it) {
                    for (std::size_t i = 0; i < nv; ++i) {
                        nw[i] = m.v[i].w;
                        if (gate[i] <= 0 || nbr[i].empty()) continue;
                        std::array<float, kJ> avg{};
                        for (const std::uint32_t j : nbr[i])
                            for (std::size_t q = 0; q < kJ; ++q) avg[q] += m.v[j].w[q];
                        const float inv = 1.0f / float(nbr[i].size());
                        for (std::size_t q = 0; q < kJ; ++q) nw[i][q] = m.v[i].w[q] + (avg[q] * inv - m.v[i].w[q]) * 0.5f * gate[i];
                    }
                    for (std::size_t i = 0; i < nv; ++i) m.v[i].w = nw[i];
                }
            }
        }

        // 5. Hem facing band: within 15 mm (along the surface) of an opening.
        std::vector<float> dist(nv, 1e9f);
        {
            using Q = std::pair<float, std::uint32_t>;
            std::priority_queue<Q, std::vector<Q>, std::greater<>> q;
            for (std::uint32_t i = 0; i < nv; ++i)
                if (boundary[i]) dist[i] = 0, q.push({0.0f, i});
            std::vector<std::vector<std::uint32_t>> full(nv);
            for (const auto& [k, n] : edge_use) {
                const auto a = std::uint32_t(k >> 32), b = std::uint32_t(k & 0xffffffffu);
                full[a].push_back(b), full[b].push_back(a);
            }
            while (!q.empty()) {
                const auto [d, i] = q.top();
                q.pop();
                if (d > dist[i] || d > 0.02f) continue;
                for (const std::uint32_t j : full[i]) {
                    const float nd = d + math::length(P[j] - P[i]);
                    if (nd < dist[j]) dist[j] = nd, q.push({nd, j});
                }
            }
        }
        const float band = 0.015f;

        // 6. UVs per chart; render vertices keyed by (vertex, chart, wrap, inner).
        const auto chart_of = [](int label) {
            if (label & 16) return 7;                // sole
            if (label & 1) return 1;                 // left arm
            if (label & 2) return 2;                 // right arm
            if (label & 4) return 3;                 // left leg
            if (label & 8) return 4;                 // right leg
            return 0;                                // torso
        };
        const float torso_cz = (L.hips.z + L.chest.z) * 0.5f;
        const auto cyl = [&](int chart, const GVert& g, Vec3 p) -> std::array<float, 2> {
            if (chart == 7) // tread planar; welt and sidewall wrap around the foot
                return std::abs(g.n.y) > 0.7f ? std::array<float, 2>{p.x / kTile, p.z / kTile}
                                              : std::array<float, 2>{(p.x + p.z) / kTile, p.y / kTile};
            if (chart == 0) {
                const float dx = p.x, dz = p.z - torso_cz;
                const float th = std::atan2(dz, dx); // seam at -x: the right side seam
                return {th * std::max(std::hypot(dx, dz), 0.05f) / kTile, p.y / kTile};
            }
            const bool arm = chart <= 2;
            const std::size_t side = std::size_t(arm ? chart - 1 : chart - 3);
            const Chain& c = arm ? L.arm[side] : L.leg[side];
            int seg = 0;
            const float s = project(c, g.p, &seg);
            const Vec3 a = c.p[std::size_t(seg)], ax = unit_or(c.p[std::size_t(seg + 1)] - a, Vec3{0, -1, 0});
            // Seam toward the body's midline (underarm / inseam): e1 points away from it.
            const Vec3 out_dir{side == 0 ? 1.0f : -1.0f, 0, 0};
            const Vec3 e1 = unit_or(out_dir - ax * math::dot(out_dir, ax), Vec3{0, 0, 1}), e2 = math::cross(ax, e1);
            const Vec3 d = p - a;
            const float th = std::atan2(math::dot(d, e2), math::dot(d, e1));
            const float r = math::length(d - ax * math::dot(d, ax));
            return {th * std::max(r, 0.02f) / kTile, -s / kTile};
        };
        BodyPart part, sole;
        part.name = "cloth_" + std::string(gi.name);
        {
            int same = 0; // belts and straps may be worn more than once: cloth_belt, cloth_belt_2, ...
            for (std::size_t q = first_new_part; q < body.parts.size(); ++q)
                if (body.parts[q].name == part.name || body.parts[q].name.starts_with(part.name + "_")) ++same;
            if (same > 0) part.name += "_" + std::to_string(same + 1);
        }
        part.base_color = {color[0], color[1], color[2], 1.0f};
        // Garment roughness multiplies the fabric map (glTF roughnessFactor); gloss lowers it.
        part.roughness = 1.0f - 0.8f * std::clamp(o.gloss.value_or(0.0f), 0.0f, 1.0f);
        part.open = true;
        sole = part;
        sole.name = part.name + "_sole";
        sole.base_color = {0.92f, 0.91f, 0.88f, 1.0f};
        if (o.type == Garment::Boots) sole.base_color = {0.05f, 0.045f, 0.04f, 1.0f};
        if (o.type == Garment::Sneakers) sole.base_color = {0.93f, 0.92f, 0.90f, 1.0f};
        sole.roughness = 1.0f;
        std::unordered_map<std::uint64_t, std::uint32_t> rv;
        std::vector<std::uint32_t> idx_main, idx_sole;
        const auto emit_vertex = [&](std::uint32_t v, int chart, bool wrap, bool inner) {
            const std::uint64_t k = std::uint64_t(v) << 8 | std::uint64_t(chart) << 2 | (wrap ? 2u : 0u) | (inner ? 1u : 0u);
            const auto it = rv.find(k);
            if (it != rv.end()) return it->second;
            const GVert& g = m.v[v];
            const Vec3 p = inner ? P[v] - N[v] * thick : P[v];
            std::array<float, 2> uv = cyl(chart, g, g.p);
            if (wrap) uv[0] += 2.0f * kPi * std::max(std::hypot(g.p.x, g.p.z - torso_cz), 0.05f) / kTile * (chart == 0 ? 1.0f : 0.0f);
            const auto id = std::uint32_t(body.positions.size());
            body.positions.push_back(p);
            body.normals.push_back(inner ? N[v] * -1.0f : N[v]);
            body.uvs.push_back(uv);
            // Skin weights: the four heaviest of the interpolated set, renormalised.
            std::array<std::pair<float, std::uint8_t>, 4> top{};
            for (std::size_t j = 0; j < kJ; ++j) {
                const float w = g.w[j];
                if (w <= top[3].first) continue;
                top[3] = {w, std::uint8_t(j)};
                std::sort(top.begin(), top.end(), [](auto a, auto b) { return a.first > b.first; });
            }
            float sum = 0;
            for (const auto& [w, j] : top) sum += w;
            SkinJoints js{};
            SkinWeights ws{};
            for (std::size_t q = 0; q < 4; ++q) {
                js[q] = top[q].first > 0 ? top[q].second : 0;
                ws[q] = sum > 0 ? top[q].first / sum : (q == 0 ? 1.0f : 0.0f);
            }
            body.skin_joints.push_back(js);
            body.skin_weights.push_back(ws);
            body.corrective_source.push_back(source_of(g));
            rv.emplace(k, id);
            return id;
        };
        for (const GTri& t : m.t) {
            const int chart = chart_of(t.label);
            bool wrap_tri = false;
            std::array<bool, 3> wrap{};
            if (chart == 0 || (chart >= 1 && chart <= 4)) {
                // A triangle straddling the cylinder seam takes the far copy of its negative-angle vertices.
                std::array<float, 3> u{};
                for (int k = 0; k < 3; ++k) u[std::size_t(k)] = cyl(chart, m.v[t.v[std::size_t(k)]], m.v[t.v[std::size_t(k)]].p)[0];
                const float span = *std::max_element(u.begin(), u.end()) - *std::min_element(u.begin(), u.end());
                if (span > 0.06f / kTile) {
                    wrap_tri = true;
                    for (int k = 0; k < 3; ++k) wrap[std::size_t(k)] = u[std::size_t(k)] < 0;
                }
            }
            std::array<std::uint32_t, 3> o3{}, i3{};
            for (int k = 0; k < 3; ++k) {
                const bool w = wrap_tri && wrap[std::size_t(k)];
                o3[std::size_t(k)] = emit_vertex(t.v[std::size_t(k)], chart, w && chart == 0, false);
                if (w && chart != 0) { // limb seams: shift u by the local circumference
                    const GVert& g = m.v[t.v[std::size_t(k)]];
                    const bool arm = chart <= 2;
                    const std::size_t side = std::size_t(arm ? chart - 1 : chart - 3);
                    const Chain& c = arm ? L.arm[side] : L.leg[side];
                    int seg = 0;
                    (void)project(c, g.p, &seg);
                    const Vec3 a = c.p[std::size_t(seg)], ax = unit_or(c.p[std::size_t(seg + 1)] - a, Vec3{0, -1, 0});
                    const Vec3 d = g.p - a;
                    const float r = std::max(math::length(d - ax * math::dot(d, ax)), 0.02f);
                    const std::uint64_t key = std::uint64_t(t.v[std::size_t(k)]) << 8 | std::uint64_t(chart) << 2 | 2u;
                    auto it = rv.find(key);
                    if (it == rv.end()) {
                        const std::uint32_t base = o3[std::size_t(k)];
                        const auto id = std::uint32_t(body.positions.size());
                        body.positions.push_back(body.positions[base]);
                        body.normals.push_back(body.normals[base]);
                        body.uvs.push_back({body.uvs[base][0] + 2.0f * kPi * r / kTile, body.uvs[base][1]});
                        body.skin_joints.push_back(body.skin_joints[base]);
                        body.skin_weights.push_back(body.skin_weights[base]);
                        body.corrective_source.push_back(body.corrective_source[base]);
                        it = rv.emplace(key, id).first;
                    }
                    o3[std::size_t(k)] = it->second;
                }
            }
            std::vector<std::uint32_t>& out = chart == 7 ? idx_sole : idx_main;
            out.insert(out.end(), {o3[0], o3[1], o3[2]});
            // Inner hem facing, reversed.
            if (dist[t.v[0]] < band && dist[t.v[1]] < band && dist[t.v[2]] < band && chart != 7) {
                for (int k = 0; k < 3; ++k) {
                    const std::uint32_t base = o3[std::size_t(k)];
                    const std::uint64_t key = std::uint64_t(base) << 1 | 1u;
                    auto it = rv.find(key | (std::uint64_t(1) << 63));
                    if (it == rv.end()) {
                        const auto id = std::uint32_t(body.positions.size());
                        body.positions.push_back(body.positions[base] - body.normals[base] * thick);
                        body.normals.push_back(body.normals[base] * -1.0f);
                        body.uvs.push_back(body.uvs[base]);
                        body.skin_joints.push_back(body.skin_joints[base]);
                        body.skin_weights.push_back(body.skin_weights[base]);
                        body.corrective_source.push_back(body.corrective_source[base]);
                        it = rv.emplace(key | (std::uint64_t(1) << 63), id).first;
                    }
                    i3[std::size_t(k)] = it->second;
                }
                out.insert(out.end(), {i3[0], i3[2], i3[1]});
                // Rim along any boundary edge of this triangle.
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t a = t.v[std::size_t(e)], b = t.v[std::size_t((e + 1) % 3)];
                    if (edge_use[std::uint64_t(std::min(a, b)) << 32 | std::max(a, b)] != 1) continue;
                    const std::uint32_t oa = o3[std::size_t(e)], ob = o3[std::size_t((e + 1) % 3)];
                    const std::uint32_t ia = i3[std::size_t(e)], ib = i3[std::size_t((e + 1) % 3)];
                    out.insert(out.end(), {oa, ia, ib, oa, ib, ob});
                }
            }
        }
        // Register the outer shell as a collider for the garments worn over it.
        for (const GTri& t : m.t) worn.add(P[t.v[0]], P[t.v[1]], P[t.v[2]]);
        worn_pts.insert(worn_pts.end(), P.begin(), P.end());
        any_worn = true;

        const auto push_part = [&](BodyPart p, std::vector<std::uint32_t>& idx, Fabric fab) {
            if (idx.empty()) return;
            p.first_index = std::uint32_t(body.indices.size());
            p.index_count = std::uint32_t(idx.size());
            body.indices.insert(body.indices.end(), idx.begin(), idx.end());
            part_fabric.emplace_back(int(body.parts.size()), fab);
            body.parts.push_back(std::move(p));
            st.triangles += std::uint32_t(idx.size() / 3);
        };
        push_part(part, idx_main, fabric);
        push_part(sole, idx_sole, Fabric::Rubber);
        // Swept trims (ADR-2631): camisole spaghetti straps and bow, shoe laces. Each is a sweep of an
        // elliptical section along a centre line, capped at both ends, skinned per centre-line point.
        {
            const auto add_v = [&](Vec3 p, Vec3 n, std::array<float, 2> uv, const std::array<float, kJ>& w, std::uint32_t corr) {
                std::array<std::pair<float, std::uint8_t>, 4> top{};
                for (std::size_t j = 0; j < kJ; ++j) {
                    if (w[j] <= top[3].first) continue;
                    top[3] = {w[j], std::uint8_t(j)};
                    std::sort(top.begin(), top.end(), [](auto a, auto b) { return a.first > b.first; });
                }
                float sum = 0;
                for (const auto& [ww, j] : top) sum += ww;
                SkinJoints js{};
                SkinWeights ws{};
                for (std::size_t q = 0; q < top.size(); ++q) { // the 4 strongest of the 8 influences
                    js[q] = top[q].first > 0 ? top[q].second : 0;
                    ws[q] = sum > 0 ? top[q].first / sum : (q == 0 ? 1.0f : 0.0f);
                }
                const auto id = std::uint32_t(body.positions.size());
                body.positions.push_back(p);
                body.normals.push_back(n);
                body.uvs.push_back(uv);
                body.skin_joints.push_back(js);
                body.skin_weights.push_back(ws);
                body.corrective_source.push_back(corr);
                return id;
            };
            struct SweepPt {
                Vec3 p, n;        // centre and the section's thin axis (away from the surface)
                float a, b;       // half width (across) and half thickness (along n)
                const std::array<float, kJ>* w;
                std::uint32_t corr;
            };
            const auto sweep = [&](std::vector<std::uint32_t>& idx, const std::vector<SweepPt>& pts, int sides) {
                const std::size_t np = pts.size();
                if (np < 2) return;
                const auto base = std::uint32_t(body.positions.size());
                float arc = 0;
                for (std::size_t i = 0; i < np; ++i) {
                    if (i > 0) arc += math::length(pts[i].p - pts[i - 1].p);
                    const Vec3 tg = unit_or(pts[std::min(i + 1, np - 1)].p - pts[i > 0 ? i - 1 : 0].p, Vec3{1, 0, 0});
                    const Vec3 across = unit_or(math::cross(tg, pts[i].n), Vec3{1, 0, 0});
                    const Vec3 nn = unit_or(math::cross(across, tg), pts[i].n);
                    const float a = std::max(pts[i].a, 1e-4f), b = std::max(pts[i].b, 1e-4f);
                    for (int k = 0; k < sides; ++k) {
                        const float th = 2 * kPi * float(k) / float(sides);
                        const float c = std::cos(th), s = std::sin(th);
                        add_v(pts[i].p + across * (a * c) + nn * (b * s), unit_or(across * (c / a) + nn * (s / b), nn),
                              {float(k) / float(sides) * 2.0f * (a + b) / kTile, arc / kTile}, *pts[i].w, pts[i].corr);
                    }
                }
                for (std::size_t i = 0; i + 1 < np; ++i) {
                    const auto r0 = base + std::uint32_t(i * std::size_t(sides)), r1 = r0 + std::uint32_t(sides);
                    for (int k = 0; k < sides; ++k) {
                        const auto k0 = std::uint32_t(k), k1 = std::uint32_t((k + 1) % sides);
                        idx.insert(idx.end(), {r0 + k0, r1 + k0, r1 + k1, r0 + k0, r1 + k1, r0 + k1});
                    }
                }
                for (const std::size_t e : {std::size_t(0), np - 1}) { // caps
                    const Vec3 tg = unit_or(pts[e].p - pts[e == 0 ? 1 : np - 2].p, Vec3{1, 0, 0});
                    const auto c = add_v(pts[e].p + tg * (0.3f * std::min(pts[e].a, pts[e].b)), tg, {0, 0}, *pts[e].w, pts[e].corr);
                    const auto r = base + std::uint32_t(e * std::size_t(sides));
                    for (int k = 0; k < sides; ++k) {
                        const auto k0 = r + std::uint32_t(k), k1 = r + std::uint32_t((k + 1) % sides);
                        if (e == 0) idx.insert(idx.end(), {k1, k0, c});
                        else idx.insert(idx.end(), {k0, k1, c});
                    }
                }
            };
            // A spindle (a puffed ribbon fold, pinched at both ends) from a to b, its width in the
            // plane of `face_n`'s normal: bow loops and tails.
            const auto spindle = [&](std::vector<std::uint32_t>& idx, Vec3 a, Vec3 b, Vec3 face_n, float wide, float thin, float skew,
                                     const std::array<float, kJ>& w, std::uint32_t corr) {
                std::vector<SweepPt> pts;
                constexpr int kN = 10;
                for (int i = 0; i <= kN; ++i) {
                    const float u = float(i) / float(kN);
                    const float pr = std::pow(std::max(0.0f, std::sin(kPi * std::pow(u, skew))), 0.6f); // sin(pi) < 0 in float
                    pts.push_back({a + (b - a) * u, face_n, std::max(wide * pr, 0.12f * wide), std::max(thin * pr, 0.25f * thin), &w, corr});
                }
                sweep(idx, pts, 10);
            };
            const auto nearest_skin_pt = [&](Vec3 q) {
                std::size_t best = 0;
                float bd = 1e30f;
                for (std::size_t i = 0; i < S.pts.size(); ++i) {
                    const float d = math::dot(S.pts[i].p - q, S.pts[i].p - q);
                    if (d < bd) bd = d, best = i;
                }
                return best;
            };
            const float k = L.U / 0.59f;
            const Vec3 up{0, 1, 0};
            TriGrid shell_grid(0.012f);
            for (const GTri& t : m.t) shell_grid.add(P[t.v[0]], P[t.v[1]], P[t.v[2]]);
            const auto clear_shell = [&](Vec3 q, float r) {
                for (int it = 0; it < 3; ++it) {
                    Vec3 nn{};
                    const float sd = shell_grid.side(q, &nn);
                    if (sd >= r) break;
                    q = q + nn * (r - sd);
                }
                return q;
            };
            if (f.cami) {
                // Straps: the outer contour of the skin in the sagittal plane at each strap's x, from the
                // front edge over the shoulder to the back edge, bridging the hollow above the collarbone.
                std::vector<std::uint32_t> idx_st;
                const float half_w = 0.5f * std::clamp(o.strap.value_or(0.006f), 0.003f, 0.03f) * k, half_t = 0.0007f;
                const float yc = L.neck_y - 0.13f * k, zc = L.neck.z;
                constexpr int NB = 72;
                const float ph0 = -0.3f * kPi, ph1 = 1.4f * kPi;
                for (int sd = -1; sd <= 1; sd += 2) {
                    const float sx = L.neck.x + float(sd) * f.strap_x;
                    std::array<float, NB> rad{};
                    rad.fill(-1.0f);
                    for (const Point& pt : S.pts) {
                        if (std::abs(pt.p.x - sx) > 0.012f * k || pt.c.w_arm[0] + pt.c.w_arm[1] > 0.3f || pt.c.w_head > 0.3f) continue;
                        float ph = std::atan2(pt.p.y - yc, pt.p.z - zc);
                        if (ph < -0.5f * kPi) ph += 2 * kPi;
                        const int b = int(std::floor((ph - ph0) / (ph1 - ph0) * float(NB)));
                        if (b < 0 || b >= NB) continue;
                        rad[std::size_t(b)] = std::max(rad[std::size_t(b)], std::hypot(pt.p.y - yc, pt.p.z - zc));
                    }
                    { // The skin is sparse over the back: bridge gaps of up to 10 bins linearly.
                        int last = -1;
                        for (int b = 0; b < NB; ++b) {
                            if (rad[std::size_t(b)] <= 0) continue;
                            if (last >= 0 && b - last > 1 && b - last <= 10)
                                for (int q = last + 1; q < b; ++q)
                                    rad[std::size_t(q)] = rad[std::size_t(last)] + (rad[std::size_t(b)] - rad[std::size_t(last)]) * float(q - last) / float(b - last);
                            last = b;
                        }
                    }
                    for (int pass = 0; pass < 4; ++pass) // round over hollows (never inward)
                        for (int b = 1; b + 1 < NB; ++b) {
                            float& v = rad[std::size_t(b)];
                            const float l = rad[std::size_t(b - 1)], r = rad[std::size_t(b + 1)];
                            if (l > 0 && r > 0) v = std::max(v, 0.5f * (l + r));
                        }
                    const auto at = [&](int b) {
                        const float ph = ph0 + (ph1 - ph0) * (float(b) + 0.5f) / float(NB);
                        const Vec3 d{0, std::sin(ph), std::cos(ph)};
                        return std::pair{Vec3{sx, yc, zc} + d * rad[std::size_t(b)], d};
                    };
                    const auto keep = [&](int b) {
                        if (rad[std::size_t(b)] <= 0) return false;
                        const auto [q, d] = at(b);
                        Coords c{};
                        c.neck_front = unit_or(Vec3{q.x - L.neck.x, 0, q.z - L.neck.z}, Vec3{0, 0, 1}).z;
                        c.x = q.x - L.neck.x;
                        return q.y > cami_edge(f, L, c) - 0.012f * k;
                    };
                    int top_b = NB / 2;
                    for (int b = 0; b < NB; ++b)
                        if (rad[std::size_t(b)] > 0 && at(b).first.y > at(top_b).first.y) top_b = b;
                    int b0 = top_b, b1 = top_b;
                    while (b0 > 0 && keep(b0 - 1)) --b0;
                    while (b1 + 1 < NB && keep(b1 + 1)) ++b1;
                    if (b1 - b0 < 4) continue;
                    std::vector<Vec3> line, dirs;
                    for (int b = b0; b <= b1; ++b) {
                        const auto [q, d] = at(b);
                        line.push_back(q + d * (ease + half_t + 0.0006f)), dirs.push_back(d);
                    }
                    for (int it = 0; it < 3; ++it) { // smooth the centre line, ends fixed
                        std::vector<Vec3> nl = line;
                        for (std::size_t i = 1; i + 1 < line.size(); ++i) {
                            const Vec3 avg = (line[i - 1] + line[i + 1]) * 0.5f;
                            nl[i] = line[i] + (avg - line[i]) * (math::dot(avg - line[i], dirs[i]) > 0 ? 0.5f : 0.2f);
                        }
                        line = nl;
                    }
                    std::vector<std::size_t> src(line.size());
                    std::vector<SweepPt> pts;
                    for (std::size_t i = 0; i < line.size(); ++i) {
                        const Vec3 q = clear_shell(line[i], half_t + 0.0006f);
                        src[i] = nearest_skin_pt(q);
                    }
                    for (std::size_t i = 0; i < line.size(); ++i) {
                        const Vec3 q = clear_shell(line[i], half_t + 0.0006f);
                        pts.push_back({q, dirs[i], half_w, half_t, &S.pts[src[i]].w, S.render_of.size() > src[i] ? S.render_of[src[i]] : ~0u});
                    }
                    sweep(idx_st, pts, 8);
                    ++st.straps;
                }
                BodyPart sp = part;
                sp.name = part.name + "_straps";
                push_part(sp, idx_st, fabric);
                // The bow at the centre front of the upper edge.
                if (const float bw = std::clamp(o.bow.value_or(0.028f), 0.0f, 0.08f) * k; bw > 0.004f) {
                    std::uint32_t v = ~0u;
                    float best = 1e9f;
                    for (std::uint32_t i = 0; i < std::uint32_t(nv); ++i) {
                        if (!boundary[i] || N[i].z < 0.4f || m.v[i].c.y < f.hem_y + 0.1f * k) continue;
                        const float sc = std::abs(P[i].x - L.neck.x) - 0.2f * P[i].z;
                        if (sc < best) best = sc, v = i;
                    }
                    if (v != ~0u) {
                        std::vector<std::uint32_t> idx_b;
                        const Vec3 n = unit_or(unit_or(N[v], Vec3{0, 0, 1}) + Vec3{0, 0, 1}, Vec3{0, 0, 1});
                        const Vec3 rt = unit_or(math::cross(up, n), Vec3{1, 0, 0}), up2 = math::cross(n, rt);
                        const float thin = 0.09f * bw;
                        const Vec3 q = P[v] - up2 * (0.12f * bw) + n * (thin + 0.0008f);
                        const auto& w = m.v[v].w;
                        const std::uint32_t corr = source_of(m.v[v]);
                        for (int sd = -1; sd <= 1; sd += 2) {
                            const float s = float(sd);
                            spindle(idx_b, q + rt * (0.03f * bw * s), q + rt * (0.5f * bw * s) + up2 * (0.07f * bw), n, 0.2f * bw, thin, 0.75f, w, corr);
                            spindle(idx_b, q, q + rt * (0.2f * bw * s) - up2 * (0.55f * bw), n, 0.07f * bw, 0.35f * thin, 1.0f, w, corr);
                        }
                        spindle(idx_b, q - rt * (0.06f * bw) + n * (0.3f * thin), q + rt * (0.06f * bw) + n * (0.3f * thin), n, 0.1f * bw, 1.2f * thin, 1.0f, w, corr);
                        BodyPart bp = part;
                        bp.name = part.name + "_bow";
                        push_part(bp, idx_b, fabric);
                        ++st.bows;
                    }
                }
            }
            if (cut.kind == Kind::Shoes && o.laces.value_or(o.type == Garment::Sneakers ? 1.0f : 0.0f) > 0.5f) {
                // Laces: eyelet pairs either side of the instep's crest from the toe box back to the collar,
                // criss-crossed, with a bow at the top row.
                std::vector<std::uint32_t> idx_l;
                const float r = 0.0014f * k;
                for (std::size_t s = 0; s < 2; ++s) {
                    const Vec3 A = L.ankle[s];
                    const Vec3 fv{L.toe[s].x - A.x, 0, L.toe[s].z - A.z};
                    const float D = math::length(fv);
                    if (D < 0.03f) continue;
                    const Vec3 fwd = fv * (1.0f / D), lat = unit_or(math::cross(up, fwd), Vec3{1, 0, 0});
                    constexpr int kRows = 6;
                    std::vector<std::array<Vec3, 2>> eye;
                    std::vector<std::uint32_t> eye_v;
                    for (int i = 0; i < kRows; ++i) {
                        const float d = D * (0.78f - 0.58f * float(i) / float(kRows - 1));
                        const float e = (0.010f + 0.004f * float(i) / float(kRows - 1)) * k;
                        std::array<Vec3, 2> pr{};
                        std::uint32_t vmid = ~0u;
                        bool ok = true;
                        for (int side = 0; side < 2 && ok; ++side) {
                            const float want = side == 0 ? -e : e;
                            std::uint32_t bv = ~0u;
                            float bs = -1e9f;
                            for (std::uint32_t v = 0; v < std::uint32_t(nv); ++v) {
                                const Vec3 dp = P[v] - A;
                                if (std::abs(math::dot(dp, fwd) - d) > 0.006f * k || N[v].y < 0.25f || m.v[v].c.y < sole_top + 0.012f * k) continue;
                                if (m.v[v].c.w_foot[s] + m.v[v].c.w_leg[s] < 0.3f) continue;
                                const float sc = P[v].y - 3.0f * std::abs(math::dot(dp, lat) - want);
                                if (sc > bs) bs = sc, bv = v;
                            }
                            if (bv == ~0u || std::abs(math::dot(P[bv] - A, lat) - want) > 0.006f * k) ok = false;
                            else pr[std::size_t(side)] = P[bv] + unit_or(N[bv], up) * (r + 0.0006f), vmid = bv;
                        }
                        if (!ok) continue;
                        eye.push_back(pr), eye_v.push_back(vmid);
                    }
                    if (eye.size() < 2) continue;
                    const auto& w = m.v[eye_v[eye_v.size() / 2]].w;
                    const std::uint32_t corr = source_of(m.v[eye_v[eye_v.size() / 2]]);
                    const auto lace = [&](Vec3 a, Vec3 b, float arch) {
                        std::vector<SweepPt> pts;
                        constexpr int kS = 8;
                        for (int q = 0; q <= kS; ++q) {
                            const float t = float(q) / float(kS);
                            Vec3 c = a + (b - a) * t + up * (arch * std::sin(kPi * t));
                            c = clear_shell(c, r + 0.0004f);
                            pts.push_back({c, up, r, 0.7f * r, &w, corr});
                        }
                        sweep(idx_l, pts, 6);
                    };
                    lace(eye[0][0], eye[0][1], 0.0f);
                    for (std::size_t i = 0; i + 1 < eye.size(); ++i) {
                        lace(eye[i][0], eye[i + 1][1], 0.0f);
                        lace(eye[i][1], eye[i + 1][0], 1.6f * r); // over the other at the crossing
                        ++st.lace_rows;
                    }
                    // Bow: two loops lying back over the tongue and two short ends.
                    const Vec3 mtop = (eye.back()[0] + eye.back()[1]) * 0.5f + up * r;
                    for (int sd = -1; sd <= 1; sd += 2) {
                        const Vec3 tip = clear_shell(mtop + lat * (float(sd) * 0.020f * k) - fwd * (0.006f * k) + up * (0.002f * k), 2 * r);
                        spindle(idx_l, mtop, tip, up, 0.0045f * k, 1.2f * r, 0.8f, w, corr);
                        const Vec3 end = clear_shell(mtop + lat * (float(sd) * 0.008f * k) + fwd * (0.028f * k), 2 * r);
                        lace(mtop, end, 0.002f * k);
                    }
                }
                BodyPart lp = part;
                lp.name = part.name + "_laces";
                lp.base_color = {std::min(part.base_color[0] * 1.04f, 1.0f), std::min(part.base_color[1] * 1.04f, 1.0f),
                                 std::min(part.base_color[2] * 1.04f, 1.0f), 1.0f};
                push_part(lp, idx_l, Fabric::Cotton);
            }
        }
        // Hardware (ADR-0776): a metal buckle frame with a prong bar on a belt's front (at `offset`), and a
        // slider on each strap 12 cm above its lowest point. Each piece sits on the
        // nearest shell vertex, oriented by its normal and the vertical, and copies its skin weights.
        if (const float bk = o.buckle.value_or(0.0f); bk > 0 && (f.kind == Kind::Band || f.kind == Kind::Strap) && !m.v.empty()) {
            std::vector<std::uint32_t> idx_hw;
            const auto place = [&](float x_target, float y_target) {
                std::uint32_t best = 0;
                float score = -1e9f;
                for (std::uint32_t v = 0; v < std::uint32_t(m.v.size()); ++v) {
                    if (N[v].z < 0.3f) continue; // front-facing shell only
                    const float sc = P[v].z - 2.0f * std::abs(P[v].x - x_target) - 2.0f * std::abs(P[v].y - y_target);
                    if (sc > score) score = sc, best = v;
                }
                return best;
            };
            const auto add_frame = [&](std::uint32_t v, float half_w, float half_h, bool prong) {
                // Rigid metal does not follow the bust slope: half way between the normal and forward.
                const Vec3 n = unit_or(unit_or(N[v], Vec3{0, 0, 1}) + Vec3{0, 0, 1}, Vec3{0, 0, 1});
                // Level across (no lean on the slope of the chest), upright in the shell's plane.
                const Vec3 rt = unit_or(math::cross(Vec3{0, 1, 0}, n), Vec3{1, 0, 0});
                const Vec3 up = math::cross(n, rt);
                const float bar = std::max(0.0025f, 0.14f * half_h * 2.0f), depth = 0.0022f;
                // Tilted off the surface, its far edge would sink into the shell: lift it by the tilt.
                const Vec3 vn = unit_or(N[v], Vec3{0, 0, 1});
                const float tilt = math::length(math::cross(n, vn));
                const Vec3 c0 = P[v] + vn * (0.0015f + std::max(half_w, half_h) * tilt) + n * (0.5f * depth);
                std::array<std::pair<float, std::uint8_t>, 4> top{};
                for (std::size_t j = 0; j < kJ; ++j) {
                    const float w = m.v[v].w[j];
                    if (w <= top[3].first) continue;
                    top[3] = {w, std::uint8_t(j)};
                    std::sort(top.begin(), top.end(), [](auto a, auto b) { return a.first > b.first; });
                }
                float sum = 0;
                for (const auto& [w, j] : top) sum += w;
                SkinJoints js{};
                SkinWeights ws{};
                for (std::size_t q = 0; q < 4; ++q) {
                    js[q] = top[q].first > 0 ? top[q].second : 0;
                    ws[q] = sum > 0 ? top[q].first / sum : (q == 0 ? 1.0f : 0.0f);
                }
                // Cast hardware is a rounded wire (ADR-1619): a tube of elliptical section (hb across
                // in the plane, hd deep) swept along a centre line, with smooth normals, so the frame
                // catches a rolling highlight instead of reading as flat-shaded boxes.
                const auto tube = [&](const std::vector<Vec3>& path, bool closed, float ra, float rd) {
                    constexpr int kSides = 10;
                    const std::size_t np = path.size();
                    if (np < 2) return;
                    const auto base = std::uint32_t(body.positions.size());
                    for (std::size_t i = 0; i < np; ++i) {
                        const Vec3 prev = path[closed ? (i + np - 1) % np : (i == 0 ? 0 : i - 1)];
                        const Vec3 nxt = path[closed ? (i + 1) % np : std::min(i + 1, np - 1)];
                        const Vec3 tg = unit_or(nxt - prev, rt);
                        const Vec3 side = unit_or(math::cross(n, tg), up); // in the plane, across the wire
                        for (int k = 0; k < kSides; ++k) {
                            const float an = 6.2831853f * float(k) / float(kSides);
                            const float cs = std::cos(an), sn = std::sin(an);
                            body.positions.push_back(path[i] + side * (ra * cs) + n * (rd * sn));
                            body.normals.push_back(unit_or(side * (cs / ra) + n * (sn / rd), n));
                            body.uvs.push_back({float(i) / float(np), float(k) / float(kSides)});
                            body.skin_joints.push_back(js);
                            body.skin_weights.push_back(ws);
                            body.corrective_source.push_back(source_of(m.v[v]));
                        }
                    }
                    const std::size_t segs = closed ? np : np - 1;
                    for (std::size_t i = 0; i < segs; ++i) {
                        const auto r0 = base + std::uint32_t(i * kSides), r1 = base + std::uint32_t(((i + 1) % np) * kSides);
                        for (int k = 0; k < kSides; ++k) {
                            const auto k1 = std::uint32_t((k + 1) % kSides), k0 = std::uint32_t(k);
                            idx_hw.insert(idx_hw.end(), {r0 + k0, r1 + k0, r1 + k1, r0 + k0, r1 + k1, r0 + k1});
                        }
                    }
                    if (!closed) // round caps: collapse each end ring onto its centre
                        for (const std::size_t e : {std::size_t(0), np - 1}) {
                            const auto c = std::uint32_t(body.positions.size());
                            const Vec3 tg = unit_or(path[e == 0 ? 0 : np - 1] - path[e == 0 ? 1 : np - 2], rt);
                            body.positions.push_back(path[e] + tg * (0.6f * ra));
                            body.normals.push_back(tg);
                            body.uvs.push_back({0, 0});
                            body.skin_joints.push_back(js);
                            body.skin_weights.push_back(ws);
                            body.corrective_source.push_back(source_of(m.v[v]));
                            const auto r = base + std::uint32_t(e * kSides);
                            for (int k = 0; k < kSides; ++k)
                                idx_hw.insert(idx_hw.end(), {r + std::uint32_t(k), r + std::uint32_t((k + 1) % kSides), c});
                        }
                };
                const float hb = 0.5f * bar, hd = 0.5f * depth;
                // Rounded-rectangle centre line, inset by the wire's half width, corner radius 1.2 bars.
                {
                    const float ex = half_w - hb, ey = half_h - hb, cr = std::min({1.2f * bar, 0.9f * ex, 0.9f * ey});
                    std::vector<Vec3> loop;
                    const float cx[4] = {ex - cr, -(ex - cr), -(ex - cr), ex - cr}, cy[4] = {ey - cr, ey - cr, -(ey - cr), -(ey - cr)};
                    for (int q = 0; q < 4; ++q)
                        for (int k = 0; k <= 4; ++k) {
                            const float an = 1.5707963f * (float(q) + float(k) / 4.0f);
                            loop.push_back(c0 + rt * (cx[q] + cr * std::cos(an)) + up * (cy[q] + cr * std::sin(an)));
                        }
                    tube(loop, true, hb, hd);
                }
                if (prong) {
                    const Vec3 bx = c0 - rt * (0.25f * half_w);
                    tube({bx + up * (half_h - bar), bx - up * (half_h - bar)}, false, 0.8f * hb, hd); // centre bar
                    // The prong: from the centre bar over the frame's right side, arched off the strap.
                    tube({bx + n * (0.4f * depth), c0 + rt * (0.3f * half_w) + n * (0.9f * depth),
                          c0 + rt * (half_w - hb) + n * (0.9f * depth)}, false, 0.45f * hb, 0.6f * hd);
                }
            };
            if (f.kind == Kind::Band) {
                const float hh = std::max(0.5f * f.band_w * 1.15f, 0.5f * bk);
                add_frame(place(std::clamp(o.offset.value_or(0.0f), -0.3f, 0.3f), f.band_y), 0.85f * hh, hh, true);
            } else {
                const float hh = 0.5f * std::max(f.band_w * 1.3f, bk);
                for (int sd = -1; sd <= 1; sd += 2) add_frame(place(float(sd) * f.strap_x, f.band_y + 0.12f), 0.5f * f.band_w * 1.35f, hh, false);
            }
            BodyPart hw = part;
            hw.name = part.name + "_buckle";
            hw.base_color = {0.62f, 0.62f, 0.64f, 1.0f};
            hw.roughness = 0.22f;
            hw.metallic = 1.0f;
            hw.open = false;
            hw.double_sided = true;
            if (!idx_hw.empty()) {
                hw.first_index = std::uint32_t(body.indices.size());
                hw.index_count = std::uint32_t(idx_hw.size());
                body.indices.insert(body.indices.end(), idx_hw.begin(), idx_hw.end());
                body.parts.push_back(std::move(hw));
                st.triangles += std::uint32_t(idx_hw.size() / 3);
            }
        }
        ++st.garments;
    }
    if (st.garments == 0) return false;
    if (st.min_clearance_mm > 1e8f) st.min_clearance_mm = 0;

    // Fabric maps, one set per fabric used.
    if (outfit.texture_size >= 64 && outfit.texture_size <= 4096 && (outfit.texture_size & (outfit.texture_size - 1)) == 0) {
        std::array<std::array<int, 3>, kFabricCount> made{};
        for (auto& a : made) a = {-1, -1, -1};
        for (const auto& [pi, fab] : part_fabric) {
            auto& tex = made[std::size_t(fab)];
            if (tex[0] < 0) {
                FabricMaps fm = bake_fabric(fab, outfit.texture_size);
                std::string nm(kFabricNames[std::size_t(fab)]);
                nm[0] = char(std::toupper(static_cast<unsigned char>(nm[0])));
                const std::uint32_t s = outfit.texture_size;
                body.textures.push_back({"Cloth" + nm + "Color", s, s, std::move(fm.color)});
                tex[0] = int(body.textures.size() - 1);
                body.textures.push_back({"Cloth" + nm + "Normal", s, s, std::move(fm.normal)});
                tex[1] = int(body.textures.size() - 1);
                body.textures.push_back({"Cloth" + nm + "ORM", s, s, std::move(fm.orm)});
                tex[2] = int(body.textures.size() - 1);
            }
            BodyPart& p = body.parts[std::size_t(pi)];
            p.base_color_texture = tex[0], p.normal_texture = tex[1], p.orm_texture = tex[2];
        }
    }
    (void)first_new_part;

    // Hide skin well inside the clothing: a skin triangle goes to "skin_hidden" when all three
    // of its points are at least 2.5 cm (in coverage units) inside some garment.
    if (outfit.hide_skin) {
        BodyPart& skin = body.parts[0];
        std::vector<char> hide(skin.index_count / 3, 0);
        std::uint32_t n_hide = 0;
        for (std::size_t t = 0; t < S.tris.size(); ++t) {
            const auto& tri = S.tris[t];
            if (inside[tri[0]] > 0.025f && inside[tri[1]] > 0.025f && inside[tri[2]] > 0.025f) hide[S.tri_of[t]] = 1, ++n_hide;
        }
        if (n_hide > 0) {
            std::vector<std::uint32_t> idx, hidden;
            idx.reserve(body.indices.size());
            for (std::uint32_t t = 0; t < skin.index_count / 3; ++t) {
                const std::uint32_t* ix = &body.indices[skin.first_index + 3 * t];
                (hide[t] ? hidden : idx).insert((hide[t] ? hidden : idx).end(), ix, ix + 3);
            }
            const std::uint32_t skin_end = skin.first_index + skin.index_count;
            const auto removed = std::uint32_t(hidden.size());
            idx.insert(idx.end(), body.indices.begin() + skin_end, body.indices.end());
            for (std::size_t p = 1; p < body.parts.size(); ++p) body.parts[p].first_index -= removed;
            body.parts[0].index_count -= removed;
            BodyPart h;
            h.name = "skin_hidden";
            h.first_index = std::uint32_t(idx.size());
            h.index_count = removed;
            h.base_color = body.parts[0].base_color;
            h.hidden = true;
            idx.insert(idx.end(), hidden.begin(), hidden.end());
            body.indices = std::move(idx);
            body.parts.push_back(std::move(h));
            st.hidden_skin = n_hide;
        }
    }
    body.lods.clear();
    st.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (stats) *stats = st;
    return true;
}

} // namespace gamut::anatomy::mimic
