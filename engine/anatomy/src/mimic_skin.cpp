// SPDX-License-Identifier: Apache-2.0
// MIMIC materials (ADR-0613): procedural skin, eye and mouth textures baked into a MIMIC body's
// UV layout. Every texel of a skin triangle is shaded from 3D fields evaluated at its surface
// point (so UV seams do not show in the pattern) plus landmark masks found on this body: the
// mouth rim (lips), the eyes (brows, lids, under-eye), the nose tip, cheeks and ears. Nothing
// here is scanned or third-party image data; the tone palette follows Humanoit's hand-picked
// rose-to-gold bands (src/skin/tone.js, MIT).
#include "gamut/anatomy/mimic.hpp"
#include "hair_internal.hpp"
#include "lashes_internal.hpp"
#include "body_detail_internal.hpp"
#include "genitals_internal.hpp"
#include "skin_creases_internal.hpp"
#include "mimic_internal.hpp"

#include <algorithm>
#include <unordered_map>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gamut::anatomy::mimic {
namespace {

using math::Vec3;

float clamp01(float x) noexcept { return std::clamp(x, 0.0f, 1.0f); }
float smooth(float a, float b, float x) noexcept {
    const float t = clamp01((x - a) / (b - a));
    return t * t * (3 - 2 * t);
}
float lerp(float a, float b, float t) noexcept { return a + (b - a) * t; }
Vec3 lerp(Vec3 a, Vec3 b, float t) noexcept { return a + (b - a) * t; }
Vec3 mul(Vec3 a, Vec3 b) noexcept { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
float srgb_to_linear(float c) noexcept { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
std::uint8_t to_srgb8(float c) noexcept {
    c = clamp01(c);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f;
    return std::uint8_t(std::lround(s * 255.0f));
}
std::uint8_t to_unorm8(float c) noexcept { return std::uint8_t(std::lround(clamp01(c) * 255.0f)); }

// Seeded 3D gradient noise (Perlin 2002 "improved" noise), range about [-1, 1].
class Noise {
public:
    explicit Noise(std::uint64_t seed) {
        for (int i = 0; i < 256; ++i) p_[std::size_t(i)] = std::uint8_t(i);
        std::uint64_t s = seed * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull;
        for (int i = 255; i > 0; --i) {
            s ^= s >> 33;
            s *= 0xFF51AFD7ED558CCDull;
            s ^= s >> 33;
            std::swap(p_[std::size_t(i)], p_[std::size_t(s % (std::uint64_t(i) + 1))]);
        }
        for (int i = 0; i < 256; ++i) p_[256 + std::size_t(i)] = p_[std::size_t(i)];
    }
    float operator()(float x, float y, float z) const noexcept {
        const float fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
        const int X = int(fx) & 255, Y = int(fy) & 255, Z = int(fz) & 255;
        x -= fx, y -= fy, z -= fz;
        const float u = fade(x), v = fade(y), w = fade(z);
        const int A = p_[std::size_t(X)] + Y, AA = p_[std::size_t(A)] + Z, AB = p_[std::size_t(A) + 1] + Z;
        const int B = p_[std::size_t(X) + 1] + Y, BA = p_[std::size_t(B)] + Z, BB = p_[std::size_t(B) + 1] + Z;
        return lerp(lerp(lerp(grad(AA, x, y, z), grad(BA, x - 1, y, z), u),
                         lerp(grad(AB, x, y - 1, z), grad(BB, x - 1, y - 1, z), u), v),
                    lerp(lerp(grad(AA + 1, x, y, z - 1), grad(BA + 1, x - 1, y, z - 1), u),
                         lerp(grad(AB + 1, x, y - 1, z - 1), grad(BB + 1, x - 1, y - 1, z - 1), u), v),
                    w);
    }
    float operator()(Vec3 p) const noexcept { return (*this)(p.x, p.y, p.z); }
    float fbm(Vec3 p, int octaves) const noexcept {
        float sum = 0, amp = 0.5f, norm = 0;
        for (int o = 0; o < octaves; ++o) {
            sum += amp * (*this)(p);
            norm += amp;
            amp *= 0.5f;
            p = p * 2.03f + Vec3{17.1f, 3.7f, 9.2f};
        }
        return sum / norm;
    }

private:
    static float fade(float t) noexcept { return t * t * t * (t * (t * 6 - 15) + 10); }
    float grad(int h, float x, float y, float z) const noexcept {
        h = p_[std::size_t(h & 511)] & 15;
        const float u = h < 8 ? x : y, v = h < 4 ? y : (h == 12 || h == 14 ? x : z);
        return ((h & 1) ? -u : u) + ((h & 2) ? -v : v);
    }
    std::array<std::uint8_t, 512> p_{};
};

// Humanoit's tone bands (sRGB 0..255): {rose, gold} per depth step, light to deep.
constexpr float kBands[5][2][3] = {
    {{250, 215, 213}, {253, 228, 189}}, {{225, 162, 156}, {233, 185, 125}}, {{175, 109, 100}, {187, 132, 72}},
    {{103, 59, 59}, {121, 77, 38}},     {{36, 23, 29}, {48, 31, 17}},
};
Vec3 tone_color(float depth, float warmth) {
    const float f = clamp01(depth) * 4.0f;
    const int i = std::min(int(f), 3);
    const float t = f - float(i);
    Vec3 c;
    for (int k = 0; k < 3; ++k) {
        const float a = lerp(kBands[i][0][k], kBands[i][1][k], warmth), b = lerp(kBands[i + 1][0][k], kBands[i + 1][1][k], warmth);
        (&c.x)[k] = srgb_to_linear(lerp(a, b, t) / 255.0f);
    }
    return c;
}

const BodyPart* find_part(const Body& b, std::string_view name) {
    for (const BodyPart& p : b.parts)
        if (p.name == name) return &p;
    return nullptr;
}

// Landmarks found on this body (metres, body frame). `s` scales the 63 mm adult interpupillary
// distance, so mm constants below are multiplied by `mm`.
struct Landmarks {
    Vec3 eye[2]; // 0 = +x side, 1 = -x side
    float cx{0}, mm{0.001f};
    Vec3 nose_tip, cheek[2], ear[2], mouth_mid;
    float mouth_half{0.025f};
    std::vector<Vec3> rim;                      // the lip line (mouth bag rim)
    std::vector<std::array<Vec3, 2>> rim_edges; // its edges: lip distances are to these segments
    // ADR-1900: each lip's crest (its most forward point) in vertical columns across the mouth,
    // as the distance from the lip line in `mm` units, so the painted vermilion follows this
    // body's own lips. Index 0 upper, 1 lower; column i is at t = -1 + 2 i / (kLipColumns - 1)
    // mouth half-widths from the mouth's middle; 0 = no crest found there.
    static constexpr int kLipColumns = 21;
    std::array<std::array<float, kLipColumns>, 2> lip_crest{};
    BrowShape brows;       // the groom, so the painted under-tone matches the strands (ADR-0630)
    BrowSide brow_side;    // and its left-right differences (ADR-1365)
    std::array<float, 2> lid_fold{}; // ADR-0734, per eye
    std::array<float, 2> lid_crease{}; // ADR-2666, per eye
    // Lid-opening rims (ADR-0671 liner): per eye, the upper and lower arcs as segments, and the
    // medial and lateral canthi. Empty when the body has no eye rig.
    struct Rim {
        std::vector<std::array<Vec3, 2>> arc[2]; // 0 upper, 1 lower
        Vec3 medial, lateral;
        bool ok{false};
    } eye_rim[2];
    // Body regions from the skeleton (ADR-0695): elbows, knees, knuckles (MCP and PIP joints of
    // the four fingers), the palms' centres with their dorsal directions, and the feet.
    struct Limb {
        Vec3 elbow, elbow_back, knee, knee_front, foot, palm, dorsal;
        std::vector<Vec3> knuckles;
        bool ok{false};
    } limb[2];
};

void find_rims(const Body& b, Landmarks& L) {
    const detail::LashRig rig = detail::mimic_lash_rig(b);
    for (int k = 0; k < 2; ++k) {
        const auto& rim = rig.rim[std::size_t(k)];
        if (rim.size() < 8) continue;
        Landmarks::Rim& R = L.eye_rim[k];
        std::size_t lo = 0, hi = 0;
        for (std::size_t i = 1; i < rim.size(); ++i) {
            if (b.positions[rim[i]].x < b.positions[rim[lo]].x) lo = i;
            if (b.positions[rim[i]].x > b.positions[rim[hi]].x) hi = i;
        }
        // Eye 0 is the +x eye: its medial canthus is the smaller x.
        R.medial = b.positions[rim[k == 0 ? lo : hi]];
        R.lateral = b.positions[rim[k == 0 ? hi : lo]];
        const Vec3 axis = R.lateral - R.medial;
        for (std::size_t i = 0; i < rim.size(); ++i) {
            const Vec3 a = b.positions[rim[i]], c = b.positions[rim[(i + 1) % rim.size()]];
            const Vec3 m = (a + c) * 0.5f;
            // Above or below the canthal line (in the y-z plane of the eye's front).
            const float t = std::clamp(math::dot(m - R.medial, axis) / std::max(math::dot(axis, axis), 1e-12f), 0.0f, 1.0f);
            const bool upper = m.y > R.medial.y + (R.lateral.y - R.medial.y) * t;
            R.arc[upper ? 0 : 1].push_back({a, c});
        }
        R.ok = !R.arc[0].empty() && !R.arc[1].empty();
    }
}

void find_limbs(const Body& b, Landmarks& L) {
    const auto joint = [&](std::string_view n, Vec3& out) {
        for (const Joint& j : b.joints)
            if (j.name == n) return out = j.world_position, true;
        return false;
    };
    for (int k = 0; k < 2; ++k) {
        Landmarks::Limb& M = L.limb[k];
        const std::string sfx = k == 0 ? ".L" : ".R";
        Vec3 up, lo, hand, uleg, lleg, foot, i1, p1, m1, m2;
        if (!joint("UpperArm" + sfx, up) || !joint("LowerArm" + sfx, lo) || !joint("Hand" + sfx, hand) ||
            !joint("UpperLeg" + sfx, uleg) || !joint("LowerLeg" + sfx, lleg) || !joint("Foot" + sfx, foot) ||
            !joint("Index1" + sfx, i1) || !joint("Pinky1" + sfx, p1) || !joint("Middle1" + sfx, m1) ||
            !joint("Middle2" + sfx, m2))
            continue;
        // The olecranon is behind the elbow joint, away from the bend; the patella in front of the knee.
        const Vec3 ua = math::normalize(up - lo), fa = math::normalize(hand - lo);
        Vec3 back = math::normalize(ua + fa) * -1.0f; // away from the inside of the bend
        if (math::dot(back, back) < 0.5f || !std::isfinite(back.x)) back = Vec3{0, 0, -1};
        if (back.z > 0) back = back * -1.0f;
        M.elbow = lo, M.elbow_back = back;
        M.knee = lleg, M.knee_front = Vec3{0, 0, 1};
        M.foot = foot;
        Vec3 d = math::cross(p1 - i1, m2 - m1);
        if (math::dot(d, d) < 1e-12f) continue;
        d = math::normalize(d);
        const float side = k == 0 ? 1.0f : -1.0f;
        // In the rest A-pose the palms face the thighs, so the back of the hand faces outward.
        if (d.x * side < 0) d = d * -1.0f;
        M.dorsal = d;
        M.palm = (hand + m1) * 0.5f;
        for (const char* n : {"Index1", "Middle1", "Ring1", "Pinky1", "Index2", "Middle2", "Ring2", "Pinky2"}) {
            Vec3 q;
            if (joint(std::string(n) + sfx, q)) M.knuckles.push_back(q);
        }
        M.ok = true;
    }
}

// Distance (metres) from p to the nearest lip-line edge, and that point's height.
float lip_line_distance(const Landmarks& L, Vec3 p, float& qy) {
    float d2 = std::numeric_limits<float>::max();
    qy = L.mouth_mid.y;
    for (const auto& [ea, eb] : L.rim_edges) {
        const Vec3 ab = eb - ea;
        const float tt = std::clamp(math::dot(p - ea, ab) / std::max(math::dot(ab, ab), 1e-12f), 0.0f, 1.0f);
        const Vec3 r = ea + ab * tt, d = p - r;
        const float dd = math::dot(d, d);
        if (dd < d2) d2 = dd, qy = r.y;
    }
    if (L.rim_edges.empty())
        for (const Vec3& r : L.rim) {
            const Vec3 d = p - r;
            const float dd = math::dot(d, d);
            if (dd < d2) d2 = dd, qy = r.y;
        }
    return std::sqrt(d2);
}

// ADR-1900: finds each lip's crest per column by slicing the skin with vertical planes across the
// mouth. The crest is the most forward point of the lip within 16 mm of the lip line; the painted
// vermilion then reaches a little past it, onto the lip's upper (or lower) slope, where the
// vermilion border lies on real lips. Before, the border sat at fixed distances from the lip line
// (7 and 10.5 mm at mid-lip), which on the mean body ended the upper vermilion right at its crest,
// so the upper lip's top slope was skin coloured and read as a thin lip under a fleshy band, and
// fuller or thinner lips (the UpperLip and LowerLip shapes) kept the same painted outline.
void find_lip_crests(const Body& b, const std::vector<std::uint8_t>& is_skin, Landmarks& L) {
    const BodyPart& skin = b.parts[0];
    const float mm = L.mm;
    std::vector<std::array<Vec3, 3>> near;
    for (std::uint32_t i = 0; i + 2 < skin.index_count; i += 3) {
        std::array<Vec3, 3> t{};
        bool keep = true;
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t v = b.indices[skin.first_index + i + std::uint32_t(k)];
            t[std::size_t(k)] = b.positions[v];
            const Vec3 q = t[std::size_t(k)];
            keep = keep && is_skin[v] && std::abs(q.y - L.mouth_mid.y) < 22 * mm && q.z > L.mouth_mid.z - 25 * mm &&
                   std::abs(q.x - L.mouth_mid.x) < 1.35f * L.mouth_half;
        }
        if (keep) near.push_back(t);
    }
    for (int c = 0; c < Landmarks::kLipColumns; ++c) {
        const float t = -1.0f + 2.0f * float(c) / float(Landmarks::kLipColumns - 1);
        const float x = L.mouth_mid.x + t * L.mouth_half;
        std::array<float, 2> best_z{-1e9f, -1e9f}, best_d{0, 0};
        for (const auto& tri : near)
            for (int e = 0; e < 3; ++e) {
                const Vec3 a = tri[std::size_t(e)], o = tri[std::size_t((e + 1) % 3)];
                const float da = a.x - x, db = o.x - x;
                if ((da < 0) == (db < 0) || da == db) continue;
                const Vec3 q = a + (o - a) * (da / (da - db));
                float qy = 0;
                const float d = lip_line_distance(L, q, qy) / mm;
                if (d > 16.0f || d < 1.0f) continue;
                const int k = q.y > qy ? 0 : 1;
                if (q.z > best_z[std::size_t(k)]) best_z[std::size_t(k)] = q.z, best_d[std::size_t(k)] = d;
            }
        for (int k = 0; k < 2; ++k) L.lip_crest[std::size_t(k)][std::size_t(c)] = best_z[std::size_t(k)] > -1e8f ? best_d[std::size_t(k)] : 0.0f;
    }
}

bool find_landmarks(const Body& b, Landmarks& L) {
    const BodyPart* sclera = find_part(b, "eye_sclera");
    const BodyPart* bag = find_part(b, "mouth_bag");
    if (!sclera || !bag || b.parts.empty()) return false;
    L.brows = b.brows;
    L.brow_side = b.brow_side;
    L.lid_fold = b.lid_fold;
    L.lid_crease = b.lid_crease;
    Vec3 sum[2]{};
    int n[2]{};
    for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
        const Vec3 p = b.positions[b.indices[sclera->first_index + i]];
        const int k = p.x >= 0 ? 0 : 1;
        sum[k] = sum[k] + p;
        ++n[k];
    }
    if (!n[0] || !n[1]) return false;
    L.eye[0] = sum[0] / float(n[0]);
    L.eye[1] = sum[1] / float(n[1]);
    L.cx = 0.5f * (L.eye[0].x + L.eye[1].x);
    L.mm = std::abs(L.eye[0].x - L.eye[1].x) / 63.0f;
    const float mm = L.mm;
    const Vec3 ec = (L.eye[0] + L.eye[1]) * 0.5f;
    const BodyPart& skin = b.parts[0];
    std::vector<std::uint8_t> is_skin(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < skin.index_count; ++i) is_skin[b.indices[skin.first_index + i]] = 1;
    std::vector<std::uint8_t> seen(b.positions.size(), 0);
    for (std::uint32_t i = 0; i < bag->index_count; ++i) {
        const std::uint32_t v = b.indices[bag->first_index + i];
        if (is_skin[v] && !seen[v]) {
            seen[v] = 1;
            L.rim.push_back(b.positions[v]);
        }
    }
    if (L.rim.size() < 8) return false;
    // Rim edges: mouth-bag triangle edges with both ends on the skin. Distances to the nearest rim
    // vertex instead scalloped the vermilion border between vertices.
    for (std::uint32_t i = 0; i + 2 < bag->index_count; i += 3)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t va = b.indices[bag->first_index + i + std::uint32_t(e)];
            const std::uint32_t vb = b.indices[bag->first_index + i + std::uint32_t((e + 1) % 3)];
            if (is_skin[va] && is_skin[vb]) L.rim_edges.push_back({b.positions[va], b.positions[vb]});
        }
    Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
    for (const Vec3& p : L.rim) lo = math::min(lo, p), hi = math::max(hi, p);
    L.mouth_mid = (lo + hi) * 0.5f;
    L.mouth_half = std::max(0.5f * (hi.x - lo.x), 10 * mm);
    // Nose tip: the most forward skin point between the eyes and the mouth near the midline.
    float best = -1e9f;
    L.nose_tip = ec;
    std::array<float, 2> cheek_best{-1e9f, -1e9f};
    for (std::size_t v = 0; v < b.positions.size(); ++v) {
        if (!is_skin[v]) continue;
        const Vec3 p = b.positions[v];
        if (std::abs(p.x - L.cx) < 12 * mm && p.y < ec.y - 10 * mm && p.y > L.mouth_mid.y + 8 * mm && p.z > best) {
            best = p.z;
            L.nose_tip = p;
        }
        for (int k = 0; k < 2; ++k) {
            const float side = k == 0 ? 1.0f : -1.0f;
            const float tx = L.cx + side * 42 * mm, ty = ec.y - 30 * mm;
            if (std::abs(p.x - tx) < 6 * mm && std::abs(p.y - ty) < 6 * mm && p.z > cheek_best[std::size_t(k)]) {
                cheek_best[std::size_t(k)] = p.z;
                L.cheek[k] = p;
            }
        }
    }
    for (int k = 0; k < 2; ++k) {
        if (cheek_best[std::size_t(k)] < -1e8f) L.cheek[k] = L.eye[k] + Vec3{0, -30 * mm, 0};
        const float side = k == 0 ? 1.0f : -1.0f;
        L.ear[k] = {L.cx + side * 74 * mm, ec.y - 12 * mm, ec.z - 88 * mm};
    }
    find_lip_crests(b, is_skin, L);
    find_rims(b, L);
    find_limbs(b, L);
    return true;
}

struct Shade {
    Vec3 albedo;
    float height;    // micro relief (unitless, ~[-1, 1])
    float roughness; // perceptual
    float occlusion;
    float fuzz{0};   // vellus hair density (peach fuzz, ADR-1510), 0..1
};

class SkinShader {
public:
    SkinShader(const Landmarks& L, const SkinLook& look) : L_(L), look_(look), n_(look.seed), m_(look.seed ^ 0xA5A5ull) {
        base_ = tone_color(look.tone, look.warmth);
        hair_ = {look.hair_color[0], look.hair_color[1], look.hair_color[2]};
        const Makeup& mk = look.makeup;
        makeup_ = mk.liner > 0 || mk.lower_liner > 0 || mk.shadow > 0 || mk.blush > 0;
    }

    // Micro relief: pores (0.8 mm), fine crossing lines (2.4 mm) and soft undulation (9 mm);
    // detail finer than ~2 texels (`footprint`: metres per texel) fades out instead of aliasing.
    struct Relief {
        float height, pore, undul;
    };
    // Lips: distance to the lip line, against a vermilion height that peaks mid-lip (upper with
    // a Cupid's bow) and tapers to the corners.
    // `lip`: the vermilion (0..1); `edge`: its border ridge.
    void lips(Vec3 p, float& lip, float& edge) const {
        float in = 0, side = 0;
        bool up = false;
        lips(p, lip, edge, in, side, up);
    }
    // ADR-1618: also `in`, 0 at the lip line (the wet inner vermilion) to 1 at the border,
    // `side`, 0 mid-lip to 1 at the corners, and `upper` for the upper lip.
    void lips(Vec3 p, float& lip, float& edge, float& in, float& side, bool& upper_out) const {
        lip = edge = in = side = 0;
        upper_out = false;
        const float t = (p.x - L_.mouth_mid.x) / L_.mouth_half;
        if (std::abs(t) < 1.25f && std::abs(p.y - L_.mouth_mid.y) < 20 * L_.mm && p.z > L_.mouth_mid.z - 25 * L_.mm) {
            float qy = L_.mouth_mid.y;
            const float d = lip_line_distance(L_, p, qy) / L_.mm;
            const float shape = std::sqrt(std::max(0.0f, 1.0f - t * t));
            const bool upper = p.y > qy;
            const float bow = upper ? 0.8f * std::exp(-std::pow((std::abs(t) - 0.18f) / 0.13f, 2.0f)) +
                                          // ADR-1618: fills the midline (was -0.5 over 0.006): the scan's rim
                                          // already dips there, so a further notch cut a deep pale V.
                                          0.7f * std::exp(-t * t / 0.004f)
                                    : 0.0f;
            // ADR-1618: lower 10.5 mm (was 9): a pale band of skin showed between the vermilion and the shadow under the lip.
            float h = (upper ? 7.0f : 10.5f) * shape + 1.2f + bow;
            // ADR-1900: the border lies past the lip's own crest, onto its outer slope (22 % of the
            // crest's distance on the upper lip, 12 % on the lower), never nearer than the fixed
            // outline and at most 3.5 mm past it; it fades back to the fixed outline at the corners,
            // where the slices run along the lip line rather than across the lips.
            if (const float c = lip_crest(upper ? 0 : 1, t); c > 0) {
                const float fit = std::clamp(c * (upper ? 1.22f : 1.12f) + (upper ? bow * 0.5f : 0.0f), h, h + 3.5f);
                const float w = clamp01((1.0f - std::abs(t)) / 0.55f);
                h = lerp(h, fit, w * w * (3.0f - 2.0f * w));
            }
            lip = smooth(h + 1.0f, h - 0.8f, d);
            // ADR-1902: the white roll is the pale ridge of skin just outside the border (strongest on
            // the upper lip), not the border line itself.
            edge = (upper ? 1.0f : 0.6f) * std::exp(-std::pow((d - (h + 0.7f)) / 0.65f, 2.0f));
            in = clamp01(d / std::max(h, 1.0f));
            side = clamp01(std::abs(t));
            upper_out = upper;
        }
    }

    // ADR-1900: the lip crest at t mouth half-widths, interpolated between columns (0 = none).
    [[nodiscard]] float lip_crest(int k, float t) const {
        const float f = (std::clamp(t, -1.0f, 1.0f) + 1.0f) * 0.5f * float(Landmarks::kLipColumns - 1);
        const int i = std::min(int(f), Landmarks::kLipColumns - 2);
        const float a = L_.lip_crest[std::size_t(k)][std::size_t(i)], b = L_.lip_crest[std::size_t(k)][std::size_t(i + 1)];
        if (a <= 0 || b <= 0) return std::max(a, b);
        return lerp(a, b, f - float(i));
    }

    // Regional pore and microrelief mix (ADR-1510), from the face masks at a point. Facial pores
    // are follicular openings whose size and density follow the sebaceous glands: largest and
    // densest on the nose and the cheeks beside it, then the central forehead and chin, medium on
    // the outer cheeks and temples, small and sparse on the thin periorbital skin, none on the
    // vermilion. Off the face the body keeps the even 0.5 mm scatter.
    struct PoreMix {
        float fine{0.6f};  // 0.35 mm scatter of small follicular openings
        float main{1.0f};  // the 0.5 mm scatter
        float large{0.0f}; // 0.9 mm scatter of large sebaceous pores
        float size{1.0f};  // radius scale of the main scatter
        float lines{1.0f}; // the fine cross-hatched skin-line network (dermatoglyphs)
        float stretch{0};  // pores drawn out downward (cheeks: gravity and age)
        float spacing{0.5f}; // mm between the main scatter's pits
        float depth{1.0f};   // depth scale of the main scatter
        float face{0.0f};    // the face mask: the cellular microrelief (ADR-1567) is face-weighted
        float eye{0.0f};     // thin periorbital skin: finer, shallower relief
    };

    // ADR-1567: cellular noise in millimetre space. F1 and F2 are the distances (mm) to the
    // nearest and second-nearest jittered feature point of cells `cell` mm across, and `id` the
    // nearest point's hash. F2 - F1 is the distance to the cell wall (times about two), which is
    // where the skin's furrows run.
    struct Cells {
        float f1{1e9f}, f2{1e9f};
        std::uint32_t id{0};
        Vec3 at{};
    };
    Cells cells(Vec3 pm, float cell, std::uint32_t salt) const noexcept {
        const Vec3 sc = pm * (1.0f / cell);
        const float bx = std::floor(sc.x), by = std::floor(sc.y), bz = std::floor(sc.z);
        Cells c;
        for (int dz = -1; dz <= 1; ++dz)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int ix = int(bx) + dx, iy = int(by) + dy, iz = int(bz) + dz;
                    std::uint32_t h = std::uint32_t(ix) * 73856093u ^ std::uint32_t(iy) * 19349663u ^ std::uint32_t(iz) * 83492791u ^
                                      std::uint32_t(look_.seed) * 2654435761u ^ salt;
                    const auto rnd = [&h] {
                        h ^= h >> 16, h *= 0x7FEB352Du, h ^= h >> 15, h *= 0x846CA68Bu, h ^= h >> 16;
                        return float(h & 0xFFFFu) / 65535.0f;
                    };
                    const Vec3 fp{float(ix) + 0.1f + 0.8f * rnd(), float(iy) + 0.1f + 0.8f * rnd(), float(iz) + 0.1f + 0.8f * rnd()};
                    const Vec3 d = (sc - fp) * cell;
                    const float dd = math::length(d);
                    if (dd < c.f1) c.f2 = c.f1, c.f1 = dd, c.id = h, c.at = fp * cell;
                    else if (dd < c.f2) c.f2 = dd;
                }
        return c;
    }

    // ADR-1567: the face's microrelief as skin actually is, in relief units (0.1 mm of height).
    // A close photograph or scan of facial skin shows (Graham et al. 2013, "Measurement-based
    // synthesis of facial microgeometry"): a network of primary furrows
    // (dermatoglyphs, 20-80 um deep) that divide the skin into slightly domed plateaus 0.5-1.5 mm
    // across, finer secondary furrows inside them, and follicular pores (funnels 0.1-0.25 mm wide
    // and up to about 0.15 mm deep) that sit in the furrow network, most often where furrows meet.
    // The old relief had pits as isolated Gaussians 50 um deep and the lines as zero crossings of
    // noise at 22 % weight, so the face's normal map tilted about 2 degrees on average (a scan
    // tilts 6-9) and rendered as polished wax. `fmm`: texel footprint in mm.
    float face_microrelief(Vec3 pm, float fmm, const PoreMix& mix, float& pore_out) const {
        pore_out = 0;
        if (mix.face <= 0) return 0.0f;
        // A slow domain warp so the cell walls meander instead of running as straight Voronoi edges.
        const Vec3 warp{n_(pm * (1 / 1.3f) + Vec3{11, 5, 3}), n_(pm * (1 / 1.3f) + Vec3{2, 41, 7}), n_(pm * (1 / 1.3f) + Vec3{9, 9, 71})};
        // Plateaus are longer across the face's tension lines than along them; the cheeks' lines
        // run downward and outward, so the cells are drawn out a little along y.
        const Vec3 q = Vec3{pm.x, pm.y * (1.0f / (1.0f + 0.25f * mix.stretch)), pm.z} + warp * 0.22f;
        const float thin = clamp01(mix.eye);
        // Primary furrows: plateaus about 0.9 mm on the cheeks, 0.6 mm on the thin lid skin.
        const float c1 = lerp(0.9f, 0.55f, thin);
        const Cells A = cells(q, c1, 0x51A1u);
        const float wall1 = 0.5f * (A.f2 - A.f1); // mm to the wall
        const float w1 = 0.045f, we1 = std::max(w1, 0.55f * fmm);
        const float groove1 = (w1 / we1) * std::exp(-wall1 * wall1 / (we1 * we1));
        // Each plateau domes slightly between its walls (the soft cobbles the highlight breaks on).
        // ADR-1572: each plateau's dome has its own height, most of them low, so the highlight
        // breaks on a few cobbles instead of a regular field of equal bumps (read as goosebumps).
        const float dome_amp = [&] {
            std::uint32_t h = A.id ^ 0x2545F491u;
            h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12;
            const float r = float(h & 0xFFFFu) / 65535.0f;
            return 0.15f + 0.85f * r * r;
        }();
        const float dome = dome_amp * (smooth(0.0f, 0.45f * c1, wall1) - 0.5f);
        // Secondary furrows inside the plateaus, finer and shallower; they fade out under the texel.
        const float c2 = c1 * 0.38f;
        float groove2 = 0;
        if (const float f2fade = smooth(1.5f, 3.0f, c2 / fmm); f2fade > 0) {
            const Cells B = cells(q * 1.0f + Vec3{3.1f, 7.7f, 1.3f}, c2, 0x7E57u);
            const float wall2 = 0.5f * (B.f2 - B.f1);
            const float w2 = 0.025f, we2 = std::max(w2, 0.55f * fmm);
            groove2 = f2fade * (w2 / we2) * std::exp(-wall2 * wall2 / (we2 * we2));
        }
        // Pores: one candidate per cell of the region's pore spacing, on its own jittered grid;
        // each has its own size and depth, and about a quarter of the cells have none (fewer on
        // the sebaceous nose), so the pattern is irregular. Funnel profile: a steep core inside
        // soft shoulders, so a pore reads as a dark dot with a soft rim rather than a pinhole.
        float pore = 0;
        {
            const Cells P = cells(q + Vec3{17.3f, 5.1f, 29.9f}, std::max(0.35f, mix.spacing), 0xF0A5u);
            std::uint32_t h = P.id ^ 0x9E3779B9u;
            const auto rnd = [&h] {
                h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12, h *= 0x297A2D39u, h ^= h >> 15;
                return float(h & 0xFFFFu) / 65535.0f;
            };
            const float present = rnd();
            if (present > 0.28f - 0.2f * mix.large) {
                const float own = 0.55f + 0.9f * rnd() * rnd();
                const float big = mix.large > 0 && rnd() < 0.5f * mix.large ? 1.3f : 1.0f; // ADR-1610: was 1.6, orange craters on the nose
                const float r = 0.085f * mix.size * own * big * (1.0f - 0.35f * thin); // core radius mm
                const float re = std::max(r, 0.6f * fmm);
                const float x = P.f1 / re;
                const float core = std::exp(-x * x);
                const float shoulder = std::exp(-x * x * 0.18f);
                pore = (r / re) * (r / re) * (0.75f * core + 0.25f * shoulder) * own * big;
            }
        }
        // The cavity the colour, roughness and occlusion read: the pore funnels plus the primary
        // furrows (the dark lines a cross-polarised scan shows between the plateaus).
        pore_out = std::min(pore * mix.depth + 0.45f * groove1 * mix.lines, 1.5f);
        const float k = (1.0f - 0.45f * thin) * mix.face;
        // Heights in relief units (0.1 mm): furrows 100 um and 40 um, domes +-30 um, pores to
        // 250 um. About twice the measured depths: a furrow 45 um wide is widened to the 0.1 mm
        // texel and loses most of its slope, and the bake has to keep the slope the eye sees in a
        // photograph (the same reason scan normal maps are sharpened), so the face's map tilts
        // 5-8 degrees like a scan's instead of 3.
        return k * (-1.0f * groove1 * mix.lines - 0.4f * groove2 * mix.lines + 0.45f * dome * mix.lines - 2.4f * pore * mix.depth);
    }
    PoreMix pore_mix(Vec3 p, Vec3 nrm) const { return mix_of(face(p, nrm)); }

    Relief relief(Vec3 p, float footprint) const { return relief(p, footprint, PoreMix{}); }
    Relief relief(Vec3 p, float footprint, const PoreMix& mix) const {
        const float q = 1.0f / L_.mm; // to millimetres
        const Vec3 pm = p * q;
        const float fmm = footprint * q;
        const float fp = smooth(2.0f, 4.0f, 2.0f * mix.spacing / fmm), fl = smooth(2.0f, 4.0f, 2.4f / fmm);
        const float vary = 1.0f + 0.35f * n_(pm * (1 / 8.0f) + Vec3{9, 4, 61});
        // One jittered scatter of pits: one per cell of `spacing` mm, radius `r` mm. A pit
        // narrower than the texel footprint is widened and made shallower in proportion, so its
        // average darkening stays the same and it does not alias. Each pit has its own depth and
        // size (hash), and on the cheeks is drawn out downward by `stretch`.
        const auto scatter = [&](float spacing, float r, std::uint32_t salt, float fade) {
            if (fade <= 0) return 0.0f;
            const Vec3 sc = pm * (1 / spacing);
            const float bx = std::floor(sc.x - 0.5f), by = std::floor(sc.y - 0.5f), bz = std::floor(sc.z - 0.5f);
            float best = 0;
            for (int i = 0; i < 8; ++i) {
                const float cx = bx + float(i & 1), cy = by + float((i >> 1) & 1), cz = bz + float(i >> 2);
                std::uint32_t hsh = std::uint32_t(int(cx)) * 73856093u ^ std::uint32_t(int(cy)) * 19349663u ^
                                    std::uint32_t(int(cz)) * 83492791u ^ std::uint32_t(look_.seed) ^ salt;
                const auto rnd = [&hsh] {
                    hsh ^= hsh >> 16, hsh *= 0x7FEB352Du, hsh ^= hsh >> 15, hsh *= 0x846CA68Bu, hsh ^= hsh >> 16;
                    return float(hsh & 0xFFFFu) / 65535.0f;
                };
                const float jx = 0.15f + 0.7f * rnd(), jy = 0.15f + 0.7f * rnd(), jz = 0.15f + 0.7f * rnd();
                const float own = 0.6f + 0.8f * rnd(); // this pit's size
                Vec3 d = (sc - Vec3{cx + jx, cy + jy, cz + jz}) * spacing;
                d.y *= 1.0f / (1.0f + mix.stretch);
                const float rr = r * own, re = std::max(rr, 0.6f * fmm);
                best = std::max(best, (rr * rr) / (re * re) * std::exp(-math::dot(d, d) / (re * re)) * own);
            }
            return fade * best;
        };
        float pore = 0;
        if (fp > 0) {
            pore = mix.main * mix.depth * scatter(mix.spacing, 0.09f * vary * mix.size, 0u, fp) * vary;
            pore += 0.45f * mix.fine * scatter(0.35f, 0.05f, 0x5EB0u, smooth(2.0f, 4.0f, 0.7f / fmm));
        }
        // The large sebaceous pores (0.9 mm apart) still resolve at about 0.45 mm texels, so a
        // 2048 body atlas keeps them on the nose and beside it.
        if (const float fq = smooth(2.0f, 4.0f, 1.8f / fmm); fq > 0) pore += 0.7f * mix.large * scatter(0.9f, 0.15f * vary, 0xB16u, fq) * vary;
        const float lines = fl * (std::abs(n_(pm * (1 / 2.4f) + Vec3{41, 7, 3})) - 0.25f);
        // The skin-line network: zero crossings of two anisotropic noises make thin grooves that
        // meet in small polygons (0.3-1 mm across), the plateaus the pores sit in.
        float net = 0;
        if (mix.lines > 0) {
            const float fn = smooth(2.0f, 4.0f, 0.6f / fmm);
            if (fn > 0) {
                const float g1 = smooth(0.10f, 0.0f, std::abs(m_(pm.x * 1.6f, pm.y * 0.9f, pm.z * 1.6f + 31.0f)));
                const float g2 = smooth(0.10f, 0.0f, std::abs(m_(pm.x * 0.9f + 7.0f, pm.y * 1.6f, pm.z * 0.9f)));
                net = fn * mix.lines * std::max(g1, 0.8f * g2);
            }
        }
        const float undul = n_.fbm(pm * (1 / 9.0f) + Vec3{5, 91, 23}, 2);
        // ADR-1544: the skin's own surface texture, the soft cobbles 1-3 mm across between the
        // pores and lines (the "orange peel" a close photograph shows in the highlight). It
        // resolves at 0.45 mm texels, so a 2048 atlas breaks the specular up where the pores
        // themselves are too fine to bake; without it the face read as polished wax.
        const float cobble = smooth(2.0f, 4.0f, 2.2f / fmm) * n_.fbm(pm * (1 / 1.7f) + Vec3{17, 3, 47}, 2);
        // Lip furrows: vertical grooves across the vermilion (1 to 2 mm apart, about 6 mm long),
        // so the lips break up their highlight instead of reading as smooth balloons.
        float furrow = 0, dome = 0;
        if (fl > 0) {
            float lip = 0, edge = 0, lin = 0, lside = 0;
            bool lup = false;
            lips(p, lip, edge, lin, lside, lup);
            // ADR-1618: the vermilion's own roundness. The template's lower lip is flat-fronted, so it
            // lit as one bright slab with a hard lower edge; a dome across each lip (peaking mid-lip,
            // 1.2 mm on the lower lip, 0.6 mm on the upper, fading at the corners) turns its lower
            // half away from a key light and rolls it into the shadow under the lip.
            if (lip > 0) {
                const float across = std::sin(3.14159265f * clamp01(lin * 0.95f));
                const float along = 1.0f - smooth(0.5f, 1.0f, lside);
                dome = lip * across * along * (lup ? 6.0f : 12.0f);
            }
            if (lip > 0) {
                // Main furrows plus finer, shorter ones between them, broken along their length.
                // ADR-1581: the noise varies with x and y only. With z in it, its zero contours on the
                // domed lower lip closed into rings (a fingerprint in the highlight), not vertical grooves.
                const float f1 = 1.0f - smooth(0.0f, 0.35f, std::abs(n_(pm.x * (1 / 1.3f), pm.y * (1 / 6.0f), 17.0f)));
                const float f2 = 1.0f - smooth(0.0f, 0.25f, std::abs(m_(pm.x * (1 / 0.55f), pm.y * (1 / 2.5f), 5.0f)));
                furrow = lip * fl * (f1 + 0.45f * f2 * smooth(-0.2f, 0.3f, n_(pm * 0.4f + Vec3{3, 3, 3})));
            }
        }
        // Age (ADR-0720): coarser pores and crepey fine lines.
        const float age = clamp01(look_.age);
        // ADR-1567: on the face the cellular microrelief replaces the isolated pits and the noise
        // line network; the body keeps them.
        float fpore = 0;
        const float micro = face_microrelief(pm, fmm, mix, fpore) * (1.0f + 0.5f * age);
        const float body = 1.0f - clamp01(mix.face);
        return {(body * (-0.5f * pore * (1.0f + 0.35f * age) - 0.22f * net * (1.0f + 0.6f * age)) + 0.3f * lines * (1.0f + 0.8f * age) +
                 0.25f * undul + 0.6f * mix.main * cobble - 0.9f * furrow + micro) *
                    look_.pores + dome,
                std::max(pore * body, fpore), undul};
    }

    // Upper-lid crease (supratarsal fold): where the levator's fibres insert into the lid skin, the
    // skin above folds over the tarsal plate. It follows the lash line about 8 mm above it at
    // mid-lid (6-8 mm in men, 8-10 mm in women of European descent) and runs closer to the margin
    // towards both canthi. Returns its height in metres (a groove about 0.35 mm deep with the fold
    // above it rising 0.15 mm) and `groove` (0..1) for its shading. Zero away from the eyes.
    float crease(Vec3 p, float& groove) const {
        groove = 0;
        float h = 0;
        const float mm = L_.mm;
        for (int k = 0; k < 2; ++k) {
            const Landmarks::Rim& R = L_.eye_rim[k];
            if (!R.ok) continue;
            const Vec3 mid = (R.medial + R.lateral) * 0.5f;
            if (math::length(p - mid) > 26 * mm || p.z < mid.z - 12 * mm || p.y < mid.y - 2 * mm) continue;
            const float side = k == 0 ? 1.0f : -1.0f;
            const float span = std::max(std::abs(R.lateral.x - R.medial.x), 10 * mm);
            const float t = (p.x - R.medial.x) * side / span; // 0 medial .. 1 lateral (unclamped)
            Vec3 at;
            const float du = arc_distance(R.arc[0], p, at);
            if (p.y < at.y) continue;
            const float u = std::clamp(0.8f * t + 0.05f, 0.0f, 1.0f);
            // ADR-0734: a full lid (+) hangs over the crease, so it shows lower and fainter and is
            // gone at +1 (a monolid); a hollow lid (-) shows it higher and deeper.
            const float lf = std::clamp(L_.lid_fold[std::size_t(k)], -1.0f, 1.0f);
            const float H = (2.5f + 3.5f * std::sin(3.14159265f * u)) * (lf > 0 ? 1.0f - 0.45f * lf : 1.0f - 0.25f * lf);
            const float ends = smooth(-0.05f, 0.12f, t) * smooth(1.08f, 0.85f, t) *
                               (lf > 0 ? 1.0f - lf : 1.0f - 0.5f * lf);
            // ADR-2666: a defined crease (+) is deeper, narrower and holds more shadow; under a
            // hooded lid (-) the fold covers it, so it fades to a fifth.
            const float lc = std::clamp(L_.lid_crease[std::size_t(k)], -1.0f, 1.0f);
            // The relief does not deepen: the mesh's own fold carries the step, and a steeper
            // groove on top turns the normals in the crease away from a key light, where skin
            // shading leaves only its red wrap (an orange line). The shadow does the rest.
            const float def = lc > 0 ? 1.0f + 1.4f * lc : 1.0f + 0.8f * lc;
            const float relief = lc > 0 ? 1.0f : def;
            const float g = std::exp(-std::pow((du - H) / 1.2f, 2.0f)) * ends;
            const float fold = std::exp(-std::pow((du - H - 1.6f) / 1.4f, 2.0f)) * ends;
            groove = std::max(groove, std::min(g * def, 1.6f));
            h += (-0.25f * g + 0.15f * fold) * relief * mm;
        }
        return h;
    }

    // Elbows, knees and knuckles (ADR-0695): thicker, drier, slightly darker skin over the bony
    // points (more melanin and keratin, pinker over the knee); palms and soles paler (thick
    // epidermis, few melanocytes). `dark` and `pale` are 0..1 masks.
    void limbs(Vec3 p, Vec3 nrm, float& dark, float& pale) const {
        dark = pale = 0;
        const float mm = L_.mm;
        for (int k = 0; k < 2; ++k) {
            const Landmarks::Limb& M = L_.limb[k];
            if (!M.ok) continue;
            if (math::length(p - M.elbow) < 100 * mm) {
                const Vec3 c = M.elbow + M.elbow_back * (12 * mm);
                dark = std::max(dark, gauss(p - c, 22 * mm) * smooth(0.0f, 0.5f, math::dot(nrm, M.elbow_back)));
            }
            if (math::length(p - M.knee) < 140 * mm) {
                const Vec3 c = M.knee + M.knee_front * (35 * mm);
                dark = std::max(dark, 0.8f * gauss(mul(p - c, Vec3{1.0f, 0.75f, 1.0f}), 26 * mm) *
                                          smooth(0.0f, 0.5f, math::dot(nrm, M.knee_front)));
            }
            if (math::length(p - M.palm) < 110 * mm) {
                const float back = math::dot(nrm, M.dorsal);
                for (const Vec3& q : M.knuckles)
                    dark = std::max(dark, 0.9f * gauss(p - q, 8 * mm) * smooth(0.1f, 0.6f, back));
                pale = std::max(pale, gauss(p - M.palm, 55 * mm) * smooth(0.0f, -0.5f, back));
            }
            if (p.y < M.foot.y + 10 * mm && math::length(p - M.foot) < 230 * mm)
                pale = std::max(pale, smooth(-0.3f, -0.8f, nrm.y));
        }
    }

    // ADR-1580: the upper lash line. A hundred or more lash roots in two or three rows within about
    // a millimetre of the margin, with their shadow on the lid, read as a dark line along the upper
    // lid from across a room; the lashes themselves are under a pixel wide there and vanish.
    // 0..1, strongest just above the margin over the lash-bearing part of the lid (from the
    // punctum to the outer corner), none at the inner canthus.
    float upper_lash_line(Vec3 p) const {
        float m = 0;
        const float mm = L_.mm;
        for (int k = 0; k < 2; ++k) {
            const Landmarks::Rim& R = L_.eye_rim[k];
            if (!R.ok) continue;
            const Vec3 mid = (R.medial + R.lateral) * 0.5f;
            if (math::length(p - mid) > 22 * mm || p.y < mid.y - 4 * mm) continue;
            const float side = k == 0 ? 1.0f : -1.0f;
            const float span = std::max(std::abs(R.lateral.x - R.medial.x), 10 * mm);
            const float t = (p.x - R.medial.x) * side / span;
            Vec3 at, lo_at;
            const float du = arc_distance(R.arc[0], p, at), dl = arc_distance(R.arc[1], p, lo_at);
            if (dl < du) continue;
            const float ends = smooth(0.10f, 0.22f, t) * smooth(1.04f, 0.92f, t);
            // Darkest over the first 0.5 mm, fading by about 2 mm; wider laterally.
            const float w = 1.3f + 0.6f * clamp01(t);
            m = std::max(m, std::exp(-std::pow(std::max(du - 0.3f, 0.0f) / w, 2.0f)) * ends);
        }
        return m;
    }

    // Lower lid margin: the last 1-2 mm of skin before the waterline is thin, wet and pinker
    // (capillaries close under a thin epidermis), not the colour of the cheek.
    float lower_margin(Vec3 p) const {
        float m = 0;
        const float mm = L_.mm;
        for (int k = 0; k < 2; ++k) {
            const Landmarks::Rim& R = L_.eye_rim[k];
            if (!R.ok) continue;
            const Vec3 mid = (R.medial + R.lateral) * 0.5f;
            if (math::length(p - mid) > 22 * mm || p.y > mid.y + 2 * mm) continue;
            Vec3 at, up_at;
            const float dl = arc_distance(R.arc[1], p, at), du = arc_distance(R.arc[0], p, up_at);
            if (du < dl) continue;
            m = std::max(m, std::exp(-std::pow(dl / 1.6f, 2.0f)));
        }
        return m;
    }

    Shade operator()(Vec3 p, Vec3 nrm, float footprint) const {
        const Vec3 pm = p * (1.0f / L_.mm);
        // Masks.
        const Face f = face(p, nrm);
        const Relief rf = relief(p, footprint, mix_of(f));
        const float pore = rf.pore, undul = rf.undul;
        Vec3 c = base_;
        // Melanin mottling (large soft blotches) and a little chroma variation.
        const float blot = n_.fbm(pm * (1 / 35.0f) + Vec3{3, 1, 7}, 3);
        c = c * (1.0f + 0.14f * blot);
        // ADR-1544: uneven pigment and blood at 4-15 mm on the face (real skin varies 3-6 % in
        // brightness patch to patch; the bake had about 1 %), the red channel varying on its own
        // where capillaries are denser.
        if (f.face > 0) {
            const float mel = n_.fbm(pm * (1 / 6.0f) + Vec3{91, 13, 5}, 2);
            const float hb = n_.fbm(pm * (1 / 11.0f) + Vec3{23, 61, 2}, 2);
            c = c * (1.0f + 0.11f * f.face * mel);
            c = mul(c, Vec3{1.0f, 1.0f - 0.06f * f.face * hb, 1.0f - 0.05f * f.face * hb});
        }
        // Regional undertones (as on photographed faces): a yellower forehead, a redder middle
        // third, a darker, cooler orbit.
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{1.02f, 1.0f, 0.93f}, f.forehead));
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.90f, 0.86f, 0.90f}, 0.6f * f.socket));
        const float hue = n_(pm * (1 / 60.0f) + Vec3{77, 5, 1});
        c = mul(c, Vec3{1.0f + 0.03f * hue, 1.0f, 1.0f - 0.03f * hue});
        // Haemoglobin: cheeks, nose, ears, chin; deeper tones show it less.
        const float blood = clamp01(look_.flush * (0.9f * f.cheek + 0.7f * f.nose + 0.8f * f.ear + 0.3f * f.chin)) *
                            (1.0f - 0.6f * clamp01(look_.tone));
        c = mul(c, Vec3{1.0f, 1.0f - 0.30f * blood, 1.0f - 0.24f * blood});
        // Broken capillaries and small red spots around the nose and on the cheeks.
        const float spot = smooth(0.55f, 0.75f, m_(pm * (1 / 2.2f) + Vec3{13, 17, 19})) *
                           clamp01(f.nose + 0.6f * f.cheek + 0.3f * f.chin);
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.98f, 0.80f, 0.82f}, 0.2f * spot * /* ADR-1610: was 0.5, an orange-red rash of dots on the nose */ (1.0f - 0.6f * clamp01(look_.tone))));
        // Beard shadow: shaved follicles read as a blue-grey cast plus dark dots ~0.8 mm apart.
        float follicle = 0;
        if (look_.stubble > 0 && f.beard > 0) {
            // ADR-1920: a square-root response, so half stubble reads as a light five o'clock shadow
            // rather than nothing (the old linear slider was invisible below about 0.6).
            const float sb = std::sqrt(clamp01(look_.stubble)) * f.beard;
            // ADR-1920: once a texel is wider than the follicle spacing the dots are not dropped but
            // replaced by their mean cover (about a third of the skin), so the shadow keeps its weight
            // at portrait distance; before, stubble 0.5 left a 2048 px face almost bare.
            const float dots = smooth(0.45f, 0.70f, m_(pm * (1 / 0.45f) + Vec3{29, 3, 11}));
            const float resolved = smooth(2.0f, 4.0f, 0.8f / (footprint / L_.mm));
            follicle = lerp(0.32f, dots, resolved);
            // ADR-1920: the cut hairs show through the translucent epidermis as a grey-blue-green
            // cast (deeper than the old 0.80/0.84/0.88 at 70 %), strongest over the chin and
            // moustache where the follicles are densest, fading onto the cheek.
            const float moustache = smooth(30 * L_.mm, 18 * L_.mm, std::abs(p.x - L_.cx)) *
                                    smooth(L_.mouth_mid.y - 2 * L_.mm, L_.mouth_mid.y + 4 * L_.mm, p.y);
            const float dense = clamp01(0.55f + 0.45f * (f.chin + moustache));
            const float tone_k = 1.0f - 0.55f * clamp01(look_.tone); // deeper skin hides the cast
            c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.60f, 0.67f, 0.72f}, 0.9f * sb * dense * tone_k)); // ADR-1924: deeper (was 0.70, 0.76, 0.80 at 0.85)
            // The hair stubs seen through the skin are cooler than the hair colour itself (Rayleigh
            // scatter in the dermis above them), so the dark target is half the hair, half a grey-blue.
            const float lum = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
            const Vec3 stub = lerp(math::min(hair_, c * 0.45f), Vec3{0.36f, 0.42f, 0.47f} * lum, 0.5f);
            c = lerp(c, stub, clamp01((0.85f * follicle + 0.16f) * sb * dense)); // ADR-1924: was 0.75 / 0.10
        }
        // Under-eye: thin, slightly darker and cooler skin.
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.86f, 0.80f, 0.86f}, f.under_eye));
        // Upper eyelid: a touch darker and pinker.
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.93f, 0.85f, 0.85f}, f.lid));
        float knob = 0, pale = 0;
        limbs(p, nrm, knob, pale);
        if (knob > 0) c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.86f, 0.77f, 0.74f}, 0.55f * knob));
        if (pale > 0) c = lerp(c, mul(c, Vec3{1.10f, 1.02f, 0.98f}) + Vec3{0.02f, 0.01f, 0.01f}, 0.6f * pale * (0.5f + clamp01(look_.tone)));
        // ADR-1580: the upper lash line, toward the lash colour (near black, a little of the hair's).
        if (const float ll = upper_lash_line(p); ll > 0) c = lerp(c, math::min(c, hair_ * 0.35f + Vec3{0.012f, 0.010f, 0.009f}), 0.75f * ll);
        const float lmargin = lower_margin(p);
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.92f, 0.70f, 0.68f}, 0.7f * lmargin));
        // The lid crease: a soft, slightly pinker shadow line in the fold.
        float crease_g = 0;
        crease(p, crease_g);
        c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.88f, 0.80f, 0.80f}, std::min(0.5f * crease_g, 0.75f)));
        // Freckles: small melanin spots on the face and shoulders.
        if (look_.freckles > 0) {
            const float fr = smooth(0.62f - 0.25f * look_.freckles, 0.72f - 0.25f * look_.freckles, m_(pm * (1 / 1.6f))) *
                             smooth(0.0f, 0.4f, m_.fbm(pm * (1 / 25.0f), 2) + 0.2f) * std::max(f.cheek * 1.4f + f.nose, f.face * 0.6f);
            c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.72f, 0.62f, 0.52f}, clamp01(fr * look_.freckles)));
        }
        // Age (ADR-0720): sallower and more mottled, darker under the eyes, and solar lentigines
        // (flat brown spots 2-6 mm across) where the sun reaches: the face and the backs of the hands.
        if (look_.age > 0) {
            const float age = clamp01(look_.age);
            c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{1.0f, 0.965f, 0.90f}, 0.6f * age));
            c = c * (1.0f + 0.10f * age * blot);
            c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.93f, 0.88f, 0.92f}, age * f.under_eye));
            float sun = f.face * (0.5f + 0.5f * clamp01(f.forehead + f.cheek + f.nose));
            for (int k = 0; k < 2; ++k) {
                const Landmarks::Limb& M = L_.limb[k];
                if (M.ok && math::length(p - M.palm) < 120 * L_.mm)
                    sun = std::max(sun, gauss(p - M.palm, 70 * L_.mm) * smooth(0.1f, 0.6f, math::dot(nrm, M.dorsal)));
            }
            if (sun > 0) {
                const float lo = 0.66f - 0.10f * age;
                const float lent = smooth(lo, lo + 0.06f, m_(pm * (1 / 3.5f) + Vec3{51, 23, 7})) *
                                   smooth(-0.1f, 0.4f, m_.fbm(pm * (1 / 40.0f) + Vec3{2, 9, 4}, 2));
                c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.74f, 0.60f, 0.46f}, clamp01(1.4f * lent * sun * age) * (1.0f - 0.5f * clamp01(look_.tone))));
            }
        }
        // Lips: the vermilion, redder and darker, with vertical furrows.
        Vec3 lip_tone{1, 1, 1};
        if (f.lip > 0) {
            // ADR-1581: rosier (more blue against the skin's own warm base; was 0.80, 0.48, 0.50,
            // which turned salmon-orange on a warm base), and the colour furrows vertical (no z).
            // ADR-1632: half toward a fixed muted rose. A pure multiply of the warm skin base stayed
            // salmon-orange once the subsurface red and the warm key were added; natural vermilion is
            // a desaturated rose, closer to the base in value than in hue.
            // ADR-1921: calibrated to measured vermilion colour. Natural lips are only about 10 L*
            // darker than the cheek, +7 a* and -6 b* (cross-polarised lip and cheek colorimetry),
            // which is (0.78, 0.58, 0.72) of the skin in linear RGB: blue held above green, so the
            // lip turns rose rather than orange. The old mix (about 0.63, 0.33, 0.38) was twice as
            // saturated, and with the inner tone below read as a painted salmon slab. Flush deepens it.
            const float lip_blood = clamp01(look_.flush);
            const Vec3 lip = mul(base_, lerp(Vec3{0.80f, 0.60f, 0.76f}, Vec3{0.74f, 0.48f, 0.64f}, lip_blood)) * (1.0f - 0.15f * clamp01(look_.tone));
            const float furrow = 0.06f * n_(pm.x * 1.6f, pm.y * 0.25f, 0.0f);
            // ADR-1618: the vermilion is not one colour. It is deepest and most saturated at the
            // wet inner line where the mucosa shows, darker toward the corners, a little darker on
            // the upper lip, and the furrows hold a darker tone, so the lip reads as a soft volume
            // rather than a flat painted slab.
            const float inner = 1.0f - smooth(0.0f, 0.45f, f.lip_in);
            const float corner = smooth(0.55f, 0.95f, f.lip_side);
            const float groove = smooth(0.2f, 0.75f, 1.0f - std::abs(n_(pm.x * (1 / 1.3f), pm.y * (1 / 6.0f), 17.0f)) / 0.35f);
            Vec3 tone = lerp(Vec3{1, 1, 1}, Vec3{0.84f, 0.74f, 0.80f}, 0.75f * inner); // ADR-1921: was 0.80/0.66/0.72 at 85 %
            tone = mul(tone, lerp(Vec3{1, 1, 1}, Vec3{0.84f, 0.80f, 0.82f}, corner));
            tone = mul(tone, f.lip_upper ? Vec3{0.93f, 0.91f, 0.92f} : Vec3{1.03f, 1.02f, 1.02f});
            tone = tone * (1.0f - 0.10f * groove * (1.0f - inner));
            lip_tone = tone;
            // ADR-1902: natural vermilion pales over its outer quarter toward the border, so the lip
            // reads as a soft volume edged by the white roll rather than a painted outline (lipstick
            // below still fills to the border).
            const float outer = smooth(0.62f, 1.0f, f.lip_in);
            c = lerp(c, mul(lip, tone) * (1.0f + furrow), f.lip * (1.0f - 0.30f * outer));
        }
        // The vermilion border: a thin, slightly lighter ridge (the "white roll").
        c = c * (1.0f + 0.08f * f.lip_edge); // ADR-1902: 8 % (was 6 % on the border line)
        // Brow under-tone beneath the hair strands: stroke noise stretched along the brow.
        float brow = 0;
        if (f.brow > 0 && look_.brows > 0) {
            const float stroke = smooth(-0.1f, 0.5f, m_(pm.x * 0.35f, pm.y * 2.2f, pm.z * 0.35f));
            brow = clamp01(f.brow * look_.brows * (0.6f + 0.6f * stroke)); // ADR-1586: denser fill
            // Under-tone only: the hairs are geometry (ADR-0616); this darkens the skin between them.
            // ADR-1586: 50 % toward a darker under-tone (was 30 % toward base * 0.45): the skin between
            // the hairs is shadowed by them, so the gaps no longer read as bright skin speckle.
            c = lerp(c, math::min(hair_ * 1.2f, base_ * 0.38f), 0.85f * brow);
        }
        // Makeup (ADR-0671): shadow and blush tint the skin, lipstick replaces the vermilion
        // colour, liner covers last.
        const Makeup& mk = look_.makeup;
        const auto rgb = [](const std::array<float, 3>& a) { return Vec3{a[0], a[1], a[2]}; };
        if (f.blush > 0) {
            const Vec3 bc = rgb(mk.blush_color);
            const float peak = std::max({bc.x, bc.y, bc.z, 1e-3f});
            c = mul(c, lerp(Vec3{1, 1, 1}, bc / peak, 0.55f * clamp01(mk.blush) * f.blush));
        }
        if (f.shadow > 0) c = lerp(c, mul(rgb(mk.shadow_color), Vec3{1, 1, 1} + c * 0.5f), 0.75f * clamp01(mk.shadow) * f.shadow);
        if (mk.lipstick > 0 && f.lip > 0) {
            const float furrow = 0.08f * n_(pm.x * 1.6f, pm.y * 0.25f, pm.z * 1.6f);
            c = lerp(c, mul(rgb(mk.lip_color), lerp(Vec3{1, 1, 1}, lip_tone, 0.7f)) * (1.0f + furrow), clamp01(mk.lipstick) * f.lip);
        }
        const float liner = clamp01(std::max(clamp01(mk.liner) * f.liner, clamp01(mk.lower_liner) * f.lower_liner));
        if (liner > 0) c = lerp(c, rgb(mk.liner_color), liner);
        // Pores read darker (cavity), the large sebaceous ones on the nose a little more. ADR-1567:
        // 12 % on the face (it was 4.5 %, under the eye's threshold, so the albedo showed no pores
        // at all; a cross-polarised scan's pores and furrows are 10-25 % darker than the plateaus).
        // ADR-1610: half as dark on the nose, whose sparse 0.9 mm sebaceous pits read as an orange rash
        // of separate dots; their relief still shades them.
        const float cavity = 1.0f - (0.02f + 0.12f * f.face) * pore * (1.0f - 0.5f * clamp01(f.nose * 1.3f));
        // ADR-1923: a pore's floor is keratin and sebum, not deeper skin: darken toward a muted
        // grey-brown of the skin's own luminance, not a more saturated copy of it (multiplying an
        // orange skin by 0.88 drew the nose's sebaceous pits as an orange-red rash).
        {
            const float lum = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
            const Vec3 floor_c = lerp(c, Vec3{lum * 1.08f, lum * 1.0f, lum * 0.90f}, 0.6f) * cavity;
            c = lerp(c * cavity, floor_c, clamp01(pore));
        }
        // ADR-1510: fine pigment variation and small imperfections, kept faint so the skin stays
        // clean: melanin speckle at 1-2 mm, a few flat pale-brown macules (1-2 mm), a pinker alar
        // crease and nasal sidewall (the facial artery's branches under thin skin).
        if (f.face > 0) {
            const float tone = clamp01(look_.tone);
            const float speck = m_(pm * (1 / 1.3f) + Vec3{61, 2, 37});
            c = c * (1.0f + 0.08f * f.face * speck);
            const float mac = smooth(0.80f, 0.86f, m_(pm * (1 / 1.8f) + Vec3{7, 77, 3})) *
                              smooth(0.1f, 0.5f, m_.fbm(pm * (1 / 30.0f) + Vec3{4, 8, 15}, 2));
            c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{0.90f, 0.84f, 0.78f}, 0.55f * mac * f.face * (1.0f - f.lip)));
            c = mul(c, lerp(Vec3{1, 1, 1}, Vec3{1.0f, 0.88f, 0.88f}, 0.35f * f.perinasal * (1.0f - 0.6f * tone)));
        }

        // ADR-1544: 0.55 on the face (Unreal's skin guidance starts near 0.4-0.5 with its dual
        // lobes; 0.62 left the face matte and the highlight too wide to show its texture).
        float rough = 0.62f - 0.07f * f.face + 0.06f * undul;
        // ADR-1544: oil and dryness in patches (sebum spreads unevenly), so the highlight breaks
        // into islands instead of one even sheen.
        rough += 0.07f * f.face * n_.fbm(pm * (1 / 7.0f) + Vec3{3, 33, 71}, 2);
        rough = lerp(rough, 0.45f, f.tzone);    // forehead and nose: oilier
        if (look_.sheen > 0) { // ADR-0778: oily highlights on the T-zone, nose tip and cheekbone tops
            const float oily = std::max({f.tzone, f.nose, 0.7f * f.cheek_top});
            rough = lerp(rough, 0.37f, clamp01(look_.sheen) * oily); // ADR-1618: 0.37 (was 0.30): pore normals broke a 0.30 lobe into white glitter on the nose ridge
            rough = lerp(rough, 0.48f, 0.5f * clamp01(look_.sheen) * f.face * (1.0f - oily));
        }
        rough = lerp(rough, 0.52f, f.lip);      // moist lips (ADR-1581: 0.45, was 0.38, a plastic sheen; ADR-1610: 0.52, the broad sheen washed the lower lip out)
        // ADR-1618: wet at the inner line (the highlight band of a closed mouth), drier at the border.
        rough = lerp(rough, lerp(0.34f, 0.58f, smooth(0.15f, 0.7f, f.lip_in)), f.lip);
        rough = lerp(rough, 0.38f - 0.2f * clamp01(mk.gloss), clamp01(mk.lipstick + mk.gloss) * f.lip);
        rough = lerp(rough, 0.45f, liner);
        rough = lerp(rough, 0.52f, f.under_eye);
        rough = lerp(rough, 0.70f, brow);
        rough = lerp(rough, 0.66f, 0.8f * follicle);
        rough += 0.06f * pore;
        rough = lerp(rough, 0.36f, 0.6f * lmargin);
        rough = lerp(rough, 0.72f, 0.6f * knob);
        // Vellus hair (ADR-1510): densest on the cheeks, jaw, temples, forehead sides and upper lip,
        // thinner on the nose and the T-zone, none on the vermilion, lids and the lid margins.
        float fuzz = 0;
        if (f.face > 0) {
            fuzz = f.face * (0.55f + 0.45f * clamp01(f.cheek + f.beard + 0.6f * f.forehead));
            fuzz *= (1.0f - 0.6f * clamp01(f.nose * 1.3f)) * (1.0f - 0.4f * f.tzone) * (1.0f - f.lip) * (1.0f - 0.8f * f.lid) *
                    (1.0f - 0.7f * f.under_eye) * (1.0f - brow) * (1.0f - lmargin);
            fuzz *= 0.75f + 0.25f * n_(pm * (1 / 6.0f) + Vec3{2, 71, 9});
        }
        return {c, rf.height, std::clamp(rough, 0.2f, 0.95f), (1.0f - 0.25f * pore) * (1.0f - 0.35f * crease_g), clamp01(fuzz)};
    }

private:
    struct Face {
        float face{0}, lip{0}, cheek{0}, nose{0}, ear{0}, chin{0}, under_eye{0}, lid{0}, brow{0}, tzone{0}, cheek_top{0};
        float perinasal{0}; // the medial cheeks beside the nose and the alar creases (ADR-1510)
        float beard{0};    // jaw, chin, upper lip and sideburns (where a beard grows)
        float forehead{0}; // above the brows
        float socket{0};   // the orbit around the eye, wider than the lid and tear trough
        float lip_edge{0}; // the vermilion border
        float lip_in{0}, lip_side{0}; // ADR-1618: lip line (0) to border (1); mid-lip (0) to corner (1)
        bool lip_upper{false};
        // Makeup (ADR-0671).
        float liner{0}, lower_liner{0}, shadow{0}, blush{0};
    };
    static float gauss(Vec3 d, float r) noexcept { return std::exp(-math::dot(d, d) / (r * r)); }

    // ADR-1510: the pore mix of a point from its face masks (see PoreMix).
    PoreMix mix_of(const Face& f) const {
        PoreMix m;
        if (f.face <= 0) return m;
        const float nose = clamp01(f.nose * 1.3f), peri = clamp01(f.perinasal);
        const float eye = clamp01(std::max(f.under_eye * 1.2f, f.lid) + 0.5f * f.socket);
        const float lip = clamp01(f.lip);
        const float face = clamp01(f.face);
        // Large sebaceous pores: nose, beside it, the central forehead and the chin.
        m.large = clamp01(1.0f * nose + 0.75f * peri + 0.35f * f.tzone * (1.0f - nose) + 0.4f * f.chin) * (1.0f - eye);
        m.size = 1.0f + 0.30f * nose + 0.15f * peri - 0.45f * eye;
        m.main = lerp(1.0f, 0.35f, eye) * (1.0f + 0.15f * clamp01(f.cheek + f.forehead));
        // The visible pores are sparser than the follicles: about 1 mm apart on the cheeks and
        // the forehead (50-100 per cm²), 0.6 mm on the nose and beside it, 0.7 mm under the eyes
        // where they are also small. Packed at the follicles' 0.35-0.5 mm they fused into an even
        // texel noise; at these spacings each pit stays a separate dot a few texels wide on a
        // 4096 atlas, deeper so it holds a little shadow and breaks up the highlight.
        m.spacing = lerp(0.5f, lerp(lerp(0.95f, 0.6f, clamp01(nose + peri)), 0.7f, eye), face);
        // ADR-1923: 35 % shallower on the nose: its sparse sebaceous pits, deep enough to hold a
        // shadow, turned to red dots once the scattering blur refilled them with red light.
        m.depth = lerp(1.0f, 1.7f, face) * (1.0f - 0.4f * eye) * (1.0f - 0.35f * nose);
        m.fine = lerp(0.6f, 0.3f, face) * (1.0f - 0.3f * nose);
        m.lines = lerp(1.0f, 0.75f, face) + 0.5f * eye; // finer, denser lines on the thin lid skin
        m.stretch = 0.35f * clamp01(f.cheek + peri) * (1.0f - nose);
        m.face = face * (1.0f - lip);
        m.eye = eye;
        // The vermilion has no follicles; its relief is the lip furrows.
        m.large *= 1.0f - lip, m.main *= 1.0f - lip, m.fine *= 1.0f - lip, m.lines *= 1.0f - 0.8f * lip;
        return m;
    }

    Face face(Vec3 p, Vec3 nrm) const {
        Face f;
        const float mm = L_.mm;
        const Vec3 ec = (L_.eye[0] + L_.eye[1]) * 0.5f;
        if (p.y < L_.mouth_mid.y - 90 * mm || p.y > ec.y + 110 * mm) return f; // far from the head
        const float front = smooth(-0.1f, 0.4f, nrm.z);
        f.face = front * smooth(ec.z - 40 * mm, ec.z - 15 * mm, p.z) * smooth(L_.mouth_mid.y - 45 * mm, L_.mouth_mid.y - 25 * mm, p.y);
        for (int k = 0; k < 2; ++k) {
            f.cheek = std::max(f.cheek, gauss(p - L_.cheek[k], 20 * mm) * front);
            f.cheek_top = std::max(f.cheek_top, gauss(mul(p - L_.cheek[k] - Vec3{0, 10 * mm, 4 * mm}, Vec3{0.8f, 1.6f, 1.0f}), 14 * mm) * front);
            f.ear = std::max(f.ear, gauss(mul(p - L_.ear[k], Vec3{1.6f, 0.9f, 1.0f}), 26 * mm));
            const float side = k == 0 ? 1.0f : -1.0f;
            const Vec3 e = L_.eye[k];
            const float xl = (p.x - e.x) * side / mm, yl = (p.y - e.y) / mm; // lateral, up (mm)
            const float fwd = smooth(e.z - 5 * mm, e.z + 5 * mm, p.z);
            // Under-eye crescent (the tear trough) and the upper lid.
            const float ue = std::exp(-std::pow((xl + 2) / 11.0f, 2.0f) - std::pow((yl + 11) / 4.5f, 2.0f));
            f.under_eye = std::max(f.under_eye, 0.8f * ue * fwd);
            const float lid = std::exp(-std::pow(xl / 12.0f, 2.0f) - std::pow((yl - 6) / 4.0f, 2.0f));
            f.lid = std::max(f.lid, lid * fwd);
            // Brow: an arc from the medial head (-17 mm by default) to the tail (+24 mm), thick
            // medially; each side in its own groom (ADR-1365).
            const BrowShape bs = brow_for_side(L_.brows, L_.brow_side, k);
            const float head = detail::brow_head_mm(bs), tail = detail::brow_tail_mm(bs);
            if (xl > head - 3 && xl < tail + 4) {
                const float t = clamp01((xl - head) / (tail - head));
                const float yc = detail::brow_spine(t, bs);
                const float half = detail::brow_half_thickness(t, bs);
                const float along = smooth(head - 3, head + 2, xl) * smooth(tail + 3, tail - 2, xl);
                // ADR-1586: centred 0.8 mm up (the hairs lean up and out of their roots) and 1 mm softer.
                const float across = smooth(half + 2.2f, half - 0.8f, std::abs(yl - yc - 0.8f));
                f.brow = std::max(f.brow, along * across * front);
            }
        }
        if (makeup_) paint_makeup(p, f);
        f.nose = gauss(mul(p - L_.nose_tip, Vec3{1.0f, 0.8f, 1.0f}), 13 * mm) * front;
        for (int k = 0; k < 2; ++k) {
            const float side = k == 0 ? 1.0f : -1.0f;
            const Vec3 pc = L_.nose_tip + Vec3{side * 19 * mm, 4 * mm, -14 * mm};
            f.perinasal = std::max(f.perinasal, gauss(mul(p - pc, Vec3{1.0f, 0.75f, 1.0f}), 12 * mm) * front);
        }
        const Vec3 chin = L_.mouth_mid + Vec3{0, -35 * mm, -5 * mm};
        f.chin = gauss(p - chin, 16 * mm) * front;
        // T-zone: forehead centre band and the nose bridge.
        const float mid = smooth(28 * mm, 8 * mm, std::abs(p.x - L_.cx));
        f.tzone = front * mid * smooth(L_.nose_tip.y - 10 * mm, L_.nose_tip.y, p.y) * smooth(ec.y + 75 * mm, ec.y + 55 * mm, p.y);
        lips(p, f.lip, f.lip_edge, f.lip_in, f.lip_side, f.lip_upper);
        // Beard: below a line from under the nose (midline) through the lower cheek to the front of
        // the ear (sideburn), above the jaw's underside, not on the lips or nostrils.
        {
            const float ax = std::abs(p.x - L_.cx) / mm;
            // The cheek line rises gently from the moustache to the lower cheek; only near the ear
            // (the sideburn) does the beard reach eye level.
            const float cheek_line =
                ax < 22 ? lerp(L_.nose_tip.y - 9 * mm, L_.nose_tip.y - 14 * mm, ax / 22)
                        : lerp(L_.nose_tip.y - 14 * mm, L_.nose_tip.y - 7 * mm, clamp01((ax - 22) / 30)); // ADR-1924: was -2 mm
            const float ear_z = 0.5f * (L_.ear[0].z + L_.ear[1].z);
            const float near_ear = smooth(ear_z + 32 * mm, ear_z + 18 * mm, p.z);
            const float top = lerp(cheek_line, ec.y - 4 * mm, near_ear);
            f.beard = smooth(top + 4 * mm, top - 8 * mm, p.y) *
                      smooth(L_.mouth_mid.y - 85 * mm, L_.mouth_mid.y - 55 * mm, p.y) *
                      smooth(ear_z + 2 * mm, ear_z + 10 * mm, p.z) * (1.0f - f.lip) *
                      (1.0f - gauss(mul(p - L_.nose_tip, Vec3{0.8f, 1.2f, 1.0f}), 9 * mm));
            f.forehead =
                front * smooth(ec.y + 22 * mm, ec.y + 35 * mm, p.y) * smooth(ec.y + 95 * mm, ec.y + 75 * mm, p.y);
            for (int k = 0; k < 2; ++k) {
                const Vec3 e = L_.eye[k];
                f.socket = std::max(f.socket,
                                    gauss(mul(p - (e + Vec3{0, 2 * mm, 0}), Vec3{0.8f, 1.0f, 1.0f}), 19 * mm) * front);
            }
        }
        return f;
    }

    // Nearest point on an arc: distance (mm) and the point.
    float arc_distance(const std::vector<std::array<Vec3, 2>>& arc, Vec3 p, Vec3& at) const {
        float d2 = std::numeric_limits<float>::max();
        for (const auto& [a, c] : arc) {
            const Vec3 ab = c - a;
            const float tt = std::clamp(math::dot(p - a, ab) / std::max(math::dot(ab, ab), 1e-12f), 0.0f, 1.0f);
            const Vec3 r = a + ab * tt, d = p - r;
            const float dd = math::dot(d, d);
            if (dd < d2) d2 = dd, at = r;
        }
        return std::sqrt(d2) / L_.mm;
    }

    // Liner, lower liner, shadow and blush masks around each eye and cheek (ADR-0671).
    void paint_makeup(Vec3 p, Face& f) const {
        const Makeup& mk = look_.makeup;
        const float mm = L_.mm;
        for (int k = 0; k < 2; ++k) {
            const float side = k == 0 ? 1.0f : -1.0f;
            if (mk.blush > 0) {
                const Vec3 c = L_.cheek[k] + Vec3{side * 6 * mm, 7 * mm, -3 * mm};
                f.blush = std::max(f.blush, gauss(mul(p - c, Vec3{0.8f, 1.25f, 1.0f}), 21 * mm));
            }
            const Landmarks::Rim& R = L_.eye_rim[k];
            if (!R.ok) continue;
            const Vec3 mid = (R.medial + R.lateral) * 0.5f;
            if (math::length(p - mid) > 32 * mm || p.z < mid.z - 14 * mm) continue;
            const float span = std::max(std::abs(R.lateral.x - R.medial.x), 10 * mm);
            const float t = clamp01((p.x - R.medial.x) * side / span); // 0 medial .. 1 lateral
            Vec3 up_at, lo_at;
            const float du = arc_distance(R.arc[0], p, up_at), dl = arc_distance(R.arc[1], p, lo_at);
            const bool above = p.y > up_at.y - 0.15f * mm && du <= dl + 0.5f;
            const bool below = p.y < lo_at.y + 0.15f * mm && dl < du;
            // Past the lateral canthus, along the eye axis (mm), and height above the canthus.
            const float past = (p.x - R.lateral.x) * side / mm, height = (p.y - R.lateral.y) / mm;
            const float inside = smooth(1.5f, -0.5f, past); // fades the arc masks beyond the corner
            if (mk.liner > 0) {
                const float w = mk.liner_width * (0.6f + 1.2f * std::pow(t, 1.4f));
                float m = above ? smooth(w + 0.35f, w - 0.25f, du) * inside * smooth(0.0f, 0.12f, t) : 0.0f;
                if (mk.wing > 0 && past > -1.0f) {
                    const float len = 7.0f * mk.wing;
                    const float u = std::max(past, 0.0f);
                    const float half = 0.55f * w * std::max(0.0f, 1.0f - u / len);
                    const float vc = 0.45f * u + 0.35f * w; // rises ~24 degrees out of the corner
                    m = std::max(m, smooth(half + 0.3f, half - 0.2f, std::abs(height - vc)) * smooth(len + 0.3f, len - 0.3f, u) *
                                        smooth(-1.0f, 0.0f, past));
                }
                f.liner = std::max(f.liner, m);
            }
            if (mk.lower_liner > 0 && below) {
                const float w = 0.75f * mk.liner_width;
                f.lower_liner = std::max(f.lower_liner, smooth(w + 0.4f, w - 0.2f, dl) * smooth(0.25f, 0.6f, t) * inside);
            }
            if (mk.shadow > 0 && above) {
                // From the lash line up to the crease (~9 mm), deeper laterally, and a soft smoke
                // past the corner.
                const float reach = 9.0f + 3.0f * t;
                const float m = smooth(reach, reach * 0.35f, du) * (0.45f + 0.55f * t) * smooth(8.0f, 2.0f, past);
                f.shadow = std::max(f.shadow, m);
            }
        }
    }

    const Landmarks& L_;
    SkinLook look_;
    Noise n_, m_;
    Vec3 base_, hair_;
    bool makeup_{false};
};

struct Maps {
    std::uint32_t size;
    std::vector<std::uint8_t> color, normal, orm;
    std::vector<std::uint8_t> filled;
};

// Grows filled texels outward so bilinear/mip sampling at UV seams finds skin colour.
void dilate(Maps& m, int passes) {
    static constexpr std::array<std::pair<int, int>, 4> kSteps{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
    const int S = int(m.size);
    std::vector<std::uint8_t> next;
    for (int pass = 0; pass < passes; ++pass) {
        next = m.filled;
        for (int y = 0; y < S; ++y)
            for (int x = 0; x < S; ++x) {
                const std::size_t i = std::size_t(y) * std::size_t(S) + std::size_t(x);
                if (m.filled[i]) continue;
                int from = -1;
                for (const auto& [dx, dy] : kSteps) {
                    const int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= S || ny >= S) continue;
                    const std::size_t j = std::size_t(ny) * std::size_t(S) + std::size_t(nx);
                    if (m.filled[j]) {
                        from = int(j);
                        break;
                    }
                }
                if (from < 0) continue;
                for (auto* img : {&m.color, &m.normal, &m.orm})
                    for (int c = 0; c < 4; ++c) (*img)[i * 4 + std::size_t(c)] = (*img)[std::size_t(from) * 4 + std::size_t(c)];
                next[i] = 1;
            }
        m.filled.swap(next);
    }
}

// Short-range ambient occlusion per skin vertex (ADR-0635): the fraction of a cosine-weighted
// hemisphere blocked within 25 mm by the body's opaque, single-sided parts (skin, eyes, mouth), with
// nearer hits counting more. It darkens creases the shading cannot see on a smooth mesh: the
// nasolabial fold, lid crease, nostrils, mouth corners, ears, armpits, between fingers. 32 rays
// per vertex through a 6 mm grid of triangles; Moller-Trumbore intersection.
std::vector<float> vertex_occlusion(const Body& b, float mm) {
    const BodyPart& skin = b.parts[0];
    std::vector<float> ao(b.positions.size(), 1.0f);
    std::vector<std::array<std::uint32_t, 3>> tris;
    for (const BodyPart& p : b.parts) {
        if (p.double_sided || p.base_color[3] < 1.0f || p.alpha_cutoff > 0) continue;
        for (std::uint32_t i = 0; i + 2 < p.index_count; i += 3)
            tris.push_back(
                {b.indices[p.first_index + i], b.indices[p.first_index + i + 1], b.indices[p.first_index + i + 2]});
    }
    if (tris.empty()) return ao;
    const float R = 25.0f * mm, cell = 6.0f * mm;
    Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
    for (const auto& t : tris)
        for (const std::uint32_t v : t)
            lo = math::min(lo, b.positions[v]), hi = math::max(hi, b.positions[v]);
    const int nx = int((hi.x - lo.x) / cell) + 1, ny = int((hi.y - lo.y) / cell) + 1,
              nz = int((hi.z - lo.z) / cell) + 1;
    const auto cell_of = [&](Vec3 q, int& cx, int& cy, int& cz) {
        cx = int(std::floor((q.x - lo.x) / cell)), cy = int(std::floor((q.y - lo.y) / cell)),
        cz = int(std::floor((q.z - lo.z) / cell));
        return cx >= 0 && cy >= 0 && cz >= 0 && cx < nx && cy < ny && cz < nz;
    };
    std::vector<std::uint32_t> start(std::size_t(nx) * std::size_t(ny) * std::size_t(nz) + 1, 0), items;
    {
        std::vector<std::vector<std::uint32_t>> lists(start.size() - 1);
        for (std::uint32_t t = 0; t < tris.size(); ++t) {
            Vec3 a = b.positions[tris[t][0]], c = a;
            for (const std::uint32_t v : tris[t])
                a = math::min(a, b.positions[v]), c = math::max(c, b.positions[v]);
            int x0, y0, z0, x1, y1, z1;
            cell_of(a, x0, y0, z0), cell_of(c, x1, y1, z1);
            for (int z = std::max(z0, 0); z <= std::min(z1, nz - 1); ++z)
                for (int y = std::max(y0, 0); y <= std::min(y1, ny - 1); ++y)
                    for (int x = std::max(x0, 0); x <= std::min(x1, nx - 1); ++x)
                        lists[(std::size_t(z) * std::size_t(ny) + std::size_t(y)) * std::size_t(nx) + std::size_t(x)]
                            .push_back(t);
        }
        for (std::size_t i = 0; i < lists.size(); ++i)
            start[i + 1] = start[i] + std::uint32_t(lists[i].size());
        items.reserve(start.back());
        for (const auto& l : lists)
            items.insert(items.end(), l.begin(), l.end());
    }
    // Cosine-weighted hemisphere about +z (Fibonacci spiral), rotated onto each normal.
    constexpr int kRays = 32;
    std::array<Vec3, kRays> dirs;
    for (int k = 0; k < kRays; ++k) {
        const float r = std::sqrt((float(k) + 0.5f) / float(kRays)), phi = float(k) * 2.39996323f;
        dirs[std::size_t(k)] = Vec3{r * std::cos(phi), r * std::sin(phi), std::sqrt(std::max(0.0f, 1 - r * r))};
    }
    std::vector<std::uint32_t> verts;
    {
        std::vector<std::uint8_t> seen(b.positions.size(), 0);
        for (std::uint32_t i = 0; i < skin.index_count; ++i)
            if (const std::uint32_t v = b.indices[skin.first_index + i]; !seen[v]) seen[v] = 1, verts.push_back(v);
    }
    const auto work = [&](std::size_t v0, std::size_t v1) {
        std::vector<std::uint32_t> stamp(tris.size(), 0);
        std::uint32_t ray_id = 0;
        for (std::size_t vi = v0; vi < v1; ++vi) {
            const std::uint32_t v = verts[vi];
            const Vec3 n = math::normalize(b.normals[v]);
            const Vec3 t =
                math::normalize(std::abs(n.y) < 0.9f ? math::cross(n, Vec3{0, 1, 0}) : math::cross(n, Vec3{1, 0, 0}));
            const Vec3 bt = math::cross(n, t);
            const Vec3 o = b.positions[v] + n * (0.25f * mm);
            float blocked = 0;
            for (const Vec3& d0 : dirs) {
                const Vec3 d = t * d0.x + bt * d0.y + n * d0.z;
                ++ray_id;
                float best = R;
                int last = -1;
                for (float s = 0; s <= R + cell; s += 0.5f * cell) {
                    int cx, cy, cz;
                    if (!cell_of(o + d * std::min(s, R), cx, cy, cz)) continue;
                    const int ci = (cz * ny + cy) * nx + cx;
                    if (ci == last) continue;
                    last = ci;
                    for (std::uint32_t k = start[std::size_t(ci)]; k < start[std::size_t(ci) + 1]; ++k) {
                        const std::uint32_t tri = items[k];
                        if (stamp[tri] == ray_id) continue;
                        stamp[tri] = ray_id;
                        const auto& q = tris[tri];
                        if (q[0] == v || q[1] == v || q[2] == v) continue;
                        const Vec3 p0 = b.positions[q[0]], e1 = b.positions[q[1]] - p0, e2 = b.positions[q[2]] - p0;
                        const Vec3 pv = math::cross(d, e2);
                        const float det = math::dot(e1, pv);
                        if (std::abs(det) < 1e-14f) continue;
                        const float inv = 1.0f / det;
                        const Vec3 tv = o - p0;
                        const float u = math::dot(tv, pv) * inv;
                        if (u < 0 || u > 1) continue;
                        const Vec3 qv = math::cross(tv, e1);
                        const float w = math::dot(d, qv) * inv;
                        if (w < 0 || u + w > 1) continue;
                        const float hit = math::dot(e2, qv) * inv;
                        if (hit > 0.2f * mm && hit < best) best = hit;
                    }
                    if (best < s) break; // nothing nearer lies further along
                }
                if (best < R) blocked += 1.0f - (best / R) * (best / R);
            }
            ao[v] = 1.0f - blocked / float(kRays);
        }
    };
    const unsigned hw = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    const std::size_t chunk = (verts.size() + hw - 1) / hw;
    for (unsigned k = 0; k < hw; ++k) {
        const std::size_t a = std::size_t(k) * chunk, c = std::min(verts.size(), a + chunk);
        if (a < c) pool.emplace_back(work, a, c);
    }
    for (auto& th : pool)
        th.join();
    return ao;
}

// Nipple-areola pigment and relief (ADR-0652) around the sites ADR-0646 sculpts. Coordinates are
// in each site's tangent frame (normal at the nipple's centre, up = world up projected): the
// areola is an ellipse of Body::nipples' semi-axes with a slightly irregular, soft border; the
// relief carries 3-9 Montgomery tubercles (sebaceous glands, 1-2 mm) in the outer areola and fine
// radial wrinkles on the nipple.
class AreolaPaint {
  public:
    bool any{false};
    AreolaPaint(const Body& b, std::uint64_t seed) {
        const Body::NippleMarks& m = b.nipples;
        if (m.across <= 0 || m.up <= 0) return;
        across_ = m.across, up_ = m.up, nipple_ = std::max(m.nipple, 1e-4f);
        for (int k = 0; k < 2; ++k) {
            const std::uint32_t v = m.vertex[std::size_t(k)];
            if (v >= b.positions.size() || v >= b.normals.size()) continue;
            Site& st = site_[k];
            st.c = b.positions[v];
            st.n = math::normalize(b.normals[v]);
            Vec3 up = Vec3{0, 1, 0} - st.n * st.n.y;
            if (math::dot(up, up) < 1e-6f) continue;
            st.up = math::normalize(up);
            st.side = math::cross(st.up, st.n);
            std::uint64_t h = seed * 0x9E3779B97F4A7C15ull + std::uint64_t(k + 1) * 0xBF58476D1CE4E5B9ull;
            const auto rnd = [&h] {
                h ^= h >> 31, h *= 0x94D049BB133111EBull, h ^= h >> 29;
                return float((h >> 40) & 0xFFFFFF) / float(0xFFFFFF);
            };
            st.phase[0] = 6.2832f * rnd(), st.phase[1] = 6.2832f * rnd();
            st.bumps = 3 + int(rnd() * 6.99f);
            for (int i = 0; i < st.bumps; ++i) {
                const float ang = 6.2832f * (float(i) + 0.6f * rnd()) / float(st.bumps), rr = 0.55f + 0.32f * rnd();
                st.bump[i][0] = rr * std::cos(ang), st.bump[i][1] = rr * std::sin(ang);
                st.bump[i][2] = 0.6f + 0.5f * rnd(); // radius, mm
            }
            st.ok = true;
            any = true;
        }
        mm_ = across_ / 20.0f; // millimetres at this areola's scale (20 mm feminine semi-axis)
        mm_ = std::max(mm_, 1e-5f);
    }
    // 0 .. 1 areola cover at a surface point.
    float pigment(Vec3 p) const {
        float best = 0;
        for (const Site& st : site_) {
            float a, u, dn;
            if (!local(st, p, a, u, dn)) continue;
            const float th = std::atan2(u, a);
            const float rr = std::sqrt(a * a + u * u) * (1.0f + 0.014f * std::sin(3.0f * th + st.phase[0]) + 0.010f * std::sin(7.0f * th + st.phase[1]) + 0.006f * std::sin(13.0f * th + st.phase[0] + st.phase[1]));
            best = std::max(best, 1.0f - smooth(0.80f, 1.12f, rr));
        }
        return best;
    }
    // 0 .. 1 nipple cover.
    float nip(Vec3 p) const {
        float best = 0;
        for (const Site& st : site_) {
            const Vec3 d = p - st.c;
            if (!st.ok || std::fabs(math::dot(d, st.n)) > across_ + 0.01f) continue;
            const float r = std::hypot(math::dot(d, st.side), math::dot(d, st.up)) / nipple_;
            best = std::max(best, 1.0f - smooth(0.85f, 1.15f, r));
        }
        return best;
    }
    // Relief height (about 1 unit per tubercle).
    float height(Vec3 p) const {
        float hsum = 0;
        for (const Site& st : site_) {
            float a, u, dn;
            if (!local(st, p, a, u, dn)) continue;
            for (int i = 0; i < st.bumps; ++i) {
                const float da = (a - st.bump[i][0]) * across_ / mm_, du = (u - st.bump[i][1]) * up_ / mm_;
                const float q = (da * da + du * du) / (st.bump[i][2] * st.bump[i][2]);
                if (q < 9.0f) hsum += std::exp(-q);
            }
            const Vec3 d = p - st.c;
            const float r = std::hypot(math::dot(d, st.side), math::dot(d, st.up)) / nipple_;
            if (r < 1.2f) hsum += 0.35f * std::sin(14.0f * std::atan2(u, a)) * (1.0f - smooth(0.6f, 1.2f, r)) * smooth(0.1f, 0.4f, r);
        }
        return hsum;
    }

  private:
    struct Site {
        bool ok{false};
        Vec3 c{}, n{}, side{}, up{};
        float phase[2]{};
        int bumps{0};
        float bump[16][3]{};
    } site_[2];
    float across_{0}, up_{0}, nipple_{0}, mm_{1e-3f};
    bool local(const Site& st, Vec3 p, float& a, float& u, float& dn) const {
        if (!st.ok) return false;
        const Vec3 d = p - st.c;
        dn = math::dot(d, st.n);
        // Only the front of the breast: the far side of the body projects onto the same disc.
        if (dn < -0.6f * across_ - 0.012f || dn > 0.002f) return false;
        a = math::dot(d, st.side) / across_, u = math::dot(d, st.up) / up_;
        return a * a + u * u < 1.6f;
    }
};

Maps bake_skin(const Body& b, const Landmarks& L, const SkinLook& look, std::uint32_t size) {
    Maps m{size, {}, {}, {}, {}};
    const std::size_t texels = std::size_t(size) * size;
    m.color.assign(texels * 4, 0);
    m.normal.assign(texels * 4, 0);
    m.orm.assign(texels * 4, 0);
    m.filled.assign(texels, 0);
    for (std::size_t i = 0; i < texels; ++i) {
        m.normal[i * 4 + 0] = 128, m.normal[i * 4 + 1] = 128, m.normal[i * 4 + 2] = 255, m.normal[i * 4 + 3] = 255;
        m.color[i * 4 + 3] = m.orm[i * 4 + 3] = 255;
    }
    const SkinShader shade(L, look);
    const BodyPart& skin = b.parts[0];
    // Scalp under hair cards (ADR-0622): the skin takes a dark hair-tinted tone so gaps between
    // cards read as dense hair rather than bare skin.
    std::vector<float> scalp;
    detail::ScalpSampler scalp_exact;
    if (find_part(b, "hair_scalp")) scalp = scalp_mask(b), scalp_exact = detail::mimic_scalp_sampler(b);
    const Vec3 hair_tone = Vec3{look.hair_color[0], look.hair_color[1], look.hair_color[2]} * 0.55f;
    // Fantasy skin (ADR-1927): each texel keeps its ratio to the human base tone, mostly as
    // brightness (75 %) and partly per channel (25 %, so flush, lips and veins still shift hue a
    // little), on fantasy_color instead of the human tone.
    const float fantasy = std::isfinite(look.fantasy) ? std::clamp(look.fantasy, 0.0f, 1.0f) : 0.0f;
    const Vec3 fbase = tone_color(look.tone, look.warmth);
    const Vec3 fcol = math::max(Vec3{look.fantasy_color[0], look.fantasy_color[1], look.fantasy_color[2]}, Vec3{0.005f, 0.005f, 0.005f});
    const auto flum = [](Vec3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; };
    const auto refantasy = [&](Vec3 c) {
        const Vec3 r{c.x / std::max(fbase.x, 1e-3f), c.y / std::max(fbase.y, 1e-3f), c.z / std::max(fbase.z, 1e-3f)};
        const float l = flum(c) / std::max(flum(fbase), 1e-3f);
        const Vec3 ratio = Vec3{l, l, l} * 0.75f + r * 0.25f;
        return lerp(c, math::min(mul(fcol, ratio), Vec3{1, 1, 1}), fantasy);
    };
    // Hairline hairs (ADR-1515): in the scalp mask's soft band the tone is no longer a smooth
    // stain but individual fine hairs painted into the albedo, rooted at a density that follows
    // the mask and growing up and back from the face, so the skin shows between them and the
    // hairline thins out hair by hair into the forehead as a real one does.
    detail::FacePoints hfp;
    const bool hairline_hairs = !scalp.empty() && detail::mimic_face_points(b, hfp);
    const auto hairline_cover = [&](Vec3 p, float footprint, float density) {
        if (!hairline_hairs || density <= 0) return 0.0f;
        const float q = 1.0f / hfp.mm;
        // Columns of constant azimuth about the head's vertical axis (through the ears), hairs
        // running up them: across = arc length (mm) at an 80 mm radius, along = height (mm).
        const float across = 80.0f * std::atan2(p.x - hfp.eyes.x, p.z - hfp.ear_z), along = (p.y - hfp.eyes.y) * q;
        const float fmm = footprint * q, pitch = 0.32f, cell = 1.0f, w = 0.07f, ew = std::max(w, 1.2f * fmm);
        const float cc = std::floor(across / pitch);
        float cover = 0;
        for (int dc = -1; dc <= 1; ++dc) {
            const float col = cc + float(dc);
            for (int k = 0; k <= 4; ++k) { // roots in this cell or up to four cells below
                const float row = std::floor(along / cell) - float(k);
                std::uint32_t h = std::uint32_t(int(col)) * 73856093u ^ std::uint32_t(int(row)) * 19349663u ^ (std::uint32_t(look.seed) * 83492791u) ^ 0xA17Eu;
                const auto rnd = [&h] {
                    h ^= h >> 16, h *= 0x7FEB352Du, h ^= h >> 15, h *= 0x846CA68Bu, h ^= h >> 16;
                    return float(h & 0xFFFFu) / 65535.0f;
                };
                if (rnd() > density) continue;
                const float r0 = (row + rnd()) * cell, len = 2.0f + 3.0f * rnd();
                const float x0 = (col + 0.2f + 0.6f * rnd()) * pitch, lean = (rnd() - 0.5f) * 0.5f; // mm across per mm up
                const float t = (along - r0) / len;
                if (t < 0 || t > 1) continue;
                const float d = std::abs(across - (x0 + lean * (along - r0)));
                const float taper = 1.0f - 0.6f * t;
                cover = std::max(cover, (w * taper / ew) * std::clamp(1.0f - d / ew, 0.0f, 1.0f));
            }
        }
        return cover;
    };
    // Under a beard (ADR-0638) the skin takes the same dark tone, weaker, so the gaps between
    // beard cards read as dense hair instead of pale skin.
    detail::FacePoints fp;
    const bool beard = b.beard_style != 0 && find_part(b, "hair_beard") && detail::mimic_face_points(b, fp);
    const std::vector<float> cavity = vertex_occlusion(b, L.mm);
    // Nails (ADR-0643): per-vertex plate coordinates from the asset (skin render vertices come
    // first in a MIMIC body, in the asset's order).
    const detail::MimicNails nails = detail::mimic_nails(b.genitals.ok);
    const detail::MimicNostrils nostrils = detail::mimic_nostrils(b.genitals.ok);
    const AreolaPaint areola(b, look.seed);
    // Fine landmark relief (ADR-0662) from the fades generate() recorded.
    detail::FineRelief fine;
    if (b.landmark_fade.ok && b.joints.size() >= 60 && b.skin_joints.size() >= b.positions.size() &&
        b.skin_weights.size() >= b.positions.size()) {
        std::vector<Vec3> J(b.joints.size());
        for (std::size_t j = 0; j < J.size(); ++j)
            J[j] = b.joints[j].world_position;
        detail::DetailVisibility vis{};
        for (std::size_t k = 0; k < 2; ++k)
            for (std::size_t r = 0; r < detail::kDetailRegions; ++r)
                vis[k][r] = b.landmark_fade.visibility[k][r];
        fine = detail::fine_relief(J, vis, b.landmark_fade.masculine);
    }
    // Skin creases, veins and moles (ADR-0697), gated per texel by the skin weights.
    detail::SkinCreases creases = detail::skin_creases(b, L.mm, look.seed);
    creases.strength = std::clamp(look.creases * (1.0f + 0.6f * std::clamp(look.age, 0.0f, 1.0f)), 0.0f, 2.0f); // ADR-0720
    creases.mole_density = std::clamp(look.moles, 0.0f, 3.0f);
    if (creases.strength <= 0.0f && creases.mole_density <= 0.0f) creases.ok = false;
    const std::vector<detail::CreaseGate> cgate = creases.ok ? detail::crease_gates(b) : std::vector<detail::CreaseGate>{};
    const float S = float(size);
    const std::uint32_t ntri = skin.index_count / 3;
    const auto work = [&](std::uint32_t t0, std::uint32_t t1) {
        for (std::uint32_t t = t0; t < t1; ++t) {
            const std::uint32_t i0 = b.indices[skin.first_index + 3 * t], i1 = b.indices[skin.first_index + 3 * t + 1],
                                i2 = b.indices[skin.first_index + 3 * t + 2];
            const Vec3 P[3] = {b.positions[i0], b.positions[i1], b.positions[i2]};
            const Vec3 N[3] = {b.normals[i0], b.normals[i1], b.normals[i2]};
            const std::array<float, 2> U[3] = {b.uvs[i0], b.uvs[i1], b.uvs[i2]};
            const float ax = U[0][0] * S, ay = U[0][1] * S, bx = U[1][0] * S, by = U[1][1] * S, cx = U[2][0] * S, cy = U[2][1] * S;
            const float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
            if (std::abs(area) < 1e-9f) continue;
            // Tangent frame: T along +u, B along -v (glTF: +Y up in the image).
            const Vec3 e1 = P[1] - P[0], e2 = P[2] - P[0];
            const float du1 = U[1][0] - U[0][0], dv1 = U[1][1] - U[0][1], du2 = U[2][0] - U[0][0], dv2 = U[2][1] - U[0][1];
            const float det = du1 * dv2 - du2 * dv1;
            if (std::abs(det) < 1e-12f) continue;
            const Vec3 dPdu = (e1 * dv2 - e2 * dv1) / det, dPdv = (e2 * du1 - e1 * du2) / det;
            const float footprint = std::sqrt(math::length(math::cross(e1, e2)) / (std::abs(det) * S * S));
            // Nail plate coordinates and their surface gradients over this triangle.
            int nail = -1;
            float nt[3]{}, nx[3]{};
            Vec3 gt{0, 0, 0}, gx{0, 0, 0};
            if (i0 < nails.map.size() && i1 < nails.map.size() && i2 < nails.map.size()) {
                const detail::NailCoord c0 = nails.position[nails.map[i0]], c1 = nails.position[nails.map[i1]],
                                        c2 = nails.position[nails.map[i2]];
                if (c0.id != 0 && c0.id == c1.id && c0.id == c2.id) {
                    nail = c0.id - 1;
                    nt[0] = c0.t, nt[1] = c1.t, nt[2] = c2.t, nx[0] = c0.x, nx[1] = c1.x, nx[2] = c2.x;
                    const Vec3 fn = math::cross(e1, e2);
                    const float nn = math::dot(fn, fn);
                    if (nn > 0) {
                        const Vec3 b1 = math::cross(e2, fn) / nn, b2 = math::cross(fn, e1) / nn;
                        gt = b1 * (nt[1] - nt[0]) + b2 * (nt[2] - nt[0]);
                        gx = b1 * (nx[1] - nx[0]) + b2 * (nx[2] - nx[0]);
                    }
                }
            }
            // Fine relief segments that reach this triangle, with their skin-weight gate per corner.
            std::array<std::uint32_t, 16> fseg{};
            std::array<std::array<float, 3>, 16> fgate{};
            std::size_t nfine = 0;
            if (!fine.segs.empty()) {
                const float ty0 = std::min({P[0].y, P[1].y, P[2].y}), ty1 = std::max({P[0].y, P[1].y, P[2].y});
                for (std::uint32_t g = 0; g < fine.segs.size() && nfine < fseg.size(); ++g) {
                    const detail::FineRelief::Seg& sg = fine.segs[g];
                    if (ty1 < sg.y0 || ty0 > sg.y1) continue;
                    const std::uint32_t I[3] = {i0, i1, i2};
                    float any = 0;
                    for (int c = 0; c < 3; ++c)
                        any += fgate[nfine][std::size_t(c)] = detail::fine_gate(sg, b.skin_joints[I[c]], b.skin_weights[I[c]]);
                    if (any > 0) fseg[nfine++] = g;
                }
            }
            const int x0 = std::max(0, int(std::floor(std::min({ax, bx, cx})))), x1 = std::min(int(size) - 1, int(std::ceil(std::max({ax, bx, cx}))));
            const int y0 = std::max(0, int(std::floor(std::min({ay, by, cy})))), y1 = std::min(int(size) - 1, int(std::ceil(std::max({ay, by, cy}))));
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                    float w0 = ((bx - px) * (cy - py) - (cx - px) * (by - py)) / area;
                    float w1 = ((cx - px) * (ay - py) - (ax - px) * (cy - py)) / area;
                    float w2 = 1 - w0 - w1;
                    if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;
                    const Vec3 p = P[0] * w0 + P[1] * w1 + P[2] * w2;
                    const Vec3 n = math::normalize(N[0] * w0 + N[1] * w1 + N[2] * w2);
                    Vec3 T = math::normalize(dPdu - n * math::dot(n, dPdu));
                    Vec3 B = math::cross(n, T);
                    if (math::dot(B, dPdv) > 0) B = B * -1.0f; // B follows -v
                    Shade s = shade(p, n, footprint);
                    if (!scalp.empty()) {
                        // ADR-1540: the mask at this texel, not interpolated over 15 mm triangles.
                        const float hv = scalp_exact.ok() ? scalp_exact.head[i0] * w0 + scalp_exact.head[i1] * w1 + scalp_exact.head[i2] * w2 : 0.0f;
                        const float sm = scalp_exact.ok() ? (hv > 0 ? hv * scalp_exact.at(p) : 0.0f)
                                                          : scalp[i0] * w0 + scalp[i1] * w1 + scalp[i2] * w2;
                        if (sm > 0) {
                            // Solid tone only where the hair is dense (0.9 left a mid-brown scalp
                            // under black hair); the soft band gets single hairs (ADR-1515).
                            const float solid = hairline_hairs ? smooth(0.8f, 1.0f, sm) : sm;
                            s.albedo = lerp(s.albedo, hair_tone, 0.98f * solid);
                            const float hc = hairline_cover(p, footprint, smooth(0.0f, 0.8f, sm));
                            if (hc > 0) s.albedo = lerp(s.albedo, hair_tone, std::min(hc, 1.0f));
                            s.roughness = lerp(s.roughness, 0.6f, std::max(solid, hc));
                        }
                    }
                    if (beard) {
                        const float bc = detail::mimic_beard_cover(b, fp, p, n);
                        if (bc > 0) s.albedo = lerp(s.albedo, hair_tone, 0.7f * bc);
                    }
                    // Height slope by central differences along T and B over ~one texel.
                    const SkinShader::PoreMix pmix = shade.pore_mix(p, n); // ADR-1510
                    // ADR-1567: on the face, over half a texel each way: a difference across two
                    // whole texels (0.32 mm at 4096) straddled a 0.09 mm furrow or pore and
                    // cancelled most of its slope, so the face's map stayed flat whatever its relief.
                    const float h = std::max(footprint * (1.0f - 0.5f * clamp01(pmix.face)), 0.05f * L.mm);
                    float hx = shade.relief(p + T * h, footprint, pmix).height - shade.relief(p - T * h, footprint, pmix).height;
                    float hy = shade.relief(p + B * h, footprint, pmix).height - shade.relief(p - B * h, footprint, pmix).height;
                    {
                        // ADR-1510: as a true slope (relief units are 0.1 mm of height, as for the
                        // creases below): the raw difference under-tilted fine maps, so at 0.2 mm
                        // texels a 0.05 mm deep pore leaned 3 degrees instead of about 10. Never
                        // weaker than before (coarse body texels keep their look).
                        const float slope = std::clamp(0.5f * L.mm / h, 1.0f, 10.0f);
                        hx *= slope, hy *= slope;
                    }
                    if (nfine > 0) {
                        std::array<float, 16> gate{};
                        for (std::size_t g = 0; g < nfine; ++g)
                            gate[g] = fgate[g][0] * w0 + fgate[g][1] * w1 + fgate[g][2] * w2;
                        const std::span<const std::uint32_t> segs(fseg.data(), nfine);
                        const std::span<const float> gates(gate.data(), nfine);
                        const auto H = [&](Vec3 q) { return detail::fine_height(fine, segs, gates, q, n); };
                        // Metres of rise per metre, in the relief's units (the normal takes -0.10 * h).
                        const float to_units = 1.0f / 0.10f;
                        hx += to_units * (H(p + T * h) - H(p - T * h)) / (2.0f * h);
                        hy += to_units * (H(p + B * h) - H(p - B * h)) / (2.0f * h);
                    }
                    if (!cgate.empty()) {
                        // ADR-0697: creases and veins in metres, like the fine relief above.
                        detail::CreaseGate G;
                        const detail::CreaseGate& g0 = cgate[i0], &g1 = cgate[i1], &g2 = cgate[i2];
                        const auto mix = [&](float a0, float a1, float a2) { return a0 * w0 + a1 * w1 + a2 * w2; };
                        for (std::size_t q = 0; q < 2; ++q) {
                            G.hand[q] = mix(g0.hand[q], g1.hand[q], g2.hand[q]);
                            G.forearm[q] = mix(g0.forearm[q], g1.forearm[q], g2.forearm[q]);
                            G.upper[q] = mix(g0.upper[q], g1.upper[q], g2.upper[q]);
                            G.thigh[q] = mix(g0.thigh[q], g1.thigh[q], g2.thigh[q]);
                            G.shin[q] = mix(g0.shin[q], g1.shin[q], g2.shin[q]);
                            G.foot[q] = mix(g0.foot[q], g1.foot[q], g2.foot[q]);
                        }
                        G.neck = mix(g0.neck, g1.neck, g2.neck);
                        const detail::CreaseSample cs = detail::crease_sample(creases, G, p, n, footprint);
                        const bool relief = cs.height != 0.0f || cs.groove > 0 || cs.vein > 0 || cs.mole > 0;
                        if (relief) {
                            const auto CH = [&](Vec3 q) { return detail::crease_sample(creases, G, q, n, footprint).height; };
                            const float to_units = 1.0f / 0.10f;
                            hx += to_units * (CH(p + T * h) - CH(p - T * h)) / (2.0f * h);
                            hy += to_units * (CH(p + B * h) - CH(p - B * h)) / (2.0f * h);
                            // Creases hold a little shadow and redness; veins show blue-green
                            // through thin skin (less on deeper tones); moles are brown.
                            const float tone = std::clamp(look.tone, 0.0f, 1.0f);
                            s.albedo = mul(s.albedo, lerp(Vec3{1, 1, 1}, Vec3{0.90f, 0.84f, 0.84f}, 0.55f * cs.groove));
                            s.occlusion *= 1.0f - 0.25f * cs.groove;
                            s.albedo = mul(s.albedo, lerp(Vec3{1, 1, 1}, Vec3{0.86f, 0.90f, 1.0f}, 0.55f * cs.vein * (1.0f - 0.7f * tone)));
                            const Vec3 mole = mul(s.albedo, Vec3{0.52f, 0.40f, 0.34f});
                            s.albedo = lerp(s.albedo, mole, 0.85f * cs.mole);
                            s.roughness = lerp(s.roughness, s.roughness + 0.05f, cs.groove);
                        }
                    }
                    {
                        // Lid crease relief, in metres like the fine relief above.
                        float g = 0;
                        if (shade.crease(p, g) != 0.0f || g > 0) {
                            const float to_units = 1.0f / 0.10f;
                            hx += to_units * (shade.crease(p + T * h, g) - shade.crease(p - T * h, g)) / (2.0f * h);
                            hy += to_units * (shade.crease(p + B * h, g) - shade.crease(p - B * h, g)) / (2.0f * h);
                        }
                    }
                    if (b.genitals.ok && i2 < b.genitals.su.size() && i0 < b.genitals.su.size() && i1 < b.genitals.su.size()) {
                        const auto& g0 = b.genitals.su[i0];
                        const auto& g1 = b.genitals.su[i1];
                        const auto& g2 = b.genitals.su[i2];
                        if (g0[0] < 1e3f && g1[0] < 1e3f && g2[0] < 1e3f) {
                            // ADR-0790: vulval skin. Labia majora inner faces, perineum and anal
                            // verge are hyperpigmented (darker than the thigh in 41 of 50 women,
                            // Lloyd 2005); the labia minora and hood darker and redder again and
                            // smoother; vestibule, introitus and glans a moist pink mucosa.
                            const float gs = g0[0] * w0 + g1[0] * w1 + g2[0] * w2, gu = g0[1] * w0 + g1[1] * w1 + g2[1] * w2;
                            detail::VulvaShape vs;
                            vs.minora = b.genitals.minora;
                            const detail::VulvaTissue vt = detail::vulva_tissue(gs, gu, vs);
                            const float lum = 0.3f * s.albedo.x + 0.59f * s.albedo.y + 0.11f * s.albedo.z;
                            const float k = std::clamp(0.35f + 1.1f * lum, 0.35f, 0.85f) * b.genitals.pigment;
                            s.albedo = lerp(s.albedo, mul(s.albedo, Vec3{0.80f, 0.66f, 0.62f}), std::clamp(vt.pigment * k, 0.0f, 1.0f));
                            s.albedo = lerp(s.albedo, mul(s.albedo, Vec3{0.78f, 0.58f, 0.58f}), std::clamp(vt.minora * k, 0.0f, 1.0f));
                            s.roughness = lerp(s.roughness, 0.5f, vt.minora);
                            const Vec3 mucosa = lerp(Vec3{0.62f, 0.30f, 0.32f}, mul(s.albedo, Vec3{1.05f, 0.62f, 0.62f}), 0.5f);
                            s.albedo = lerp(s.albedo, mucosa, vt.mucosa);
                            s.roughness = lerp(s.roughness, 0.30f, vt.mucosa);
                            if (vt.rugae > 0) {
                                // Fine radial and transverse wrinkling, as a sinusoid across s.
                                const float r = 0.25f * vt.rugae;
                                hx += r * std::sin(gs * 2.4f + 3.0f * std::sin(gu * 0.9f));
                                hy += r * std::cos(gu * 2.1f + 2.0f * std::sin(gs * 0.7f));
                            }
                        }
                    }
                    if (areola.any) {
                        const float pig = areola.pigment(p);
                        if (pig > 0) {
                            // ADR-0652: the areola is darker and redder than the breast skin (more
                            // melanin, thinner epidermis over a denser capillary bed), the nipple
                            // a little darker again; the contrast falls as the base tone darkens.
                            const float lum = 0.3f * s.albedo.x + 0.59f * s.albedo.y + 0.11f * s.albedo.z;
                            const Vec3 tint = mul(s.albedo, Vec3{0.74f, 0.56f, 0.52f}) * (1.0f - 0.25f * areola.nip(p));
                            s.albedo = lerp(s.albedo, tint, pig * std::clamp(0.35f + 1.1f * lum, 0.35f, 0.85f));
                            s.roughness = lerp(s.roughness, s.roughness * 0.92f, pig);
                            constexpr float kAreolaRelief = 2.0f;
                            hx += kAreolaRelief * (areola.height(p + T * h) - areola.height(p - T * h));
                            hy += kAreolaRelief * (areola.height(p + B * h) - areola.height(p - B * h));
                        }
                    }
                    if (nail >= 0) {
                        // Nail: a pink bed under a glossy plate, a pale lunula at the fold, a white
                        // free edge, and the fold as a crisp groove in the normal map.
                        const detail::NailFrame& F = nails.frames[std::size_t(nail)];
                        // The fold groove is 0.35 mm wide, under one texel on the toes at 2048²: sampled
                        // per texel it broke into a dotted ring. It is never narrower than 1.5 texels.
                        const float aspect = (F.s1 - F.s0) / F.half_w,
                                    gw = std::max(0.35f * L.mm, 1.5f * footprint) / F.half_w;
                        const float tt = nt[0] * w0 + nt[1] * w1 + nt[2] * w2, xx = nx[0] * w0 + nx[1] * w1 + nx[2] * w2;
                        const detail::NailLook nl = detail::nail_look(tt, xx, aspect, F.thumb_or_hallux);
                        const Vec3 bed = math::min(mul(s.albedo, Vec3{1.10f, 0.86f, 0.86f}) * 1.08f + Vec3{0.05f, 0.03f, 0.03f}, Vec3{1, 1, 1});
                        s.albedo = lerp(s.albedo, bed, 0.85f * nl.plate);
                        s.albedo = lerp(s.albedo, s.albedo * 0.5f + Vec3{0.42f, 0.40f, 0.38f}, 0.55f * nl.lunula);
                        s.albedo = lerp(s.albedo, Vec3{0.80f, 0.78f, 0.72f}, 0.75f * nl.free_edge);
                        s.roughness = lerp(s.roughness, 0.26f, nl.plate);
                        const float rel = detail::nail_relief(tt, xx, aspect, F.thumb_or_hallux, gw);
                        s.occlusion *= 1.0f - 0.35f * std::max(0.0f, -rel);
                        const auto nrel = [&](Vec3 dp) {
                            return detail::nail_relief(tt + math::dot(gt, dp), xx + math::dot(gx, dp), aspect, F.thumb_or_hallux, gw);
                        };
                        constexpr float kNailRelief = 3.0f; // relief units (the skin's pores are about 0.5)
                        hx *= 1.0f - 0.85f * nl.plate, hy *= 1.0f - 0.85f * nl.plate; // the plate has no pores
                        hx += kNailRelief * (nrel(T * h) - nrel(T * -h));
                        hy += kNailRelief * (nrel(B * h) - nrel(B * -h));
                    }
                    // Nostril vestibules (ADR-1528): inside the naris the skin turns redder and
                    // darker, loses its pores and, deeper in, all but a trace of ambient light, so
                    // the openings read as dark from below and from the side as real ones do (no
                    // light reaches 5 mm up a 5 mm opening; the 25 mm occlusion rays cannot see it).
                    float bounce = 0.0f; // ADR-1923: bounced light under the nasal base
                    if (i0 < nostrils.map.size() && i1 < nostrils.map.size() && i2 < nostrils.map.size() && !nostrils.depth.empty()) {
                        const float nd = nostrils.depth[nostrils.map[i0]] * w0 + nostrils.depth[nostrils.map[i1]] * w1 +
                                         nostrils.depth[nostrils.map[i2]] * w2;
                        if (nd > 0.0f) {
                            const auto sm = [](float e) {
                                e = std::clamp(e, 0.0f, 1.0f);
                                return e * e * (3.0f - 2.0f * e);
                            };
                            // ADR-1923: the lining keeps the skin's colour at the rim and only darkens deeper in
                            // (0.72, 0.58, 0.56 from a third of the depth): the deep red from the rim drew a
                            // red-brown band along the inner wall that faces the camera in three-quarter views.
                            s.albedo = lerp(s.albedo, mul(s.albedo, Vec3{0.72f, 0.58f, 0.56f}), 0.6f * sm((nd - 0.3f) / 0.5f)); // ADR-1562: 60 %
                            // ADR-1618: from 0.04 deep (was 0.12 over 0.7): the shallow sill just inside the
                            // naris lit up as a pale blob under a frontal key.
                            s.occlusion *= 1.0f - 0.93f * sm((nd - 0.04f) / 0.6f);
                            s.roughness = lerp(s.roughness, 0.42f, sm(nd / 0.5f));
                            hx *= 1.0f - sm(nd / 0.4f), hy *= 1.0f - sm(nd / 0.4f);
                        }
                        // ADR-1534: the rim and the skin around it sit under the nose; the
                        // shadow maps are too coarse for a 3 mm overhang, so shade it here.
                        if (nostrils.rim.size() == nostrils.depth.size()) {
                            const float nr = nostrils.rim[nostrils.map[i0]] * w0 + nostrils.rim[nostrils.map[i1]] * w1 +
                                             nostrils.rim[nostrils.map[i2]] * w2;
                            if (nr > 0.0f) {
                                s.occlusion *= 1.0f - 0.12f * nr; // ADR-1923: 0.12 (ADR-1562: 0.30)
                                // ADR-1923: the rim and sill outside the opening face the upper lip, which
                                // throws warm light back up at them; the 25 mm occlusion rays count the lip as
                                // a blocker, so with no bounce the rim went near black and the scattering
                                // turned it into a red-brown band. Give back half the blocked light there.
                                bounce = 0.5f * nr * (1.0f - std::clamp(nd / 0.08f, 0.0f, 1.0f)); // outside the opening only
                                s.albedo = lerp(s.albedo, mul(s.albedo, Vec3{0.88f, 0.84f, 0.84f}), 0.5f * nr); // ADR-1923: was (0.80, 0.70, 0.69), a red-brown band
                            }
                        }
                    }
                    if (fantasy > 0.0f) s.albedo = refantasy(s.albedo);
                    const float k = 0.10f; // relief strength (height units per texel)
                    const Vec3 tn = math::normalize(Vec3{-k * hx, -k * hy, 1.0f});
                    const std::size_t i = std::size_t(y) * size + std::size_t(x);
                    m.color[i * 4 + 0] = to_srgb8(s.albedo.x);
                    m.color[i * 4 + 1] = to_srgb8(s.albedo.y);
                    m.color[i * 4 + 2] = to_srgb8(s.albedo.z);
                    m.normal[i * 4 + 0] = to_unorm8(0.5f + 0.5f * tn.x);
                    m.normal[i * 4 + 1] = to_unorm8(0.5f + 0.5f * tn.y);
                    m.normal[i * 4 + 2] = to_unorm8(0.5f + 0.5f * tn.z);
                    float ao = cavity[i0] * w0 + cavity[i1] * w1 + cavity[i2] * w2;
                    ao += (1.0f - ao) * bounce;
                    m.orm[i * 4 + 0] = to_unorm8(s.occlusion * ao);
                    m.orm[i * 4 + 1] = to_unorm8(s.roughness);
                    m.orm[i * 4 + 2] = 0;
                    m.orm[i * 4 + 3] = to_unorm8(1.0f - s.fuzz); // vellus density, inverted so 255 = bare (ADR-1510)
                    m.filled[i] = 1;
                }
        }
    };
    const unsigned hw = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    if (hw <= 1 || ntri < 1024) {
        work(0, ntri);
    } else {
        // Bucket triangles by the band of their first UV row; a triangle spanning bands is run by
        // the band owning its min row, and bands are processed in two phases (even, odd) so no
        // two concurrent bands touch adjacent rows.
        const unsigned bands = hw * 4;
        std::vector<std::vector<std::uint32_t>> bucket(bands);
        for (std::uint32_t t = 0; t < ntri; ++t) {
            float vmin = 1, vmax = 0;
            for (int c = 0; c < 3; ++c) {
                const float v = b.uvs[b.indices[skin.first_index + 3 * t + std::uint32_t(c)]][1];
                vmin = std::min(vmin, v), vmax = std::max(vmax, v);
            }
            if (vmax - vmin > 0.8f / float(bands)) {
                bucket[0].push_back(t | 0x80000000u); // large: run serially afterwards
                continue;
            }
            bucket[std::min(bands - 1, unsigned(std::clamp(vmin, 0.0f, 0.999f) * float(bands)))].push_back(t);
        }
        const auto run_list = [&](const std::vector<std::uint32_t>& list, bool large) {
            for (const std::uint32_t e : list)
                if (bool(e & 0x80000000u) == large) work(e & 0x7FFFFFFFu, (e & 0x7FFFFFFFu) + 1);
        };
        for (unsigned phase = 0; phase < 2; ++phase) {
            std::vector<std::thread> pool;
            for (unsigned k = phase; k < bands; k += 2) pool.emplace_back([&, k] { run_list(bucket[k], false); });
            for (auto& th : pool) th.join();
        }
        run_list(bucket[0], true);
    }
    dilate(m, 8);
    return m;
}

// Eye (ADR-0613, layered since ADR-1509), in the eye parts' planar UVs. The iris is painted as the
// layers a slit lamp shows: the stroma's radial trabeculae (wavy, crossing fibres a few hundredths of
// a millimetre wide), the collarette (a zig-zag ridge about a third of the way out, splitting the
// darker, warmer pupillary zone from the ciliary zone), crypts of Fuchs (deep lacunae either side
// of it, where the dark posterior pigment shows through), concentric contraction furrows in the
// outer ciliary zone, a few pigment flecks in the anterior border layer, a crenellated pigment ruff
// at the pupil margin and the darker limbal ring. Its height field (ridges up, crypts and furrows
// down) also writes `normal`, so the stroma is lit as relief under the cornea. The sclera is a
// slightly blue off-white near the limbus (thin sclera over the uvea) warming toward the canthi,
// with conjunctival vessels that enter from the canthi, branch and taper toward the cornea, and a
// faint conjunctival texture in the normal map.
struct EyeMaps {
    std::vector<std::uint8_t> color, normal;
};
EyeMaps bake_eye(const SkinLook& look, std::uint32_t size, float limbus_uv, float pupil_uv) {
    // ADR-0781: a wider painted iris spills onto the sclera just outside the geometric limbus.
    limbus_uv *= 1.0f + 0.2f * std::clamp(look.iris_size, 0.0f, 1.0f);
    EyeMaps out;
    out.color.assign(std::size_t(size) * size * 4, 255);
    out.normal.assign(std::size_t(size) * size * 4, 255);
    const Noise n(look.seed ^ 0xE7Eull), m(look.seed ^ 0x1A15ull);
    const Vec3 iris{look.iris_color[0], look.iris_color[1], look.iris_color[2]};
    const Vec3 sclera{0.71f, 0.645f, 0.575f}, vessel{0.50f, 0.10f, 0.09f};
    constexpr float kPi = 3.14159265f;
    // Iris layers at (rn: 0 pupil margin .. 1 limbus, angle a). Returns height (unitless, about
    // +-1) and writes the colour.
    const auto iris_at = [&](float rn, float a, Vec3* colour) {
        const float ca = std::cos(a), sa = std::sin(a);
        // Trabeculae: two families of thin radial ridges whose angle wanders with radius, so the
        // fibres weave instead of running as straight spokes.
        const float wob = 0.10f * n(ca * 3.0f, sa * 3.0f, rn * 2.0f + 11.0f);
        const float f1 = 0.5f + 0.5f * std::sin((a + wob + 0.05f * rn) * 140.0f + 3.0f * n(ca * 6.0f, sa * 6.0f, rn * 4.0f));
        const float f2 = 0.5f + 0.5f * std::sin((a - wob * 1.3f - 0.07f * rn) * 230.0f + 2.0f * n(ca * 9.0f + 5, sa * 9.0f, rn * 6.0f));
        const float fibre = std::pow(f1, 6.0f) * 0.65f + std::pow(f2, 8.0f) * 0.35f;
        const float bundle = n(ca * 22.0f, sa * 22.0f, rn * 2.5f + 3.0f); // coarse fibre bundles
        // Collarette: a ridge whose radius zig-zags with angle.
        const float cr = 0.33f + 0.035f * std::sin(a * 23.0f + 2.0f * n(ca * 4.0f, sa * 4.0f, 1.7f)) + 0.02f * n(ca * 7.0f, sa * 7.0f, 4.1f);
        const float collar = std::exp(-std::pow((rn - cr) / 0.045f, 2.0f));
        // Crypts of Fuchs: elongated radial pits beside the collarette and in the ciliary zone.
        const float cv = n(ca * 16.0f + 7.0f, sa * 16.0f, rn * 3.5f);
        const float crypt = smooth(0.30f, 0.62f, cv) * (std::exp(-std::pow((rn - cr - 0.12f) / 0.10f, 2.0f)) +
                                                        0.6f * std::exp(-std::pow((rn - cr + 0.10f) / 0.06f, 2.0f)));
        // Contraction furrows: broken concentric grooves in the outer ciliary zone.
        const float fr = rn * 38.0f + 1.5f * n(ca * 5.0f, sa * 5.0f, 8.3f);
        const float furrow = std::pow(0.5f + 0.5f * std::cos(fr), 12.0f) * smooth(0.55f, 0.72f, rn) * smooth(0.97f, 0.86f, rn) *
                             smooth(-0.1f, 0.35f, n(ca * 8.0f, sa * 8.0f, rn * 1.0f + 21.0f));
        // Pigment ruff: a dark crenellated frill at the margin.
        const float ruff_w = 0.035f + 0.015f * (0.5f + 0.5f * std::sin(a * 61.0f));
        const float ruff = smooth(ruff_w, ruff_w * 0.4f, rn);
        const float limbal = smooth(0.80f, 1.0f, rn);
        const float height = 0.9f * fibre + 0.35f * bundle + 0.9f * collar - 1.3f * crypt - 0.7f * furrow + 0.4f * ruff - 0.3f * limbal;
        if (colour) {
            Vec3 ic = iris * (0.68f + 0.30f * fibre + 0.20f * bundle);
            // Pupillary zone darker and warmer; ciliary zone lighter where the stroma is thick.
            ic = lerp(ic, mul(iris, Vec3{1.05f, 0.85f, 0.60f}) * 0.80f, smooth(cr + 0.03f, cr - 0.06f, rn));
            ic = lerp(ic, mul(iris, Vec3{1.40f, 1.28f, 1.05f}), 0.35f * collar); // the collarette catches light
            ic = lerp(ic, iris * 0.30f, 0.7f * crypt);                           // posterior pigment through crypts
            ic = ic * (1.0f - 0.35f * furrow);
            const float fleck = smooth(0.80f, 0.86f, m(ca * 12.0f, sa * 12.0f, rn * 6.0f)) * smooth(0.2f, 0.4f, rn) * smooth(0.9f, 0.7f, rn);
            ic = lerp(ic, mul(iris, Vec3{0.75f, 0.50f, 0.30f}) * 0.7f + Vec3{0.05f, 0.025f, 0.01f}, 0.6f * fleck);
            ic = lerp(ic, Vec3{0.035f, 0.020f, 0.012f}, 0.85f * ruff);
            ic = ic * (1.0f - 0.70f * limbal * limbal);
            *colour = ic;
        }
        return height;
    };
    const auto sclera_at = [&](float u, float v, float r, float a, Vec3* colour) {
        // Conjunctival vessels: ridged noise stretched along the radius, so the vessels run from the
        // canthi toward the limbus, thicker and denser where the sclera shows (nasal and temporal).
        const float ca = std::cos(a), sa = std::sin(a);
        const float exposed = 0.35f + 0.65f * std::pow(std::abs(ca), 1.5f);
        const float out_r = smooth(limbus_uv + 0.01f, 0.45f, r);
        const float v1 = 1.0f - std::abs(n(ca * 18.0f, sa * 18.0f, r * 9.0f + 2.0f));
        const float v2 = 1.0f - std::abs(n(ca * 40.0f + 3.0f, sa * 40.0f, r * 20.0f + 7.0f));
        const float big = std::pow(clamp01(v1), 22.0f) * smooth(limbus_uv + 0.04f, limbus_uv + 0.16f, r);
        const float fine = std::pow(clamp01(v2), 30.0f) * out_r;
        const float vessels = clamp01((0.8f * big + 0.55f * fine) * exposed);
        const float bump = n(u * 90.0f, v * 90.0f, 3.3f);
        if (colour) {
            Vec3 sc = lerp(mul(sclera, Vec3{0.96f, 0.98f, 1.03f}), mul(sclera, Vec3{1.02f, 0.93f, 0.84f}), smooth(limbus_uv + 0.04f, 0.46f, r));
            sc = lerp(sc, mul(sc, Vec3{1.0f, 0.88f, 0.86f}), 0.5f * exposed * out_r * smooth(0.0f, 0.5f, n(ca * 5.0f, sa * 5.0f, r * 3.0f)));
            sc = sc * (1.0f + 0.03f * bump);
            sc = lerp(sc, vessel, 0.65f * vessels);
            sc = lerp(sc, sc * 0.80f, smooth(limbus_uv + 0.035f, limbus_uv, r)); // shaded limbus edge
            // ADR-1532: the limbal ring, a soft grey-brown band about half a millimetre wide where
            // the clear cornea meets the sclera; it is what makes an iris read as set into the eye.
            const float ring = smooth(limbus_uv + 0.026f, limbus_uv + 0.004f, r);
            sc = lerp(sc, mul(iris, Vec3{0.35f, 0.33f, 0.34f}) + Vec3{0.05f, 0.048f, 0.05f}, 0.80f * ring);
            *colour = sc;
        }
        return 0.15f * bump + 0.6f * vessels;
    };
    const auto height_at = [&](float u, float v, Vec3* colour) {
        const float r = std::sqrt(u * u + v * v), a = std::atan2(v, u);
        const float rn = (r - pupil_uv) / (limbus_uv - pupil_uv);
        const float t = smooth(limbus_uv - 0.006f, limbus_uv + 0.006f, r);
        Vec3 ic{}, sc{};
        float h = 0;
        if (t < 1) h += (1 - t) * iris_at(std::max(rn, 0.0f), a, colour ? &ic : nullptr);
        if (t > 0) h += t * sclera_at(u, v, r, a, colour ? &sc : nullptr);
        if (colour) *colour = rn < 0 ? Vec3{0.012f, 0.010f, 0.010f} : lerp(ic, sc, t);
        return h;
    };
    const float e = 1.0f / float(size);
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const float u = (float(x) + 0.5f) / float(size) - 0.5f, v = (float(y) + 0.5f) / float(size) - 0.5f;
            Vec3 c;
            (void)height_at(u, v, &c);
            const float hx = (height_at(u + e, v, nullptr) - height_at(u - e, v, nullptr)) * 0.5f;
            const float hy = (height_at(u, v - e, nullptr) - height_at(u, v + e, nullptr)) * 0.5f; // +y is up (-v)
            const float k = 0.9f * float(size) / 512.0f; // the same slope at every map size
            const Vec3 tn = math::normalize(Vec3{-k * hx, -k * hy, 1.0f});
            const std::size_t i = (std::size_t(y) * size + x) * 4;
            out.color[i + 0] = to_srgb8(c.x), out.color[i + 1] = to_srgb8(c.y), out.color[i + 2] = to_srgb8(c.z), out.color[i + 3] = 255;
            out.normal[i + 0] = to_unorm8(0.5f + 0.5f * tn.x), out.normal[i + 1] = to_unorm8(0.5f + 0.5f * tn.y);
            out.normal[i + 2] = to_unorm8(0.5f + 0.5f * tn.z), out.normal[i + 3] = 255;
        }
    (void)kPi;
    return out;
}

// Mouth maps in the dental parts' planar UVs (head-local mm: x = (u - 0.5) * 80 lateral, y =
// (0.5 - v) * 80 up from the occlusal plane). Teeth: enamel with a yellower cervical third, a
// greyer translucent incisal edge, faint perikymata and per-tooth shade drift; the back teeth are
// darker (a cheap stand-in for mouth occlusion). Gums: stippled attached gingiva near the teeth,
// redder mucosa beyond. Tongue: papillae and a darker midline groove.
struct MouthMaps {
    std::vector<std::uint8_t> teeth, gum, gum_n, tongue, tongue_n, cavity;
};
MouthMaps bake_mouth(const SkinLook& look, std::uint32_t size) {
    MouthMaps m;
    const std::size_t texels = std::size_t(size) * size;
    for (auto* v : {&m.teeth, &m.gum, &m.gum_n, &m.tongue, &m.tongue_n, &m.cavity}) v->assign(texels * 4, 255);
    const Noise n(look.seed ^ 0x70074ull);
    const float mm_per_texel = 80.0f / float(size);
    const auto height_normal = [&](std::vector<std::uint8_t>& out, std::size_t i, float hx, float hy, float k) {
        const Vec3 t = math::normalize(Vec3{-k * hx, -k * hy, 1.0f});
        out[i * 4 + 0] = to_unorm8(0.5f + 0.5f * t.x), out[i * 4 + 1] = to_unorm8(0.5f + 0.5f * t.y), out[i * 4 + 2] = to_unorm8(0.5f + 0.5f * t.z);
    };
    const auto put = [](std::vector<std::uint8_t>& out, std::size_t i, Vec3 c) {
        out[i * 4 + 0] = to_srgb8(c.x), out[i * 4 + 1] = to_srgb8(c.y), out[i * 4 + 2] = to_srgb8(c.z);
    };
    const auto stipple = [&](float x, float y) { return smooth(0.1f, 0.6f, n(x * 1.4f, y * 1.4f, 3.3f)); };
    const auto papillae = [&](float x, float y) { return smooth(0.2f, 0.7f, n(x * 1.1f, y * 1.1f, 7.7f)); };
    for (std::uint32_t py = 0; py < size; ++py)
        for (std::uint32_t px = 0; px < size; ++px) {
            const std::size_t i = std::size_t(py) * size + px;
            const float x = ((float(px) + 0.5f) / float(size) - 0.5f) * 80.0f, y = (0.5f - (float(py) + 0.5f) / float(size)) * 80.0f;
            const float ay = std::abs(y), ax = std::abs(x);
            const float back = smooth(8.0f, 26.0f, ax); // premolars and molars sit further back
            // Teeth.
            Vec3 enamel{0.62f, 0.56f, 0.45f};
            const float shade = n(x * 0.12f, 0.5f, 1.5f); // per-tooth drift (teeth are ~7-10 mm wide)
            enamel = mul(enamel, Vec3{1.0f + 0.03f * shade, 1.0f + 0.02f * shade, 1.0f - 0.04f * shade});
            enamel = lerp(enamel, Vec3{0.55f, 0.45f, 0.30f}, 0.55f * smooth(4.0f, 10.0f, ay)); // cervical
            enamel = lerp(enamel, Vec3{0.42f, 0.45f, 0.48f}, 0.45f * smooth(1.6f, 0.2f, ay) * smooth(14.0f, 6.0f, ax)); // incisal
            enamel = enamel * (1.0f + 0.025f * n(x * 0.4f, y * 3.0f, 9.1f));                   // perikymata
            enamel = enamel * (1.0f - 0.55f * back);
            put(m.teeth, i, enamel);
            // Gums.
            const float st = stipple(x, y);
            Vec3 gum = lerp(Vec3{0.62f, 0.27f, 0.28f}, Vec3{0.52f, 0.14f, 0.16f}, smooth(11.0f, 16.0f, ay));
            gum = gum * (1.0f - 0.08f * st) * (1.0f - 0.45f * back);
            put(m.gum, i, gum);
            const float e = mm_per_texel;
            height_normal(m.gum_n, i, (stipple(x + e, y) - stipple(x - e, y)) * 0.5f, (stipple(x, y + e) - stipple(x, y - e)) * 0.5f, 0.6f);
            // Tongue.
            const float pa = papillae(x, y);
            const float groove = std::exp(-x * x / 2.5f);
            Vec3 tongue = Vec3{0.44f, 0.15f, 0.16f} * (1.0f + 0.12f * pa) * (1.0f - 0.25f * groove);
            tongue = tongue * (1.0f - 0.5f * smooth(10.0f, 22.0f, ax));
            put(m.tongue, i, tongue);
            // Cavity (its own UVs: v = depth from the lips): moist inner lip, then darker toward
            // the throat, where little light reaches.
            const float depth = (float(py) + 0.5f) / float(size);
            Vec3 cav = lerp(Vec3{0.50f, 0.17f, 0.17f}, Vec3{0.30f, 0.06f, 0.07f}, smooth(0.08f, 0.35f, depth));
            cav = cav * lerp(1.0f, 0.12f, smooth(0.3f, 0.9f, depth)) * (1.0f + 0.06f * n(float(px) * 0.05f, depth * 6.0f, 2.2f));
            put(m.cavity, i, cav);
            height_normal(m.tongue_n, i, (papillae(x + e, y) - papillae(x - e, y)) * 0.5f,
                          (papillae(x, y + e) - papillae(x, y - e)) * 0.5f, 0.8f);
        }
    return m;
}

bool valid_size(std::uint32_t s) noexcept { return s >= 64 && s <= 8192 && (s & (s - 1)) == 0; }

// Eye-occlusion fade (ADR-1901): alpha across the strip, v = 0 at the lid margin, 1 at its outer edge.
// The part's factor is just under 1 so exporters write BLEND; the texture carries the curve.
constexpr std::uint32_t kOcclusionFadeSize = 32;
constexpr float kOcclusionFadeFactor = 0.99f;
float occlusion_fade(float v) {
    const float t = std::clamp(v, 0.0f, 1.0f);
    return std::clamp(0.74f * std::pow(1.0f - t, 0.75f) / kOcclusionFadeFactor, 0.0f, 1.0f);
}

} // namespace

bool bake_materials(Body& body, const SkinLook& look, const BakeOptions& options) {
    if (body.model != Model::Mimic || body.parts.empty() || body.uvs.size() != body.positions.size() ||
        body.normals.size() != body.positions.size() || !valid_size(options.skin_size) || !valid_size(options.eye_size) || !valid_size(options.mouth_size))
        return false;
    Landmarks L;
    if (!find_landmarks(body, L)) return false;
    const Maps m = bake_skin(body, L, look, options.skin_size);
    // Hair-card atlases (ADR-0622) belong to add_hair(); keep them and re-point their parts.
    // Garment fabric maps (ADR-0770) belong to dress(); keep them too (colour, normal and ORM).
    std::vector<Texture> keep;
    struct Kept {
        BodyPart* part;
        std::array<int, 3> tex; // into `keep`, -1 = none
        std::array<float, 4> color;
    };
    std::vector<Kept> keep_parts;
    std::unordered_map<int, int> kept_index; // old texture index -> index into keep
    for (BodyPart& p : body.parts) {
        if (!p.name.starts_with("hair_") && !p.name.starts_with("cloth_")) continue;
        Kept k{&p, {-1, -1, -1}, p.base_color};
        const int slots[3] = {p.base_color_texture, p.normal_texture, p.orm_texture};
        for (int s = 0; s < 3; ++s) {
            const int t = slots[s];
            if (t < 0 || std::size_t(t) >= body.textures.size()) continue;
            auto it = kept_index.find(t);
            if (it == kept_index.end()) {
                it = kept_index.emplace(t, int(keep.size())).first;
                keep.push_back(body.textures[std::size_t(t)]);
            }
            k.tex[std::size_t(s)] = it->second;
        }
        keep_parts.push_back(k);
    }
    body.textures.clear();
    body.wrinkles = {};
    const auto add = [&](std::string name, std::uint32_t size, std::vector<std::uint8_t> rgba) {
        body.textures.push_back({std::move(name), size, size, std::move(rgba)});
        return int(body.textures.size() - 1);
    };
    const int color = add("SkinColor", m.size, m.color);
    const int normal = add("SkinNormal", m.size, m.normal);
    const int orm = add("SkinORM", m.size, m.orm);
    // The eye parts map the eye's front onto [0,1]^2 around its centre with the eye radius r at
    // 0.5; the limbus sits at 0.49 r and the pupil at 0.33 of that (see eye_rig()).
    const float limbus_uv = 0.49f * 0.5f, pupil_uv = 0.33f * limbus_uv;
    EyeMaps eye_maps = bake_eye(look, options.eye_size, limbus_uv, pupil_uv);
    const int eye = add("EyeColor", options.eye_size, std::move(eye_maps.color));
    MouthMaps mouth = bake_mouth(look, options.mouth_size);
    const std::uint32_t ms = options.mouth_size;
    const int teeth = add("TeethColor", ms, std::move(mouth.teeth));
    const int gum = add("GumColor", ms, std::move(mouth.gum));
    const int gum_n = add("GumNormal", ms, std::move(mouth.gum_n));
    const int tongue = add("TongueColor", ms, std::move(mouth.tongue));
    const int tongue_n = add("TongueNormal", ms, std::move(mouth.tongue_n));
    const int cavity = add("MouthCavityColor", ms, std::move(mouth.cavity));
    const int eye_n = add("EyeNormal", options.eye_size, std::move(eye_maps.normal)); // ADR-1509
    // ADR-1901: the eye occlusion fades continuously from the lid margin onto the eye. Its three bands
    // (ADR-0618) span v 0..1 across the strip; one white texture carries the fade in its alpha, so the
    // shade no longer steps at the band edges and reaches zero at the outer edge instead of leaving
    // a faint grey band across the iris. 0.74 at the margin, about the old bands' 0.66/0.40/0.17 at
    // their middles.
    std::vector<std::uint8_t> fade(std::size_t(kOcclusionFadeSize) * kOcclusionFadeSize * 4, 255);
    for (std::uint32_t y = 0; y < kOcclusionFadeSize; ++y) {
        const float a = occlusion_fade((float(y) + 0.5f) / float(kOcclusionFadeSize));
        for (std::uint32_t x = 0; x < kOcclusionFadeSize; ++x)
            fade[(std::size_t(y) * kOcclusionFadeSize + x) * 4 + 3] = std::uint8_t(std::lround(255.0f * a));
    }
    const int occ_fade = add("EyeOcclusionFade", kOcclusionFadeSize, std::move(fade));
    for (BodyPart& p : body.parts) {
        p.base_color_texture = p.normal_texture = p.orm_texture = -1;
        if (p.name == "mouth_bag") p.base_color_texture = cavity, p.base_color = {1, 1, 1, 1};
        if (p.name == "teeth_upper" || p.name == "teeth_lower") p.base_color_texture = teeth, p.base_color = {1, 1, 1, 1};
        if (p.name == "gum_upper" || p.name == "gum_lower") p.base_color_texture = gum, p.normal_texture = gum_n, p.base_color = {1, 1, 1, 1};
        if (p.name == "tongue") p.base_color_texture = tongue, p.normal_texture = tongue_n, p.base_color = {1, 1, 1, 1};
        // Hair parts take the look's hair colour: brows as given, lashes darker (ADR-0616).
        if (p.name == "eye_brows") p.base_color = {look.hair_color[0], look.hair_color[1], look.hair_color[2], 1};
        if (p.name == "eye_lashes") {
            const float k = 0.25f * (1.0f - 0.7f * std::clamp(look.makeup.mascara, 0.0f, 1.0f)); // ADR-0671
            p.base_color = {look.hair_color[0] * k, look.hair_color[1] * k, look.hair_color[2] * k, 1};
        }
        // Scalp and beard cards carry their colour in their atlas (ADR-0638) and keep a white factor.
        if (&p == &body.parts[0]) {
            p.base_color_texture = color, p.normal_texture = normal, p.orm_texture = orm;
            p.base_color = {1, 1, 1, 1};
        } else if (p.name.starts_with("eye_occlusion")) {
            p.base_color_texture = occ_fade; // the fade is in the texture; the factor keeps the shade's colour
            p.base_color[3] = kOcclusionFadeFactor;
        } else if (p.name == "eye_sclera" || p.name == "eye_iris") {
            p.base_color_texture = eye;
            p.normal_texture = eye_n;
            p.base_color = {1, 1, 1, 1};
        }
    }
    std::vector<int> placed(keep.size(), -1);
    for (Kept& k : keep_parts) {
        int* slots[3] = {&k.part->base_color_texture, &k.part->normal_texture, &k.part->orm_texture};
        for (int s = 0; s < 3; ++s) {
            const int t = k.tex[std::size_t(s)];
            if (t < 0) continue;
            if (placed[std::size_t(t)] < 0) {
                Texture& x = keep[std::size_t(t)];
                body.textures.push_back(std::move(x));
                placed[std::size_t(t)] = int(body.textures.size() - 1);
            }
            *slots[s] = placed[std::size_t(t)];
        }
        if (k.part->name.starts_with("cloth_")) k.part->base_color = k.color; // the dye, not the hair colour
    }
    // Age (ADR-0720): permanent lines are the body's own expression wrinkles held partly in, composed
    // into the base normal map (normals only: the blood-flow colour belongs to the live expression).
    if (look.age > 0.0f) {
        const std::size_t before = body.textures.size();
        if (bake_wrinkles(body)) {
            const float a = std::clamp(look.age, 0.0f, 1.0f);
            std::array<float, kWrinkleRegions> w{};
            const auto regions = wrinkle_regions();
            for (std::size_t r = 0; r < regions.size(); ++r) {
                const std::string_view n = regions[r].name;
                const float k = n.starts_with("brow_raise")   ? 0.50f
                                : n.starts_with("crows_feet") ? 0.65f
                                : n.starts_with("smile")      ? 0.55f
                                : n.starts_with("brow_lower") ? 0.40f
                                : n == "lips_purse"           ? 0.40f
                                : n.starts_with("lids")       ? 0.35f
                                : n == "chin"                 ? 0.15f
                                                              : 0.10f;
                w[r] = k * a;
            }
            Texture aged;
            if (compose_wrinkles(body, w, aged, nullptr)) body.textures[std::size_t(normal)].rgba = std::move(aged.rgba);
        }
        body.textures.resize(before);
        body.wrinkles = {};
    }
    if (options.wrinkles) (void)bake_wrinkles(body); // ADR-0696; the skin maps stay valid without them
    return true;
}

std::span<const MakeupControlInfo> makeup_controls() noexcept {
    static constexpr MakeupControlInfo kControls[] = {
        {"liner", "Liner", 0, 1, 0, &Makeup::liner},
        {"liner_width", "Liner width", 0.3f, 3, 1, &Makeup::liner_width},
        {"wing", "Liner wing", 0, 1, 0, &Makeup::wing},
        {"lower_liner", "Lower liner", 0, 1, 0, &Makeup::lower_liner},
        {"shadow", "Eyeshadow", 0, 1, 0, &Makeup::shadow},
        {"lipstick", "Lipstick", 0, 1, 0, &Makeup::lipstick},
        {"gloss", "Lip gloss", 0, 1, 0, &Makeup::gloss},
        {"blush", "Blush", 0, 1, 0, &Makeup::blush},
        {"mascara", "Mascara", 0, 1, 0, &Makeup::mascara},
    };
    return kControls;
}

std::array<float, 3> skin_base_color(const SkinLook& look) noexcept {
    const Vec3 c = tone_color(look.tone, look.warmth);
    return {c.x, c.y, c.z};
}

} // namespace gamut::anatomy::mimic

namespace gamut::anatomy::detail {
bool mimic_face_points(const Body& body, FacePoints& out) {
    mimic::Landmarks L;
    if (body.model != Model::Mimic || !mimic::find_landmarks(body, L)) return false;
    out.eyes = (L.eye[0] + L.eye[1]) * 0.5f;
    out.nose_tip = L.nose_tip, out.mouth_mid = L.mouth_mid, out.mouth_half = L.mouth_half;
    out.ear_z = 0.5f * (L.ear[0].z + L.ear[1].z);
    out.ear_x = 0.5f * (std::abs(L.ear[0].x - L.cx) + std::abs(L.ear[1].x - L.cx));
    out.mm = L.mm;
    return true;
}
} // namespace gamut::anatomy::detail
