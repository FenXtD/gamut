// SPDX-License-Identifier: Apache-2.0
// The CPU ray-tracing scene shared by the lightmapper (ADR-0122) and the path tracer (ADR-2420):
// world-space triangles in a binned-SAH BVH. The GPU path tracer uploads nodes() and tris() as
// they are, so the node layout here is the one path_trace.comp walks.
#pragma once
#include "gamut/core/math.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace gamut::render::bvh {

using math::Vec3;

struct Tri {
    Vec3 v0, e1, e2; // world space
    Vec3 n;          // unit geometric normal (counter-clockwise front)
    std::uint32_t instance{0};
    std::uint32_t i0{0}, i1{0}, i2{0}; // source mesh vertex indices
};

struct BvhNode {
    Vec3 bmin, bmax;
    std::uint32_t first{0}; // leaf: first triangle; inner: right child (left child is this + 1)
    std::uint32_t count{0}; // triangles in a leaf, 0 for inner nodes
};

struct Hit {
    float t{std::numeric_limits<float>::max()};
    std::uint32_t tri{0};
    float u{0}, v{0};
    bool found{false};
};

struct Ray {
    Vec3 o, d, inv;
};

inline Ray make_ray(Vec3 o, Vec3 d) {
    auto inv = [](float x) { return std::fabs(x) > 1e-12f ? 1.0f / x : (x >= 0 ? 1e12f : -1e12f); };
    return {o, d, {inv(d.x), inv(d.y), inv(d.z)}};
}

inline bool slab(const Ray& r, Vec3 bmin, Vec3 bmax, float tmax, float& tnear) {
    float t0 = 0.0f, t1 = tmax;
    for (int a = 0; a < 3; ++a) {
        float tn = (bmin[a] - r.o[a]) * r.inv[a];
        float tf = (bmax[a] - r.o[a]) * r.inv[a];
        if (tn > tf) std::swap(tn, tf);
        t0 = std::max(t0, tn);
        t1 = std::min(t1, tf);
        if (t0 > t1) return false;
    }
    tnear = t0;
    return true;
}

// Möller–Trumbore, two-sided.
inline bool intersect(const Ray& r, const Tri& t, float tmax, float& out_t, float& out_u, float& out_v) {
    const Vec3 p = math::cross(r.d, t.e2);
    const float det = math::dot(t.e1, p);
    if (std::fabs(det) < 1e-12f) return false;
    const float inv = 1.0f / det;
    const Vec3 s = r.o - t.v0;
    const float u = math::dot(s, p) * inv;
    if (u < 0.0f || u > 1.0f) return false;
    const Vec3 q = math::cross(s, t.e1);
    const float v = math::dot(r.d, q) * inv;
    if (v < 0.0f || u + v > 1.0f) return false;
    const float tt = math::dot(t.e2, q) * inv;
    if (tt <= 0.0f || tt >= tmax) return false;
    out_t = tt;
    out_u = u;
    out_v = v;
    return true;
}

class Bvh {
public:
    void build(std::vector<Tri> tris) {
        tris_ = std::move(tris);
        nodes_.clear();
        if (tris_.empty()) return;
        order_.resize(tris_.size());
        centroids_.resize(tris_.size());
        for (std::uint32_t i = 0; i < tris_.size(); ++i) {
            order_[i] = i;
            const Tri& t = tris_[i];
            centroids_[i] = t.v0 + (t.e1 + t.e2) * (1.0f / 3.0f);
        }
        nodes_.reserve(tris_.size() * 2);
        nodes_.push_back({});
        subdivide(0, 0, static_cast<std::uint32_t>(tris_.size()));
        std::vector<Tri> sorted(tris_.size());
        for (std::size_t i = 0; i < order_.size(); ++i) sorted[i] = tris_[order_[i]];
        tris_ = std::move(sorted);
        order_.clear();
        centroids_.clear();
    }

    [[nodiscard]] const Tri& tri(std::uint32_t i) const { return tris_[i]; }
    [[nodiscard]] std::size_t size() const { return tris_.size(); }
    [[nodiscard]] const std::vector<Tri>& tris() const { return tris_; }
    [[nodiscard]] const std::vector<BvhNode>& nodes() const { return nodes_; }

    Hit closest(const Ray& r, float tmax) const {
        Hit h;
        h.t = tmax;
        if (nodes_.empty()) return h;
        // Each entry keeps the distance at which the ray enters the node, measured when its
        // parent was opened (ADR-1484): a popped node is skipped once a closer hit was found,
        // instead of testing its box a second time.
        struct Entry {
            std::uint32_t node;
            float tnear;
        };
        Entry stack[64];
        int sp = 0;
        float t_root = 0;
        if (!slab(r, nodes_[0].bmin, nodes_[0].bmax, h.t, t_root)) return h;
        stack[sp++] = {0, t_root};
        while (sp > 0) {
            const Entry e = stack[--sp];
            if (e.tnear > h.t) continue;
            const BvhNode& n = nodes_[e.node];
            if (n.count > 0) {
                for (std::uint32_t i = n.first; i < n.first + n.count; ++i) {
                    float t = 0, u = 0, v = 0;
                    if (intersect(r, tris_[i], h.t, t, u, v)) {
                        h.t = t;
                        h.u = u;
                        h.v = v;
                        h.tri = i;
                        h.found = true;
                    }
                }
                continue;
            }
            const std::uint32_t l = e.node + 1, rr = n.first;
            float tl = 0, tr = 0;
            const bool hl = slab(r, nodes_[l].bmin, nodes_[l].bmax, h.t, tl);
            const bool hr = slab(r, nodes_[rr].bmin, nodes_[rr].bmax, h.t, tr);
            if (sp > 61) { // never expected: the build bounds the depth at 48
                if (hl) stack[sp++] = {l, tl};
                continue;
            }
            if (hl && hr) {
                if (tl < tr) {
                    stack[sp++] = {rr, tr};
                    stack[sp++] = {l, tl};
                } else {
                    stack[sp++] = {l, tl};
                    stack[sp++] = {rr, tr};
                }
            } else if (hl) {
                stack[sp++] = {l, tl};
            } else if (hr) {
                stack[sp++] = {rr, tr};
            }
        }
        return h;
    }

    bool occluded(const Ray& r, float tmax) const {
        if (nodes_.empty()) return false;
        std::uint32_t stack[64];
        int sp = 0;
        stack[sp++] = 0;
        while (sp > 0) {
            const BvhNode& n = nodes_[stack[--sp]];
            float tn = 0;
            if (!slab(r, n.bmin, n.bmax, tmax, tn)) continue;
            if (n.count > 0) {
                for (std::uint32_t i = n.first; i < n.first + n.count; ++i) {
                    float t = 0, u = 0, v = 0;
                    if (intersect(r, tris_[i], tmax, t, u, v)) return true;
                }
                continue;
            }
            const std::uint32_t self = static_cast<std::uint32_t>(&n - nodes_.data());
            if (sp > 61) continue;
            stack[sp++] = self + 1;
            stack[sp++] = n.first;
        }
        return false;
    }

private:
    void bounds_of(std::uint32_t first, std::uint32_t count, Vec3& bmin, Vec3& bmax) const {
        bmin = Vec3{std::numeric_limits<float>::max()};
        bmax = Vec3{-std::numeric_limits<float>::max()};
        for (std::uint32_t i = first; i < first + count; ++i) {
            const Tri& t = tris_[order_[i]];
            for (Vec3 p : {t.v0, t.v0 + t.e1, t.v0 + t.e2}) {
                bmin = math::min(bmin, p);
                bmax = math::max(bmax, p);
            }
        }
    }

    static float area(Vec3 bmin, Vec3 bmax) {
        const Vec3 e = bmax - bmin;
        return e.x < 0 ? 0.0f : 2.0f * (e.x * e.y + e.y * e.z + e.z * e.x);
    }

    void subdivide(std::uint32_t node, std::uint32_t first, std::uint32_t count, int depth = 0) {
        Vec3 bmin, bmax;
        bounds_of(first, count, bmin, bmax);
        nodes_[node].bmin = bmin;
        nodes_[node].bmax = bmax;
        auto make_leaf = [&] {
            nodes_[node].first = first;
            nodes_[node].count = count;
        };
        if (count <= 4 || depth >= 48) {
            make_leaf();
            return;
        }
        // Binned SAH over centroid bounds.
        Vec3 cmin{std::numeric_limits<float>::max()}, cmax{-std::numeric_limits<float>::max()};
        for (std::uint32_t i = first; i < first + count; ++i) {
            cmin = math::min(cmin, centroids_[order_[i]]);
            cmax = math::max(cmax, centroids_[order_[i]]);
        }
        constexpr int kBins = 12;
        float best_cost = std::numeric_limits<float>::max();
        int best_axis = -1, best_split = 0;
        for (int a = 0; a < 3; ++a) {
            const float extent = cmax[a] - cmin[a];
            if (extent <= 1e-9f) continue;
            struct Bin {
                Vec3 bmin{std::numeric_limits<float>::max()}, bmax{-std::numeric_limits<float>::max()};
                std::uint32_t n{0};
            };
            std::array<Bin, kBins> bins{};
            const float scale = static_cast<float>(kBins) / extent;
            for (std::uint32_t i = first; i < first + count; ++i) {
                const std::uint32_t ti = order_[i];
                const int b = std::min(kBins - 1, static_cast<int>((centroids_[ti][a] - cmin[a]) * scale));
                const Tri& t = tris_[ti];
                for (Vec3 p : {t.v0, t.v0 + t.e1, t.v0 + t.e2}) {
                    bins[b].bmin = math::min(bins[b].bmin, p);
                    bins[b].bmax = math::max(bins[b].bmax, p);
                }
                ++bins[b].n;
            }
            std::array<float, kBins - 1> left_area{}, right_area{};
            std::array<std::uint32_t, kBins - 1> left_n{}, right_n{};
            Vec3 lmin{std::numeric_limits<float>::max()}, lmax{-std::numeric_limits<float>::max()};
            Vec3 rmin = lmin, rmax = lmax;
            std::uint32_t ln = 0, rn = 0;
            for (int i = 0; i < kBins - 1; ++i) {
                ln += bins[i].n;
                lmin = math::min(lmin, bins[i].bmin);
                lmax = math::max(lmax, bins[i].bmax);
                left_n[i] = ln;
                left_area[i] = ln ? area(lmin, lmax) : 0.0f;
                const int j = kBins - 1 - i;
                rn += bins[j].n;
                rmin = math::min(rmin, bins[j].bmin);
                rmax = math::max(rmax, bins[j].bmax);
                right_n[j - 1] = rn;
                right_area[j - 1] = rn ? area(rmin, rmax) : 0.0f;
            }
            for (int i = 0; i < kBins - 1; ++i) {
                if (left_n[i] == 0 || right_n[i] == 0) continue;
                const float cost = left_area[i] * static_cast<float>(left_n[i]) + right_area[i] * static_cast<float>(right_n[i]);
                if (cost < best_cost) {
                    best_cost = cost;
                    best_axis = a;
                    best_split = i;
                }
            }
        }
        const float leaf_cost = area(bmin, bmax) * static_cast<float>(count);
        std::uint32_t mid = first;
        if (best_axis >= 0 && best_cost < leaf_cost) {
            const float scale = static_cast<float>(kBins) / (cmax[best_axis] - cmin[best_axis]);
            auto* begin = order_.data() + first;
            auto* end = begin + count;
            auto* m = std::stable_partition(begin, end, [&](std::uint32_t ti) {
                const int b = std::min(kBins - 1, static_cast<int>((centroids_[ti][best_axis] - cmin[best_axis]) * scale));
                return b <= best_split;
            });
            mid = static_cast<std::uint32_t>(m - order_.data());
        } else if (count <= 16) {
            make_leaf();
            return;
        }
        if (mid == first || mid == first + count) { // degenerate split: median on the widest axis
            int axis = 0;
            const Vec3 e = cmax - cmin;
            if (e.y > e[axis]) axis = 1;
            if (e.z > e[axis]) axis = 2;
            auto* begin = order_.data() + first;
            std::stable_sort(begin, begin + count,
                             [&](std::uint32_t a, std::uint32_t b) { return centroids_[a][axis] < centroids_[b][axis]; });
            mid = first + count / 2;
        }
        const auto left = static_cast<std::uint32_t>(nodes_.size());
        nodes_.push_back({});
        subdivide(left, first, mid - first, depth + 1);
        const auto right = static_cast<std::uint32_t>(nodes_.size());
        nodes_.push_back({});
        subdivide(right, mid, first + count - mid, depth + 1);
        nodes_[node].first = right;
        nodes_[node].count = 0;
        (void)left; // left == node + 1 by construction
    }

    std::vector<Tri> tris_;
    std::vector<BvhNode> nodes_;
    std::vector<std::uint32_t> order_;
    std::vector<Vec3> centroids_;
};

} // namespace gamut::render::bvh
