// SPDX-License-Identifier: Apache-2.0
// MIMIC mesh conform (ADR-2401): fit a MIMIC character to a triangle mesh of any topology.
//
// Both surfaces are reduced to area-uniform point samples with normals. A similarity
// T(x) = s R x + t takes the target into MIMIC's frame; it is found by trying Y-up and Z-up with
// four facings, each refined by trimmed symmetric closest-point (Horn) iterations, and it keeps
// being refined while the shape is fitted.
//
// The shape is fitted in stages (body, local girths, head spaces, sculpt handles). Each stage
// measures the Jacobian of the MIMIC samples with respect to its variables once, by forward
// differences on the skin-only generator, and then runs damped Gauss-Newton on that linear
// model, re-finding closest points in both directions every iteration. The residual metric is
// point-to-plane plus a tenth of the tangential distance; trimming drops the worst pairs and
// pairs whose normals disagree, so open necks, missing hands and the mouth cavity do not pull.
// Every variable is whitened by its population spread and pulled toward zero (the mean), so a
// noisy or partial scan lands on a plausible person rather than overfitting.
#include "gamut/anatomy/mimic_fit.hpp"
#include "measure_internal.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::mimic {
namespace {

using math::Quat;
using math::Vec3;

// Deterministic generator (the standard distributions differ between libraries).
struct Lcg {
    std::uint64_t state;
    double next() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return double(state >> 11) * (1.0 / 9007199254740992.0);
    }
};

struct Cloud {
    std::vector<Vec3> p, n;
};

// Static 3-d tree over a point set.
class KdTree {
public:
    void build(std::span<const Vec3> pts) {
        pts_.assign(pts.begin(), pts.end());
        idx_.resize(pts_.size());
        std::iota(idx_.begin(), idx_.end(), 0u);
        axis_.assign(pts_.size(), 0);
        if (!idx_.empty()) build_range(0, idx_.size());
    }
    [[nodiscard]] std::uint32_t nearest(Vec3 q, float* d2_out = nullptr) const {
        std::uint32_t best = ~0u;
        float bd = std::numeric_limits<float>::infinity();
        if (!idx_.empty()) search(0, idx_.size(), q, best, bd);
        if (d2_out) *d2_out = bd;
        return best;
    }

private:
    void build_range(std::size_t lo, std::size_t hi) {
        if (hi - lo <= 1) return;
        Vec3 mn{std::numeric_limits<float>::infinity()}, mx{-std::numeric_limits<float>::infinity()};
        for (std::size_t i = lo; i < hi; ++i) mn = math::min(mn, pts_[idx_[i]]), mx = math::max(mx, pts_[idx_[i]]);
        const Vec3 ext = mx - mn;
        const int ax = ext.x >= ext.y && ext.x >= ext.z ? 0 : (ext.y >= ext.z ? 1 : 2);
        const std::size_t mid = (lo + hi) / 2;
        std::nth_element(idx_.begin() + std::ptrdiff_t(lo), idx_.begin() + std::ptrdiff_t(mid), idx_.begin() + std::ptrdiff_t(hi),
                         [&](std::uint32_t a, std::uint32_t b) { return pts_[a][ax] < pts_[b][ax]; });
        axis_[mid] = std::uint8_t(ax);
        build_range(lo, mid);
        build_range(mid + 1, hi);
    }
    void search(std::size_t lo, std::size_t hi, Vec3 q, std::uint32_t& best, float& bd) const {
        if (hi <= lo) return;
        const std::size_t mid = (lo + hi) / 2;
        const Vec3 p = pts_[idx_[mid]];
        const Vec3 d = p - q;
        const float d2 = math::dot(d, d);
        if (d2 < bd || (d2 == bd && idx_[mid] < best)) bd = d2, best = idx_[mid];
        if (hi - lo == 1) return;
        const int ax = axis_[mid];
        const float diff = q[ax] - p[ax];
        if (diff < 0) {
            search(lo, mid, q, best, bd);
            if (diff * diff < bd) search(mid + 1, hi, q, best, bd);
        } else {
            search(mid + 1, hi, q, best, bd);
            if (diff * diff < bd) search(lo, mid, q, best, bd);
        }
    }
    std::vector<Vec3> pts_;
    std::vector<std::uint32_t> idx_;
    std::vector<std::uint8_t> axis_;
};

// Area-uniform samples of a triangle soup (face normals). Empty when nothing is valid.
Cloud sample_mesh(const ConformMesh& m, int count, std::uint64_t seed) {
    Cloud out;
    std::vector<double> cum;
    std::vector<std::uint32_t> tris;
    double total = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const std::uint32_t a = m.indices[t], b = m.indices[t + 1], c = m.indices[t + 2];
        if (a >= m.positions.size() || b >= m.positions.size() || c >= m.positions.size()) continue;
        const Vec3 pa = m.positions[a], pb = m.positions[b], pc = m.positions[c];
        const Vec3 cr = math::cross(pb - pa, pc - pa);
        const float area = 0.5f * math::length(cr);
        if (!(area > 0) || !std::isfinite(area)) continue;
        total += area;
        cum.push_back(total);
        tris.push_back(std::uint32_t(t));
    }
    if (tris.empty() || count <= 0) return out;
    Lcg rng{seed};
    out.p.reserve(std::size_t(count));
    out.n.reserve(std::size_t(count));
    for (int i = 0; i < count; ++i) {
        // Stratified along the cumulative area, so the samples cover the surface evenly.
        const double u = (double(i) + rng.next()) / double(count) * total;
        const std::size_t k = std::size_t(std::lower_bound(cum.begin(), cum.end(), u) - cum.begin());
        const std::size_t t = tris[std::min(k, tris.size() - 1)];
        const Vec3 pa = m.positions[m.indices[t]], pb = m.positions[m.indices[t + 1]], pc = m.positions[m.indices[t + 2]];
        float r1 = float(rng.next()), r2 = float(rng.next());
        if (r1 + r2 > 1) r1 = 1 - r1, r2 = 1 - r2;
        out.p.push_back(pa + (pb - pa) * r1 + (pc - pa) * r2);
        out.n.push_back(math::normalize(math::cross(pb - pa, pc - pa)));
    }
    return out;
}

// The skin render vertices of a skin-only MIMIC body, and which of them belong to the head
// (skin weight on Head and its descendants at least one half).
struct SkinSet {
    std::vector<std::uint32_t> verts;
    std::vector<std::uint8_t> head; // per render vertex
    std::vector<float> area;        // per render vertex
};

SkinSet skin_set(const Body& body) {
    SkinSet s;
    const std::size_t nv = body.positions.size();
    s.head.assign(nv, 0);
    s.area.assign(nv, 0.0f);
    std::vector<std::uint8_t> used(nv, 0);
    // The skin-only generator has no parts yet: all of it is skin.
    std::vector<std::array<std::uint32_t, 2>> ranges;
    for (const BodyPart& part : body.parts)
        if (part.name == "skin") ranges.push_back({part.first_index, part.index_count});
    if (body.parts.empty()) ranges.push_back({0u, std::uint32_t(body.indices.size())});
    for (const auto& [first, count] : ranges) {
        for (std::uint32_t i = first; i + 2 < first + count; i += 3) {
            const std::uint32_t a = body.indices[i], b = body.indices[i + 1], c = body.indices[i + 2];
            const float ar = 0.5f * math::length(math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a]));
            for (const std::uint32_t v : {a, b, c}) s.area[v] += ar / 3.0f, used[v] = 1;
        }
    }
    std::vector<std::uint8_t> in_head(body.joints.size(), 0);
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        const int parent = body.joints[j].parent;
        in_head[j] = body.joints[j].name == "Head" || (parent >= 0 && std::size_t(parent) < j && in_head[std::size_t(parent)]);
    }
    for (std::uint32_t v = 0; v < nv; ++v) {
        if (!used[v]) continue;
        s.verts.push_back(v);
        float w = 0;
        if (v < body.skin_joints.size())
            for (int k = 0; k < kSkinInfluences; ++k) {
                const std::uint16_t j = body.skin_joints[v][std::size_t(k)];
                if (j < in_head.size() && in_head[j]) w += body.skin_weights[v][std::size_t(k)];
            }
        s.head[v] = w >= 0.5f;
    }
    return s;
}

// Area-weighted choice of `count` distinct vertices (weighted reservoir keys), deterministic.
std::vector<std::uint32_t> pick_samples(const SkinSet& s, bool head_only, int count, std::uint64_t seed) {
    std::vector<std::pair<double, std::uint32_t>> keyed;
    Lcg rng{seed};
    for (const std::uint32_t v : s.verts) {
        if (head_only && !s.head[v]) continue;
        const double w = std::max(1e-12, double(s.area[v]));
        const double u = std::max(1e-300, rng.next());
        keyed.emplace_back(std::log(u) / w, v);
    }
    const std::size_t k = std::min(keyed.size(), std::size_t(std::max(count, 1)));
    std::partial_sort(keyed.begin(), keyed.begin() + std::ptrdiff_t(k), keyed.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
    std::vector<std::uint32_t> out;
    out.reserve(k);
    for (std::size_t i = 0; i < k; ++i) out.push_back(keyed[i].second);
    std::sort(out.begin(), out.end());
    return out;
}

// Similarity transform target -> MIMIC.
struct Sim {
    float s{1};
    Quat r;
    Vec3 t;
    [[nodiscard]] Vec3 apply(Vec3 x) const { return r.rotate(x) * s + t; }
};

// Largest eigenvector of a symmetric 4x4 matrix by cyclic Jacobi rotations.
std::array<double, 4> top_eigenvector(std::array<double, 16> a) {
    std::array<double, 16> v{};
    for (int i = 0; i < 4; ++i) v[std::size_t(i * 5)] = 1;
    for (int sweep = 0; sweep < 32; ++sweep) {
        double off = 0;
        for (int p = 0; p < 4; ++p)
            for (int q = p + 1; q < 4; ++q) off += a[std::size_t(p * 4 + q)] * a[std::size_t(p * 4 + q)];
        if (off < 1e-30) break;
        for (int p = 0; p < 4; ++p)
            for (int q = p + 1; q < 4; ++q) {
                const double apq = a[std::size_t(p * 4 + q)];
                if (std::fabs(apq) < 1e-300) continue;
                const double theta = (a[std::size_t(q * 4 + q)] - a[std::size_t(p * 4 + p)]) / (2 * apq);
                const double tt = (theta >= 0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1));
                const double c = 1 / std::sqrt(tt * tt + 1), sn = tt * c;
                for (int k = 0; k < 4; ++k) {
                    const double akp = a[std::size_t(k * 4 + p)], akq = a[std::size_t(k * 4 + q)];
                    a[std::size_t(k * 4 + p)] = c * akp - sn * akq;
                    a[std::size_t(k * 4 + q)] = sn * akp + c * akq;
                }
                for (int k = 0; k < 4; ++k) {
                    const double apk = a[std::size_t(p * 4 + k)], aqk = a[std::size_t(q * 4 + k)];
                    a[std::size_t(p * 4 + k)] = c * apk - sn * aqk;
                    a[std::size_t(q * 4 + k)] = sn * apk + c * aqk;
                }
                for (int k = 0; k < 4; ++k) {
                    const double vkp = v[std::size_t(k * 4 + p)], vkq = v[std::size_t(k * 4 + q)];
                    v[std::size_t(k * 4 + p)] = c * vkp - sn * vkq;
                    v[std::size_t(k * 4 + q)] = sn * vkp + c * vkq;
                }
            }
    }
    int best = 0;
    for (int i = 1; i < 4; ++i)
        if (a[std::size_t(i * 5)] > a[std::size_t(best * 5)]) best = i;
    return {v[std::size_t(best)], v[std::size_t(4 + best)], v[std::size_t(8 + best)], v[std::size_t(12 + best)]};
}

// Weighted similarity taking a_i onto b_i (Horn's quaternion method, Umeyama scale).
Sim fit_similarity(std::span<const Vec3> a, std::span<const Vec3> b, std::span<const float> w, bool with_rotation,
                   bool with_scale, const Sim& fallback) {
    double ws = 0;
    Vec3 ca{}, cb{};
    for (std::size_t i = 0; i < a.size(); ++i) ws += w[i], ca += a[i] * w[i], cb += b[i] * w[i];
    if (ws <= 0) return fallback;
    ca = ca / float(ws), cb = cb / float(ws);
    Sim out = fallback;
    if (with_rotation) {
        double S[3][3] = {};
        for (std::size_t i = 0; i < a.size(); ++i) {
            const Vec3 x = a[i] - ca, y = b[i] - cb;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) S[r][c] += double(w[i]) * double(x[r]) * double(y[c]);
        }
        const double xx = S[0][0], xy = S[0][1], xz = S[0][2], yx = S[1][0], yy = S[1][1], yz = S[1][2], zx = S[2][0],
                     zy = S[2][1], zz = S[2][2];
        const std::array<double, 16> N = {xx + yy + zz, yz - zy,      zx - xz,       xy - yx,
                                          yz - zy,      xx - yy - zz, xy + yx,       zx + xz,
                                          zx - xz,      xy + yx,      -xx + yy - zz, yz + zy,
                                          xy - yx,      zx + xz,      yz + zy,       -xx - yy + zz};
        const auto e = top_eigenvector(N);
        out.r = math::normalize(Quat{float(e[1]), float(e[2]), float(e[3]), float(e[0])});
    }
    if (with_scale) {
        double num = 0, den = 0;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const Vec3 x = out.r.rotate(a[i] - ca), y = b[i] - cb;
            num += double(w[i]) * double(math::dot(x, y));
            den += double(w[i]) * double(math::dot(x, x));
        }
        if (den > 0 && num > 0) out.s = float(num / den);
    }
    out.t = cb - out.r.rotate(ca) * out.s;
    return out;
}

// One closest-point pair in MIMIC's frame: MIMIC sample i against a target point q with the
// normal n used by the residual metric, and a weight.
struct Pair {
    std::uint32_t sample;
    Vec3 q, n;
    float w;
};

struct PairOptions {
    float trim{0.9f};
    std::size_t reverse_stride{1};                        // every n-th target point starts a reverse pair
    const std::vector<std::uint8_t>* reverse_ok{nullptr}; // per target point; null = all
    // Per MIMIC point: on the open edge of the fitted region. A target point whose nearest MIMIC
    // point is on the edge lies beyond the region (a scan's neck past a head) and starts no pair.
    const std::vector<std::uint8_t>* model_edge{nullptr};
};

// Symmetric trimmed pairs between MIMIC samples (positions mp, normals mn) and the target
// samples already moved into MIMIC's frame (tp, tn).
std::vector<Pair> find_pairs(std::span<const Vec3> mp, std::span<const Vec3> mn, std::span<const Vec3> tp,
                             std::span<const Vec3> tn, const KdTree& tree_t, const PairOptions& o) {
    KdTree tree_m;
    tree_m.build(mp);
    std::vector<Pair> fwd, rev;
    std::vector<float> dfwd, drev;
    for (std::uint32_t i = 0; i < mp.size(); ++i) {
        float d2 = 0;
        const std::uint32_t k = tree_t.nearest(mp[i], &d2);
        if (k == ~0u) continue;
        if (std::fabs(math::dot(mn[i], tn[k])) < 0.5f) continue;
        fwd.push_back({i, tp[k], tn[k], 1.0f});
        dfwd.push_back(d2);
    }
    for (std::uint32_t k = 0; k < tp.size(); k += std::uint32_t(std::max<std::size_t>(o.reverse_stride, 1))) {
        if (o.reverse_ok && !(*o.reverse_ok)[k]) continue;
        float d2 = 0;
        const std::uint32_t i = tree_m.nearest(tp[k], &d2);
        if (i == ~0u || (o.model_edge && (*o.model_edge)[i])) continue;
        if (std::fabs(math::dot(mn[i], tn[k])) < 0.5f) continue;
        rev.push_back({i, tp[k], tn[k], 1.0f}); // the target normal: fixed while the model moves
        drev.push_back(d2);
    }
    const auto trim = [&](std::vector<Pair>& pairs, std::vector<float>& d) {
        if (pairs.empty()) return;
        std::vector<float> sorted = d;
        const std::size_t keep = std::clamp(std::size_t(float(sorted.size()) * o.trim), std::size_t(1), sorted.size());
        std::nth_element(sorted.begin(), sorted.begin() + std::ptrdiff_t(keep - 1), sorted.end());
        const float cut = sorted[keep - 1];
        std::vector<Pair> kept;
        for (std::size_t i = 0; i < pairs.size(); ++i)
            if (d[i] <= cut) kept.push_back(pairs[i]);
        pairs.swap(kept);
    };
    trim(fwd, dfwd);
    trim(rev, drev);
    // Each direction carries half the weight however many pairs it kept.
    for (Pair& p : fwd) p.w = 0.5f / float(fwd.size());
    for (Pair& p : rev) p.w = 0.5f / float(rev.size());
    fwd.insert(fwd.end(), rev.begin(), rev.end());
    return fwd;
}

float pairs_rms_mm(std::span<const Pair> pairs, std::span<const Vec3> mp) {
    double e = 0, w = 0;
    for (const Pair& p : pairs) {
        const float dn = math::dot(mp[p.sample] - p.q, p.n); // point to plane: sample spacing does not count
        e += double(p.w) * double(dn * dn);
        w += double(p.w);
    }
    return w > 0 ? float(std::sqrt(e / w) * 1000.0) : 0.0f;
}

// ---- Variables ---------------------------------------------------------------------------

enum class Kind : std::uint8_t { Identity, Proportion, Girth, Belly, HeadSize, Gnm, Face, Sculpt, Turn };

struct Var {
    Kind kind;
    int index{0};
    int axis{0};             // sculpt: x, y, z
    std::vector<int> props;  // proportion group
    float sigma{1}, lo{-3}, hi{3};
};

float& slot(Params& p, const Var& v) {
    switch (v.kind) {
    case Kind::Identity: return p.identity[std::size_t(v.index)];
    case Kind::Proportion: return p.proportions[std::size_t(v.props.front())];
    case Kind::Girth: return p.girth[std::size_t(v.index)];
    case Kind::Belly: return p.belly;
    case Kind::HeadSize: return p.head_size;
    case Kind::Gnm: return p.gnm[std::size_t(v.index)];
    case Kind::Face: return p.face[std::size_t(v.index)];
    case Kind::Sculpt: return p.sculpt[std::size_t(v.index)][std::size_t(v.axis)];
    case Kind::Turn: break; // held by the fitter (ADR-2405)
    }
    return p.belly;
}
void assign(Params& p, const Var& v, float x) {
    x = std::clamp(x, v.lo, v.hi);
    slot(p, v) = x;
    for (const int i : v.props) p.proportions[std::size_t(i)] = x;
}

std::vector<Var> identity_vars(int first, int last) {
    std::vector<Var> out;
    for (int i = first; i < last; ++i) out.push_back({Kind::Identity, i, 0, {}, 1.0f, -3.0f, 3.0f});
    return out;
}

std::vector<Var> proportion_vars() {
    std::vector<Var> out;
    static constexpr std::string_view groups[][2] = {
        {"spine_length", {}}, {"neck_length", {}}, {"shoulder_width", {}}, {"uparms", {}}, {"lowarms", {}},
        {"hip_width", {}},    {"uplegs", {}},      {"lowlegs", {}},        {"l_hands", "r_hands"},
    };
    const auto list = proportions();
    for (const auto& g : groups) {
        Var v{Kind::Proportion, 0, 0, {}, 1, 0, 0};
        for (const std::string_view n : g)
            if (!n.empty())
                if (const int i = proportion_index(n); i >= 0) v.props.push_back(i);
        if (v.props.empty()) continue;
        const ProportionInfo& pi = list[std::size_t(v.props.front())];
        if (!(pi.max > pi.min)) continue;
        v.lo = pi.min, v.hi = pi.max, v.sigma = (pi.max - pi.min) * 0.25f;
        out.push_back(std::move(v));
    }
    return out;
}

struct Stage {
    std::string_view name;
    std::vector<Var> vars;
    bool head_only{false};
    float prior{1.0f}; // (mm per sigma)^2 of mean squared residual
    bool fit_similarity{true};
};

// ---- The fit -------------------------------------------------------------------------------

class Fitter {
public:
    Fitter(const ConformMesh& target, const Params& start, const ConformOptions& o) : o_(o), params_(start) {
        params_.genitals.vulva = 0; // one topology during the fit; restored at the end
        // Dense on the target side, so a closest point is close to the surface itself.
        tgt_ = sample_mesh(target, std::clamp(o.samples * 16, 4096, 80000), 0x5eedc0f0ull);
        stride_ = std::max<std::size_t>(1, tgt_.p.size() / std::size_t(std::max(o.samples, 1)));
    }

    ConformResult run(const Params& start) {
        ConformResult res;
        const auto t0 = std::chrono::steady_clock::now();
        if (tgt_.p.size() < 64) {
            res.error = "the mesh has no usable triangles";
            return res;
        }
        regenerate();
        skin_ = skin_set(body_);
        find_boundary();
        samples_ = pick_samples(skin_, o_.region == ConformRegion::Head, o_.samples, 0xc0f0a11ull);
        if (samples_.size() < 64) {
            res.error = "the MIMIC region has too few skin vertices";
            return res;
        }
        all_samples_ = samples_;
        refresh_points();

        align();
        // Point-to-plane refinement of the similarity alone (the shape stages keep refining it).
        fit_stage(Stage{"align", {}, false, 1.0f});
        res.rms_start_mm = current_rms();
        res.stages.push_back({"align", 0, res.rms_start_mm});

        for (Stage& st : stages()) {
            if (st.name == "pose") st.vars = turn_vars();
            if (st.vars.empty()) continue;
            fit_stage(st);
            res.stages.push_back({st.name, int(st.vars.size()), current_rms()});
        }
        if (o_.residual) {
            const int moved = fit_residual();
            res.stages.push_back({"residual", moved, current_rms()});
        }

        res.params = params_;
        res.params.genitals = start.genitals;
        if (pose_on()) res.pose_turns = turn_quats(turns_);
        res.scale = sim_.s, res.rotation = sim_.r, res.offset = sim_.t;
        res.rms_mm = current_rms();
        if (o_.region == ConformRegion::Body && o_.units_per_metre > 0 && sim_.s > 0) {
            // The mesh in metres is (fitted body) / (s * units_per_metre).
            const float h = body_.height_m / (sim_.s * o_.units_per_metre) * 100.0f;
            if (std::isfinite(h) && h >= 50.0f && h <= 250.0f) {
                res.params.height_cm = h;
                // The residual is in mm of the finished body: follow the height change.
                const float f = h / (body_.height_m * 100.0f);
                if (std::isfinite(f) && f > 0) res.height_scale = f;
                if (std::isfinite(f) && f > 0)
                    for (auto& d : res.params.residual)
                        for (float& c : d) c = std::clamp(c * f, -kResidualLimitMm, kResidualLimitMm);
            }
        }
        res.ok = true;
        res.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return res;
    }

private:
    void refresh_points() {
        mp_.resize(samples_.size());
        mn_.resize(samples_.size());
        for (std::size_t i = 0; i < samples_.size(); ++i) {
            mp_[i] = body_.positions[samples_[i]];
            mn_[i] = samples_[i] < body_.normals.size() ? body_.normals[samples_[i]] : Vec3{0, 1, 0};
        }
        // A head fit's region is open at the neck: mark the samples within 1.5 cm of its edge.
        edge_.clear();
        if (o_.region != ConformRegion::Head || boundary_.empty()) return;
        std::vector<Vec3> bp;
        for (const std::uint32_t v : boundary_) bp.push_back(body_.positions[v]);
        KdTree tree;
        tree.build(bp);
        edge_.assign(samples_.size(), 0);
        for (std::size_t i = 0; i < samples_.size(); ++i) {
            float d2 = 0;
            edge_[i] = tree.nearest(mp_[i], &d2) != ~0u && d2 < 0.015f * 0.015f;
        }
    }

    const std::vector<std::uint8_t>* edge() const { return edge_.empty() ? nullptr : &edge_; }

    // Head skin vertices that share a skin triangle with a vertex outside the head.
    void find_boundary() {
        boundary_.clear();
        std::vector<std::uint8_t> in(body_.positions.size(), 0), mark(body_.positions.size(), 0);
        for (const std::uint32_t v : skin_.verts) in[v] = 1;
        for (std::size_t i = 0; i + 2 < body_.indices.size(); i += 3) {
            const std::uint32_t t[3] = {body_.indices[i], body_.indices[i + 1], body_.indices[i + 2]};
            if (!in[t[0]] || !in[t[1]] || !in[t[2]]) continue;
            const int heads = int(skin_.head[t[0]]) + int(skin_.head[t[1]]) + int(skin_.head[t[2]]);
            if (heads == 0 || heads == 3) continue;
            for (const std::uint32_t v : t)
                if (skin_.head[v]) mark[v] = 1;
        }
        for (std::uint32_t v = 0; v < mark.size(); ++v)
            if (mark[v]) boundary_.push_back(v);
    }

    void move_target(const Sim& sm, std::vector<Vec3>& tp, std::vector<Vec3>& tn) const {
        tp.resize(tgt_.p.size());
        tn.resize(tgt_.n.size());
        for (std::size_t k = 0; k < tgt_.p.size(); ++k) tp[k] = sm.apply(tgt_.p[k]), tn[k] = sm.r.rotate(tgt_.n[k]);
    }

    // Trimmed symmetric ICP on the similarity alone, against the current MIMIC points.
    float icp(Sim& sm, int iterations, bool rotation, bool scale, std::size_t stride) const {
        std::vector<Vec3> tp, tn;
        float rms = 0;
        std::vector<Vec3> sub_p, sub_n;
        std::vector<std::uint8_t> sub_e;
        for (std::size_t i = 0; i < mp_.size(); i += stride) {
            sub_p.push_back(mp_[i]), sub_n.push_back(mn_[i]);
            if (!edge_.empty()) sub_e.push_back(edge_[i]);
        }
        for (int it = 0; it <= iterations; ++it) {
            move_target(sm, tp, tn);
            KdTree tree;
            tree.build(tp);
            const std::vector<Pair> pairs = find_pairs(sub_p, sub_n, tp, tn, tree, {o_.trim, stride_ * stride, reverse_ok_, sub_e.empty() ? nullptr : &sub_e});
            rms = pairs_rms_mm(pairs, sub_p);
            if (it == iterations || pairs.size() < 16) break;
            // Pairs hold target points in MIMIC's frame; map them back to the target's own frame.
            std::vector<Vec3> a, b;
            std::vector<float> w;
            const Quat rinv = sm.r.conjugate();
            for (const Pair& p : pairs) {
                a.push_back(rinv.rotate((p.q - sm.t) / sm.s));
                b.push_back(sub_p[p.sample]);
                w.push_back(p.w);
            }
            sm = fit_similarity(a, b, w, rotation, scale, sm);
        }
        return rms;
    }

    void align() {
        // Centroid and RMS radius on both sides give the starting offset and scale.
        const auto moments = [](std::span<const Vec3> pts, Vec3& c, float& r) {
            c = Vec3{};
            for (const Vec3& p : pts) c += p;
            c = c / float(std::max<std::size_t>(pts.size(), 1));
            double s = 0;
            for (const Vec3& p : pts) s += double(math::dot(p - c, p - c));
            r = float(std::sqrt(s / double(std::max<std::size_t>(pts.size(), 1))));
        };
        Vec3 cm, ct;
        float rm = 0, rt = 0;
        moments(mp_, cm, rm);
        moments(tgt_.p, ct, rt);
        if (!o_.align) {
            sim_ = Sim{1, Quat{}, Vec3{}};
            icp(sim_, 8, false, false, 1);
            return;
        }
        const float s0 = rt > 0 ? rm / rt : 1.0f;
        float best = std::numeric_limits<float>::infinity();
        const float half_pi = 1.5707963f;
        for (int up = 0; up < 2; ++up)
            for (int yaw = 0; yaw < 4; ++yaw) {
                // up 1: the mesh is Z-up (Blender, most scanners); turn +Z onto +Y.
                const Quat base = up ? Quat::axis_angle({1, 0, 0}, -half_pi) : Quat{};
                Sim sm;
                sm.r = math::normalize(Quat::axis_angle({0, 1, 0}, half_pi * float(yaw)) * base);
                sm.s = s0;
                sm.t = cm - sm.r.rotate(ct) * s0;
                const float e = icp(sm, 12, true, true, 3);
                if (e < best) best = e, sim_ = sm;
            }
        icp(sim_, 16, true, true, 1);
    }

    // ADR-2403: per-position offsets toward the target, point-to-plane along the target normal,
    // kept where the pair is trustworthy (close, facing the same way, mutual nearest) and
    // smoothed over the template's edges. Six correspondence rounds. Returns the positions
    // that received data in the last round.
    int fit_residual() {
        const auto map = detail::mimic_weld();
        const std::size_t np = detail::mimic_position_count();
        if (map.size() != body_.positions.size() || np == 0) return 0;
        // Position adjacency (CSR) from the render triangles.
        std::vector<std::uint64_t> edges;
        edges.reserve(body_.indices.size() * 2);
        for (std::size_t i = 0; i + 2 < body_.indices.size(); i += 3)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t a = map[body_.indices[i + std::size_t(e)]], b = map[body_.indices[i + std::size_t((e + 1) % 3)]];
                if (a == b || a >= np || b >= np) continue;
                edges.push_back(std::uint64_t(a) << 32 | b);
                edges.push_back(std::uint64_t(b) << 32 | a);
            }
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        std::vector<std::uint32_t> start(np + 1, 0), nbr(edges.size());
        for (std::size_t k = 0; k < edges.size(); ++k) ++start[std::size_t(edges[k] >> 32) + 1], nbr[k] = std::uint32_t(edges[k]);
        for (std::size_t p = 0; p < np; ++p) start[p + 1] += start[p];

        // One skin render vertex per position; positions without one take no data.
        const bool head_only = o_.region == ConformRegion::Head;
        // A head fit still matches against the whole skin, so target points beyond the head
        // (a scan's neck and shoulders) find MIMIC's own neck and are dropped, not pulled onto
        // the head.
        std::vector<std::uint32_t> rep(np, ~0u);
        std::vector<std::uint8_t> takes(np, 0);
        for (const std::uint32_t v : skin_.verts)
            if (map[v] < np && rep[map[v]] == ~0u) rep[map[v]] = v, takes[map[v]] = !head_only || skin_.head[v];

        // A posed fit measures offsets on the posed body; the residual lives in the rest pose.
        // Skinning is linear in the rest position for each vertex (posed = M_v rest + b_v), so
        // M_v, found by skinning unit offsets, takes an offset back exactly.
        std::array<std::vector<Vec3>, 3> cols;
        if (pose_on())
            for (int a = 0; a < 3; ++a) {
                Body b = rest_;
                const Vec3 e{a == 0 ? 0.01f : 0.0f, a == 1 ? 0.01f : 0.0f, a == 2 ? 0.01f : 0.0f};
                for (Vec3& q : b.positions) q = q + e;
                apply_pose(b, turns_);
                cols[std::size_t(a)].resize(b.positions.size());
                for (std::size_t v = 0; v < b.positions.size(); ++v) cols[std::size_t(a)][v] = (b.positions[v] - body_.positions[v]) * 100.0f;
            }
        const auto to_rest = [&](std::uint32_t v, Vec3 d) {
            if (cols[0].size() <= v) return d;
            const Vec3 c0 = cols[0][v], c1 = cols[1][v], c2 = cols[2][v];
            const float det = dot(c0, math::cross(c1, c2));
            if (!(std::abs(det) > 1e-6f)) return d;
            // Rows of the inverse are the cross products of the columns over the determinant.
            return Vec3{dot(math::cross(c1, c2), d), dot(math::cross(c2, c0), d), dot(math::cross(c0, c1), d)} / det;
        };

        std::vector<Vec3> R(np, Vec3{});
        if (params_.residual.size() == np)
            for (std::size_t p = 0; p < np; ++p)
                R[p] = Vec3{params_.residual[p][0], params_.residual[p][1], params_.residual[p][2]} * 0.001f;
        const float lambda = std::clamp(std::isfinite(o_.residual_smoothing) ? o_.residual_smoothing : 0.3f, 0.05f, 20.0f);
        const float lim = kResidualLimitMm * 0.001f;
        std::vector<Vec3> tp, tn;
        move_target(sim_, tp, tn);
        KdTree ttree;
        ttree.build(tp);
        int got = 0;
        for (int round = 0; round < 12; ++round) {
            std::vector<Vec3> X;
            std::vector<std::uint32_t> xpos;
            for (std::size_t p = 0; p < np; ++p)
                if (rep[p] != ~0u) X.push_back(body_.positions[rep[p]]), xpos.push_back(std::uint32_t(p));
            KdTree mtree;
            mtree.build(X);
            // Positions near the open edge of a head region take no data (Turk-Levoy).
            std::vector<std::uint8_t> near_edge(X.size(), 0);
            if (head_only && !boundary_.empty()) {
                std::vector<Vec3> bp;
                for (const std::uint32_t v : boundary_) bp.push_back(body_.positions[v]);
                KdTree btree;
                btree.build(bp);
                for (std::size_t i = 0; i < X.size(); ++i) {
                    float d2 = 0;
                    near_edge[i] = btree.nearest(X[i], &d2) != ~0u && d2 < 0.015f * 0.015f;
                }
            }
            std::vector<Vec3> D(np, Vec3{});
            std::vector<float> W(np, 0.0f), dist;
            std::vector<std::uint32_t> taken;
            for (std::size_t i = 0; i < X.size(); ++i) {
                if (near_edge[i] || !takes[xpos[i]]) continue;
                const std::uint32_t p = xpos[i];
                float d2 = 0;
                const std::uint32_t k = ttree.nearest(X[i], &d2);
                if (k == ~0u || d2 > 0.04f * 0.04f) continue;
                const Vec3 n = body_.normals.size() > rep[p] ? body_.normals[rep[p]] : Vec3{0, 1, 0};
                if (std::abs(dot(n, tn[k])) < 0.5f) continue;
                float back2 = 0;
                const std::uint32_t m = mtree.nearest(tp[k], &back2);
                if (m == ~0u || length(X[m] - X[i]) > 0.006f) continue;
                D[p] = R[p] + to_rest(rep[p], tn[k] * dot(tp[k] - X[i], tn[k]));
                W[p] = 1.0f;
                taken.push_back(p);
                dist.push_back(std::sqrt(d2));
            }
            // Reverse pairs: every target point pulls its nearest MIMIC vertex toward it, so narrow
            // protrusions (horns, ears, a snout) that no MIMIC vertex is closest to still grow.
            std::vector<Vec3> rsum(np, Vec3{});
            std::vector<float> rcount(np, 0.0f);
            for (std::size_t k = 0; k < tp.size(); ++k) {
                float d2 = 0;
                const std::uint32_t m = mtree.nearest(tp[k], &d2);
                if (m == ~0u || near_edge[m] || !takes[xpos[m]] || d2 > 0.04f * 0.04f) continue;
                const std::uint32_t p = xpos[m];
                const Vec3 n = body_.normals.size() > rep[p] ? body_.normals[rep[p]] : Vec3{0, 1, 0};
                if (dot(n, tn[k]) < 0.0f) continue;
                rsum[p] = rsum[p] + n * dot(tp[k] - X[m], n); // along MIMIC's normal: no sliding
                rcount[p] += 1.0f;
            }
            for (std::size_t p = 0; p < np; ++p) {
                if (rcount[p] <= 0.0f) continue;
                // Mean offset of the points this vertex is the nearest to, as one more data term.
                // Weighted by how many points chose this vertex (up to 4), so a sparse vertex on a
                // dense feature is not averaged away by its neighbours.
                const Vec3 rev = R[p] + to_rest(rep[p], rsum[p] / rcount[p]);
                const float wr = std::min(rcount[p] / 8.0f, 4.0f);
                if (W[p] > 0.0f) D[p] = (D[p] * W[p] + rev * wr) / (W[p] + wr), W[p] += wr;
                else D[p] = rev, W[p] = wr, taken.push_back(std::uint32_t(p)), dist.push_back(length(rsum[p] / rcount[p]));
            }
            if (taken.empty()) break;
            // Trim: pairs much longer than the typical one are outliers.
            std::vector<float> sorted = dist;
            std::nth_element(sorted.begin(), sorted.begin() + std::ptrdiff_t(sorted.size() / 2), sorted.end());
            const float cut = std::max(4.0f * sorted[sorted.size() / 2], 0.025f);
            got = 0;
            for (std::size_t j = 0; j < taken.size(); ++j)
                if (dist[j] > cut) W[taken[j]] = 0.0f, D[taken[j]] = Vec3{};
                else ++got;
            // Gauss-Seidel on  sum W|R - D|^2 + lambda sum_edges |R_i - R_j|^2 + mu |R|^2.
            constexpr float mu = 0.002f;
            for (int it = 0; it < 80; ++it)
                for (std::size_t p = 0; p < np; ++p) {
                    if (!takes[p] && rep[p] != ~0u) continue; // outside a head fit's region: stays put
                    Vec3 sum{};
                    const std::uint32_t deg = start[p + 1] - start[p];
                    for (std::uint32_t e = start[p]; e < start[p + 1]; ++e) sum = sum + R[nbr[e]];
                    const float den = W[p] + lambda * float(deg) + mu;
                    R[p] = (D[p] * W[p] + sum * lambda) / den;
                }
            params_.residual.assign(np, {});
            for (std::size_t p = 0; p < np; ++p) {
                R[p] = Vec3{std::clamp(R[p].x, -lim, lim), std::clamp(R[p].y, -lim, lim), std::clamp(R[p].z, -lim, lim)};
                params_.residual[p] = {R[p].x * 1000.0f, R[p].y * 1000.0f, R[p].z * 1000.0f};
            }
            regenerate();
            refresh_points();
        }
        return got;
    }

    float current_rms() const {
        std::vector<Vec3> tp, tn;
        move_target(sim_, tp, tn);
        KdTree tree;
        tree.build(tp);
        return pairs_rms_mm(find_pairs(mp_, mn_, tp, tn, tree, {o_.trim, stride_, reverse_ok_, edge()}), mp_);
    }

    std::vector<Stage> stages() const {
        std::vector<Stage> out;
        const float pr = std::max(o_.prior, 0.0f);
        // ADR-2405: the pose first (on the start shape), and again once the body shape is fitted.
        // Its variables are filled in by run(), from the current skeleton.
        const Stage pose{"pose", {}, false, 0.05f};
        // Three passes at the start: each pass re-measures the Jacobian about the new pose, as the
        // linear model holds only for small turns.
        if (pose_on()) out.push_back(pose), out.push_back(pose), out.push_back(pose);
        if (o_.region == ConformRegion::Body) {
            Stage body{"body", {}, false, 1.0f * pr};
            if (o_.identity) {
                auto ids = identity_vars(0, int(kIdentityCount));
                body.vars.insert(body.vars.end(), ids.begin(), ids.end());
            }
            if (o_.proportions) {
                auto pv = proportion_vars();
                body.vars.insert(body.vars.end(), pv.begin(), pv.end());
            }
            out.push_back(std::move(body));
            if (pose_on()) out.push_back(pose), out.push_back(out[out.size() - 2]), out.push_back(pose);
            if (o_.girths) {
                Stage local{"local", {}, false, 0.6f * pr};
                for (const Girth g : {Girth::Neck, Girth::UpperArm, Girth::Forearm, Girth::Wrist, Girth::Thigh, Girth::Calf,
                                      Girth::Ankle, Girth::Bust})
                    local.vars.push_back({Kind::Girth, int(g), 0, {}, 0.12f, -0.3f, 0.5f});
                local.vars.push_back({Kind::Belly, 0, 0, {}, 0.4f, -1.0f, 1.0f});
                out.push_back(std::move(local));
            }
        } else if (o_.identity) {
            Stage head{"identity", identity_vars(20, 40), true, 1.0f * pr};
            out.push_back(std::move(head));
        }
        Stage head{"head", {}, true, 0.5f * pr};
        if (o_.gnm)
            for (int i = 0; i < 113; ++i) head.vars.push_back({Kind::Gnm, i, 0, {}, 1.0f, -4.0f, 4.0f});
        if (o_.face_shapes)
            for (int i = 0; i < int(kFaceShapeCount); ++i)
                // ADR-2666: no landmark sees the lid crease, so the fit leaves it to the artist.
                if (i != int(FaceShape::LidCrease)) head.vars.push_back({Kind::Face, i, 0, {}, 0.35f, -1.0f, 1.0f});
        out.push_back(std::move(head));
        if (o_.sculpt) {
            Stage sc{"sculpt", {}, true, 0.3f * pr};
            for (int i = 0; i < int(kSculptHandleCount); ++i)
                for (int a = 0; a < 3; ++a) sc.vars.push_back({Kind::Sculpt, i, a, {}, 2.5f, -kSculptLimitMm, kSculptLimitMm});
            out.push_back(std::move(sc));
        }
        return out;
    }

    // A head stage of a body fit works on head samples, and only target points nearest to the
    // head start reverse pairs.
    void use_samples(bool head_only) {
        reverse_ok_ = nullptr;
        if (!head_only || o_.region == ConformRegion::Head) {
            samples_ = all_samples_;
            refresh_points();
            return;
        }
        samples_ = pick_samples(skin_, true, o_.samples, 0x4eadull);
        refresh_points();
        std::vector<Vec3> skin_pos;
        for (const std::uint32_t v : skin_.verts) skin_pos.push_back(body_.positions[v]);
        KdTree all;
        all.build(skin_pos);
        std::vector<Vec3> tp, tn;
        move_target(sim_, tp, tn);
        head_ok_.assign(tp.size(), 0);
        for (std::size_t k2 = 0; k2 < tp.size(); ++k2) {
            const std::uint32_t i = all.nearest(tp[k2]);
            head_ok_[k2] = i != ~0u && skin_.head[skin_.verts[i]];
        }
        reverse_ok_ = &head_ok_;
    }

    void fit_stage(const Stage& st) {
        use_samples(st.head_only);
        const std::size_t k = st.vars.size(), ns = samples_.size();
        // Jacobian per whitened unit, forward differences on the skin generator.
        std::vector<float> x0(k);
        for (std::size_t j = 0; j < k; ++j) x0[j] = value(st.vars[j]);
        std::vector<Vec3> P0 = mp_;
        std::vector<Vec3> J(k * ns);
        for (std::size_t j = 0; j < k; ++j) {
            const Var& v = st.vars[j];
            float h = 0.25f * v.sigma;
            if (x0[j] + h > v.hi) h = -h;
            Params p = params_;
            Turns tw = turns_;
            set_value(p, tw, v, x0[j] + h);
            const float actual = (v.kind == Kind::Turn ? tw[std::size_t(v.index)][std::size_t(v.axis)] : slot(p, v)) - x0[j];
            if (actual == 0) continue;
            // A turn only re-skins the rest body; a shape variable regenerates it.
            Body b = v.kind == Kind::Turn ? rest_ : detail::mimic_generate_skin(p);
            if (pose_on()) apply_pose(b, tw);
            const float inv = v.sigma / actual;
            for (std::size_t i = 0; i < ns; ++i) J[j * ns + i] = (b.positions[samples_[i]] - P0[i]) * inv;
        }
        // Whitened values: y = x / sigma, prior pulls y toward 0 (the population mean).
        std::vector<double> y(k);
        for (std::size_t j = 0; j < k; ++j) y[j] = double(x0[j]) / double(st.vars[j].sigma);
        const std::vector<double> y_start = y;
        const double lambda = double(st.prior) * 1e-6 * 0.25; // (0.5 mm)^2 per sigma^2 at prior 1
        const double tangential = 0.1;
        std::vector<Vec3> mp(ns);
        const auto model = [&](const std::vector<double>& yy) {
            for (std::size_t i = 0; i < ns; ++i) {
                Vec3 p = P0[i];
                for (std::size_t j = 0; j < k; ++j) {
                    const double dy = yy[j] - y_start[j];
                    if (dy != 0) p += J[j * ns + i] * float(dy);
                }
                mp[i] = p;
            }
        };
        std::vector<Vec3> tp, tn;
        for (int it = 0; it < std::max(o_.iterations, 1); ++it) {
            model(y);
            move_target(sim_, tp, tn);
            KdTree tree;
            tree.build(tp);
            const std::vector<Pair> pairs = find_pairs(mp, mn_, tp, tn, tree, {o_.trim, stride_, reverse_ok_, edge()});
            if (pairs.size() < 16) break;
            // Unknowns: the k shape variables, then the similarity update about the target's
            // centroid c in MIMIC's frame, q' = c + (1 + sigma) R(omega) (q - c) + tau, which is
            // omega (3), sigma and tau (3) with alignment, tau alone without.
            const std::size_t ks = o_.align ? 7 : 3, K = k + ks;
            // Head pairs of a body fit must not move the body. A head-only fit keeps the scale
            // found by alignment: head size and the scale are otherwise one ambiguous direction.
            const bool fit_sim = st.fit_similarity && !(st.head_only && o_.region == ConformRegion::Body);
            const bool fit_scale = fit_sim && (o_.region == ConformRegion::Body || k == 0);
            Vec3 c{};
            for (const Vec3& q : tp) c += q;
            c = c / float(std::max<std::size_t>(tp.size(), 1));
            std::vector<double> H(K * K, 0.0), g(K, 0.0), jn(K), jx(K), jy(K), jz(K);
            for (const Pair& pr : pairs) {
                const std::size_t i = pr.sample;
                const Vec3 d = mp[i] - pr.q;
                const Vec3 n = pr.n;
                const double dn = double(math::dot(d, n));
                const auto put = [&](std::size_t j, Vec3 col) {
                    jx[j] = col.x, jy[j] = col.y, jz[j] = col.z;
                    jn[j] = double(math::dot(col, n));
                };
                for (std::size_t j = 0; j < k; ++j) put(j, J[j * ns + i]);
                // d = p - q': d d / d omega = [q - c]_x, d d / d sigma = -(q - c), d d / d tau = -I.
                const Vec3 r = fit_sim ? pr.q - c : Vec3{};
                const float t1 = fit_sim ? -1.0f : 0.0f;
                std::size_t j = k;
                if (o_.align) {
                    put(j++, Vec3{0, -r.z, r.y} * -1.0f); // column x of [r]_x is (0, r.z, -r.y)
                    put(j++, Vec3{r.z, 0, -r.x} * -1.0f);
                    put(j++, Vec3{-r.y, r.x, 0} * -1.0f);
                    put(j++, fit_scale ? r * -1.0f : Vec3{});
                }
                put(j++, {t1, 0, 0});
                put(j++, {0, t1, 0});
                put(j++, {0, 0, t1});
                const double w = pr.w, wt = w * tangential, wn = w * (1.0 - tangential);
                for (std::size_t a2 = 0; a2 < K; ++a2) {
                    if (jx[a2] == 0 && jy[a2] == 0 && jz[a2] == 0) continue;
                    double* row = &H[a2 * K];
                    const double ax = wt * jx[a2], ay = wt * jy[a2], az = wt * jz[a2], an = wn * jn[a2];
                    for (std::size_t b2 = a2; b2 < K; ++b2) row[b2] += ax * jx[b2] + ay * jy[b2] + az * jz[b2] + an * jn[b2];
                    g[a2] += wt * (jx[a2] * d.x + jy[a2] * d.y + jz[a2] * d.z) + wn * jn[a2] * dn;
                }
            }
            for (std::size_t a2 = 0; a2 < K; ++a2)
                for (std::size_t b2 = 0; b2 < a2; ++b2) H[a2 * K + b2] = H[b2 * K + a2];
            // Marquardt damping (relative to each diagonal, so units do not matter) keeps the
            // linear model honest far from its base; the prior pulls shape toward the mean.
            for (std::size_t a2 = 0; a2 < K; ++a2) {
                H[a2 * K + a2] = H[a2 * K + a2] * 1.01 + 1e-14;
                if (a2 < k) H[a2 * K + a2] += lambda, g[a2] += lambda * y[a2];
            }
            const std::vector<double> step = solve_spd(H, g);
            for (std::size_t j2 = 0; j2 < k; ++j2) {
                const Var& v = st.vars[j2];
                const double ny = std::clamp(y[j2] - step[j2], double(v.lo / v.sigma), double(v.hi / v.sigma));
                y[j2] = std::isfinite(ny) ? ny : y[j2];
            }
            if (fit_sim) {
                std::size_t j2 = k;
                Quat dr;
                float ds = 0;
                if (o_.align) {
                    const Vec3 om{float(-step[j2]), float(-step[j2 + 1]), float(-step[j2 + 2])};
                    j2 += 3;
                    const float ang = math::length(om);
                    if (ang > 1e-9f && ang < 0.5f) dr = Quat::axis_angle(om, ang);
                    ds = std::clamp(float(-step[j2++]), -0.2f, 0.2f);
                }
                const Vec3 tau{float(-step[j2]), float(-step[j2 + 1]), float(-step[j2 + 2])};
                if (std::isfinite(ds) && std::isfinite(tau.x) && std::isfinite(tau.y) && std::isfinite(tau.z)) {
                    // q' = c + (1 + ds) dr (s R q + t - c) + tau
                    sim_.s *= 1.0f + ds;
                    sim_.r = math::normalize(dr * sim_.r);
                    sim_.t = c + dr.rotate(sim_.t - c) * (1.0f + ds) + tau;
                }
            }
        }
        for (std::size_t j = 0; j < k; ++j) set_value(params_, turns_, st.vars[j], float(y[j] * double(st.vars[j].sigma)));
        regenerate();
        refresh_points();
        // Report every stage on the same (whole-region) samples.
        use_samples(false);
    }

    // Cholesky solve of a symmetric positive definite system (H is damped, so it is definite).
    static std::vector<double> solve_spd(std::vector<double> A, std::vector<double> b) {
        const std::size_t n = b.size();
        for (std::size_t j = 0; j < n; ++j) {
            double d = A[j * n + j];
            for (std::size_t p = 0; p < j; ++p) d -= A[j * n + p] * A[j * n + p];
            if (!(d > 1e-300)) d = 1e-300;
            const double l = std::sqrt(d);
            A[j * n + j] = l;
            for (std::size_t i = j + 1; i < n; ++i) {
                double s = A[i * n + j];
                for (std::size_t p = 0; p < j; ++p) s -= A[i * n + p] * A[j * n + p];
                A[i * n + j] = s / l;
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            double s = b[i];
            for (std::size_t p = 0; p < i; ++p) s -= A[i * n + p] * b[p];
            b[i] = s / A[i * n + i];
        }
        for (std::size_t i = n; i-- > 0;) {
            double s = b[i];
            for (std::size_t p = i + 1; p < n; ++p) s -= A[p * n + i] * b[p];
            b[i] = s / A[i * n + i];
        }
        return b;
    }

    using Turns = std::vector<std::array<float, 3>>; // rotation vectors, rest world axes

    bool pose_on() const { return o_.pose && o_.region == ConformRegion::Body; }

    float value(const Var& v) {
        return v.kind == Kind::Turn ? turns_[std::size_t(v.index)][std::size_t(v.axis)] : slot(params_, v);
    }
    static void set_value(Params& p, Turns& tw, const Var& v, float x) {
        if (v.kind == Kind::Turn) tw[std::size_t(v.index)][std::size_t(v.axis)] = std::clamp(x, v.lo, v.hi);
        else assign(p, v, x);
    }

    static std::vector<Quat> turn_quats(const Turns& tw) {
        std::vector<Quat> q(tw.size());
        for (std::size_t j = 0; j < tw.size(); ++j) {
            const Vec3 r{tw[j][0], tw[j][1], tw[j][2]};
            const float a = length(r);
            if (a > 1e-7f && std::isfinite(a)) q[j] = Quat::axis_angle(r / a, a);
        }
        return q;
    }

    // The rest body skinned into the pose (linear blend skinning, about a millisecond).
    static void apply_pose(Body& b, const Turns& tw) {
        if (tw.size() != b.joints.size()) return;
        const Pose ps = pose_from_turns(b.joints, turn_quats(tw));
        std::vector<Vec3> pos, nrm;
        skin(b, ps, pos, nrm);
        if (pos.size() == b.positions.size()) b.positions = std::move(pos);
        if (nrm.size() == b.normals.size()) b.normals = std::move(nrm);
    }

    void regenerate() {
        rest_ = detail::mimic_generate_skin(params_);
        if (turns_.size() != rest_.joints.size()) turns_.assign(rest_.joints.size(), {});
        body_ = rest_;
        if (pose_on()) apply_pose(body_, turns_);
    }

    // ADR-2405: the posed joints, three rotation-vector components each (radians, whitened by
    // 0.6 rad, within +-2.6 rad).
    std::vector<Var> turn_vars() const {
        static constexpr std::string_view names[] = {"Spine",      "Chest",      "Neck",       "Head",       "Shoulder.L",
                                                     "UpperArm.L", "LowerArm.L", "Hand.L",     "Shoulder.R", "UpperArm.R",
                                                     "LowerArm.R", "Hand.R",     "UpperLeg.L", "LowerLeg.L", "Foot.L",
                                                     "UpperLeg.R", "LowerLeg.R", "Foot.R"};
        std::vector<Var> out;
        for (const std::string_view n : names)
            for (std::size_t j = 0; j < rest_.joints.size(); ++j)
                if (rest_.joints[j].name == n)
                    for (int a = 0; a < 3; ++a) out.push_back({Kind::Turn, int(j), a, {}, 0.6f, -2.6f, 2.6f});
        return out;
    }

    ConformOptions o_;
    Params params_;
    Body rest_;   // body_ before the pose
    Turns turns_; // per joint (ADR-2405)
    Cloud tgt_;
    Body body_;
    SkinSet skin_;
    std::vector<std::uint32_t> samples_;
    std::vector<std::uint32_t> all_samples_;
    std::vector<std::uint8_t> head_ok_;
    std::vector<std::uint8_t> edge_;      // per sample, head region only
    std::vector<std::uint32_t> boundary_; // render vertices on the head region's open edge
    const std::vector<std::uint8_t>* reverse_ok_{nullptr};
    std::size_t stride_{1};
    std::vector<Vec3> mp_, mn_;
    Sim sim_;
};

} // namespace

ConformResult conform(const ConformMesh& target, const Params& start, const ConformOptions& options) {
    ConformOptions o = options;
    o.samples = std::clamp(o.samples, 64, 20000);
    o.iterations = std::clamp(o.iterations, 1, 32);
    o.trim = std::isfinite(o.trim) ? std::clamp(o.trim, 0.3f, 1.0f) : 0.9f;
    o.prior = std::isfinite(o.prior) ? std::clamp(o.prior, 0.0f, 100.0f) : 1.0f;
    if (!std::isfinite(o.units_per_metre) || o.units_per_metre < 0) o.units_per_metre = 0;
    for (const Vec3& p : target.positions)
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
            ConformResult bad;
            bad.error = "the mesh has non-finite positions";
            return bad;
        }
    Fitter fitter(target, start, o);
    return fitter.run(start);
}

float conform_distance_mm(const ConformMesh& target, const Body& body, ConformRegion region, int samples) {
    const Cloud tgt = sample_mesh(target, std::clamp(samples * 16, 4096, 80000), 0xd15ca11ull);
    const SkinSet skin = skin_set(body);
    const std::vector<std::uint32_t> picked = pick_samples(skin, region == ConformRegion::Head, samples, 0xd15cull);
    if (tgt.p.empty() || picked.empty()) return std::numeric_limits<float>::infinity();
    std::vector<Vec3> mp, mn;
    for (const std::uint32_t v : picked) {
        mp.push_back(body.positions[v]);
        mn.push_back(v < body.normals.size() ? body.normals[v] : Vec3{0, 1, 0});
    }
    KdTree tree;
    tree.build(tgt.p);
    return pairs_rms_mm(find_pairs(mp, mn, tgt.p, tgt.n, tree, {0.9f, std::size_t(16), nullptr}), mp);
}

namespace {

bool obj_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

// The next whitespace-separated token of `line` from `at`.
std::string_view obj_token(std::string_view line, std::size_t& at) {
    while (at < line.size() && obj_space(line[at])) ++at;
    const std::size_t b = at;
    while (at < line.size() && !obj_space(line[at])) ++at;
    return line.substr(b, at - b);
}

bool obj_float(std::string_view t, float& v) {
    if (t.empty() || t.size() > 64) return false;
    char buf[65];
    t.copy(buf, t.size());
    buf[t.size()] = 0;
    char* end = nullptr;
    v = std::strtof(buf, &end);
    return end == buf + t.size() && std::isfinite(v);
}

} // namespace

bool read_obj(std::string_view text, ConformMesh& out, std::string& error) {
    out = {};
    error.clear();
    std::size_t line_no = 0;
    std::string joined;
    std::vector<std::uint32_t> poly;
    const auto fail = [&](std::string_view what) {
        error = "line " + std::to_string(line_no) + ": " + std::string(what);
        out = {};
        return false;
    };
    for (std::size_t at = 0; at < text.size();) {
        // One logical line: a trailing backslash continues it on the next physical line.
        joined.clear();
        for (;;) {
            const std::size_t e = std::min(text.find('\n', at), text.size());
            std::string_view part = text.substr(at, e - at);
            at = e < text.size() ? e + 1 : e;
            ++line_no;
            while (!part.empty() && (part.back() == '\r' || obj_space(part.back()))) part.remove_suffix(1);
            if (!part.empty() && part.back() == '\\' && at < text.size()) {
                part.remove_suffix(1);
                joined.append(part).push_back(' ');
                continue;
            }
            joined.append(part);
            break;
        }
        std::string_view line = joined;
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        std::size_t k = 0;
        const std::string_view tag = obj_token(line, k);
        if (tag == "v") {
            math::Vec3 p;
            if (!obj_float(obj_token(line, k), p.x) || !obj_float(obj_token(line, k), p.y) || !obj_float(obj_token(line, k), p.z))
                return fail("a vertex needs three finite numbers");
            if (out.positions.size() >= std::size_t(std::numeric_limits<std::int32_t>::max()))
                return fail("too many vertices");
            out.positions.push_back(p);
        } else if (tag == "f") {
            poly.clear();
            for (std::string_view ref = obj_token(line, k); !ref.empty(); ref = obj_token(line, k)) {
                const std::string_view first = ref.substr(0, ref.find('/'));
                long long idx = 0;
                const auto [ptr, ec] = std::from_chars(first.data(), first.data() + first.size(), idx);
                if (ec != std::errc{} || ptr != first.data() + first.size() || idx == 0)
                    return fail("a face refers to a vertex that is not a whole number other than 0");
                const long long n = static_cast<long long>(out.positions.size());
                const long long v = idx > 0 ? idx - 1 : n + idx; // negative: relative to the end
                if (v < 0 || v >= n) return fail("a face refers to a vertex that is not defined before it");
                poly.push_back(static_cast<std::uint32_t>(v));
            }
            if (poly.size() < 3) return fail("a face needs at least three vertices");
            for (std::size_t i = 1; i + 1 < poly.size(); ++i)
                out.indices.insert(out.indices.end(), {poly[0], poly[i], poly[i + 1]});
        }
    }
    if (out.indices.empty()) {
        error = "the file has no faces";
        out = {};
        return false;
    }
    return true;
}

float guess_units_per_metre(const ConformMesh& mesh, ConformRegion region) {
    if (mesh.positions.empty()) return 0.0f;
    math::Vec3 lo = mesh.positions.front(), hi = lo;
    for (const math::Vec3& p : mesh.positions) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return 0.0f;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const float extent = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
    if (!(extent > 0)) return 0.0f;
    const float expected = region == ConformRegion::Head ? 0.25f : 1.75f;
    float best = 1.0f, best_err = std::numeric_limits<float>::max();
    for (const float u : {1.0f, 39.3701f, 100.0f, 1000.0f}) {
        const float err = std::fabs(std::log(extent / (u * expected)));
        if (err < best_err) best_err = err, best = u;
    }
    return best;
}

} // namespace gamut::anatomy::mimic
