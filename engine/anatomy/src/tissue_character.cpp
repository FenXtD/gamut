// MIMIC soft tissue for one character (ADR-1751): the default regions plus breasts and buttocks,
// masked to the body's own mounds and scaled by their measured size and the character's physique.
// Original Gamut code. The breast response follows published bare-breasted kinematics: relative
// nipple travel of about 4 cm while walking and 4-10 cm vertically while running across A-G cups
// (Scurr et al. 2010, 2011; McGhee et al. 2013), a damping ratio near 0.2 (an 80B finite-element
// fit) and a spring several times stiffer below the static equilibrium than above it (a piecewise
// mass-spring-damper fit to free-falling breasts, J. Biomech. 2018).
#include "gamut/anatomy/tissue.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace gamut::anatomy::tissue {

using math::Vec3;

Physique Physique::clamped() const noexcept {
    const auto c = [](float v, float lo, float hi, float d) { return std::isfinite(v) ? std::clamp(v, lo, hi) : d; };
    Physique p = *this;
    p.amount = c(amount, 0.0f, 2.0f, 1.0f);
    p.breast_firmness = c(breast_firmness, -1.0f, 1.0f, 0.0f);
    p.glute_firmness = c(glute_firmness, -1.0f, 1.0f, 0.0f);
    p.body_firmness = c(body_firmness, -1.0f, 1.0f, 0.0f);
    p.support = c(support, 0.0f, 1.0f, 0.0f);
    return p;
}

namespace {

float smooth(float a, float b, float x) {
    if (b <= a) return x >= a ? 1.0f : 0.0f;
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

int find_joint(const Body& b, std::string_view n) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == n) return int(j);
    return -1;
}

// Summed skin weight of `v` on joints whose name starts with one of `prefixes`.
float weight_on(const Body& b, std::size_t v, const std::vector<std::uint8_t>& on) {
    float w = 0;
    for (std::size_t k = 0; k < std::size_t(kSkinInfluences); ++k)
        if (const std::size_t j = b.skin_joints[v][k]; j < on.size() && on[j]) w += b.skin_weights[v][k];
    return w;
}

std::vector<std::uint8_t> joint_set(const Body& b, std::initializer_list<std::string_view> prefixes) {
    std::vector<std::uint8_t> on(b.joints.size(), 0);
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        for (const std::string_view p : prefixes)
            if (b.joints[j].name.starts_with(p)) on[j] = 1;
    return on;
}

Mask to_mask(std::string name, const std::vector<float>& w) {
    Mask m;
    m.name = std::move(name);
    for (std::size_t v = 0; v < w.size(); ++v)
        if (w[v] > 1e-4f) {
            m.vertices.push_back(std::uint32_t(v));
            m.weights.push_back(std::min(1.0f, w[v]));
        }
    return m;
}

// The fold below a mound's apex `c`: in 1 cm slices between c.y + from and c.y + to, of the
// skin within 2.5 cm of the apex's x facing that way, the surface on the mound's side (`dir` +1 front, -1 back)
// is the outermost vertex; the fold is the slice where that surface is innermost.
float surface_fold(const Body& b, const std::vector<std::uint8_t>& skin, Vec3 c, float from, float to, float dir) {
    constexpr int kSlices = 16;
    std::array<float, kSlices> outer;
    outer.fill(-std::numeric_limits<float>::max());
    const int n = std::clamp(int(std::lround((to - from) / 0.01f)), 1, kSlices);
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        const Vec3 p = b.positions[v];
        if (!skin[v] || std::fabs(p.x - c.x) > 0.025f || (p.z - c.z) * dir > 0.001f) continue;
        // Only skin facing the mound's way (a sparse slice must not read the far side).
        if (v < b.normals.size() && b.normals[v].z * dir < 0.5f) continue;
        const int k = int(std::floor((p.y - c.y - from) / 0.01f));
        if (k < 0 || k >= n) continue;
        outer[std::size_t(k)] = std::max(outer[std::size_t(k)], p.z * dir);
    }
    float fold = std::numeric_limits<float>::max();
    for (int k = 0; k < n; ++k)
        if (outer[std::size_t(k)] > -std::numeric_limits<float>::max()) fold = std::min(fold, outer[std::size_t(k)]);
    return fold == std::numeric_limits<float>::max() ? c.z : fold * dir;
}

Region* find_region(Profile& p, std::string_view name) {
    for (Region& r : p.regions)
        if (r.name == name) return &r;
    return nullptr;
}

} // namespace

CharacterTissue character_tissue(const Body& body, const Physique& in) {
    const Physique ph = in.clamped();
    CharacterTissue out;
    out.profile = default_profile();
    out.profile.name = "character";
    // ADR-2490: no breast or buttock soft tissue on a child body.
    if (!ph.enabled || (body.age_years > 0 && body.age_years < 18)) {
        out.profile.quality = Quality::Off;
        return out;
    }
    const std::size_t V = body.positions.size();
    const int chest = find_joint(body, "Chest"), hips = find_joint(body, "Hips");
    if (V == 0 || chest < 0 || hips < 0 || body.skin_joints.size() < V || body.skin_weights.size() < V) return out;

    std::vector<std::uint8_t> skin(V, 0);
    bool found = false;
    for (const BodyPart& part : body.parts)
        if (part.name == "skin") {
            found = true;
            for (std::uint32_t i = part.first_index; i < part.first_index + part.index_count && i < body.indices.size(); ++i)
                if (body.indices[i] < V) skin[body.indices[i]] = 1;
        }
    if (!found) std::fill(skin.begin(), skin.end(), std::uint8_t(1));

    const Vec3 C = body.joints[std::size_t(chest)].world_position;
    const Vec3 H = body.joints[std::size_t(hips)].world_position;
    const auto limbs = joint_set(body, {"UpperArm", "LowerArm", "Hand", "Neck", "Head", "Shoulder"});
    const auto legs = joint_set(body, {"Hips", "UpperLeg"});
    const auto& P = body.positions;

    // ---- Breasts: apex per side, projection in front of the sternum ---------------------------
    std::array<std::vector<float>, 2> breast_w{std::vector<float>(V, 0.0f), std::vector<float>(V, 0.0f)};
    std::array<float, 2> bust_proj{0, 0};
    for (int side = 0; side < 2; ++side) {
        const float sx = side == 0 ? 1.0f : -1.0f;
        std::uint32_t apex = body.nipples.vertex[std::size_t(side)];
        if (apex >= V || !skin[apex]) {
            apex = ~0u;
            for (std::size_t v = 0; v < V; ++v) {
                const float ax = (P[v].x - C.x) * sx;
                if (!skin[v] || ax < 0.06f || ax > 0.13f || P[v].y < C.y || P[v].y > C.y + 0.18f) continue;
                if (weight_on(body, v, limbs) > 0.3f) continue;
                if (apex == ~0u || P[v].z > P[apex].z) apex = std::uint32_t(v);
            }
        }
        if (apex == ~0u) continue;
        const Vec3 c = P[apex];
        // The fold under the breast: the front surface (deepest of 1 cm slices) 2-14 cm below the apex.
        bust_proj[std::size_t(side)] = std::max(0.0f, c.z - surface_fold(body, skin, c, -0.14f, -0.02f, +1.0f));
        out.nipple[std::size_t(side)] = apex;
    }
    out.bust_projection = 0.5f * (bust_proj[0] + bust_proj[1]);
    // Apex in front of its fold: about 1-2 cm on a flat chest (the pectoral) to 11 cm on a full bust.
    out.bust = smooth(0.015f, 0.11f, out.bust_projection);
    for (int side = 0; side < 2; ++side) {
        const std::uint32_t apex = out.nipple[std::size_t(side)];
        if (apex == ~0u) continue;
        const float sx = side == 0 ? 1.0f : -1.0f;
        const Vec3 c = P[apex];
        const float proj = std::max(bust_proj[std::size_t(side)], 0.012f);
        // The footprint of ADR-0644's mound: wider towards the armpit, taller above the apex.
        const float spread = std::clamp(std::fabs(c.x - C.x) / 0.095f, 0.7f, 1.4f);
        const float base = 1.0f + 0.5f * out.bust;
        const float r_med = 0.065f * spread * base, r_lat = 0.085f * spread * (1.0f + 0.25f * out.bust);
        const float r_up = 0.095f * spread * base, r_down = 0.07f * spread * base;
        const float cy = c.y - 0.015f * spread * out.bust;
        for (std::size_t v = 0; v < V; ++v) {
            if (!skin[v] || P[v].z < C.z) continue;
            const float limb = 1.0f - smooth(0.35f, 0.6f, weight_on(body, v, limbs)); // not the armpit or neck
            if (limb <= 0) continue;
            const float dx = (P[v].x - c.x) * sx, dy = P[v].y - cy;
            const float ex = dx / (dx < 0 ? r_med : r_lat), ey = dy / (dy > 0 ? r_up : r_down);
            const float d2 = ex * ex + ey * ey;
            if (d2 >= 1.0f) continue;
            // The base stays on the chest wall and the apex moves most (a pivot, not a slide).
            const float lift = smooth(c.z - proj - 0.01f, c.z - 0.4f * proj, P[v].z);
            breast_w[std::size_t(side)][v] = (1 - d2) * (1 - d2) * lift * limb;
        }
    }

    // ---- Buttocks: apex per side, projection behind the sacrum --------------------------------
    std::array<std::vector<float>, 2> glute_w{std::vector<float>(V, 0.0f), std::vector<float>(V, 0.0f)};
    std::array<float, 2> seat_proj{0, 0};
    for (int side = 0; side < 2; ++side) {
        const float sx = side == 0 ? 1.0f : -1.0f;
        std::uint32_t apex = ~0u;
        for (std::size_t v = 0; v < V; ++v) {
            const float ax = (P[v].x - H.x) * sx;
            if (!skin[v] || ax < 0.04f || ax > 0.13f || P[v].y < H.y - 0.16f || P[v].y > H.y + 0.04f || P[v].z > H.z) continue;
            if (weight_on(body, v, legs) < 0.5f) continue;
            if (apex == ~0u || P[v].z < P[apex].z) apex = std::uint32_t(v);
        }
        if (apex == ~0u) continue;
        out.buttock[std::size_t(side)] = apex;
        // The gluteal fold: the back surface (shallowest of 1 cm slices) 3-16 cm below the apex.
        seat_proj[std::size_t(side)] = std::max(0.0f, surface_fold(body, skin, P[apex], -0.16f, -0.03f, -1.0f) - P[apex].z);
    }
    out.seat_projection = 0.5f * (seat_proj[0] + seat_proj[1]);
    // Apex behind the gluteal fold: about 5.5 cm on a lean male seat to 9 cm on a full one.
    out.seat = smooth(0.045f, 0.09f, out.seat_projection);
    for (int side = 0; side < 2; ++side) {
        const std::uint32_t apex = out.buttock[std::size_t(side)];
        if (apex == ~0u) continue;
        const float sx = side == 0 ? 1.0f : -1.0f;
        const Vec3 c = P[apex];
        const float B = std::max(0.03f, H.z - c.z); // apex depth behind the hip joint
        const float r_med = 0.06f, r_lat = 0.085f, r_up = 0.095f, r_down = 0.065f;
        for (std::size_t v = 0; v < V; ++v) {
            if (!skin[v] || P[v].z > H.z) continue;
            const float dx = (P[v].x - c.x) * sx, dy = P[v].y - c.y;
            const float ex = dx / (dx < 0 ? r_med : r_lat), ey = dy / (dy > 0 ? r_up : r_down);
            const float d2 = ex * ex + ey * ey;
            if (d2 >= 1.0f) continue;
            const float behind = smooth(0.35f * B, 0.8f * B, H.z - P[v].z);
            const float cleft = smooth(0.004f, 0.025f, (P[v].x - H.x) * sx); // this side of the midline only
            glute_w[std::size_t(side)][v] = (1 - d2) * (1 - d2) * behind * cleft;
        }
    }

    // ---- Regions ------------------------------------------------------------------------------
    Profile& prof = out.profile;
    const float amount = ph.amount;
    const float inertia = std::min(2.0f, 0.5f + 0.5f * amount);
    // The conservative regions follow the body firmness and the amount.
    for (Region& r : prof.regions) {
        const float f = ph.body_firmness;
        r.frequency_hz = std::clamp(r.frequency_hz * std::pow(1.25f, f), 0.5f, 12.0f);
        r.damping = std::clamp(r.damping * (1.0f + 0.2f * f), 0.05f, 2.0f);
        r.max_offset = std::clamp(r.max_offset * (1.0f - 0.3f * f) * amount, 0.0f, 0.2f);
        r.sag = std::clamp(r.sag * (1.0f - 0.3f * f) * amount, 0.0f, 0.05f);
        r.mass = std::clamp(r.mass * inertia, 0.0f, 2.0f);
    }
    const bool has_breasts = out.nipple[0] != ~0u || out.nipple[1] != ~0u;
    const bool has_glutes = out.buttock[0] != ~0u || out.buttock[1] != ~0u;
    // The chest and pelvis regions keep the skin round the mounds; the mounds get their own.
    std::vector<float> wall(V, 0.0f), seat_rest(V, 0.0f);
    for (std::size_t v = 0; v < V; ++v) {
        if (!skin[v]) continue;
        wall[v] = 1.0f - std::max(breast_w[0][v], breast_w[1][v]);
        seat_rest[v] = 1.0f - std::max(glute_w[0][v], glute_w[1][v]);
    }
    if (has_breasts)
        if (Region* r = find_region(prof, "chest")) r->mask = "chest_wall";
    if (has_glutes)
        if (Region* r = find_region(prof, "pelvis")) r->mask = "pelvis_rest";

    const float b = out.bust, fb = ph.breast_firmness, sup = ph.support;
    for (int side = 0; side < 2 && has_breasts; ++side) {
        if (out.nipple[std::size_t(side)] == ~0u) continue;
        Region r;
        r.name = side == 0 ? "breast_l" : "breast_r";
        r.joints = {"Chest", "Spine", "Hips"};
        r.min_weight = 0.2f;
        r.depth_min = r.depth_max = 0.0f;
        // A full bust: about 2-2.7 Hz above rest and 2.5 times that below it, damping ratio 0.2;
        // a flat chest is a small, stiff pectoral layer.
        r.frequency_hz = std::clamp(1.8f * (2.5f - 1.5f * b) * std::pow(1.35f, fb) * (1.0f + 0.7f * sup), 0.5f, 12.0f);
        r.frequency_below = std::clamp(r.frequency_hz * 2.5f, 0.0f, 24.0f);
        r.damping = std::clamp(0.2f + 0.06f * fb + 0.35f * sup, 0.05f, 2.0f);
        r.mass = std::clamp((0.3f + 0.6f * b) * inertia, 0.0f, 2.0f);
        r.max_offset = std::clamp((0.004f + 0.042f * b) * (1.0f - 0.25f * fb) * (1.0f - 0.5f * sup) * amount, 0.0f, 0.2f);
        r.sag = std::clamp((0.006f + 0.03f * b) * (1.0f - 0.4f * fb) * (1.0f - 0.7f * sup) * amount, 0.0f, 0.05f);
        r.compression = 0.5f;
        r.handles = 4;
        r.collide = {"upper_arm_l", "upper_arm_r"};
        r.mask = r.name;
        prof.regions.push_back(std::move(r));
        out.masks.push_back(to_mask(side == 0 ? "breast_l" : "breast_r", breast_w[std::size_t(side)]));
    }
    const float s = out.seat, fg = ph.glute_firmness;
    for (int side = 0; side < 2 && has_glutes; ++side) {
        if (out.buttock[std::size_t(side)] == ~0u) continue;
        Region r;
        r.name = side == 0 ? "glute_l" : "glute_r";
        r.joints = {"Hips", side == 0 ? "UpperLeg.L" : "UpperLeg.R", side == 0 ? "UpperLegTwist.L" : "UpperLegTwist.R"};
        r.min_weight = 0.3f;
        r.depth_min = r.depth_max = 0.0f;
        r.frequency_hz = std::clamp(3.6f * (1.35f - 0.35f * s) * std::pow(1.3f, fg), 0.5f, 12.0f);
        r.frequency_below = std::clamp(r.frequency_hz * 1.6f, 0.0f, 24.0f);
        r.damping = std::clamp(0.26f + 0.08f * fg, 0.05f, 2.0f);
        r.mass = std::clamp((0.5f + 0.4f * s) * inertia, 0.0f, 2.0f);
        r.max_offset = std::clamp((0.008f + 0.022f * s) * (1.0f - 0.25f * fg) * amount, 0.0f, 0.2f);
        r.sag = std::clamp((0.003f + 0.01f * s) * (1.0f - 0.3f * fg) * amount, 0.0f, 0.05f);
        r.compression = 0.4f;
        r.handles = 3;
        r.collide = {side == 0 ? "thigh_r" : "thigh_l"};
        r.mask = r.name;
        prof.regions.push_back(std::move(r));
        out.masks.push_back(to_mask(side == 0 ? "glute_l" : "glute_r", glute_w[std::size_t(side)]));
    }
    if (has_breasts) out.masks.push_back(to_mask("chest_wall", wall));
    if (has_glutes) out.masks.push_back(to_mask("pelvis_rest", seat_rest));
    if (amount <= 0) prof.quality = Quality::Off;
    return out;
}

} // namespace gamut::anatomy::tissue
