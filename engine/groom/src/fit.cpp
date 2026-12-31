// SPDX-License-Identifier: Apache-2.0
// Groom fitting (ADR-2305): carrying a groom from one head to another.
#include "gamut/groom/fit.hpp"
#include "gamut/core/json.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_map>

namespace gamut::groom {

using namespace math;

namespace {

Error bad(std::string_view what) { return make_error(ErrorCode::InvalidArgument, std::format("groom fit: {}", what)); }

// Closest point of triangle abc to p, with its barycentric coordinates (Ericson, Real-Time
// Collision Detection 5.1.5).
Vec3 closest_point(Vec3 p, Vec3 a, Vec3 b, Vec3 c, Vec3& bary) noexcept {
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return bary = {1, 0, 0}, a;
    const Vec3 bp = p - b;
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return bary = {0, 1, 0}, b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
        const float v = d1 / (d1 - d3);
        return bary = {1 - v, v, 0}, a + ab * v;
    }
    const Vec3 cp = p - c;
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return bary = {0, 0, 1}, c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
        const float w = d2 / (d2 - d6);
        return bary = {1 - w, 0, w}, a + ac * w;
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return bary = {0, 1 - w, w}, b + (c - b) * w;
    }
    const float den = 1.0f / (va + vb + vc);
    const float v = vb * den, w = vc * den;
    return bary = {1 - v - w, v, w}, a + ab * v + ac * w;
}

// Uniform grid over a surface's triangles for exact closest-point queries.
class TriangleGrid {
public:
    struct Hit {
        std::uint32_t triangle{0};
        Vec3 bary{1, 0, 0}, point{};
        float distance{std::numeric_limits<float>::max()};
    };
    explicit TriangleGrid(const Surface& s) : s_(s) {
        const std::size_t tris = s.indices.size() / 3;
        Vec3 lo = s.positions[s.indices[0]], hi = lo;
        double edge = 0.0;
        for (std::size_t t = 0; t < tris; ++t)
            for (int k = 0; k < 3; ++k) {
                const Vec3 p = s.positions[s.indices[3 * t + k]];
                lo = min(lo, p), hi = max(hi, p);
                edge += length(p - s.positions[s.indices[3 * t + (k + 1) % 3]]);
            }
        lo_ = lo;
        cell_ = std::max(static_cast<float>(edge / static_cast<double>(3 * tris)) * 2.0f, 1e-4f);
        const Vec3 e = hi - lo;
        // At most ~2 M cells: coarser cells for huge, sparse meshes.
        while ((e.x / cell_ + 1) * (e.y / cell_ + 1) * (e.z / cell_ + 1) > 2.0e6f) cell_ *= 1.5f;
        for (std::size_t t = 0; t < tris; ++t) {
            const Vec3 a = s.positions[s.indices[3 * t]], b = s.positions[s.indices[3 * t + 1]], c = s.positions[s.indices[3 * t + 2]];
            const auto [x0, y0, z0] = cell(min(min(a, b), c));
            const auto [x1, y1, z1] = cell(max(max(a, b), c));
            for (std::int32_t x = x0; x <= x1; ++x)
                for (std::int32_t y = y0; y <= y1; ++y)
                    for (std::int32_t z = z0; z <= z1; ++z) cells_[key(x, y, z)].push_back(static_cast<std::uint32_t>(t));
        }
        reach_ = static_cast<int>(std::ceil(length(e) / cell_)) + 1;
    }
    [[nodiscard]] Hit closest(Vec3 p) const {
        Hit best;
        const auto [cx, cy, cz] = cell(p);
        for (int ring = 0; ring <= reach_; ++ring) {
            for (std::int32_t dx = -ring; dx <= ring; ++dx)
                for (std::int32_t dy = -ring; dy <= ring; ++dy)
                    for (std::int32_t dz = -ring; dz <= ring; ++dz) {
                        if (std::max({std::abs(dx), std::abs(dy), std::abs(dz)}) != ring) continue;
                        const auto it = cells_.find(key(cx + dx, cy + dy, cz + dz));
                        if (it == cells_.end()) continue;
                        for (const std::uint32_t t : it->second) {
                            const Vec3 a = s_.positions[s_.indices[3 * t]], b = s_.positions[s_.indices[3 * t + 1]],
                                       c = s_.positions[s_.indices[3 * t + 2]];
                            Vec3 bary;
                            const Vec3 q = closest_point(p, a, b, c, bary);
                            const float d = length(p - q);
                            if (d < best.distance) best = {t, bary, q, d};
                        }
                    }
            // Everything within `ring` cells of p's cell has been searched.
            if (best.distance <= static_cast<float>(ring) * cell_) break;
        }
        return best;
    }

private:
    struct Cell {
        std::int32_t x, y, z;
    };
    [[nodiscard]] Cell cell(Vec3 p) const noexcept {
        const auto c = [&](float v, float o) {
            const double q = std::floor(static_cast<double>(v - o) / static_cast<double>(cell_));
            return std::isfinite(q) ? static_cast<std::int32_t>(std::clamp(q, -1048576.0, 1048575.0)) : 0;
        };
        return {c(p.x, lo_.x), c(p.y, lo_.y), c(p.z, lo_.z)};
    }
    static std::uint64_t key(std::int32_t x, std::int32_t y, std::int32_t z) noexcept {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x) & 0x1FFFFF) << 42) |
               (static_cast<std::uint64_t>(static_cast<std::uint32_t>(y) & 0x1FFFFF) << 21) |
               (static_cast<std::uint64_t>(static_cast<std::uint32_t>(z) & 0x1FFFFF));
    }
    const Surface& s_;
    Vec3 lo_{};
    float cell_{1.0f};
    int reach_{1};
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells_;
};

// 3x3 matrices as columns, for the polar decomposition.
struct M3 {
    Vec3 c0, c1, c2;
};
float det(const M3& m) noexcept { return dot(m.c0, cross(m.c1, m.c2)); }
// Inverse transpose: the cofactor matrix over the determinant.
M3 inverse_transpose(const M3& m) noexcept {
    const float d = det(m);
    const float inv = std::abs(d) > 1e-20f ? 1.0f / d : 0.0f;
    return {cross(m.c1, m.c2) * inv, cross(m.c2, m.c0) * inv, cross(m.c0, m.c1) * inv};
}
Quat quat_of(const M3& m) noexcept {
    const float m00 = m.c0.x, m10 = m.c0.y, m20 = m.c0.z, m01 = m.c1.x, m11 = m.c1.y, m21 = m.c1.z, m02 = m.c2.x, m12 = m.c2.y,
                m22 = m.c2.z;
    const float tr = m00 + m11 + m22;
    Quat q;
    if (tr > 0.0f) {
        const float r = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(m21 - m12) / r, (m02 - m20) / r, (m10 - m01) / r, 0.25f * r};
    } else if (m00 > m11 && m00 > m22) {
        const float r = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q = {0.25f * r, (m01 + m10) / r, (m02 + m20) / r, (m21 - m12) / r};
    } else if (m11 > m22) {
        const float r = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q = {(m01 + m10) / r, 0.25f * r, (m12 + m21) / r, (m02 - m20) / r};
    } else {
        const float r = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q = {(m02 + m20) / r, (m12 + m21) / r, 0.25f * r, (m10 - m01) / r};
    }
    return normalize(q);
}

// Dense solve with partial pivoting; false when singular.
bool solve(std::vector<double>& a, std::vector<double>& b, std::size_t n, std::size_t rhs) {
    for (std::size_t k = 0; k < n; ++k) {
        std::size_t piv = k;
        for (std::size_t i = k + 1; i < n; ++i)
            if (std::abs(a[i * n + k]) > std::abs(a[piv * n + k])) piv = i;
        if (!(std::abs(a[piv * n + k]) > 1e-12)) return false;
        if (piv != k) {
            for (std::size_t j = 0; j < n; ++j) std::swap(a[k * n + j], a[piv * n + j]);
            for (std::size_t r = 0; r < rhs; ++r) std::swap(b[k * rhs + r], b[piv * rhs + r]);
        }
        const double inv = 1.0 / a[k * n + k];
        for (std::size_t i = k + 1; i < n; ++i) {
            const double f = a[i * n + k] * inv;
            if (f == 0.0) continue;
            for (std::size_t j = k; j < n; ++j) a[i * n + j] -= f * a[k * n + j];
            for (std::size_t r = 0; r < rhs; ++r) b[i * rhs + r] -= f * b[k * rhs + r];
        }
    }
    for (std::size_t k = n; k-- > 0;) {
        for (std::size_t r = 0; r < rhs; ++r) {
            double v = b[k * rhs + r];
            for (std::size_t j = k + 1; j < n; ++j) v -= a[k * n + j] * b[j * rhs + r];
            b[k * rhs + r] = v / a[k * n + k];
        }
    }
    return true;
}

bool valid_surface(const Surface& s) {
    if (s.indices.size() < 3 || s.indices.size() % 3 != 0) return false;
    for (const std::uint32_t i : s.indices)
        if (i >= s.positions.size()) return false;
    for (const Vec3 p : s.positions)
        if (!std::isfinite(p.x + p.y + p.z)) return false;
    return true;
}

// A curve moved by the fit: every point mapped, the root placed at `root`, and (optionally) each
// segment given back its rest length along its mapped direction.
void move_curve(const SpaceFit& f, std::span<Vec3> pts, Vec3 root, bool keep_length) {
    if (pts.empty()) return;
    const Vec3 shift = root - f.apply(pts[0]);
    std::vector<Vec3> rest(pts.begin(), pts.end());
    for (Vec3& p : pts) p = f.apply(p) + shift;
    pts[0] = root;
    if (!keep_length) return;
    for (std::size_t i = 1; i < pts.size(); ++i) {
        const float len = length(rest[i] - rest[i - 1]);
        const Vec3 d = pts[i] - pts[i - 1];
        const float dl = length(d);
        // The mapped direction of the segment, from the mapped (not yet re-lengthened) points.
        pts[i] = pts[i - 1] + (dl > 1e-9f ? d * (len / dl) : (rest[i] - rest[i - 1]));
        // Later points keep their mapped offsets from this one.
        const Vec3 moved = pts[i] - (pts[i - 1] + d);
        for (std::size_t j = i + 1; j < pts.size(); ++j) pts[j] = pts[j] + moved;
    }
}

} // namespace

Result<SpaceFit> SpaceFit::fit(std::span<const Vec3> from, std::span<const Vec3> to, std::uint32_t samples, float smoothing) {
    if (from.size() != to.size()) return bad("the correspondences must come in pairs");
    if (from.size() < 4) return bad("at least 4 correspondences are needed");
    const std::size_t want = std::clamp<std::size_t>(samples, 4, 2048);
    // Farthest-point sampling of the source positions.
    std::vector<std::uint32_t> pick;
    std::vector<float> gap(from.size(), std::numeric_limits<float>::max());
    std::uint32_t next = 0;
    for (std::size_t k = 0; k < std::min(want, from.size()); ++k) {
        pick.push_back(next);
        const Vec3 at = from[next];
        float far = -1.0f;
        for (std::size_t i = 0; i < from.size(); ++i) {
            const Vec3 d = from[i] - at;
            gap[i] = std::min(gap[i], dot(d, d));
            if (gap[i] > far) far = gap[i], next = static_cast<std::uint32_t>(i);
        }
        if (far <= 0.0f) break; // every remaining point coincides with a picked one
    }
    const std::size_t m = pick.size();
    if (m < 4) return bad("the correspondences need at least 4 distinct points");
    const std::size_t n = m + 4;
    std::vector<double> a(n * n, 0.0), b(n * 3, 0.0);
    // Centre on the first centre for conditioning.
    for (std::size_t i = 0; i < m; ++i) {
        const Vec3 pi = from[pick[i]];
        for (std::size_t j = 0; j < m; ++j) a[i * n + j] = length(pi - from[pick[j]]);
        a[i * n + i] += static_cast<double>(std::max(smoothing, 0.0f));
        a[i * n + m] = 1.0, a[i * n + m + 1] = pi.x, a[i * n + m + 2] = pi.y, a[i * n + m + 3] = pi.z;
        a[m * n + i] = 1.0, a[(m + 1) * n + i] = pi.x, a[(m + 2) * n + i] = pi.y, a[(m + 3) * n + i] = pi.z;
        const Vec3 t = to[pick[i]];
        b[i * 3] = t.x, b[i * 3 + 1] = t.y, b[i * 3 + 2] = t.z;
    }
    if (!solve(a, b, n, 3)) return bad("the correspondences are degenerate (all on one plane or line)");
    SpaceFit f;
    for (std::size_t i = 0; i < m; ++i) {
        f.centre_.push_back(from[pick[i]]);
        f.weight_.push_back({static_cast<float>(b[i * 3]), static_cast<float>(b[i * 3 + 1]), static_cast<float>(b[i * 3 + 2])});
    }
    const auto row = [&](std::size_t r) {
        return Vec3{static_cast<float>(b[r * 3]), static_cast<float>(b[r * 3 + 1]), static_cast<float>(b[r * 3 + 2])};
    };
    f.a0_ = row(m), f.ax_ = row(m + 1), f.ay_ = row(m + 2), f.az_ = row(m + 3);
    for (const std::uint32_t i : pick) f.max_error_ = std::max(f.max_error_, length(f.apply(from[i]) - to[i]));
    for (const float w : {f.a0_.x, f.ax_.x, f.ay_.z, f.az_.z})
        if (!std::isfinite(w)) return bad("the fit did not converge");
    return f;
}

Vec3 SpaceFit::apply(Vec3 p) const noexcept {
    Vec3 r = a0_ + ax_ * p.x + ay_ * p.y + az_ * p.z;
    for (std::size_t i = 0; i < centre_.size(); ++i) r = r + weight_[i] * length(p - centre_[i]);
    return r;
}

void SpaceFit::jacobian(Vec3 p, Vec3& dx, Vec3& dy, Vec3& dz) const noexcept {
    dx = ax_, dy = ay_, dz = az_;
    for (std::size_t i = 0; i < centre_.size(); ++i) {
        const Vec3 d = p - centre_[i];
        const float r = length(d);
        if (r <= 1e-9f) continue;
        const Vec3 g = d * (1.0f / r);
        dx = dx + weight_[i] * g.x, dy = dy + weight_[i] * g.y, dz = dz + weight_[i] * g.z;
    }
}

Quat SpaceFit::rotation(Vec3 p) const noexcept {
    M3 m;
    jacobian(p, m.c0, m.c1, m.c2);
    if (!(det(m) > 1e-12f)) return {};
    // Higham's iteration: M <- (M + M^-T) / 2 converges to the polar rotation.
    for (int it = 0; it < 30; ++it) {
        const M3 t = inverse_transpose(m);
        const M3 n{(m.c0 + t.c0) * 0.5f, (m.c1 + t.c1) * 0.5f, (m.c2 + t.c2) * 0.5f};
        const float change = length(n.c0 - m.c0) + length(n.c1 - m.c1) + length(n.c2 - m.c2);
        m = n;
        if (change < 1e-7f) break;
    }
    return quat_of(m);
}

Result<Groom> fit_groom(const Groom& groom, const Surface& source, const Surface& target, const FitOptions& options, FitReport* report) {
    if (!valid_surface(source)) return bad("the source surface needs triangles with indices in range and finite positions");
    if (!valid_surface(target)) return bad("the target surface needs triangles with indices in range and finite positions");
    FitReport local;
    FitReport& rep = report ? *report : local;
    rep = {};
    rep.same_topology = source.positions.size() == target.positions.size() && source.indices == target.indices;
    if (options.source_landmarks.size() != options.target_landmarks.size()) return bad("landmarks must come in pairs");
    std::vector<Vec3> from, to;
    if (rep.same_topology) from.assign(source.positions.begin(), source.positions.end()), to.assign(target.positions.begin(), target.positions.end());
    from.insert(from.end(), options.source_landmarks.begin(), options.source_landmarks.end());
    to.insert(to.end(), options.target_landmarks.begin(), options.target_landmarks.end());
    if (!rep.same_topology && options.source_landmarks.size() < 4)
        return bad("heads of different topology need at least 4 landmark pairs");
    auto fit = SpaceFit::fit(from, to, options.samples, options.smoothing);
    if (!fit) return fit.error();
    rep.centres = static_cast<std::uint32_t>(fit->centres());
    rep.max_centre_error = fit->max_error();
    const TriangleGrid src_grid(source), dst_grid(target);
    // Where a point on (or near) the source scalp lands on the target scalp.
    const auto land = [&](Vec3 p, std::uint32_t& tri, Vec3& bary) {
        if (rep.same_topology) {
            const TriangleGrid::Hit h = src_grid.closest(p);
            tri = h.triangle, bary = h.bary;
            const Vec3 a = target.positions[target.indices[3 * h.triangle]], b = target.positions[target.indices[3 * h.triangle + 1]],
                       c = target.positions[target.indices[3 * h.triangle + 2]];
            const Vec3 on = a * h.bary.x + b * h.bary.y + c * h.bary.z;
            // A root lifted off the source surface keeps its lift, turned with the surface.
            return on + fit->rotation(p).rotate(p - h.point);
        }
        const Vec3 mapped = fit->apply(p);
        const TriangleGrid::Hit h = dst_grid.closest(mapped);
        rep.max_root_offset = std::max(rep.max_root_offset, h.distance);
        tri = h.triangle, bary = h.bary;
        return h.point;
    };
    Groom out = groom;
    for (Layer& l : out.layers) {
        for (Guide& g : l.guides) {
            if (g.points.empty()) continue;
            std::uint32_t tri = 0;
            Vec3 bary{1, 0, 0};
            const Vec3 root = land(g.points[0], tri, bary);
            const Quat r = fit->rotation(g.points[0]);
            move_curve(*fit, g.points, root, options.keep_length);
            g.root = g.points[0];
            g.normal = normalize(r.rotate(g.normal));
            g.triangle = tri, g.bary = bary;
            ++rep.guides;
        }
        if (AuthoredStrands& au = l.authored; !au.empty()) {
            const std::uint32_t pps = au.points_per_strand;
            for (std::size_t s = 0; s * pps < au.points.size(); ++s) {
                const std::span<Vec3> pts(au.points.data() + s * pps, pps);
                std::uint32_t tri = 0;
                Vec3 bary;
                move_curve(*fit, pts, land(pts[0], tri, bary), options.keep_length);
                ++rep.authored_strands;
            }
            if (auto rb = rebind_authored_strands(l); !rb) return rb.error();
        }
        for (HairJoint& j : l.rig.joints) {
            j.rotation = normalize(fit->rotation(j.position) * j.rotation);
            j.position = fit->apply(j.position);
        }
    }
    if (auto v = validate(out); !v) return v.error();
    return out;
}

Result<LandmarkPairs> parse_landmarks(std::string_view text, float scale) {
    auto doc = json::parse(text);
    if (!doc) return doc.error();
    LandmarkPairs out;
    const auto points = [&](const char* key, std::vector<Vec3>& v) {
        const json::Value* list = doc->find(key);
        if (!list || !list->is_array()) return false;
        for (const json::Value& e : list->as_array()) {
            if (!e.is_array() || e.size() != 3) return false;
            const Vec3 q{e[0].as_float(NAN), e[1].as_float(NAN), e[2].as_float(NAN)};
            if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z)) return false;
            v.push_back(q * scale);
        }
        return true;
    };
    if (!points("source", out.source) || !points("target", out.target))
        return make_error(ErrorCode::InvalidArgument, "landmarks need \"source\" and \"target\" arrays of [x, y, z] points");
    if (out.source.size() != out.target.size())
        return make_error(ErrorCode::InvalidArgument, "landmarks: \"source\" and \"target\" differ in length");
    return out;
}

} // namespace gamut::groom
