// SPDX-License-Identifier: Apache-2.0
// MIMIC photo face fit (ADR-0670).
//
// Model: the 478 landmark anchors (mimic_landmarks.inc) evaluated on a generated body, plus a
// linear expression term, seen through a scaled-orthographic camera:
//     u_k = s (R X_k)_x + t_x,   v_k = -s (R X_k)_y + t_y,
//     X_k(theta, e) = X_k(theta) + sum_j e_j D_jk.
// Unknowns: head identity (20), face shapes (20), the expression channels that move landmarks,
// and the pose (rotation vector, log scale, offset). Each outer iteration regenerates the body,
// builds the shape Jacobian by forward differences (generate() is a few ms), rebuilds the
// expression deltas, then runs damped Gauss-Newton on the linearised model with analytic pose
// derivatives. Residuals are divided by the photo's eye spacing, so weights and priors do not
// depend on the image size.
#include "gamut/anatomy/mimic_fit.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace gamut::anatomy::mimic {
namespace {

using math::Vec3;

constexpr LandmarkAnchor kAnchors[kPhotoLandmarkCount] = {
#include "mimic_landmarks.inc"
};

// MediaPipe region index sets (FaceLandmarksConnections; subject's left = "left").
constexpr std::uint16_t kLips[] = {0,   13,  14,  17,  37,  39,  40,  61,  78,  80,  81,  82,  84,  87,
                                   88,  91,  95,  146, 178, 181, 185, 191, 267, 269, 270, 291, 308, 310,
                                   311, 312, 314, 317, 318, 321, 324, 375, 402, 405, 409, 415};
constexpr std::uint16_t kEyes[] = {249, 263, 362, 373, 374, 380, 381, 382, 384, 385, 386, 387, 388, 390, 398, 466,
                                   7,   33,  133, 144, 145, 153, 154, 155, 157, 158, 159, 160, 161, 163, 173, 246};
constexpr std::uint16_t kBrows[] = {276, 282, 283, 285, 293, 295, 296, 300, 334, 336,
                                    46,  52,  53,  55,  63,  65,  66,  70,  105, 107};
constexpr std::uint16_t kOval[] = {10,  21,  54,  58,  67,  93,  103, 109, 127, 132, 136, 148,
                                   149, 150, 152, 162, 172, 176, 234, 251, 284, 288, 297, 323,
                                   332, 338, 356, 361, 365, 377, 378, 379, 389, 397, 400, 454};
constexpr std::uint16_t kNose[] = {1,   2,   4,   5,   6,   19,  45,  48,  64,  94,  97,  98,
                                   115, 168, 195, 197, 220, 275, 278, 294, 326, 327, 344, 440};

template <std::size_t N> bool in(const std::uint16_t (&set)[N], std::size_t k) {
    return std::find(std::begin(set), std::end(set), std::uint16_t(k)) != std::end(set);
}

// Channels that the landmarks can see. Others (tongue, cheek puff, nose sneer) stay at their
// observed value.
constexpr std::string_view kFitChannels[] = {
    "eyeBlinkLeft",     "eyeBlinkRight",    "eyeSquintLeft",   "eyeSquintRight",   "eyeWideLeft",
    "eyeWideRight",     "browDownLeft",     "browDownRight",   "browInnerUp",      "browOuterUpLeft",
    "browOuterUpRight", "mouthSmileLeft",   "mouthSmileRight", "mouthPressLeft",   "mouthPressRight",
    "mouthPucker",      "mouthFunnel",      "jawOpen",         "mouthRollLower",   "mouthRollUpper",
    "mouthShrugUpper",  "mouthDimpleLeft",  "mouthDimpleRight", "mouthLeft",       "mouthRight",
    "mouthFrownLeft",   "mouthFrownRight",  "mouthStretchLeft", "mouthStretchRight"};

Vec3 anchor_point(const LandmarkAnchor& a, std::span<const Vec3> pos) {
    return pos[a.vertex[0]] * a.weight[0] + pos[a.vertex[1]] * a.weight[1] + pos[a.vertex[2]] * a.weight[2];
}

std::vector<Vec3> anchors_of(const Body& b, std::span<const LandmarkAnchor> anchors) {
    std::vector<Vec3> x(anchors.size());
    for (std::size_t k = 0; k < anchors.size(); ++k) x[k] = anchor_point(anchors[k], b.positions);
    return x;
}

// Rotation matrix rows from a rotation vector (Rodrigues).
struct Mat3 {
    Vec3 r0, r1, r2;
    [[nodiscard]] Vec3 mul(Vec3 v) const { return {math::dot(r0, v), math::dot(r1, v), math::dot(r2, v)}; }
};
Mat3 rodrigues(Vec3 w) {
    const float th = math::length(w);
    if (th < 1e-9f) return {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const Vec3 k = w * (1.0f / th);
    const float c = std::cos(th), s = std::sin(th), C = 1 - c;
    return {{c + k.x * k.x * C, k.x * k.y * C - k.z * s, k.x * k.z * C + k.y * s},
            {k.y * k.x * C + k.z * s, c + k.y * k.y * C, k.y * k.z * C - k.x * s},
            {k.z * k.x * C - k.y * s, k.z * k.y * C + k.x * s, c + k.z * k.z * C}};
}
Mat3 mul(const Mat3& a, const Mat3& b) {
    const Vec3 c0{b.r0.x, b.r1.x, b.r2.x}, c1{b.r0.y, b.r1.y, b.r2.y}, c2{b.r0.z, b.r1.z, b.r2.z};
    return {{math::dot(a.r0, c0), math::dot(a.r0, c1), math::dot(a.r0, c2)},
            {math::dot(a.r1, c0), math::dot(a.r1, c1), math::dot(a.r1, c2)},
            {math::dot(a.r2, c0), math::dot(a.r2, c1), math::dot(a.r2, c2)}};
}
math::Quat to_quat(const Mat3& m) {
    const float tr = m.r0.x + m.r1.y + m.r2.z;
    math::Quat q;
    if (tr > 0) {
        const float s = std::sqrt(tr + 1) * 2;
        q = {(m.r2.y - m.r1.z) / s, (m.r0.z - m.r2.x) / s, (m.r1.x - m.r0.y) / s, 0.25f * s};
    } else if (m.r0.x > m.r1.y && m.r0.x > m.r2.z) {
        const float s = std::sqrt(1 + m.r0.x - m.r1.y - m.r2.z) * 2;
        q = {0.25f * s, (m.r0.y + m.r1.x) / s, (m.r0.z + m.r2.x) / s, (m.r2.y - m.r1.z) / s};
    } else if (m.r1.y > m.r2.z) {
        const float s = std::sqrt(1 + m.r1.y - m.r0.x - m.r2.z) * 2;
        q = {(m.r0.y + m.r1.x) / s, 0.25f * s, (m.r1.z + m.r2.y) / s, (m.r0.z - m.r2.x) / s};
    } else {
        const float s = std::sqrt(1 + m.r2.z - m.r0.x - m.r1.y) * 2;
        q = {(m.r0.z + m.r2.x) / s, (m.r1.z + m.r2.y) / s, 0.25f * s, (m.r1.x - m.r0.y) / s};
    }
    return q;
}

// Solves A x = b for a small dense symmetric positive definite system (Cholesky); false if singular.
bool solve_spd(std::vector<double>& A, std::vector<double>& b, std::size_t n) {
    for (std::size_t j = 0; j < n; ++j) {
        double d = A[j * n + j];
        for (std::size_t k = 0; k < j; ++k) d -= A[j * n + k] * A[j * n + k];
        if (d <= 1e-14) return false;
        d = std::sqrt(d);
        A[j * n + j] = d;
        for (std::size_t i = j + 1; i < n; ++i) {
            double s = A[i * n + j];
            for (std::size_t k = 0; k < j; ++k) s -= A[i * n + k] * A[j * n + k];
            A[i * n + j] = s / d;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        double s = b[i];
        for (std::size_t k = 0; k < i; ++k) s -= A[i * n + k] * b[k];
        b[i] = s / A[i * n + i];
    }
    for (std::size_t i = n; i-- > 0;) {
        double s = b[i];
        for (std::size_t k = i + 1; k < n; ++k) s -= A[k * n + i] * b[k];
        b[i] = s / A[i * n + i];
    }
    return true;
}

} // namespace

std::span<const LandmarkAnchor> photo_landmarks() noexcept { return kAnchors; }

float photo_landmark_weight(std::size_t k) noexcept {
    if (k >= 468) return 0.0f;
    if (in(kEyes, k) || in(kLips, k) || in(kNose, k)) return 1.0f;
    if (in(kBrows, k)) return 0.7f;
    if (in(kOval, k)) return 0.5f;
    return 0.35f;
}

PhotoFitResult fit_photo(const PhotoLandmarks& photo, const Params& start, const PhotoFitOptions& o) {
    PhotoFitResult res;
    res.params = start;
    const auto names = expression_names();
    res.expression.assign(names.size(), 0.0f);
    for (std::size_t i = 0; i < std::min(photo.expression.size(), names.size()); ++i) res.expression[i] = photo.expression[i];
    if (photo.points.size() < kPhotoLandmarkCount) return res;
    const std::vector<float> observed = res.expression;

    // Shape variables: (kind, index). kind 0 identity, 1 face shape, 2 expression channel, 3 GNM head component.
    struct Var {
        int kind;
        std::size_t index;
    };
    std::vector<Var> vars;
    if (o.identity)
        for (std::size_t i = 20; i < 40; ++i) vars.push_back({0, i});
    if (o.face_shapes)
        // Not the stylization shapes (ADR-0686): a photo of a person is fitted with anatomy.
        for (std::size_t i = 0; i < std::size_t(FaceShape::NoseSize); ++i) vars.push_back({1, i});
    for (int i = 0; i < std::clamp(o.gnm_components, 0, 113) && std::size_t(i) < res.params.gnm.size(); ++i) vars.push_back({3, std::size_t(i)});
    const std::span<const std::string_view> channels =
        o.channels.empty() ? std::span<const std::string_view>(kFitChannels) : std::span<const std::string_view>(o.channels);
    if (o.expression)
        for (const std::string_view ch : channels)
            for (std::size_t i = 0; i < names.size(); ++i)
                if (names[i] == ch) vars.push_back({2, i});
    const std::size_t nv = vars.size(), np = 6, n = nv + np;
    const auto value = [&](const Var& v) -> float& {
        return v.kind == 0 ? res.params.identity[v.index] : v.kind == 1 ? res.params.face[v.index] : v.kind == 3 ? res.params.gnm[v.index] : res.expression[v.index];
    };
    // Identity and face priors pull toward the start, so a preset or slider choice the landmarks
    // cannot decide (one view leaves depth and overall character ambiguous) survives the fit.
    std::vector<double> x_start(nv);
    for (std::size_t j = 0; j < nv; ++j) x_start[j] = vars[j].kind == 2 ? 0.0 : double(value(vars[j]));
    const auto bounds = [&](const Var& v, float x) {
        return v.kind == 0 ? std::clamp(x, -o.identity_limit, o.identity_limit)
               : v.kind == 1 ? std::clamp(x, -o.face_limit, o.face_limit)
               : v.kind == 3 ? std::clamp(x, -o.gnm_limit, o.gnm_limit)
                             : std::clamp(x, 0.0f, 1.0f);
    };

    // Photo normalisation: eye spacing between the outer canthi (33, 263).
    const auto& P = photo.points;
    const float eye_px = std::hypot(P[263][0] - P[33][0], P[263][1] - P[33][1]);
    if (!(eye_px > 1.0f)) return res;
    std::vector<double> wk(kPhotoLandmarkCount);
    for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) {
        const float extra = k < photo.weights.size() ? photo.weights[k] : 1.0f;
        // Silhouette points disagree between bake views by design; with a sliding contour their
        // spread says nothing about reliability.
        const float sp = o.sliding_contour && in(kOval, k) ? 0.0f : kAnchors[k].spread_mm / 2.0f;
        wk[k] = double(photo_landmark_weight(k) * extra / (1.0f + sp * sp));
    }

    // Anchors used this iteration: the baked table, except that face-oval points slide to the
    // current silhouette (see below).
    std::vector<LandmarkAnchor> anchors(std::begin(kAnchors), std::end(kAnchors));
    // Pose initialisation: centroid, scale from eye spacing, roll from the eye line.
    Body body = generate(res.params);
    std::vector<Vec3> X0 = anchors_of(body, anchors);
    float cu = 0, cv = 0;
    Vec3 cx{};
    double wsum = 0;
    for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k)
        if (wk[k] > 0) cu += float(wk[k]) * P[k][0], cv += float(wk[k]) * P[k][1], cx = cx + X0[k] * float(wk[k]), wsum += wk[k];
    cu /= float(wsum), cv /= float(wsum), cx = cx * float(1.0 / wsum);
    const float eye_m = math::length(X0[263] - X0[33]);
    float log_s = std::log(eye_px / std::max(eye_m, 1e-4f));
    Mat3 R = rodrigues(Vec3{0, 0, -std::atan2(P[263][1] - P[33][1], P[263][0] - P[33][0])});
    float tu = cu - std::exp(log_s) * R.mul(cx).x, tv = cv + std::exp(log_s) * R.mul(cx).y;

    const auto rms_of = [&](std::span<const Vec3> X) {
        double e = 0, w = 0;
        const float s = std::exp(log_s);
        for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) {
            if (wk[k] <= 0) continue;
            const Vec3 q = R.mul(X[k]);
            const double du = (s * q.x + tu - P[k][0]) / eye_px, dv = (-s * q.y + tv - P[k][1]) / eye_px;
            e += wk[k] * (du * du + dv * dv), w += wk[k];
        }
        return float(std::sqrt(e / std::max(w, 1e-12)) * 100.0);
    };

    std::vector<Expression> shapes;
    std::vector<std::vector<Vec3>> D; // per expression var: delta per landmark
    std::vector<std::vector<Vec3>> J; // per shape var: d X / d var (identity, face)
    bool first = true;
    for (int it = 0; it < o.iterations; ++it) {
        res.iterations = it + 1;
        // Rebuild the linear model at the current shape.
        body = generate(res.params);
        if (o.sliding_contour && !first) {
            // A face-oval landmark is where the cheek or jaw turns away from the camera, so it is
            // a different skin point for every head rotation. For each one, take the skin points
            // within 30 mm of its baked anchor that project within a narrow band along the ray
            // from the face centre through the detected landmark, and use the outermost one.
            const float sc = std::exp(log_s);
            float cu2 = 0, cv2 = 0;
            double w2 = 0;
            for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k)
                if (wk[k] > 0 && !in(kOval, k)) cu2 += float(wk[k]) * P[k][0], cv2 += float(wk[k]) * P[k][1], w2 += wk[k];
            cu2 /= float(w2), cv2 /= float(w2);
            const BodyPart* skin = nullptr;
            for (const BodyPart& bp : body.parts)
                if (bp.name == "skin") skin = &bp;
            if (skin) {
                std::vector<std::uint32_t> verts(body.indices.begin() + skin->first_index,
                                                 body.indices.begin() + skin->first_index + skin->index_count);
                std::sort(verts.begin(), verts.end());
                verts.erase(std::unique(verts.begin(), verts.end()), verts.end());
                for (const std::uint16_t k : kOval) {
                    const Vec3 a = anchor_point(kAnchors[k], body.positions);
                    float dx = P[k][0] - cu2, dy = P[k][1] - cv2;
                    const float dl = std::hypot(dx, dy);
                    if (dl < 1) continue;
                    dx /= dl, dy /= dl;
                    float best = -1e9f;
                    std::uint32_t bv = ~0u;
                    for (const std::uint32_t v : verts) {
                        const Vec3 d = body.positions[v] - a;
                        if (math::dot(d, d) > 0.03f * 0.03f) continue;
                        const Vec3 q = R.mul(body.positions[v]);
                        const float pu = sc * q.x + tu - cu2, pv = -sc * q.y + tv - cv2;
                        const float tang = std::abs(pu * dy - pv * dx), rad = pu * dx + pv * dy;
                        if (tang < 0.0025f * sc && rad > best) best = rad, bv = v;
                    }
                    if (bv != ~0u) anchors[k] = {{bv, bv, bv}, {1, 0, 0}, kAnchors[k].spread_mm};
                }
            }
        }
        X0 = anchors_of(body, anchors);
        shapes = expressions(body);
        D.assign(nv, {});
        J.assign(nv, {});
        for (std::size_t j = 0; j < nv; ++j) {
            const Var& v = vars[j];
            if (v.kind == 2) {
                D[j].assign(kPhotoLandmarkCount, Vec3{});
                const Expression& ex = shapes[v.index];
                for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k)
                    for (int c = 0; c < 3; ++c) {
                        const auto f = std::lower_bound(ex.indices.begin(), ex.indices.end(), anchors[k].vertex[std::size_t(c)]);
                        if (f != ex.indices.end() && *f == anchors[k].vertex[std::size_t(c)])
                            D[j][k] = D[j][k] + ex.position_deltas[std::size_t(f - ex.indices.begin())] * anchors[k].weight[std::size_t(c)];
                    }
                continue;
            }
            const float h = 0.05f, x = value(v);
            const float xp = bounds(v, x + h), step = xp - x != 0 ? xp - x : -h;
            value(v) = x + step;
            const std::vector<Vec3> Xp = anchors_of(generate(res.params), anchors);
            value(v) = x;
            J[j].resize(kPhotoLandmarkCount);
            for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) J[j][k] = (Xp[k] - X0[k]) * (1.0f / step);
        }
        // Current landmark positions including the expression term.
        std::vector<float> base(nv);
        for (std::size_t j = 0; j < nv; ++j) base[j] = value(vars[j]);
        const auto model = [&](std::span<const float> x, std::vector<Vec3>& out) {
            out = X0;
            for (std::size_t j = 0; j < nv; ++j) {
                const float d = vars[j].kind == 2 ? x[j] : x[j] - base[j];
                if (d == 0) continue;
                const std::vector<Vec3>& B = vars[j].kind == 2 ? D[j] : J[j];
                for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) out[k] = out[k] + B[k] * d;
            }
        };
        std::vector<float> x = base;
        std::vector<Vec3> X;
        model(x, X);
        if (first) res.rms_start = rms_of(X), first = false;
        double lambda = 1e-3;
        for (int inner = 0; inner < 12; ++inner) {
            const float s = std::exp(log_s);
            std::vector<double> A(n * n, 0.0), g(n, 0.0);
            double cost = 0;
            std::vector<double> row(n);
            for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) {
                if (wk[k] <= 0) continue;
                const Vec3 q = R.mul(X[k]);
                const double r[2] = {(s * q.x + tu - P[k][0]) / eye_px, (-s * q.y + tv - P[k][1]) / eye_px};
                for (int c = 0; c < 2; ++c) {
                    const double sign = c == 0 ? 1.0 : -1.0;
                    // Shape derivatives: s R dX (x or -y component).
                    for (std::size_t j = 0; j < nv; ++j) {
                        const Vec3 dX = vars[j].kind == 2 ? D[j][k] : J[j][k];
                        const Vec3 dq = R.mul(dX);
                        row[j] = sign * s * (c == 0 ? dq.x : dq.y) / eye_px;
                    }
                    // Pose: rotation perturbation R' = exp([w]) R -> dq = w x q.
                    const Vec3 ex{1, 0, 0}, ey{0, 1, 0}, ez{0, 0, 1};
                    const Vec3 dw[3] = {math::cross(ex, q), math::cross(ey, q), math::cross(ez, q)};
                    for (int a = 0; a < 3; ++a) row[nv + std::size_t(a)] = sign * s * (c == 0 ? dw[a].x : dw[a].y) / eye_px;
                    row[nv + 3] = sign * s * (c == 0 ? q.x : q.y) / eye_px; // d/d log s
                    row[nv + 4] = c == 0 ? 1.0 / eye_px : 0.0;
                    row[nv + 5] = c == 1 ? 1.0 / eye_px : 0.0;
                    for (std::size_t i = 0; i < n; ++i) {
                        if (row[i] == 0) continue;
                        g[i] += wk[k] * row[i] * r[c];
                        for (std::size_t j = 0; j <= i; ++j) A[i * n + j] += wk[k] * row[i] * row[j];
                    }
                    cost += wk[k] * r[c] * r[c];
                }
            }
            // Priors (identity and face toward the start; expressions toward the observation).
            for (std::size_t j = 0; j < nv; ++j) {
                const Var& v = vars[j];
                const double pw = v.kind == 0 ? o.identity_prior : v.kind == 1 ? o.face_prior : v.kind == 3 ? o.gnm_prior : o.expression_prior;
                const double target = v.kind == 2 ? observed[v.index] : x_start[j];
                A[j * n + j] += pw;
                g[j] += pw * (x[j] - target);
                cost += pw * (x[j] - target) * (x[j] - target);
            }
            for (std::size_t i = 0; i < n; ++i)
                for (std::size_t j = i + 1; j < n; ++j) A[i * n + j] = A[j * n + i];
            // Levenberg-Marquardt step with backtracking on the linearised cost.
            bool accepted = false;
            for (int tries = 0; tries < 8 && !accepted; ++tries) {
                std::vector<double> M = A, b(n);
                for (std::size_t i = 0; i < n; ++i) M[i * n + i] += lambda * (1.0 + A[i * n + i]), b[i] = -g[i];
                if (!solve_spd(M, b, n)) {
                    lambda *= 10;
                    continue;
                }
                std::vector<float> xn = x;
                for (std::size_t j = 0; j < nv; ++j) xn[j] = bounds(vars[j], x[j] + float(b[j]));
                const Mat3 Rn = mul(rodrigues(Vec3{float(b[nv]), float(b[nv + 1]), float(b[nv + 2])}), R);
                const float log_sn = log_s + float(b[nv + 3]), tun = tu + float(b[nv + 4]), tvn = tv + float(b[nv + 5]);
                std::vector<Vec3> Xn;
                model(xn, Xn);
                double cn = 0;
                const float sn = std::exp(log_sn);
                for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) {
                    if (wk[k] <= 0) continue;
                    const Vec3 q = Rn.mul(Xn[k]);
                    const double du = (sn * q.x + tun - P[k][0]) / eye_px, dv = (-sn * q.y + tvn - P[k][1]) / eye_px;
                    cn += wk[k] * (du * du + dv * dv);
                }
                for (std::size_t j = 0; j < nv; ++j) {
                    const Var& v = vars[j];
                    const double pw = v.kind == 0 ? o.identity_prior : v.kind == 1 ? o.face_prior : v.kind == 3 ? o.gnm_prior : o.expression_prior;
                    const double target = v.kind == 2 ? observed[v.index] : x_start[j];
                    cn += pw * (xn[j] - target) * (xn[j] - target);
                }
                if (cn < cost) {
                    x = xn, R = Rn, log_s = log_sn, tu = tun, tv = tvn, X = std::move(Xn);
                    lambda = std::max(1e-6, lambda * 0.3);
                    accepted = true;
                } else lambda *= 10;
            }
            if (!accepted) break;
        }
        for (std::size_t j = 0; j < nv; ++j) value(vars[j]) = x[j];
    }
    // Final error on the regenerated body (the linear model is only exact at its base).
    body = generate(res.params);
    std::vector<Vec3> X = anchors_of(body, anchors);
    shapes = expressions(body);
    for (std::size_t e = 0; e < shapes.size() && e < res.expression.size(); ++e) {
        const float w = res.expression[e];
        if (w == 0) continue;
        for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k)
            for (int c = 0; c < 3; ++c) {
                const auto f = std::lower_bound(shapes[e].indices.begin(), shapes[e].indices.end(), anchors[k].vertex[std::size_t(c)]);
                if (f != shapes[e].indices.end() && *f == anchors[k].vertex[std::size_t(c)])
                    X[k] = X[k] + shapes[e].position_deltas[std::size_t(f - shapes[e].indices.begin())] * (w * anchors[k].weight[std::size_t(c)]);
            }
    }
    res.rms = rms_of(X);
    res.rotation = to_quat(R);
    res.scale = std::exp(log_s);
    res.offset = {tu, tv};
    res.projected.resize(kPhotoLandmarkCount);
    for (std::size_t k = 0; k < kPhotoLandmarkCount; ++k) {
        const Vec3 q = R.mul(X[k]);
        res.projected[k] = {res.scale * q.x + tu, -res.scale * q.y + tv};
    }
    return res;
}

} // namespace gamut::anatomy::mimic
