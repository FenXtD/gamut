// SPDX-License-Identifier: Apache-2.0
// MIMIC Human (ADR-0610): loads the embedded MHR-derived base model and generates bodies.
//
// Asset format (little-endian, written by tools/anatomy/bake_mimic.py):
//   "GMIM" u32 version=1, P positions, R render vertices, T triangles, J=60, NI identity, NE facs
//   f32[P][3] rest positions (metres, starter A-pose)      u8[P][4] joints   u8[P][4] weights (sum 255)
//   u32[R] position of each render vertex                    f32[R][2] uv
//   u32[T][3] render indices (counter-clockwise from outside)
//   J x { u32 n, u32[n] positions, f32[n] affine weights }   joint regressor
//   (NI + NE) x { u8 len, name, f32 scale, u32 n, u32[n] positions, i16[n][3] deltas } shapes
//   u32 NP=68, NP x { u8 len, name, f32 min, f32 max, f32 scale, u32 n, u32[n] positions,
//                     i16[n][3] deltas, f32[J][3] joint deltas }      proportions (per unit)
//   u8[P] left wrist-subtree weight (x/255), u8[P] right            exact hand scale
//   2 x { u32 n, u32[n] positions, f32[n][3] residual }               wrist blend band, left/right
//   "GMIE"
#include "gamut/anatomy/mimic.hpp"
#include "face_internal.hpp"
#include "measure_internal.hpp"
#include "hair_internal.hpp"
#include "lashes_internal.hpp"
#include "mouth_internal.hpp"
#include "age_internal.hpp"
#include "mimic_internal.hpp"
#include "body_detail_internal.hpp"
#include "genitals_internal.hpp"
#include "nails_internal.hpp"
#include "toes_internal.hpp"
#include "gnm_transfer_internal.hpp"
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic_fit.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <queue>
#include <unordered_map>
#include <thread>
#include <unordered_set>
#include <stdexcept>
#include <string>

namespace gamut::anatomy::embedded {
std::span<const std::uint8_t> kMimicLod1();
} // namespace gamut::anatomy::embedded

namespace gamut::anatomy {
namespace {

#include "layout.inc"

using math::Quat;
using math::Vec3;

constexpr float kInf = std::numeric_limits<float>::infinity();

struct Shape {
    std::string name;
    float scale{0};
    std::vector<std::uint32_t> idx;
    std::vector<std::array<std::int16_t, 3>> d;
};

struct Proportion {
    Shape shape;
    float min{0}, max{0};
    std::array<Vec3, kLayoutJoints> joint{};
};

struct Regressor {
    std::vector<std::uint32_t> idx;
    std::vector<float> w;
};

struct Asset {
    bool genital{false}; // the ADR-0790 variant (refined groin); only bodies with genitals use it
    std::uint32_t np{0}, nr{0}, nt{0};
    std::vector<Vec3> pos;
    std::vector<SkinJoints> joints;
    std::vector<SkinWeights> weights;
    std::vector<std::uint32_t> map; // render vertex -> position
    std::vector<std::array<float, 2>> uv;
    std::vector<std::uint32_t> tri;
    std::array<Regressor, kLayoutJoints> reg;
    std::vector<Shape> shapes; // identity then facs
    std::vector<Proportion> props;
    std::array<std::vector<float>, 2> hand_w; // left, right
    std::array<std::vector<std::uint32_t>, 2> hand_e_idx;
    std::array<std::vector<Vec3>, 2> hand_e;
    // Derived adjacency.
    std::vector<std::uint32_t> first_render;          // position -> one render vertex
    std::vector<std::uint32_t> render_start, render_of; // position -> render vertices (CSR)
    std::vector<std::uint32_t> tri_start, tri_of;       // position -> incident triangles (CSR)
    // ADR-0724: positions that may fall in the chest smoothing band and their one rings (CSR).
    std::vector<std::uint32_t> chest_ids, chest_ring_start, chest_ring;
    std::vector<float> chest_w; // smoothing weight per chest_ids entry
    float rest_height{0};
    // Forefoot refinement (ADR-0642): positions [base_np, np) are edge midpoints added at load;
    // parents[i - base_np] are the two positions each interpolates.
    std::uint32_t base_np{0};
    std::vector<std::array<std::uint32_t, 2>> parents;
    std::array<detail::ToeField, 2> toes; // left, right
    // Nails (ADR-0643): fingers L thumb..pinky, R, then toes L hallux..fifth, R; per-position coords.
    std::array<detail::NailFrame, detail::kNails> nails;
    std::vector<detail::NailCoord> nail_pos;
    // Nostril vestibules (ADR-1528): per position, how far into the carved naris it lies (0 outside
    // the opening, 1 at full depth), so the skin bake can darken the cavity.
    std::vector<float> nostril_depth;
    std::vector<float> nostril_rim; // ADR-1534: 1 on the naris rim, fading to 0 1.8 radii out
    mimic::NoseReport nose;         // ADR-2635: the GNM nose graft
    // Micro-detail sites (ADR-0646): navel, nipple on +x, nipple on -x.
    std::array<detail::MicroSite, 3> micro;
    // MakeHuman forefoot transfer (ADR-0647).
    // The displacements are surface detail, not skeleton: joint regression subtracts each
    // regressor's response to them so the joints stay where MHR's regressor puts them.
    std::array<Vec3, 2> foot_joint{};
    bool makehuman_feet{false};
    std::vector<Vec3> makehuman_delta; // per position (empty if not applied)
    std::vector<Vec3> reg_offset;      // per joint
    // External genitalia (ADR-0790): the sculpted region's positions, their template (s, u)
    // coordinates in mm, region weights and one rings (CSR), and the template's hip-joint span.
    std::vector<std::uint32_t> gen_ids, gen_ring_start, gen_ring;
    std::vector<std::array<float, 2>> gen_su;
    std::vector<float> gen_w;
    std::vector<std::uint32_t> gen_of; // position -> index into gen_ids, or ~0u
    float gen_hip_span{0};
};

// Joint j of a body with positions P (the regressor minus its response to the baked forefoot).
Vec3 regress(const Asset& a, std::span<const Vec3> P, std::size_t j) {
    const Regressor& g = a.reg[j];
    Vec3 p{0, 0, 0};
    for (std::size_t n = 0; n < g.idx.size(); ++n)
        p = p + P[g.idx[n]] * g.w[n];
    return j < a.reg_offset.size() ? p - a.reg_offset[j] : p;
}

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> s) : s_(s) {}
    template <class T> void read(T* out, std::size_t n) {
        const std::size_t bytes = sizeof(T) * n;
        if (bytes > s_.size() - at_) throw std::runtime_error("mimic asset is truncated");
        if (bytes == 0) return; // empty vectors have no storage: memcpy(nullptr, ..., 0) is UB (ASan lane)
        std::memcpy(out, s_.data() + at_, bytes);
        at_ += bytes;
    }
    template <class T> T get() {
        T v{};
        read(&v, 1);
        return v;
    }
    [[nodiscard]] std::size_t left() const { return s_.size() - at_; }

private:
    std::span<const std::uint8_t> s_;
    std::size_t at_{0};
};

void csr(std::size_t n, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& pairs, std::vector<std::uint32_t>& start,
         std::vector<std::uint32_t>& items) {
    start.assign(n + 1, 0);
    for (const auto& [k, _] : pairs) ++start[k + 1];
    for (std::size_t i = 0; i < n; ++i) start[i + 1] += start[i];
    items.resize(pairs.size());
    std::vector<std::uint32_t> fill(start.begin(), start.end() - 1);
    for (const auto& [k, v] : pairs) items[fill[k]++] = v;
}

// The scan-derived weights let a few limb joints reach a little past the midline (a 5-11 %
// Shoulder.R share on the left of the neck base, UpperLeg.R in the gluteal cleft): raising one
// shoulder then tugs the other side's skin. Contralateral limb weight fades into the joint's
// nearest midline ancestor (Chest, Hips) from 1.5 cm to 3.5 cm off the midline, so each
// vertex's total is unchanged (ADR-0641).
void midline_weights(const std::vector<Vec3>& pos, std::vector<SkinJoints>& joints,
                     std::vector<SkinWeights>& weights) {
    std::array<int, kLayoutJoints> side{}, central{};
    for (int j = 0; j < kLayoutJoints; ++j) {
        const std::string_view n = kLayout[j].name;
        side[std::size_t(j)] = n.ends_with(".L") ? 1 : n.ends_with(".R") ? -1 : 0;
        int c = j;
        while (c >= 0 && (std::string_view(kLayout[c].name).ends_with(".L") || std::string_view(kLayout[c].name).ends_with(".R")))
            c = kLayout[c].parent;
        central[std::size_t(j)] = c < 0 ? 0 : c;
    }
    for (std::size_t i = 0; i < pos.size(); ++i) {
        const float x = pos[i].x;
        const float t = std::clamp((std::abs(x) - 0.015f) / 0.02f, 0.0f, 1.0f);
        if (t <= 0) continue;
        const int here = x > 0 ? 1 : -1;
        std::array<float, kLayoutJoints> acc{};
        bool moved = false;
        for (int k = 0; k < 4; ++k) {
            const int j = joints[i][std::size_t(k)];
            float w = weights[i][std::size_t(k)];
            if (w > 0 && side[std::size_t(j)] == -here) {
                acc[std::size_t(central[std::size_t(j)])] += w * t;
                w *= 1 - t;
                moved = true;
            }
            acc[std::size_t(j)] += w;
        }
        if (!moved) continue;
        // Keep the four largest influences, renormalised.
        std::array<std::pair<float, int>, 4> top{};
        for (int j = 0; j < kLayoutJoints; ++j) {
            const float w = acc[std::size_t(j)];
            if (w <= top[3].first) continue;
            int k = 3;
            while (k > 0 && w > top[std::size_t(k - 1)].first) top[std::size_t(k)] = top[std::size_t(k - 1)], --k;
            top[std::size_t(k)] = {w, j};
        }
        const float sum = top[0].first + top[1].first + top[2].first + top[3].first;
        for (int k = 0; k < 4; ++k) {
            joints[i][std::size_t(k)] = std::uint8_t(top[std::size_t(k)].second);
            weights[i][std::size_t(k)] = sum > 0 ? top[std::size_t(k)].first / sum : (k == 0 ? 1.0f : 0.0f);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Forefoot refinement (ADR-0642). MHR's LOD 1 forefoot has about 7 mm edges, too coarse for
// separate toes. Triangles in the toe zone are split 1-to-4 (twice at the clefts and tips, once
// elsewhere) with conforming closure of their neighbours (1-to-2 or 1-to-3). Every new position is
// an edge midpoint, appended after MHR's positions, so all existing indices (landmarks, regressor,
// correctives, fixtures) stay valid; its weights, shape deltas, proportions and UVs are the
// parents' averages. UV seams are kept: midpoints are shared per position edge but split per
// render edge.

void merge_weights(const Asset& a, std::uint32_t p, std::uint32_t q, SkinJoints& jo, SkinWeights& wo) {
    std::array<float, kLayoutJoints> acc{};
    for (int k = 0; k < 4; ++k) {
        acc[a.joints[p][std::size_t(k)]] += 0.5f * a.weights[p][std::size_t(k)];
        acc[a.joints[q][std::size_t(k)]] += 0.5f * a.weights[q][std::size_t(k)];
    }
    std::array<std::pair<float, int>, 4> top{};
    for (int j = 0; j < kLayoutJoints; ++j) {
        const float w = acc[std::size_t(j)];
        if (w <= top[3].first) continue;
        int k = 3;
        while (k > 0 && w > top[std::size_t(k - 1)].first) top[std::size_t(k)] = top[std::size_t(k - 1)], --k;
        top[std::size_t(k)] = {w, j};
    }
    const float sum = top[0].first + top[1].first + top[2].first + top[3].first;
    for (int k = 0; k < 4; ++k) {
        const bool used = top[std::size_t(k)].first > 0;
        jo[std::size_t(k)] = used ? std::uint8_t(top[std::size_t(k)].second) : 0;
        wo[std::size_t(k)] = sum > 0 ? top[std::size_t(k)].first / sum : (k == 0 ? 1.0f : 0.0f);
    }
}

// One refinement pass over the triangles `mark` selects.
void refine_pass(Asset& a, const std::vector<char>& mark) {
    const auto ekey = [](std::uint32_t x, std::uint32_t y) {
        if (x > y) std::swap(x, y);
        return (std::uint64_t(x) << 32) | y;
    };
    std::unordered_map<std::uint64_t, std::uint32_t> pmid, rmid; // position edge -> position, render edge -> render
    std::unordered_set<std::uint64_t> split;                     // split position edges
    std::vector<char> on_split(a.pos.size(), 0);                 // positions on a split edge
    std::size_t marked = 0;
    for (std::uint32_t t = 0; t < a.nt; ++t) marked += mark[t] != 0;
    split.reserve(marked * 2);
    pmid.reserve(marked * 2);
    rmid.reserve(marked * 2);
    for (std::uint32_t t = 0; t < a.nt; ++t) {
        if (!mark[t]) continue;
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t p = a.map[a.tri[3 * t + std::uint32_t(e)]];
            split.insert(ekey(p, a.map[a.tri[3 * t + std::uint32_t((e + 1) % 3)]]));
            on_split[p] = 1;
        }
    }
    const auto mid_render = [&](std::uint32_t ra, std::uint32_t rb) {
        const std::uint64_t rk = ekey(ra, rb);
        if (const auto it = rmid.find(rk); it != rmid.end()) return it->second;
        const std::uint32_t pa = a.map[ra], pb = a.map[rb];
        const std::uint64_t pk = ekey(pa, pb);
        std::uint32_t pm;
        if (const auto it = pmid.find(pk); it != pmid.end()) {
            pm = it->second;
        } else {
            pm = std::uint32_t(a.pos.size());
            pmid.emplace(pk, pm);
            a.pos.push_back((a.pos[pa] + a.pos[pb]) * 0.5f);
            SkinJoints jo{};
            SkinWeights wo{};
            merge_weights(a, pa, pb, jo, wo);
            a.joints.push_back(jo);
            a.weights.push_back(wo);
            for (auto& hw : a.hand_w) hw.push_back(0.5f * (hw[pa] + hw[pb]));
            a.parents.push_back({pa, pb});
        }
        const std::uint32_t rm = std::uint32_t(a.map.size());
        a.map.push_back(pm);
        a.uv.push_back({0.5f * (a.uv[ra][0] + a.uv[rb][0]), 0.5f * (a.uv[ra][1] + a.uv[rb][1])});
        rmid.emplace(rk, rm);
        return rm;
    };
    std::vector<std::uint32_t> out;
    out.reserve(a.tri.size() + mark.size() * 9);
    const auto emit = [&](std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        out.push_back(x);
        out.push_back(y);
        out.push_back(z);
    };
    for (std::uint32_t t = 0; t < a.nt; ++t) {
        const std::uint32_t v[3] = {a.tri[3 * t], a.tri[3 * t + 1], a.tri[3 * t + 2]};
        bool s[3];
        int count = 0;
        // Most triangles are far from the refined zone: skip the edge lookups when no corner is on
        // a split edge.
        if (!on_split[a.map[v[0]]] && !on_split[a.map[v[1]]] && !on_split[a.map[v[2]]]) {
            emit(v[0], v[1], v[2]);
            continue;
        }
        for (int e = 0; e < 3; ++e) count += (s[e] = split.contains(ekey(a.map[v[e]], a.map[v[(e + 1) % 3]])));
        if (count == 0) {
            emit(v[0], v[1], v[2]);
            continue;
        }
        if (count == 3) {
            const std::uint32_t m01 = mid_render(v[0], v[1]), m12 = mid_render(v[1], v[2]), m20 = mid_render(v[2], v[0]);
            emit(v[0], m01, m20);
            emit(m01, v[1], m12);
            emit(m20, m12, v[2]);
            emit(m01, m12, m20);
            continue;
        }
        // Rotate so that edge 0 (v0 -> v1) is split and, with two splits, edge 1 too.
        int r = 0;
        if (count == 1) {
            while (!s[r]) ++r;
        } else {
            while (s[r] == false || s[(r + 1) % 3] == false) ++r;
        }
        const std::uint32_t a0 = v[r], a1 = v[(r + 1) % 3], a2 = v[(r + 2) % 3];
        const std::uint32_t m01 = mid_render(a0, a1);
        if (count == 1) {
            emit(a0, m01, a2);
            emit(m01, a1, a2);
        } else {
            const std::uint32_t m12 = mid_render(a1, a2);
            emit(m01, a1, m12);
            // Quad a0, m01, m12, a2: split along the shorter diagonal.
            const Vec3 P0 = a.pos[a.map[a0]], P1 = a.pos[a.map[m01]], P2 = a.pos[a.map[m12]], P3 = a.pos[a.map[a2]];
            if (math::dot(P2 - P0, P2 - P0) <= math::dot(P3 - P1, P3 - P1)) {
                emit(a0, m01, m12);
                emit(a0, m12, a2);
            } else {
                emit(a0, m01, a2);
                emit(m01, m12, a2);
            }
        }
    }
    a.tri = std::move(out);
    a.nt = std::uint32_t(a.tri.size() / 3);
    a.np = std::uint32_t(a.pos.size());
    a.nr = std::uint32_t(a.map.size());
}

// Shape deltas for the refined positions: each new position averages its parents (parents come
// first, so one ordered sweep suffices). Rounded to the int16 grid of the shape.
void refine_shape(const Asset& a, Shape& sh, std::vector<std::array<std::int32_t, 3>>& dense, std::vector<char>& has) {
    if (a.parents.empty()) return;
    std::vector<std::uint32_t> touched;
    for (std::size_t n = 0; n < sh.idx.size(); ++n) {
        const std::uint32_t i = sh.idx[n];
        dense[i] = {sh.d[n][0], sh.d[n][1], sh.d[n][2]};
        has[i] = 1;
        touched.push_back(i);
    }
    for (std::size_t k = 0; k < a.parents.size(); ++k) {
        const auto [p, q] = a.parents[k];
        if (!has[p] && !has[q]) continue;
        const std::uint32_t i = a.base_np + std::uint32_t(k);
        std::array<std::int32_t, 3> d{};
        for (int c = 0; c < 3; ++c) d[std::size_t(c)] = (dense[p][std::size_t(c)] + dense[q][std::size_t(c)]) / 2;
        dense[i] = d;
        has[i] = 1;
        touched.push_back(i);
        if (d[0] == 0 && d[1] == 0 && d[2] == 0) continue;
        sh.idx.push_back(i);
        sh.d.push_back({std::int16_t(d[0]), std::int16_t(d[1]), std::int16_t(d[2])});
    }
    for (const std::uint32_t i : touched) dense[i] = {0, 0, 0}, has[i] = 0;
}

int layout_index(std::string_view name);

// Hand-scale residuals (per position) for the refined positions: parents' average.
void refine_hand_residuals(Asset& a) {
    for (std::size_t side = 0; side < 2; ++side) {
        std::vector<Vec3> dense(a.np, Vec3{0, 0, 0});
        std::vector<char> has(a.np, 0);
        for (std::size_t n = 0; n < a.hand_e_idx[side].size(); ++n) dense[a.hand_e_idx[side][n]] = a.hand_e[side][n], has[a.hand_e_idx[side][n]] = 1;
        for (std::size_t k = 0; k < a.parents.size(); ++k) {
            const auto [p, q] = a.parents[k];
            if (!has[p] && !has[q]) continue;
            const std::uint32_t i = a.base_np + std::uint32_t(k);
            dense[i] = (dense[p] + dense[q]) * 0.5f, has[i] = 1;
            a.hand_e_idx[side].push_back(i);
            a.hand_e[side].push_back(dense[i]);
        }
    }
}

// Each position's dominant joint.
std::vector<int> owners(const Asset& a) {
    std::vector<int> o(a.np, 0);
    for (std::uint32_t p = 0; p < a.np; ++p) {
        int best = 0;
        for (int k = 1; k < 4; ++k)
            if (a.weights[p][std::size_t(k)] > a.weights[p][std::size_t(best)]) best = k;
        o[p] = a.joints[p][std::size_t(best)];
    }
    return o;
}

// The ten finger nail frames on the current rest surface (ADR-0643).
void finger_frames(Asset& a, const std::array<Vec3, kLayoutJoints>& J) {
    const std::vector<int> own = owners(a);
    static constexpr const char* kFinger[5] = {"Thumb", "Index", "Middle", "Ring", "Pinky"};
    for (int side = 0; side < 2; ++side) {
        detail::NailJoints nj;
        nj.side = side == 0 ? 1.0f : -1.0f;
        const std::string suffix = side == 0 ? ".L" : ".R";
        for (int f = 0; f < 5; ++f)
            for (int k = 0; k < 3; ++k) {
                const int j = layout_index(std::string(kFinger[f]) + std::to_string(k + 1) + suffix);
                if (j < 0) return;
                nj.finger[std::size_t(f)][std::size_t(k)] = J[std::size_t(j)];
                if (k == 2) nj.distal[std::size_t(f)] = j;
            }
        detail::finger_nail_frames(a.pos, own, nj, std::span<detail::NailFrame>(a.nails).subspan(std::size_t(side) * 5, 5));
    }
}

// Toes (ADR-0642) and nails (ADR-0643): refines the forefoot and the fingertips, sculpts the
// toes, then the nail plates, and records each position's nail coordinates.
// MakeHuman forefoot (ADR-0647): per-position displacements baked by
// tools/anatomy/bake_mimic_mh_feet.py from the CC0 MakeHuman base mesh onto the toe-sculpted
// template, in micrometres.
struct MhFootPoint {
    std::uint32_t pos;
    std::int16_t dx, dy, dz;
};
#include "mimic_mh_feet.inc"

bool g_skip_makehuman_feet = false;

void apply_makehuman_feet(Asset& a, std::uint32_t feet_np) {
    if (g_skip_makehuman_feet) return;
    if (feet_np != kMhFeetPositions)
        throw std::runtime_error("mimic asset: MakeHuman foot table does not match the template");
    a.makehuman_delta.assign(a.np, Vec3{0, 0, 0});
    for (const MhFootPoint& m : kMhFeet) {
        const Vec3 d = Vec3{float(m.dx), float(m.dy), float(m.dz)} * 1e-6f;
        a.pos[m.pos] = a.pos[m.pos] + d;
        a.makehuman_delta[m.pos] = d;
    }
    a.reg_offset.assign(a.reg.size(), Vec3{0, 0, 0});
    for (std::size_t j = 0; j < a.reg.size(); ++j) {
        const Regressor& g = a.reg[j];
        for (std::size_t n = 0; n < g.idx.size(); ++n)
            a.reg_offset[j] = a.reg_offset[j] + a.makehuman_delta[g.idx[n]] * g.w[n];
    }
    a.makehuman_feet = true;
}

// Torso refinement (ADR-0687). MHR's LOD 1 torso front has 15-36 mm edges; growing the bust
// stretches the breast's to 50-77 mm, so the breast's silhouette is faceted and every garment cut
// across the chest (cup tops, lapels, straps) wobbles by a triangle's width. One 1-to-4 pass over
// the front of the chest, from 30 cm to 5 cm below the neck joint (the under-bust to below the
// collarbones; higher, the denser surface changes how the hair's distance field pushes hanging
// hair), on triangles whose longest edge is over 12 mm. The sculpt fields (bust, landmarks, girths) are evaluated per position, so the
// midpoints take the curved surface, not the flat triangle. Run after the forefoot passes, so their
// position indices (and the MakeHuman foot table) are unchanged.
void refine_torso(Asset& a, const std::array<Vec3, kLayoutJoints>& J) {
    const int hi = layout_index("Hips"), ni = layout_index("Neck"), si = layout_index("Spine");
    if (hi < 0 || ni < 0 || si < 0) return;
    const Vec3 hips = J[std::size_t(hi)], neck = J[std::size_t(ni)], spine = J[std::size_t(si)];
    std::vector<char> mark(a.nt, 0);
    for (std::uint32_t t = 0; t < a.nt; ++t) {
        Vec3 c{0, 0, 0}, v[3];
        for (int e = 0; e < 3; ++e) c = c + (v[e] = a.pos[a.map[a.tri[3 * t + std::uint32_t(e)]]]);
        c = c * (1.0f / 3.0f);
        if (c.y < neck.y - 0.30f || c.y > neck.y - 0.05f || c.z < spine.z || std::abs(c.x - hips.x) > 0.16f) continue;
        float longest = 0;
        for (int e = 0; e < 3; ++e) longest = std::max(longest, math::length(v[e] - v[(e + 1) % 3]));
        mark[t] = longest > 0.012f;
    }
    refine_pass(a, mark);
    // The breasts stretch most (about twice): a second pass there on edges over 8 mm.
    mark.assign(a.nt, 0);
    for (std::uint32_t t = 0; t < a.nt; ++t) {
        Vec3 c{0, 0, 0}, v[3];
        for (int e = 0; e < 3; ++e) c = c + (v[e] = a.pos[a.map[a.tri[3 * t + std::uint32_t(e)]]]);
        c = c * (1.0f / 3.0f);
        const float ax = std::abs(c.x - hips.x);
        if (c.y < neck.y - 0.25f || c.y > neck.y - 0.06f || c.z < spine.z + 0.02f || ax < 0.01f || ax > 0.16f) continue;
        float longest = 0;
        for (int e = 0; e < 3; ++e) longest = std::max(longest, math::length(v[e] - v[(e + 1) % 3]));
        mark[t] = longest > 0.011f;
    }
    refine_pass(a, mark);
}

// Genital refinement (ADR-0790). MHR's LOD 1 groin has 15-50 mm edges along the midline, far too
// coarse for the labia (a pudendal cleft a few millimetres wide, labia minora 1-2 mm off the
// midline). Five nested 1-to-4 passes around the template's sagittal curve take the edges to about
// 10, 5, 2.5, 1.2 and 0.6 mm (the finest only in the cleft itself). Every new position is an edge
// midpoint, so a body without the detail keeps exactly the surface it had. Run after the torso
// passes, so their position indices are unchanged.
void refine_genitals(Asset& a, const std::array<Vec3, kLayoutJoints>& J) {
    const int hi = layout_index("Hips");
    if (hi < 0) return;
    const Vec3 hips = J[std::size_t(hi)];
    for (int level = 1; level <= 5; ++level) {
        std::vector<std::uint32_t> welded(a.tri.size());
        for (std::size_t i = 0; i < a.tri.size(); ++i) welded[i] = a.map[a.tri[i]];
        const detail::PelvicCurve curve = detail::pelvic_curve(a.pos, welded, hips);
        if (!curve.ok) return;
        std::vector<char> mark(a.nt, 0);
        for (std::uint32_t t = 0; t < a.nt; ++t) {
            Vec3 c{0, 0, 0}, v[3];
            for (int e = 0; e < 3; ++e) c = c + (v[e] = a.pos[welded[3 * t + std::uint32_t(e)]]);
            c = c * (1.0f / 3.0f);
            if (c.y > hips.y || std::fabs(c.x - hips.x) > 0.07f) continue;
            const detail::CurveCoord cc = detail::curve_coord(curve, c.y, c.z);
            if (detail::genital_refine_level(cc.s, detail::surface_u((c.x - hips.x) * 1000.0f, cc.d), cc.d) < level) continue;
            float longest = 0;
            for (int e = 0; e < 3; ++e) longest = std::max(longest, math::length(v[e] - v[(e + 1) % 3]));
            // Each level aims at 20 mm / 2^level; already finer triangles are left alone.
            mark[t] = longest > 0.75f * 0.020f / float(1 << level);
        }
        refine_pass(a, mark);
    }
}

// ADR-1511, ADR-1528: the nostril vestibules. MHR's LOD 1 nose has 3 mm edges and its nostrils
// are 3-4 mm dimples, so from below the nose read as a painted shadow. Each nostril is placed from
// the nose's own landmarks rather than from the deepest dimple (which lies in the alar-facial
// groove at the side of the nose, ADR-1528): the tip (the most forward midline point between 15
// and 70 mm below the eyes), then on each side a point of the nasal base 6.5 mm out from the
// midline and 9.5 mm behind the tip (the middle of an adult naris, which runs from the soft
// triangle about 4 mm behind the tip to the sill at the alar base), dropped onto the lowest skin
// there; the basal plane's normal is the area-weighted normal of the downward-facing triangles
// within 5 mm of it. Used twice: on the template to refine the zone, and once to carve it.
struct NostrilFrame {
    bool ok{false};
    float mm{1e-3f};
    std::array<Vec3, 2> c{};  // the naris centre on the basal surface, body's left then right
    std::array<Vec3, 2> nb{}; // the basal plane's outward (downward) normal
    std::array<float, 2> sx{1.0f, -1.0f};
};

NostrilFrame nostril_frame(const std::vector<Vec3>& P, const std::vector<std::uint32_t>& welded, Vec3 eye_l, Vec3 eye_r) {
    NostrilFrame F;
    F.mm = std::max(std::abs(eye_l.x - eye_r.x), 0.03f) / 63.0f;
    const float mm = F.mm, cx = 0.5f * (eye_l.x + eye_r.x);
    const Vec3 ec = (eye_l + eye_r) * 0.5f;
    Vec3 tip{0, 0, -kInf};
    for (const Vec3& q : P)
        if (std::abs(q.x - cx) < 4.0f * mm && q.y < ec.y - 15.0f * mm && q.y > ec.y - 70.0f * mm && q.z > tip.z) tip = q;
    if (!std::isfinite(tip.z) || tip.z < ec.z) return F;
    F.sx = {eye_l.x > cx ? 1.0f : -1.0f, eye_l.x > cx ? -1.0f : 1.0f};
    for (int side = 0; side < 2; ++side) {
        const Vec3 seed{cx + F.sx[std::size_t(side)] * 6.5f * mm, tip.y, tip.z - 9.5f * mm};
        // The lowest skin within 1.5 mm (horizontally) of the seed, no more than 25 mm below the tip.
        Vec3 base{0, kInf, 0};
        for (const Vec3& q : P) {
            const float dx = q.x - seed.x, dz = q.z - seed.z;
            if (dx * dx + dz * dz < 2.25f * mm * mm && q.y < base.y && q.y > tip.y - 25.0f * mm) base = q;
        }
        if (!std::isfinite(base.y)) return F;
        Vec3 nsum{0, 0, 0};
        for (std::size_t t = 0; t + 2 < welded.size(); t += 3) {
            const Vec3 a = P[welded[t]], b = P[welded[t + 1]], c = P[welded[t + 2]];
            const Vec3 m = (a + b + c) * (1.0f / 3.0f);
            const Vec3 d = m - base;
            if (d.x * d.x + d.z * d.z > 25.0f * mm * mm || std::abs(d.y) > 3.0f * mm) continue;
            const Vec3 n = math::cross(b - a, c - a); // area-weighted
            const float nl = math::length(n);
            if (nl <= 0 || n.y > -0.35f * nl) continue;
            nsum = nsum + n;
        }
        if (math::length(nsum) <= 0) return F;
        F.c[std::size_t(side)] = base;
        F.nb[std::size_t(side)] = math::normalize(nsum);
    }
    F.ok = true;
    return F;
}

// The naris: a teardrop in the basal plane, its long axis running back and out from the tip at
// about 25 degrees to the midline, rounded at the alar base behind and narrowing to the soft
// triangle in front (half-axes 5.2 x 2.5 mm, widening to 1.3x behind and narrowing to 0.7x in
// front: a 10-11 x 5-6 mm opening, nasal-index norms for an adult). The vestibule rises through
// the basal plane and leans slightly back and in toward the septum.
struct NostrilAxes {
    Vec3 l, b, u;
};
NostrilAxes nostril_axes(const NostrilFrame& F, int side) {
    const Vec3 nb = F.nb[std::size_t(side)];
    Vec3 l = Vec3{F.sx[std::size_t(side)] * 0.45f, 0, -1};
    l = math::normalize(l - nb * math::dot(l, nb));
    return {l, math::cross(nb, l), math::normalize(nb * -1.0f + Vec3{-0.12f * F.sx[std::size_t(side)], 0, -0.30f})};
}
constexpr float kNostrilLong = 5.2f, kNostrilWide = 2.5f, kNostrilDepth = 6.5f; // mm
// Elliptic radius of a basal-plane offset (la, lb in half-axis units, la > 0 behind): the teardrop.
float naris_radius(float la, float lb) {
    const float wide = 1.0f + 0.3f * std::clamp(la, -1.0f, 1.0f);
    return std::sqrt(la * la + (lb / wide) * (lb / wide));
}

// Two 1-to-4 passes over the nostril zone (3 -> 1.5 -> 0.75 mm edges), so the carved walls have
// rings to bend through. Run after the torso passes and before the genital ones, so both
// template variants share every index up to the genital positions.
void refine_nostrils(Asset& a, const std::array<Vec3, kLayoutJoints>& J) {
    const int el = layout_index("Eye.L"), er = layout_index("Eye.R");
    if (el < 0 || er < 0) return;
    for (int level = 1; level <= 2; ++level) {
        std::vector<std::uint32_t> welded(a.tri.size());
        for (std::size_t i = 0; i < a.tri.size(); ++i) welded[i] = a.map[a.tri[i]];
        const NostrilFrame F = nostril_frame(a.pos, welded, J[std::size_t(el)], J[std::size_t(er)]);
        if (!F.ok) return;
        const float reach = (level == 1 ? 9.0f : 7.5f) * F.mm, edge = (level == 1 ? 1.4f : 0.9f) * F.mm;
        std::vector<char> mark(a.nt, 0);
        for (std::uint32_t t = 0; t < a.nt; ++t) {
            Vec3 v[3];
            for (int e = 0; e < 3; ++e) v[e] = a.pos[welded[3 * t + std::uint32_t(e)]];
            const Vec3 c = (v[0] + v[1] + v[2]) * (1.0f / 3.0f);
            bool near = false;
            for (const Vec3& n : F.c) near = near || math::length(c - n) < reach;
            if (!near) continue;
            float longest = 0;
            for (int e = 0; e < 3; ++e) longest = std::max(longest, math::length(v[e] - v[(e + 1) % 3]));
            mark[t] = longest > edge;
        }
        refine_pass(a, mark);
    }
}

void refine_extremities(Asset& a, bool genitals) {
    a.base_np = a.np;
    std::array<Vec3, kLayoutJoints> J{};
    for (int j = 0; j < kLayoutJoints; ++j) {
        const Regressor& g = a.reg[std::size_t(j)];
        Vec3 p{0, 0, 0};
        for (std::size_t n = 0; n < g.idx.size(); ++n) p = p + a.pos[g.idx[n]] * g.w[n];
        J[std::size_t(j)] = p;
    }
    const char* toe[2] = {"Toe.L", "Toe.R"};
    const char* foot[2] = {"Foot.L", "Foot.R"};
    for (int side = 0; side < 2; ++side) {
        const int ti = layout_index(toe[side]), fi = layout_index(foot[side]);
        if (ti < 0 || fi < 0) return;
        a.toes[std::size_t(side)] = detail::toe_field(a.pos, J[std::size_t(ti)], J[std::size_t(fi)], side == 0 ? 1.0f : -1.0f);
        a.foot_joint[std::size_t(side)] = J[std::size_t(fi)];
        if (!a.toes[std::size_t(side)].ok) return;
    }
    finger_frames(a, J);
    const std::span<const detail::NailFrame> fingers(a.nails.data(), 10);
    const detail::MicroAnchors micro = detail::micro_anchors(a.pos, J);
    for (int level = 1; level <= 3; ++level) {
        std::vector<char> mark(a.nt, 0);
        for (std::uint32_t t = 0; t < a.nt; ++t) {
            Vec3 c{0, 0, 0};
            for (int e = 0; e < 3; ++e) c = c + a.pos[a.map[a.tri[3 * t + std::uint32_t(e)]]];
            c = c * (1.0f / 3.0f);
            for (const auto& F : a.toes)
                if (detail::toe_refine_level(F, c) >= level) mark[t] = 1;
            if (level == 1 && !mark[t] && detail::nail_refine(fingers, c)) mark[t] = 1;
            if (!mark[t] && detail::micro_refine_level(micro, c) >= level) mark[t] = 1;
        }
        refine_pass(a, mark);
    }
    // The MakeHuman foot table (ADR-0647) was baked on the template refined this far.
    const std::uint32_t feet_np = a.np;
    refine_torso(a, J);
    refine_nostrils(a, J);
    if (genitals) refine_genitals(a, J);
    std::vector<std::array<std::int32_t, 3>> dense(a.np, {0, 0, 0});
    std::vector<char> has(a.np, 0);
    for (Shape& sh : a.shapes) refine_shape(a, sh, dense, has);
    for (Proportion& pr : a.props) refine_shape(a, pr.shape, dense, has);
    refine_hand_residuals(a);
    std::vector<std::uint32_t> welded(a.tri.size());
    for (std::size_t i = 0; i < a.tri.size(); ++i) welded[i] = a.map[a.tri[i]];
    for (const auto& F : a.toes) detail::sculpt_toes(F, a.pos, welded);
    apply_makehuman_feet(a, feet_np);
    // Nails: the fingers re-measured on the refined surface, the toes on the sculpted one.
    finger_frames(a, J);
    for (std::size_t side = 0; side < 2; ++side) {
        const detail::ToeField& F = a.toes[side];
        for (int k = 0; k < detail::kToes; ++k) {
            const float u0 = F.edge[std::size_t(k)], u1 = F.edge[std::size_t(k + 1)];
            a.nails[10 + side * 5 + std::size_t(k)] =
                detail::toe_nail_frame(a.pos, F.mtp + F.l * (0.5f * (u0 + u1)), F.f, F.l, 0.5f * (u1 - u0), k == 0);
        }
    }
    detail::sculpt_nails(a.nails, a.pos, welded);
    a.nail_pos = detail::nail_coords(a.nails, a.pos, welded);
    // Micro-detail sites on the refined template (ADR-0646).
    const std::array<std::pair<Vec3, detail::MicroKind>, 3> sites = {{{micro.navel, detail::MicroKind::Navel},
                                                                      {micro.nipple_l, detail::MicroKind::Nipple},
                                                                      {micro.nipple_r, detail::MicroKind::Nipple}}};
    for (std::size_t s = 0; s < 3; ++s) {
        detail::MicroSite& site = a.micro[s];
        site.kind = sites[s].second;
        const Vec3 target = sites[s].first;
        float best = 1e9f;
        for (std::uint32_t p = 0; p < a.np; ++p) {
            const Vec3 d = a.pos[p] - target;
            if (const float d2 = math::dot(d, d); d2 < best) best = d2, site.anchor = p;
        }
        if (best > 0.01f * 0.01f) continue;
        const Vec3 c = a.pos[site.anchor];
        const float reach = site.kind == detail::MicroKind::Navel ? 0.04f : 0.035f;
        for (std::uint32_t p = 0; p < a.np; ++p) {
            const Vec3 d = a.pos[p] - c;
            if (math::dot(d, d) < reach * reach && d.z > -0.03f) site.region.push_back(p);
        }
        for (std::size_t t = 0; t < welded.size(); t += 3) {
            bool in = true;
            for (int e = 0; e < 3; ++e) {
                const Vec3 d = a.pos[welded[t + std::size_t(e)]] - c;
                in = in && math::dot(d, d) < 0.012f * 0.012f;
            }
            if (in) site.frame_tris.push_back({welded[t], welded[t + 1], welded[t + 2]});
        }
        site.ok = !site.frame_tris.empty();
    }
}

// ADR-1511: carves each nostril's vestibule into the refined template, once at load, so every
// identity, face shape and expression (all deltas on the template) carries the cavity with the
// nose. Positions inside the opening ellipse that face down (the dimple's floor and walls, not the
// ala's outside or the columella's face) move up, back and in by up to kNostrilDepth, full depth
// from half the radius in, so the rim keeps its place and the wall is steep just inside it, as a
// real nostril's is. The joint regressors are offset so the joints stay where MHR puts them.
void carve_nostrils(Asset& a) {
    const int el = layout_index("Eye.L"), er = layout_index("Eye.R");
    if (el < 0 || er < 0) return;
    const auto joint = [&](int j) {
        const Regressor& g = a.reg[std::size_t(j)];
        Vec3 q{0, 0, 0};
        for (std::size_t n = 0; n < g.idx.size(); ++n) q = q + a.pos[g.idx[n]] * g.w[n];
        return q;
    };
    std::vector<std::uint32_t> welded(a.tri.size());
    for (std::size_t i = 0; i < a.tri.size(); ++i) welded[i] = a.map[a.tri[i]];
    const NostrilFrame F = nostril_frame(a.pos, welded, joint(el), joint(er));
    if (!F.ok) return;
    std::vector<Vec3> pn(a.np, Vec3{0, 0, 0});
    for (std::size_t t = 0; t + 2 < welded.size(); t += 3) {
        const Vec3 n = math::cross(a.pos[welded[t + 1]] - a.pos[welded[t]], a.pos[welded[t + 2]] - a.pos[welded[t]]);
        for (int e = 0; e < 3; ++e) pn[welded[t + std::size_t(e)]] = pn[welded[t + std::size_t(e)]] + n;
    }
    const float mm = F.mm;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    std::vector<Vec3> d(a.np, Vec3{0, 0, 0});
    a.nostril_rim.assign(a.np, 0.0f);
    for (int side = 0; side < 2; ++side) {
        const NostrilAxes X = nostril_axes(F, side);
        const Vec3 c = F.c[std::size_t(side)], nb = F.nb[std::size_t(side)];
        for (std::uint32_t p = 0; p < a.np; ++p) {
            const Vec3 q = a.pos[p] - c;
            if (math::dot(q, q) > 144.0f * mm * mm) continue;
            const float h = -math::dot(q, nb); // height above the basal plane, into the nose
            if (h > 3.0f * mm || h < -3.0f * mm) continue;
            const float la = math::dot(q, X.l) / (kNostrilLong * mm);
            const float r = naris_radius(la, math::dot(q, X.b) / (kNostrilWide * mm));
            // ADR-1534: the rim and the skin just around the opening (the sill toward the lip, the
            // soft triangle toward the tip) sit in the nose's own shadow; record how close they are
            // so the skin bake can shade them.
            // ADR-1923: only the basal skin that faces down (the sill, the soft triangle, the rim's
            // underside); the ala's outer wall faces sideways and is lit, and shading it drew a dark
            // red-brown band round the nostril in three-quarter views.
            if (r < 1.8f && h < 2.5f * mm && math::dot(pn[p], pn[p]) > 0) {
                const float down = smooth((math::dot(math::normalize(pn[p]), nb) - 0.2f) / 0.5f);
                a.nostril_rim[p] = std::max(a.nostril_rim[p], down * smooth((1.8f - r) / 0.8f));
            }
            if (r >= 1.0f || math::dot(pn[p], pn[p]) <= 0) continue;
            // The basal skin only: not the ala's outside or the tip above the opening.
            const float facing = smooth((math::dot(math::normalize(pn[p]), nb) + 0.1f) / 0.5f);
            // Full depth from 0.45 of the radius in: the rim keeps its place and the wall turns
            // steeply in just inside it, as a real naris's does.
            // ADR-1562: the front of the opening, toward the soft triangle, is shallow (30 % of the depth
            // at its apex), so from the front it reads as a thin shadow, not a notch.
            const float front = 0.3f + 0.7f * smooth((la + 1.0f) / 1.2f);
            const float w = front * smooth((1.0f - r) / 0.55f) * facing * smooth((3.0f * mm - h) / (2.0f * mm));
            d[p] = d[p] + X.u * (kNostrilDepth * mm * w);
        }
    }
    // A few rounds of one-ring averaging, so the gates leave no folds where the dimple's floor
    // meets its walls (the rim, where the field is zero, stays fixed).
    std::vector<char> moved(a.np, 0);
    for (std::uint32_t p = 0; p < a.np; ++p) moved[p] = math::dot(d[p], d[p]) > 0;
    std::vector<std::size_t> zone; // triangles touching a moved position
    for (std::size_t t = 0; t + 2 < welded.size(); t += 3)
        if (moved[welded[t]] || moved[welded[t + 1]] || moved[welded[t + 2]]) zone.push_back(t);
    std::vector<Vec3> acc(a.np, Vec3{0, 0, 0});
    std::vector<float> cnt(a.np, 0.0f);
    for (int it = 0; it < 10; ++it) {
        for (const std::size_t t : zone)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t i = welded[t + std::size_t(e)];
                acc[i] = Vec3{0, 0, 0}, cnt[i] = 0;
            }
        for (const std::size_t t : zone)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t i = welded[t + std::size_t(e)], j = welded[t + std::size_t((e + 1) % 3)];
                if (!moved[i] && !moved[j]) continue;
                acc[i] = acc[i] + d[j], cnt[i] += 1;
                acc[j] = acc[j] + d[i], cnt[j] += 1;
            }
        for (const std::size_t t : zone)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t p = welded[t + std::size_t(e)];
                if (moved[p] && cnt[p] > 0) d[p] = d[p] * 0.5f + acc[p] * (0.5f / cnt[p]), cnt[p] = 0;
            }
    }
    // ADR-1562: Taubin smoothing of the whole nasal base (the alar rims, the columella, the sills,
    // 15 mm round each naris, fading over 4 mm; 30 rounds of lambda 0.5 / mu -0.53): MHR's
    // 3 mm nose refined by 1-to-4 midpoint passes keeps the original facets, so the rims read as
    // hard creases and the columella as a square block, worst from the front.
    {
        const float reach = 15.0f * mm, fade = 4.0f * mm;
        std::vector<float> wv(a.np, 0.0f);
        for (std::uint32_t p = 0; p < a.np; ++p)
            for (const Vec3& c : F.c) wv[p] = std::max(wv[p], smooth((reach - math::length(a.pos[p] - c)) / fade));
        std::vector<Vec3> P(a.np);
        for (std::uint32_t p = 0; p < a.np; ++p) P[p] = a.pos[p] + d[p];
        std::vector<std::size_t> tz;
        for (std::size_t t = 0; t + 2 < welded.size(); t += 3)
            if (wv[welded[t]] > 0 || wv[welded[t + 1]] > 0 || wv[welded[t + 2]] > 0) tz.push_back(t);
        const int iters = 30;
        for (int it = 0; it < 2 * iters; ++it) {
            const float k = (it & 1) ? -0.53f : 0.5f;
            for (const std::size_t t : tz)
                for (int e = 0; e < 3; ++e) acc[welded[t + std::size_t(e)]] = Vec3{0, 0, 0}, cnt[welded[t + std::size_t(e)]] = 0;
            for (const std::size_t t : tz)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t i = welded[t + std::size_t(e)], j = welded[t + std::size_t((e + 1) % 3)];
                    acc[i] = acc[i] + P[j], cnt[i] += 1;
                    acc[j] = acc[j] + P[i], cnt[j] += 1;
                }
            std::vector<Vec3> Q = P;
            for (const std::size_t t : tz)
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t p = welded[t + std::size_t(e)];
                    if (wv[p] > 0 && cnt[p] > 0) Q[p] = P[p] + (acc[p] * (1.0f / cnt[p]) - P[p]) * (k * wv[p]);
                }
            P.swap(Q);
        }
        for (std::uint32_t p = 0; p < a.np; ++p)
            if (wv[p] > 0) d[p] = P[p] - a.pos[p];
    }
    if (a.reg_offset.size() != a.reg.size()) a.reg_offset.assign(a.reg.size(), Vec3{0, 0, 0});
    for (std::size_t j = 0; j < a.reg.size(); ++j) {
        const Regressor& g = a.reg[j];
        for (std::size_t n = 0; n < g.idx.size(); ++n) a.reg_offset[j] = a.reg_offset[j] + d[g.idx[n]] * g.w[n];
    }
    a.nostril_depth.assign(a.np, 0.0f);
    for (std::uint32_t p = 0; p < a.np; ++p) a.nostril_depth[p] = std::clamp(math::length(d[p]) / (kNostrilDepth * mm), 0.0f, 1.0f);
    // ADR-2635: the nose registered onto GNM's mean nose (mimic_nose.cpp). It replaces ADR-1923's
    // modelled alar lobule and groove; the carve above only gives the fit vestibules to start in.
    bool grafted = false;
    {
        std::vector<Vec3> P(a.np);
        for (std::uint32_t p = 0; p < a.np; ++p) P[p] = a.pos[p] + d[p];
        const detail::NoseGraft g = detail::graft_gnm_nose(P, welded, joint(el), joint(er), a.nostril_depth);
        if (g.ok) {
            grafted = true;
            std::vector<Vec3> gd(a.np, Vec3{0, 0, 0});
            for (const auto& [p, u] : g.moved) gd[p] = u, d[p] = d[p] + u;
            for (std::size_t j = 0; j < a.reg.size(); ++j) {
                const Regressor& rg = a.reg[j];
                for (std::size_t k = 0; k < rg.idx.size(); ++k) a.reg_offset[j] = a.reg_offset[j] + gd[rg.idx[k]] * rg.w[k];
            }
            a.nose = {true, g.zone_vertices, std::uint32_t(g.moved.size()), g.scale, g.mean_residual_mm, g.max_residual_mm};
        }
    }
    // ADR-1923: the alar lobule and the alar-facial groove. MHR's 3 mm nose carries the ala as a
    // smooth continuation of the sidewall and cheek, so from the side the nostril read as a slit
    // cut into a flat shell and the ala did not read as its own lobe. Each ala is an ellipse in the
    // side view (centred 4 mm above the naris centre and 5.5 mm behind it, half-axes 7.5 x 5.5 mm,
    // an adult lobule's 12-14 x 9-10 mm): inside it the skin is pushed out by up to 0.6 mm, easing out toward its edge, and
    // along its back a groove up to 1.1 mm deep, 1.4 mm wide, marks where the ala meets
    // the cheek and the sidewall, fading toward the tip (where the ala runs into the dome) and
    // below the base (where the groove runs out into the lip). Lateral skin only (9 mm or more
    // from the midline), along the surface normal. Only when the GNM graft is unavailable (ADR-2635).
    if (!grafted) {
        std::vector<Vec3> sc(a.np, Vec3{0, 0, 0});
        for (int side = 0; side < 2; ++side) {
            const Vec3 c = F.c[std::size_t(side)];
            const float sx = F.sx[std::size_t(side)], cx = c.x - sx * 6.5f * mm;
            const Vec3 A = c + Vec3{0, 4.0f * mm, -5.5f * mm};
            const float py = 0.25f, pz = 0.97f; // the groove's strongest direction: back, a little up
            for (std::uint32_t p = 0; p < a.np; ++p) {
                const Vec3 q = a.pos[p] - A;
                const float lat = (a.pos[p].x - cx) * sx;
                if (lat < 7.0f * mm || lat > 30.0f * mm || std::abs(q.y) > 14.0f * mm || std::abs(q.z) > 18.0f * mm) continue;
                if (math::dot(pn[p], pn[p]) <= 0) continue;
                const Vec3 n = math::normalize(pn[p]);
                const float ey = q.y / (5.5f * mm), ez = q.z / (7.5f * mm);
                const float rho = std::sqrt(ey * ey + ez * ez);
                const float gate_lat = smooth((lat - 7.0f * mm) / (2.5f * mm));
                const float facing = smooth((n.x * sx + 0.1f) / 0.4f); // the nose's side and the cheek, not the base
                // Direction round the ellipse: 1 behind and above, 0 toward the tip and below the base.
                const float u = rho > 1e-4f ? (ey * py - ez * pz) / rho : 0.0f;
                const float dir = smooth((u - 0.05f) / 0.6f);
                const float gw = (rho - 1.0f) / 0.22f;
                const float groove = 1.1f * mm * std::exp(-gw * gw) * dir;
                const float lobule = 0.6f * mm * smooth((1.1f - rho) / 0.9f);
                sc[p] = n * ((lobule - groove) * gate_lat * facing);
            }
        }
        for (std::uint32_t p = 0; p < a.np; ++p) d[p] = d[p] + sc[p];
        for (std::size_t j = 0; j < a.reg.size(); ++j) {
            const Regressor& g = a.reg[j];
            for (std::size_t n = 0; n < g.idx.size(); ++n) a.reg_offset[j] = a.reg_offset[j] + sc[g.idx[n]] * g.w[n];
        }
    }
    for (std::uint32_t p = 0; p < a.np; ++p) a.pos[p] = a.pos[p] + d[p];
}

Asset load(bool genitals) {
    Reader r(embedded::kMimicLod1());
    char magic[4];
    r.read(magic, 4);
    if (std::memcmp(magic, "GMIM", 4) != 0) throw std::runtime_error("mimic asset: bad magic");
    std::uint32_t h[7];
    r.read(h, 7);
    if (h[0] != 2 || h[4] != std::uint32_t(kLayoutJoints) || h[5] != mimic::kIdentityCount || h[6] != mimic::kFacsCount)
        throw std::runtime_error("mimic asset: unsupported version or layout");
    Asset a;
    a.np = h[1];
    a.nr = h[2];
    a.nt = h[3];
    a.pos.resize(a.np);
    std::vector<float> f(std::size_t(a.np) * 3);
    r.read(f.data(), f.size());
    for (std::uint32_t i = 0; i < a.np; ++i) a.pos[i] = Vec3{f[3 * i], f[3 * i + 1], f[3 * i + 2]};
    std::vector<std::array<std::uint8_t, 4>> j8(a.np);
    r.read(j8.data(), a.np);
    a.joints.resize(a.np);
    for (std::uint32_t i = 0; i < a.np; ++i)
        for (std::size_t k = 0; k < 4; ++k) a.joints[i][k] = j8[i][k];
    std::vector<std::array<std::uint8_t, 4>> w8(a.np);
    r.read(w8.data(), a.np);
    a.weights.resize(a.np);
    for (std::uint32_t i = 0; i < a.np; ++i) {
        for (int k = 0; k < 4; ++k) {
            if (a.joints[i][std::size_t(k)] >= kLayoutJoints) throw std::runtime_error("mimic asset: bad joint index");
            a.weights[i][std::size_t(k)] = float(w8[i][std::size_t(k)]) / 255.0f;
        }
    }
    midline_weights(a.pos, a.joints, a.weights);
    // glTF wants unused influence slots to name joint 0 (ACCESSOR_JOINTS_USED_ZERO_WEIGHT).
    for (std::uint32_t i = 0; i < a.np; ++i)
        for (int k = 0; k < 4; ++k)
            if (a.weights[i][std::size_t(k)] <= 0) a.joints[i][std::size_t(k)] = 0;
    a.map.resize(a.nr);
    r.read(a.map.data(), a.nr);
    for (const std::uint32_t m : a.map)
        if (m >= a.np) throw std::runtime_error("mimic asset: bad render map");
    a.uv.resize(a.nr);
    r.read(a.uv.data(), a.nr);
    a.tri.resize(std::size_t(a.nt) * 3);
    r.read(a.tri.data(), a.tri.size());
    for (const std::uint32_t t : a.tri)
        if (t >= a.nr) throw std::runtime_error("mimic asset: bad triangle index");
    for (Regressor& g : a.reg) {
        const auto n = r.get<std::uint32_t>();
        g.idx.resize(n);
        g.w.resize(n);
        r.read(g.idx.data(), n);
        r.read(g.w.data(), n);
        for (const std::uint32_t i : g.idx)
            if (i >= a.np) throw std::runtime_error("mimic asset: bad regressor index");
    }
    for (std::size_t s = 0; s < mimic::kIdentityCount + mimic::kFacsCount; ++s) {
        Shape sh;
        const auto len = r.get<std::uint8_t>();
        sh.name.resize(len);
        r.read(sh.name.data(), len);
        sh.scale = r.get<float>();
        const auto n = r.get<std::uint32_t>();
        sh.idx.resize(n);
        sh.d.resize(n);
        r.read(sh.idx.data(), n);
        r.read(sh.d.data(), n);
        for (const std::uint32_t i : sh.idx)
            if (i >= a.np) throw std::runtime_error("mimic asset: bad shape index");
        a.shapes.push_back(std::move(sh));
    }
    const auto read_shape = [&](Shape& sh) {
        const auto len = r.get<std::uint8_t>();
        sh.name.resize(len);
        r.read(sh.name.data(), len);
    };
    if (r.get<std::uint32_t>() != mimic::kProportionCount) throw std::runtime_error("mimic asset: bad proportion count");
    a.props.resize(mimic::kProportionCount);
    for (Proportion& pr : a.props) {
        read_shape(pr.shape);
        pr.min = r.get<float>();
        pr.max = r.get<float>();
        pr.shape.scale = r.get<float>();
        const auto n = r.get<std::uint32_t>();
        pr.shape.idx.resize(n);
        pr.shape.d.resize(n);
        r.read(pr.shape.idx.data(), n);
        r.read(pr.shape.d.data(), n);
        for (const std::uint32_t i : pr.shape.idx)
            if (i >= a.np) throw std::runtime_error("mimic asset: bad proportion index");
        std::vector<float> jd(std::size_t(kLayoutJoints) * 3);
        r.read(jd.data(), jd.size());
        for (int j = 0; j < kLayoutJoints; ++j)
            pr.joint[std::size_t(j)] = Vec3{jd[3 * std::size_t(j)], jd[3 * std::size_t(j) + 1], jd[3 * std::size_t(j) + 2]};
        if (!(pr.min <= 0.0f && pr.max >= 0.0f)) throw std::runtime_error("mimic asset: bad proportion range");
    }
    for (auto& hw : a.hand_w) {
        std::vector<std::uint8_t> b(a.np);
        r.read(b.data(), a.np);
        hw.resize(a.np);
        for (std::uint32_t i = 0; i < a.np; ++i) hw[i] = float(b[i]) / 255.0f;
    }
    for (std::size_t side = 0; side < 2; ++side) {
        const auto n = r.get<std::uint32_t>();
        a.hand_e_idx[side].resize(n);
        r.read(a.hand_e_idx[side].data(), n);
        for (const std::uint32_t i : a.hand_e_idx[side])
            if (i >= a.np) throw std::runtime_error("mimic asset: bad hand residual index");
        std::vector<float> e(std::size_t(n) * 3);
        r.read(e.data(), e.size());
        a.hand_e[side].resize(n);
        for (std::uint32_t i = 0; i < n; ++i) a.hand_e[side][i] = Vec3{e[3 * i], e[3 * i + 1], e[3 * i + 2]};
    }
    r.read(magic, 4);
    if (std::memcmp(magic, "GMIE", 4) != 0 || r.left() != 0) throw std::runtime_error("mimic asset: bad trailer");

    a.genital = genitals;
    refine_extremities(a, genitals);
    carve_nostrils(a);

    a.first_render.assign(a.np, ~0u);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pr, pt;
    pr.reserve(a.nr);
    for (std::uint32_t v = 0; v < a.nr; ++v) {
        if (a.first_render[a.map[v]] == ~0u) a.first_render[a.map[v]] = v;
        pr.emplace_back(a.map[v], v);
    }
    csr(a.np, pr, a.render_start, a.render_of);
    pt.reserve(a.tri.size());
    for (std::uint32_t t = 0; t < a.nt; ++t)
        for (int e = 0; e < 3; ++e) pt.emplace_back(a.map[a.tri[3 * t + std::uint32_t(e)]], t);
    csr(a.np, pt, a.tri_start, a.tri_of);
    {
        // ADR-0724: smooth_chest_facets' band and weights, fixed on the template (so the smoothing is
        // the same linear operator on every body and the measurement solve stays linear), with each
        // position's one ring.
        Vec3 J[3]{};
        const int ids[3] = {layout_index("Hips"), layout_index("Neck"), layout_index("Spine")};
        for (int j = 0; j < 3; ++j) {
            if (ids[j] < 0) continue;
            const Regressor& g = a.reg[std::size_t(ids[j])];
            for (std::size_t n = 0; n < g.idx.size(); ++n) J[j] = J[j] + a.pos[g.idx[n]] * g.w[n];
        }
        a.chest_ring_start.push_back(0);
        for (std::uint32_t p = 0; p < a.np && ids[0] >= 0 && ids[1] >= 0 && ids[2] >= 0; ++p) {
            const Vec3 q = a.pos[p];
            const float down = J[1].y - q.y;
            const auto smooth = [](float x) {
                x = std::clamp(x, 0.0f, 1.0f);
                return x * x * (3.0f - 2.0f * x);
            };
            const float w = smooth((down - 0.04f) / 0.03f) * smooth((0.31f - down) / 0.03f) *
                            smooth((0.15f - std::abs(q.x - J[0].x)) / 0.03f) * smooth((q.z - J[2].z) / 0.03f);
            if (w <= 0.0f) continue;
            a.chest_ids.push_back(p);
            a.chest_w.push_back(w);
            const std::size_t first = a.chest_ring.size();
            for (std::uint32_t e = a.tri_start[p]; e < a.tri_start[p + 1]; ++e)
                for (std::uint32_t k = 0; k < 3; ++k) {
                    const std::uint32_t v = a.map[a.tri[3 * a.tri_of[e] + k]];
                    if (v != p && std::find(a.chest_ring.begin() + std::ptrdiff_t(first), a.chest_ring.end(), v) == a.chest_ring.end())
                        a.chest_ring.push_back(v);
                }
            a.chest_ring_start.push_back(std::uint32_t(a.chest_ring.size()));
        }
    }
    if (genitals) {
        // ADR-0790: the genital region's coordinates on the refined template, and its one rings.
        const int ids[3] = {layout_index("Hips"), layout_index("UpperLeg.L"), layout_index("UpperLeg.R")};
        Vec3 J[3]{};
        for (int j = 0; j < 3; ++j) {
            if (ids[j] < 0) continue;
            const Regressor& g = a.reg[std::size_t(ids[j])];
            for (std::size_t n = 0; n < g.idx.size(); ++n) J[j] = J[j] + a.pos[g.idx[n]] * g.w[n];
        }
        std::vector<std::uint32_t> welded(a.tri.size());
        for (std::size_t i = 0; i < a.tri.size(); ++i) welded[i] = a.map[a.tri[i]];
        const detail::PelvicCurve curve = ids[0] >= 0 ? detail::pelvic_curve(a.pos, welded, J[0]) : detail::PelvicCurve{};
        a.gen_hip_span = math::length(J[1] - J[2]);
        a.gen_of.assign(a.np, ~0u);
        a.gen_ring_start.push_back(0);
        for (std::uint32_t p = 0; p < a.np && curve.ok; ++p) {
            const Vec3 q = a.pos[p];
            if (q.y > J[0].y || std::fabs(q.x - J[0].x) > 0.07f) continue;
            const detail::CurveCoord cc = detail::curve_coord(curve, q.y, q.z);
            const float u = detail::surface_u((q.x - J[0].x) * 1000.0f, cc.d);
            const float w = detail::genital_region_weight(cc.s, u, cc.d);
            if (w <= 0.0f) continue;
            a.gen_of[p] = std::uint32_t(a.gen_ids.size());
            a.gen_ids.push_back(p);
            a.gen_su.push_back({cc.s, u});
            a.gen_w.push_back(w);
            const std::size_t first = a.gen_ring.size();
            for (std::uint32_t e = a.tri_start[p]; e < a.tri_start[p + 1]; ++e)
                for (std::uint32_t k = 0; k < 3; ++k) {
                    const std::uint32_t v = a.map[a.tri[3 * a.tri_of[e] + k]];
                    if (v != p && std::find(a.gen_ring.begin() + std::ptrdiff_t(first), a.gen_ring.end(), v) == a.gen_ring.end())
                        a.gen_ring.push_back(v);
                }
            a.gen_ring_start.push_back(std::uint32_t(a.gen_ring.size()));
        }
    }
    float ymin = kInf, ymax = -kInf;
    for (const Vec3& p : a.pos) {
        ymin = std::min(ymin, p.y);
        ymax = std::max(ymax, p.y);
    }
    a.rest_height = ymax - ymin;
    return a;
}

// ADR-0790: the default template, or the variant with the refined groin (loaded on first use, so
// bodies without genitals never pay for its vertices).
const Asset& asset(bool genitals = false) {
    if (genitals) {
        static const Asset g = load(true);
        return g;
    }
    static const Asset a = load(false);
    return a;
}
// The template a generated body was built on.
const Asset& asset_of(const Body& body) { return asset(body.genitals.ok); }

// Starter M rest skeleton (world), the reference the socket offsets were authored against.
struct StarterRig {
    std::array<Vec3, kLayoutJoints> p;
    std::array<Quat, kLayoutJoints> q;
};
const StarterRig& starter() {
    static const StarterRig s = [] {
        StarterRig r;
        for (int j = 0; j < kLayoutJoints; ++j) {
            const LayoutJoint& L = kLayout[j];
            const Quat lq{L.r[0], L.r[1], L.r[2], L.r[3]};
            const Vec3 t{L.t_m[0], L.t_m[1], L.t_m[2]};
            if (L.parent < 0) {
                r.q[std::size_t(j)] = lq;
                r.p[std::size_t(j)] = t;
            } else {
                r.q[std::size_t(j)] = math::normalize(r.q[std::size_t(L.parent)] * lq);
                r.p[std::size_t(j)] = r.p[std::size_t(L.parent)] + r.q[std::size_t(L.parent)].rotate(t);
            }
        }
        return r;
    }();
    return s;
}

int layout_index(std::string_view name) {
    for (int j = 0; j < kLayoutJoints; ++j)
        if (name == kLayout[j].name) return j;
    return -1;
}

float len(Vec3 v) { return std::sqrt(math::dot(v, v)); }

// Normals of the welded surface `wp` (one per position), area weighted.
void position_normals(const Asset& A, const std::vector<Vec3>& wp, std::vector<Vec3>& n) {
    n.assign(A.np, Vec3{0, 0, 0});
    for (std::uint32_t t = 0; t < A.nt; ++t) {
        const std::uint32_t a = A.map[A.tri[3 * t]], b = A.map[A.tri[3 * t + 1]], c = A.map[A.tri[3 * t + 2]];
        const Vec3 f = math::cross(wp[b] - wp[a], wp[c] - wp[a]);
        n[a] = n[a] + f;
        n[b] = n[b] + f;
        n[c] = n[c] + f;
    }
    for (Vec3& v : n) {
        const float l = len(v);
        v = l > 1e-12f ? v * (1.0f / l) : Vec3{0, 1, 0};
    }
}

struct Term {
    int shape;
    float w;
};

// One expression for `body` from a weighted sum of FACS shapes.
// ADR-0681: per welded position, the factor a scaled head applies there (empty when unscaled), so
// expression deltas scale with the head.
std::vector<float> head_factors(const Body& body) {
    std::vector<float> head_k;
    if (body.head_scale == 1.0f) return head_k;
    const Asset& A = asset_of(body);
    std::vector<char> in(body.joints.size(), 0);
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        in[j] = body.joints[j].name == "Head" || (body.joints[j].parent >= 0 && in[std::size_t(body.joints[j].parent)]);
    head_k.assign(A.np, 1.0f);
    for (std::uint32_t p = 0; p < A.np; ++p) {
        if (A.render_start[p] == A.render_start[p + 1]) continue;
        const std::uint32_t v = A.render_of[A.render_start[p]];
        float w = 0;
        for (std::size_t i = 0; i < kSkinInfluences; ++i)
            if (body.skin_weights[v][i] > 0.0f && in[body.skin_joints[v][i]]) w += body.skin_weights[v][i];
        head_k[p] = 1.0f + (body.head_scale - 1.0f) * std::min(w, 1.0f);
    }
    return head_k;
}

// head_k (empty, or one per welded position) scales the deltas with the head (ADR-0681).
Expression finish_expression(const Body& body, std::string_view name, std::vector<std::uint32_t>& moved, std::vector<Vec3>& dp,
                             std::vector<char>& touched, std::vector<Vec3>& wp);

Expression make_expression(const Body& body, std::string_view name, std::span<const Term> terms, std::vector<Vec3>& dp,
                           std::vector<char>& touched, std::vector<Vec3>& wp, std::span<const float> head_k = {}) {
    const Asset& A = asset_of(body);
    const float s = body.model_scale;
    std::vector<std::uint32_t> moved;
    for (const Term& t : terms) {
        const Shape& sh = A.shapes[std::size_t(t.shape)];
        const float k = sh.scale * t.w * s;
        for (std::size_t i = 0; i < sh.idx.size(); ++i) {
            const std::uint32_t p = sh.idx[i];
            if (!touched[p]) {
                touched[p] = 1;
                moved.push_back(p);
            }
            dp[p] = dp[p] + Vec3{float(sh.d[i][0]), float(sh.d[i][1]), float(sh.d[i][2])} * (head_k.empty() ? k : k * head_k[p]);
        }
    }
    return finish_expression(body, name, moved, dp, touched, wp);
}

// Expression from offsets already accumulated in dp over `moved` (touched set): the render-vertex
// rows with position and normal deltas; restores the scratch arrays.
Expression finish_expression(const Body& body, std::string_view name, std::vector<std::uint32_t>& moved, std::vector<Vec3>& dp,
                             std::vector<char>& touched, std::vector<Vec3>& wp) {
    const Asset& A = asset_of(body);
    // Positions whose normal can change: every vertex of a triangle touching a moved position,
    // each once. Neither list needs sorting: every row is computed on its own and the rows are
    // sorted by render vertex below (sorting the two lists was a quarter of expressions()).
    std::vector<std::uint32_t> affected;
    std::vector<char> seen(A.np, 0);
    for (const std::uint32_t p : moved)
        for (std::uint32_t k = A.tri_start[p]; k < A.tri_start[p + 1]; ++k)
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t q = A.map[A.tri[3 * A.tri_of[k] + std::uint32_t(e)]];
                if (!seen[q]) seen[q] = 1, affected.push_back(q);
            }
    // Saved, not subtracted back afterwards: wp + dp - dp is not wp in floating point, and the drift
    // let one expression's rows depend on which expressions were built before it.
    std::vector<Vec3> rest(moved.size());
    for (std::size_t i = 0; i < moved.size(); ++i) rest[i] = wp[moved[i]], wp[moved[i]] = wp[moved[i]] + dp[moved[i]];

    Expression e;
    e.name = name;
    struct Row {
        std::uint32_t v;
        Vec3 dp, dn;
    };
    std::vector<Row> rows;
    for (const std::uint32_t p : affected) {
        Vec3 acc{0, 0, 0};
        for (std::uint32_t k = A.tri_start[p]; k < A.tri_start[p + 1]; ++k) {
            const std::uint32_t t = A.tri_of[k];
            const std::uint32_t a = A.map[A.tri[3 * t]], b = A.map[A.tri[3 * t + 1]], c = A.map[A.tri[3 * t + 2]];
            acc = acc + math::cross(wp[b] - wp[a], wp[c] - wp[a]);
        }
        const float l = len(acc);
        const Vec3 nn = l > 1e-12f ? acc * (1.0f / l) : Vec3{0, 1, 0};
        for (std::uint32_t k = A.render_start[p]; k < A.render_start[p + 1]; ++k) {
            const std::uint32_t v = A.render_of[k];
            const Vec3 dn = nn - body.normals[v];
            const Vec3 d = touched[p] ? dp[p] : Vec3{0, 0, 0};
            if (!touched[p] && std::fabs(dn.x) + std::fabs(dn.y) + std::fabs(dn.z) < 1e-4f) continue;
            rows.push_back({v, d, dn});
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.v < b.v; });
    e.indices.reserve(rows.size());
    for (const Row& r : rows) {
        e.indices.push_back(r.v);
        e.position_deltas.push_back(r.dp);
        e.normal_deltas.push_back(r.dn);
    }
    // Restore scratch.
    for (std::size_t i = 0; i < moved.size(); ++i) {
        const std::uint32_t p = moved[i];
        wp[p] = rest[i];
        dp[p] = Vec3{0, 0, 0};
        touched[p] = 0;
    }
    return e;
}

std::vector<Vec3> welded_positions(const Body& body) {
    const Asset& A = asset_of(body);
    std::vector<Vec3> wp(A.np);
    for (std::uint32_t p = 0; p < A.np; ++p) wp[p] = body.positions[A.first_render[p]];
    return wp;
}

bool compatible(const Body& body) {
    const Asset& A = asset_of(body);
    return body.model == Model::Mimic && body.subdivision == 0 && body.positions.size() >= A.nr && body.normals.size() == body.positions.size();
}

// ---------------------------------------------------------------------------------------------
// Eyes (ADR-0611). MHR closes each eye opening with a flat cover of bridge triangles skinned to
// the head. MIMIC removes the cover, closes the rim with a socket (a sac tucked behind the lids
// and around the eyeball) and adds a Gamut-authored procedural eyeball skinned to Eye.L/Eye.R:
// a sclera sphere opened at the limbus, an iris disc with a pupil, and a closed corneal lens.
// Everything is generated here; no third-party eye mesh is used.

Vec3 unit(Vec3 v) {
    const float l = len(v);
    return l > 1e-12f ? v * (1.0f / l) : Vec3{0, 0, 1};
}

// Topology of the two eye openings, found once on the mean body.
struct EyeRig {
    std::vector<char> cover;                  // per triangle of A.tri: 1 = part of an eye cover
    std::array<std::vector<std::uint32_t>, 2> rim; // ordered render vertices, in the cover's edge direction
    bool ok{false};
};

constexpr int kSocketRings = 6;      // rings behind the tuck ring
constexpr int kSeg = 32;             // eyeball segments around the gaze axis
constexpr int kScleraRings = 14;     // sclera rings from the limbus to the back pole (excluding the pole)
constexpr int kIrisRings = 9;        // iris rings from the limbus to the pupil margin (inclusive, ADR-1509)
constexpr int kPupilRings = 4;       // pupil rings: the margin's back edge, then the lens surface (ADR-1509)
constexpr int kCorneaRings = 8;      // corneal cap rings from the rim to the apex (excluding the apex)
constexpr float kTuck = 0.0004f;     // socket clearance over the eye surface (m)
constexpr float kLidGap = 0.0003f;   // lid clearance over the eye surface after conformance (m)
constexpr float kLidFit = 0.0030f;   // largest inward move of the lid margin onto the eyeball (m, at unit scale)
constexpr float kAhead = 0.0012f;    // eyeball centre in front of the Eye joint (the rotation pivot), at unit scale
constexpr float kGaze = 0.5236f;     // lids clear the eye anywhere within this gaze cone (30 degrees)
constexpr float kEyeSizeStep = 0.08f; // FaceShape::EyeSize at +1 scales the eye region and eyeball by 8 % (ADR-0636)
constexpr float kEyeScaleStep = 0.20f; // FaceShape::EyeScale at +1: 20 % (ADR-0686)

int eye_joint(int side) {
    static const int j[2] = {layout_index("Eye.L"), layout_index("Eye.R")};
    return j[side];
}

struct EyeShape { // in the eye's frame: centre c, gaze axis f (rest +z), all lengths in metres
    Vec3 c, f;
    Vec3 pivot;       // the Eye joint; the eye rotates about it, c = pivot + f * ahead
    float ahead;
    float r;          // sclera radius
    float limbus;     // limbus (iris) radius
    float iris_z;     // iris plane along f
    float pupil;      // pupil radius
    float lens_back;  // corneal lens back plane along f
    float lens_rim;   // corneal lens rim radius
    float cornea_r;   // corneal cap sphere radius
    float cornea_z;   // corneal sphere centre along f
};

EyeShape eye_shape(Vec3 pivot, float ahead, float r) {
    EyeShape e{};
    e.f = Vec3{0, 0, 1};
    e.pivot = pivot;
    e.ahead = ahead;
    e.c = pivot + e.f * ahead;
    e.r = r;
    e.limbus = 0.49f * r; // 5.9 mm at 12 mm
    e.iris_z = std::sqrt(r * r - e.limbus * e.limbus);
    e.pupil = 0.33f * e.limbus;
    e.lens_back = e.iris_z + 0.02f * r;
    e.lens_rim = e.limbus * 0.995f;
    e.cornea_r = 0.65f * r; // 7.8 mm at 12 mm
    e.cornea_z = e.lens_back - std::sqrt(e.cornea_r * e.cornea_r - e.lens_rim * e.lens_rim);
    return e;
}

// Distance from the centre to the eye's outer surface (sclera or cornea) along unit direction u,
// for an eye gazing along `f`.
float eye_extent(const EyeShape& e, Vec3 u, Vec3 f) {
    const float uf = math::dot(u, f);
    float t = e.r;
    // Corneal sphere centred at f * cornea_z: |u t - f z|^2 = R^2.
    const float b = uf * e.cornea_z;
    const float disc = b * b - (e.cornea_z * e.cornea_z - e.cornea_r * e.cornea_r);
    if (disc >= 0) {
        const float tc = b + std::sqrt(disc);
        if (tc * uf >= e.lens_back) t = std::max(t, tc);
    }
    return t;
}

// The mean body the rigs are built on, on the default template or the ADR-0790 variant.
mimic::Params rig_params(bool genitals) {
    mimic::Params p;
    if (genitals) p.genitals.vulva = 1.0f;
    return p;
}
const EyeRig& eye_rig(bool genitals = false);
const detail::MouthRim& mouth_rig(bool genitals = false);

// Socket ring k (0 = the tuck ring on the eye surface) for the rim points `m`, in loop order.
// Ring 0 sits on the eye surface straight behind each rim point; the deeper rings sweep back to
// ~160 degrees from the gaze axis while their azimuths blend to an even spacing, so the rings
// never fold where neighbouring rim points share an azimuth (the canthi).
std::vector<Vec3> socket_ring(const EyeShape& e, const std::vector<Vec3>& m, int k) {
    const std::size_t n = m.size();
    std::vector<Vec3> out(n);
    const Vec3 ex{1, 0, 0}, ey{0, 1, 0};
    std::vector<float> az(n), th(n);
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 u = unit(m[i] - e.c);
        th[i] = std::acos(std::clamp(math::dot(u, e.f), -1.0f, 1.0f));
        az[i] = std::atan2(math::dot(u, ey), math::dot(u, ex));
        if (i) {
            while (az[i] - az[i - 1] > 3.14159265f) az[i] -= 6.2831853f;
            while (az[i] - az[i - 1] < -3.14159265f) az[i] += 6.2831853f;
        }
        if (k == 0) { // on the eye surface, and always 0.25 mm behind its rim point (no zero-length wall)
            const float t = eye_extent(e, u, e.f), d = len(m[i] - e.c);
            out[i] = e.c + u * std::max(t + 0.05f * kTuck, std::min(t + kTuck, d - 0.00025f));
        }
    }
    if (k == 0) return out;
    const float total = az[n - 1] > az[0] ? 6.2831853f : -6.2831853f; // the loop winds once around the axis
    const float t = float(k) / float(kSocketRings), th1 = 2.8f;
    for (std::size_t i = 0; i < n; ++i) {
        const float even = az[0] + total * float(i) / float(n);
        const float a = az[i] + (even - az[i]) * std::min(1.0f, 2.0f * t);
        const float thk = th[i] + (th1 - th[i]) * t;
        const Vec3 d = e.f * std::cos(thk) + (ex * std::cos(a) + ey * std::sin(a)) * std::sin(thk);
        out[i] = e.c + d * (eye_extent(e, d, e.f) + kTuck + 0.0008f);
    }
    return out;
}
Vec3 socket_pole(const EyeShape& e) { return e.c - e.f * (e.r + kTuck + 0.0008f); }

struct EyeLayout {
    std::uint32_t socket{0}, ball{0}, end{0}; // vertex offsets per eye
};

// Vertices appended per eye: socket rings and pole, then the eyeball (sclera rings + back pole,
// iris rings sharing the limbus, pupil centre, cornea cap rings + apex, lens back rim + centre).
std::uint32_t socket_vertex_count(std::size_t nrim) { return std::uint32_t(nrim) * (kSocketRings + 1) + 1; }
constexpr std::uint32_t kBallVertices =
    kSeg * (kScleraRings + 1) + 1 + kSeg * kIrisRings + kSeg * kPupilRings + 1 + kSeg * (kCorneaRings + 1) + 1 + kSeg + 1;

// Iris relief (ADR-1509), in mm at a 12 mm eye (scaled by r / 12 mm): ring positions from the
// limbus (0) to the pupil margin (1) and their height along the gaze axis over the limbus plane.
// The iris root inserts behind the scleral spur, so the periphery lies about 0.45 mm deep (the
// shadowed "limbal" gutter seen through the cornea); the stroma rises over the ciliary zone to the
// collarette, about a third of the way out from the pupil, which stands as a low ridge; the
// pupillary zone then bows forward over the lens, so the margin sits about 0.5 mm in front of the
// root, just behind the corneal lens's back plane (Gray's Anatomy, 41st ed., ch. 42; anterior segment OCT shows the same convex
// profile). The pupil is an opening, not a painted disc: its margin turns back 0.3 mm (the
// pigment ruff) onto the anterior lens capsule, a dome of about 10 mm radius.
constexpr float kIrisT[kIrisRings] = {0.04f, 0.15f, 0.30f, 0.45f, 0.58f, 0.66f, 0.74f, 0.87f, 1.0f};
constexpr float kIrisZ[kIrisRings] = {-0.45f, -0.42f, -0.34f, -0.24f, -0.13f, -0.05f, -0.07f, -0.01f, 0.05f};
constexpr float kPupilRho[kPupilRings] = {0.96f, 0.80f, 0.55f, 0.28f}; // of the pupil radius
constexpr float kPupilBack = -0.30f;  // mm behind the margin where the ruff meets the lens
constexpr float kLensRadius = 10.0f;  // mm, anterior lens surface

const EyeRig& eye_rig(bool genitals) {
    const auto build = [](bool g) {
        const Body mean = detail::mimic_generate_skin(rig_params(g));
        const Asset& A = asset(g);
        EyeRig R;
        R.cover.assign(A.nt, 0);
        std::vector<Vec3> P(A.np);
        for (std::uint32_t v = 0; v < A.nr; ++v) P[A.map[v]] = mean.positions[v];
        const auto W = [&](std::uint32_t t, int k) { return A.map[A.tri[3 * t + std::uint32_t(k)]]; };
        // Welded edge -> triangles.
        std::vector<std::pair<std::uint64_t, std::uint32_t>> edges;
        edges.reserve(std::size_t(A.nt) * 3);
        for (std::uint32_t t = 0; t < A.nt; ++t)
            for (int k = 0; k < 3; ++k) {
                const std::uint64_t a = W(t, k), b = W(t, (k + 1) % 3);
                edges.push_back({std::min(a, b) << 32 | std::max(a, b), t});
            }
        std::sort(edges.begin(), edges.end());
        const auto other = [&](std::uint32_t t, std::uint64_t key) -> std::int64_t {
            auto it = std::lower_bound(edges.begin(), edges.end(), std::pair<std::uint64_t, std::uint32_t>{key, 0});
            std::int64_t o = -1;
            int n = 0;
            for (; it != edges.end() && it->first == key; ++it, ++n)
                if (it->second != t) o = it->second;
            return n == 2 ? o : -1;
        };
        for (int side = 0; side < 2; ++side) {
            const Vec3 e = mean.joints[std::size_t(eye_joint(side))].world_position;
            const float s = mean.model_scale;
            // Candidate seeds near the eye axis, front-most first; the cover is the first whose flood
            // (across long, mostly vertical shared edges: the cover's bridges) closes a simple loop.
            std::vector<std::pair<float, std::uint32_t>> cand;
            for (std::uint32_t t = 0; t < A.nt; ++t) {
                const Vec3 c = (P[W(t, 0)] + P[W(t, 1)] + P[W(t, 2)]) * (1.0f / 3.0f);
                if (std::hypot(c.x - e.x, c.y - e.y) < 0.004f * s) cand.push_back({-c.z, t});
            }
            std::sort(cand.begin(), cand.end());
            std::vector<std::uint32_t> sel, loop;
            std::vector<char> in(A.nt, 0);
            const auto flood = [&](std::uint32_t seed) -> bool {
                for (const std::uint32_t t : sel) in[t] = 0;
                sel.assign(1, seed);
                loop.clear();
                in[seed] = 1;
                std::vector<std::uint32_t> stack{seed};
                while (!stack.empty()) {
                    const std::uint32_t t = stack.back();
                    stack.pop_back();
                    for (int k = 0; k < 3; ++k) {
                        const std::uint64_t a = W(t, k), b = W(t, (k + 1) % 3);
                        const Vec3 d = P[a] - P[b];
                        if (len(d) <= 0.001f * s || std::fabs(d.y) <= 0.8f * std::fabs(d.x)) continue;
                        const std::int64_t o = other(t, std::min(a, b) << 32 | std::max(a, b));
                        if (o < 0 || in[std::size_t(o)]) continue;
                        in[std::size_t(o)] = 1;
                        sel.push_back(std::uint32_t(o));
                        stack.push_back(std::uint32_t(o));
                        if (sel.size() > 200) return false;
                    }
                }
                if (sel.size() < 12) return false;
                // Boundary: directed cover edges whose reverse is not in the cover.
                std::vector<std::uint64_t> dir;
                for (const std::uint32_t t : sel)
                    for (int k = 0; k < 3; ++k) dir.push_back(std::uint64_t(W(t, k)) << 32 | W(t, (k + 1) % 3));
                std::sort(dir.begin(), dir.end());
                std::vector<std::pair<std::uint32_t, std::uint32_t>> next;
                for (const std::uint64_t d : dir) {
                    const std::uint64_t rev = (d & 0xffffffffu) << 32 | d >> 32;
                    if (!std::binary_search(dir.begin(), dir.end(), rev)) next.push_back({std::uint32_t(d >> 32), std::uint32_t(d)});
                }
                std::sort(next.begin(), next.end());
                for (std::size_t i = 1; i < next.size(); ++i)
                    if (next[i].first == next[i - 1].first) return false; // not a simple loop
                if (next.empty()) return false;
                loop.push_back(next[0].first);
                for (std::size_t guard = 0; guard < next.size(); ++guard) {
                    const auto it = std::lower_bound(next.begin(), next.end(), std::pair<std::uint32_t, std::uint32_t>{loop.back(), 0});
                    if (it == next.end() || it->first != loop.back()) return false;
                    if (it->second == loop.front()) break;
                    loop.push_back(it->second);
                }
                // A disc: one simple boundary loop and Euler characteristic V - E + F = 1.
                std::vector<std::uint32_t> vs;
                for (const std::uint32_t t : sel)
                    for (int k = 0; k < 3; ++k) vs.push_back(W(t, k));
                std::sort(vs.begin(), vs.end());
                vs.erase(std::unique(vs.begin(), vs.end()), vs.end());
                const std::size_t edges_used = (sel.size() * 3 + next.size()) / 2;
                return loop.size() == next.size() && vs.size() + sel.size() == edges_used + 1;
            };
            bool found = false;
            for (const auto& [_, t] : cand)
                if ((found = flood(t))) break;
            if (!found) return R;
            for (const std::uint32_t t : sel) R.cover[t] = 1;
            for (const std::uint32_t p : loop) R.rim[std::size_t(side)].push_back(A.first_render[p]);
        }
        R.ok = true;
        return R;
    };
    if (genitals) {
        static const EyeRig rig = build(true);
        return rig;
    }
    static const EyeRig rig = build(false);
    return rig;
}

// The mouth cover (ADR-0612): on the mean body, jawDrop stretches the bridge triangles that seal
// the lips by far the most. Flood from the most stretched triangle near the midline across
// stretched welded edges; the selection must be a disc whose boundary is one simple loop.
const detail::MouthRim& mouth_rig(bool genitals) {
    const auto build = [](bool g) {
        const Body mean = detail::mimic_generate_skin(rig_params(g));
        const Asset& A = asset(g);
        detail::MouthRim R;
        R.cover.assign(A.nt, 0);
        const std::vector<Expression> fx = mimic::facs(mean);
        const Expression* drop = nullptr;
        for (const Expression& x : fx)
            if (x.name == "jawDrop") drop = &x;
        if (!drop) return R;
        std::vector<Vec3> P(A.np), Q;
        for (std::uint32_t v = 0; v < A.nr; ++v) P[A.map[v]] = mean.positions[v];
        Q = P;
        for (std::size_t k = 0; k < drop->indices.size(); ++k) {
            const std::uint32_t v = drop->indices[k];
            if (v < A.nr) Q[A.map[v]] = mean.positions[v] + drop->position_deltas[k];
        }
        const float s = mean.model_scale;
        const auto W = [&](std::uint32_t t, int k) { return A.map[A.tri[3 * t + std::uint32_t(k)]]; };
        const auto stretch = [&](std::uint32_t a, std::uint32_t b) { return len(Q[a] - Q[b]) / std::max(len(P[a] - P[b]), 1e-9f); };
        const Vec3 head = mean.joints[std::size_t(layout_index("Head"))].world_position;
        std::int64_t seed = -1;
        float best = 0;
        for (std::uint32_t t = 0; t < A.nt; ++t) {
            const Vec3 c = (P[W(t, 0)] + P[W(t, 1)] + P[W(t, 2)]) * (1.0f / 3.0f);
            if (std::fabs(c.x) > 0.004f * s || c.z < head.z) continue;
            const float st = std::max({stretch(W(t, 0), W(t, 1)), stretch(W(t, 1), W(t, 2)), stretch(W(t, 2), W(t, 0))});
            if (st > best) best = st, seed = t;
        }
        if (seed < 0 || best < 4.0f) return R;
        std::vector<std::pair<std::uint64_t, std::uint32_t>> edges;
        for (std::uint32_t t = 0; t < A.nt; ++t)
            for (int k = 0; k < 3; ++k) {
                const std::uint64_t a = W(t, k), b = W(t, (k + 1) % 3);
                edges.push_back({std::min(a, b) << 32 | std::max(a, b), t});
            }
        std::sort(edges.begin(), edges.end());
        std::vector<std::uint32_t> sel{std::uint32_t(seed)};
        std::vector<char>& in = R.cover;
        in[std::size_t(seed)] = 1;
        for (std::size_t q = 0; q < sel.size() && sel.size() < 400; ++q)
            for (int k = 0; k < 3; ++k) {
                const std::uint64_t a = W(sel[q], k), b = W(sel[q], (k + 1) % 3);
                if (stretch(std::uint32_t(a), std::uint32_t(b)) < 2.0f) continue;
                const std::uint64_t key = std::min(a, b) << 32 | std::max(a, b);
                for (auto it = std::lower_bound(edges.begin(), edges.end(), std::pair<std::uint64_t, std::uint32_t>{key, 0}); it != edges.end() && it->first == key; ++it)
                    if (!in[it->second]) in[it->second] = 1, sel.push_back(it->second);
            }
        const auto fail = [&] {
            std::fill(R.cover.begin(), R.cover.end(), char{0});
            return R;
        };
        if (sel.size() < 12 || sel.size() >= 400) return fail();
        std::vector<std::uint64_t> dir;
        for (const std::uint32_t t : sel)
            for (int k = 0; k < 3; ++k) dir.push_back(std::uint64_t(W(t, k)) << 32 | W(t, (k + 1) % 3));
        std::sort(dir.begin(), dir.end());
        std::vector<std::pair<std::uint32_t, std::uint32_t>> next;
        for (const std::uint64_t d : dir)
            if (!std::binary_search(dir.begin(), dir.end(), (d & 0xffffffffu) << 32 | d >> 32)) next.push_back({std::uint32_t(d >> 32), std::uint32_t(d)});
        std::sort(next.begin(), next.end());
        for (std::size_t i = 1; i < next.size(); ++i)
            if (next[i].first == next[i - 1].first) return fail();
        if (next.empty()) return fail();
        std::vector<std::uint32_t> loop{next[0].first};
        for (std::size_t guard = 0; guard < next.size(); ++guard) {
            const auto it = std::lower_bound(next.begin(), next.end(), std::pair<std::uint32_t, std::uint32_t>{loop.back(), 0});
            if (it == next.end() || it->first != loop.back()) return fail();
            if (it->second == loop.front()) break;
            loop.push_back(it->second);
        }
        std::vector<std::uint32_t> vs;
        for (const std::uint32_t t : sel)
            for (int k = 0; k < 3; ++k) vs.push_back(W(t, k));
        std::sort(vs.begin(), vs.end());
        vs.erase(std::unique(vs.begin(), vs.end()), vs.end());
        if (loop.size() != next.size() || vs.size() + sel.size() != (sel.size() * 3 + next.size()) / 2 + 1) return fail();
        float maxdrop = 0;
        for (const std::uint32_t p : loop) maxdrop = std::max(maxdrop, P[p].y - Q[p].y);
        if (maxdrop <= 0) return fail();
        for (const std::uint32_t p : loop) {
            R.rim.push_back(A.first_render[p]);
            const float t = std::clamp(((P[p].y - Q[p].y) / maxdrop - 0.35f) / 0.3f, 0.0f, 1.0f);
            R.lower.push_back(t * t * (3 - 2 * t));
        }
        R.ok = true;
        return R;
    };
    if (genitals) {
        static const detail::MouthRim rig = build(true);
        return rig;
    }
    static const detail::MouthRim rig = build(false);
    return rig;
}

// The eye shape of a body that has eyes, from its geometry (the sclera back pole fixes r).
EyeShape body_eye(const Body& body, int side, const EyeRig& R, std::uint32_t* socket_first = nullptr) {
    const Asset& A = asset_of(body);
    std::uint32_t at = A.nr;
    for (int s = 0; s < side; ++s) at += socket_vertex_count(R.rim[std::size_t(s)].size()) + kBallVertices;
    if (socket_first) *socket_first = at;
    // From the sclera: the limbus ring centre L0 = c + f r cos(phi_l), the back pole = c - f r.
    const std::uint32_t ball = at + socket_vertex_count(R.rim[std::size_t(side)].size());
    Vec3 l0{0, 0, 0};
    for (int i = 0; i < kSeg; ++i) l0 = l0 + body.positions[ball + std::uint32_t(i)];
    l0 = l0 * (1.0f / float(kSeg));
    const Vec3 pole = body.positions[ball + kSeg * (kScleraRings + 1)];
    const float r = len(l0 - pole) / (1.0f + std::sqrt(1.0f - 0.49f * 0.49f));
    const Vec3 pivot = body.joints[std::size_t(eye_joint(side))].world_position;
    const Vec3 c = pole + Vec3{0, 0, 1} * r;
    return eye_shape(pivot, len(c - pivot), r);
}

bool has_eyes(const Body& body) {
    return !body.parts.empty() && body.parts.size() > 1 && body.parts[1].name == "eye_socket";
}

bool conform(const EyeShape& e, Vec3& p, float gap);

// Lid edge spreading (ADR-0651, foundation D10): the lid fit and the conformance press the margin
// and the rows behind it onto the same patch of the eye surface, leaving lid edges of 0.1-0.2 mm
// and needle triangles along the lid. Each lid edge shorter than kSpreadEdge pushes its two ends
// apart along itself, in the plane tangent to the eye, by a share of the shortfall; the ends are
// then conformed again, so they only spread over the surface they already rest on. The push is a
// continuous function of the geometry (no thresholds on angles or accept tests), so the eye-region
// shapes still carry the lids as one piece.
constexpr float kSpreadEdge = 0.0008f; // m at unit scale
void spread_lid(const Asset& A, const std::vector<std::uint32_t>& skin, const std::vector<float>& wgt, const EyeShape& e,
                std::vector<Vec3>& P, float scale) {
    std::vector<std::uint32_t> rep(A.np, ~0u);
    for (std::uint32_t v = 0; v < A.nr; ++v)
        if (rep[A.map[v]] == ~0u) rep[A.map[v]] = v;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;
    for (std::size_t t = 0; t + 2 < skin.size(); t += 3)
        for (int k = 0; k < 3; ++k) {
            std::uint32_t a = A.map[skin[t + std::size_t(k)]], b = A.map[skin[t + std::size_t((k + 1) % 3)]];
            if (wgt[a] == 0.0f || wgt[b] == 0.0f || a == b) continue;
            if (a > b) std::swap(a, b);
            edges.emplace_back(a, b);
        }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    const float l0 = kSpreadEdge * scale;
    std::vector<Vec3> push(A.np);
    for (int it = 0; it < 8; ++it) {
        std::fill(push.begin(), push.end(), Vec3{0, 0, 0});
        for (const auto& [a, b] : edges) {
            const Vec3 d = P[rep[b]] - P[rep[a]];
            const float l = len(d);
            if (l >= l0 || l < 1e-9f) continue;
            const float x = 1.0f - l / l0, s = 0.25f * (l0 - l) * x * (2.0f - x); // eases to 0 at l0
            const Vec3 dir = d * (1.0f / l);
            push[a] = push[a] - dir * s;
            push[b] = push[b] + dir * s;
        }
        for (std::uint32_t q = 0; q < A.np; ++q) {
            if (rep[q] == ~0u || wgt[q] == 0.0f) continue;
            const Vec3 p = P[rep[q]], u = unit(p - e.c);
            const Vec3 t = push[q] - u * math::dot(push[q], u);
            if (math::dot(t, t) == 0.0f) continue;
            Vec3 np = p + t;
            conform(e, np, kLidGap);
            P[rep[q]] = np;
        }
    }
    for (std::uint32_t v = 0; v < A.nr; ++v)
        if (wgt[A.map[v]] > 0.0f) P[v] = P[rep[A.map[v]]];
}

// The lash rig (ADR-0614): each eye's rim and its eyeball on this body.
detail::LashRig lash_rig(const Body& body) {
    const EyeRig& R = eye_rig(body.genitals.ok);
    detail::LashRig L;
    for (int side = 0; side < 2; ++side) {
        const EyeShape e = body_eye(body, side, R);
        L.rim[std::size_t(side)] = R.rim[std::size_t(side)];
        L.centre[std::size_t(side)] = e.c;
        L.radius[std::size_t(side)] = e.r;
        L.clear[std::size_t(side)] = [e](Vec3& p, float gap) { return conform(e, p, gap); };
    }
    return L;
}

// Gaze directions sampled over the cone kGaze around f (the rest gaze first).
const std::vector<Vec3>& gazes() {
    static const std::vector<Vec3> g = [] {
        std::vector<Vec3> v{Vec3{0, 0, 1}};
        for (const float a : {kGaze / 3.0f, 2.0f * kGaze / 3.0f, kGaze})
            for (int k = 0; k < 24; ++k) {
                const float b = 6.2831853f * float(k) / 24.0f;
                v.push_back(Vec3{std::sin(a) * std::cos(b), std::sin(a) * std::sin(b), std::cos(a)});
            }
        return v;
    }();
    return g;
}

// Pushes `p` out of the eye, for every sampled gaze in the cone, to its surface + gap; returns
// whether it moved. The eye turns about its pivot, so its centre moves with the gaze.
bool conform(const EyeShape& e, Vec3& p, float gap) {
    const float from_pivot = len(p - e.pivot);
    if (from_pivot > 0.03f) return false;
    // Every gaze's centre is `ahead` from the pivot and its surface at most max(r, the cornea's
    // far point) from the centre (eye_extent), so a point farther out is never moved: the 146
    // gaze tests below would all pass. The 10 um margin covers float rounding.
    if (from_pivot - e.ahead > std::max(e.r, e.cornea_z + e.cornea_r) + gap + 1e-5f) return false;
    bool moved = false;
    for (int pass = 0; pass < 2; ++pass)
        for (const Vec3& f : gazes()) {
            const Vec3 c = e.pivot + f * e.ahead;
            const Vec3 d = p - c;
            const float l = len(d);
            const Vec3 u = unit(d);
            const float t = eye_extent(e, u, f) + gap;
            if (l >= t) continue;
            p = c + u * t;
            moved = true;
        }
    return moved;
}

void add_eyes(Body& body, float eye_scale) {
    const Asset& A = asset_of(body);
    const EyeRig& R = eye_rig(body.genitals.ok);
    if (!R.ok) return;
    const detail::MouthRim& M = mouth_rig(body.genitals.ok);
    std::vector<std::uint32_t> skin;
    skin.reserve(A.tri.size());
    for (std::uint32_t t = 0; t < A.nt; ++t)
        if (!R.cover[t] && !(M.ok && M.cover[t])) skin.insert(skin.end(), {A.tri[3 * t], A.tri[3 * t + 1], A.tri[3 * t + 2]});
    std::vector<std::uint32_t> socket_idx, sclera, iris, pupil, cornea;
    const auto push = [&](std::vector<std::uint32_t>& to, std::uint32_t a, std::uint32_t b, std::uint32_t c) { to.insert(to.end(), {a, b, c}); };
    const auto add = [&](Vec3 p, Vec3 n, std::array<float, 2> uv, SkinJoints j, SkinWeights w) {
        body.positions.push_back(p);
        body.normals.push_back(n);
        body.uvs.push_back(uv);
        body.skin_joints.push_back(j);
        body.skin_weights.push_back(w);
        return std::uint32_t(body.positions.size() - 1);
    };
    for (int side = 0; side < 2; ++side) {
        const std::vector<std::uint32_t>& rim = R.rim[std::size_t(side)];
        const std::size_t n = rim.size();
        // Lid skin: the margin and four rings around it (falloff weights for the lid fit).
        std::vector<float> wgt(A.np, 0.0f);
        {
            std::vector<std::uint32_t> front;
            for (const std::uint32_t m : rim) wgt[A.map[m]] = 1.0f, front.push_back(A.map[m]);
            const float falloff[4] = {0.78f, 0.52f, 0.28f, 0.1f};
            for (const float fw : falloff) {
                std::vector<std::uint32_t> nxt;
                for (const std::uint32_t q : front)
                    for (std::uint32_t k = A.tri_start[q]; k < A.tri_start[q + 1]; ++k) {
                        const std::uint32_t t = A.tri_of[k];
                        if (R.cover[t]) continue;
                        for (int j = 0; j < 3; ++j) {
                            const std::uint32_t o = A.map[A.tri[3 * t + std::uint32_t(j)]];
                            if (wgt[o] == 0.0f) wgt[o] = fw, nxt.push_back(o);
                        }
                    }
                front = std::move(nxt);
            }
        }
        // Sclera radius: 12 mm scaled with the body and the eye size (eye_scale), kept 1.2 mm inside the nearest skin
        // that is not lid (the lids are fitted and conformed below).
        const Vec3 pivot = body.joints[std::size_t(eye_joint(side))].world_position;
        const float ahead = kAhead * body.model_scale * eye_scale; // the eye region is scaled about the pivot
        const Vec3 c = pivot + Vec3{0, 0, 1} * ahead;
        float dmin = kInf;
        for (std::uint32_t v = 0; v < A.nr; ++v)
            if (wgt[A.map[v]] == 0.0f) dmin = std::min(dmin, len(body.positions[v] - c));
        const float r = std::max(0.5f * dmin, std::min(0.012f * body.model_scale * eye_scale, dmin - 0.0012f));
        const EyeShape e = eye_shape(pivot, ahead, r);
        // Lid fit: the margin (with falloff) is drawn toward the eyeball so the lids rest on it as
        // real lids do, by at most kLidFit; then every vertex clears the eye at any gaze.
        for (std::uint32_t v = 0; v < A.nr; ++v) {
            const float k = wgt[A.map[v]];
            if (k == 0.0f) continue;
            const Vec3 u = unit(body.positions[v] - c);
            const float d = len(body.positions[v] - c), t = eye_extent(e, u, e.f) + kLidGap;
            if (d > t) body.positions[v] = c + u * (d - k * std::min(kLidFit * body.model_scale * eye_scale, d - t));
        }
        for (std::uint32_t v = 0; v < A.nr; ++v) conform(e, body.positions[v], kLidGap);
        spread_lid(A, skin, wgt, e, body.positions, body.model_scale * eye_scale);
        // Lid normals from the skin without the cover (ADR-0641): the base normals still count the
        // cover's bridge triangles, which turned the lid margin's normals toward the cornea.
        {
            std::vector<Vec3> acc(A.np, Vec3{0, 0, 0});
            for (std::size_t t = 0; t + 2 < skin.size(); t += 3) {
                const std::uint32_t a = A.map[skin[t]], b = A.map[skin[t + 1]], c2 = A.map[skin[t + 2]];
                if (wgt[a] == 0.0f && wgt[b] == 0.0f && wgt[c2] == 0.0f) continue;
                const Vec3 f = math::cross(body.positions[skin[t + 1]] - body.positions[skin[t]],
                                           body.positions[skin[t + 2]] - body.positions[skin[t]]);
                acc[a] = acc[a] + f, acc[b] = acc[b] + f, acc[c2] = acc[c2] + f;
            }
            for (std::uint32_t v = 0; v < A.nr; ++v)
                if (wgt[A.map[v]] > 0.0f && len(acc[A.map[v]]) > 1e-12f) body.normals[v] = unit(acc[A.map[v]]);
        }
        // Socket.
        const std::uint32_t s0 = std::uint32_t(body.positions.size());
        std::vector<Vec3> rp(n);
        for (std::size_t i = 0; i < n; ++i) rp[i] = body.positions[rim[i]];
        for (int k = 0; k < kSocketRings + 1; ++k) {
            const std::vector<Vec3> ring = socket_ring(e, rp, k);
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint32_t m = rim[i];
                add(ring[i], unit(c - ring[i]), body.uvs[m], body.skin_joints[m], body.skin_weights[m]);
            }
        }
        const std::uint32_t pole = add(socket_pole(e), e.f, body.uvs[rim[0]], body.skin_joints[rim[0]], body.skin_weights[rim[0]]);
        const auto ring = [&](int k, std::size_t i) { return k < 0 ? rim[i % n] : s0 + std::uint32_t(k) * std::uint32_t(n) + std::uint32_t(i % n); };
        for (int k = -1; k < kSocketRings; ++k)
            for (std::size_t i = 0; i < n; ++i) {
                push(socket_idx, ring(k, i), ring(k, i + 1), ring(k + 1, i + 1));
                push(socket_idx, ring(k, i), ring(k + 1, i + 1), ring(k + 1, i));
            }
        for (std::size_t i = 0; i < n; ++i) push(socket_idx, ring(kSocketRings, i), ring(kSocketRings, i + 1), pole);
        // Eyeball, skinned rigidly to the eye joint.
        const SkinJoints ej{std::uint16_t(eye_joint(side)), 0, 0, 0};
        const SkinWeights ew{1, 0, 0, 0};
        const Vec3 ex{1, 0, 0}, ey{0, 1, 0}, ez = e.f;
        const auto at = [&](float rho, float z, float a) { return c + ex * (rho * std::cos(a)) + ey * (rho * std::sin(a)) + ez * z; };
        const auto uv = [&](Vec3 p) { return std::array<float, 2>{0.5f + (p.x - c.x) / (2 * r), 0.5f - (p.y - c.y) / (2 * r)}; };
        const auto ang = [&](int i) { return 6.2831853f * float(i % kSeg) / float(kSeg); };
        // Sclera: rings from the limbus (polar phi_l) back to the pole.
        const float phl = std::asin(e.limbus / r);
        const std::uint32_t sc0 = std::uint32_t(body.positions.size());
        for (int k = 0; k <= kScleraRings; ++k) {
            const float ph = phl + (3.14159265f - phl) * float(k) / float(kScleraRings + 1);
            for (int i = 0; i < kSeg; ++i) {
                const Vec3 p = at(r * std::sin(ph), r * std::cos(ph), ang(i));
                add(p, unit(p - c), uv(p), ej, ew);
            }
        }
        const std::uint32_t sback = add(c - ez * r, ez * -1.0f, uv(c), ej, ew);
        const auto S = [&](int k, int i) { return sc0 + std::uint32_t(k * kSeg + (i % kSeg)); };
        // Winding: counter-clockwise seen from outside. Angle runs counter-clockwise seen from the
        // front (+z) and rings run front to back.
        for (int k = 0; k < kScleraRings; ++k)
            for (int i = 0; i < kSeg; ++i) {
                push(sclera, S(k, i), S(k + 1, i), S(k + 1, i + 1));
                push(sclera, S(k, i), S(k + 1, i + 1), S(k, i + 1));
            }
        for (int i = 0; i < kSeg; ++i) push(sclera, S(kScleraRings, i), sback, S(kScleraRings, i + 1));
        // Iris (ADR-1509): ring 0 is the sclera's limbus ring; the relief of kIrisZ, with normals
        // from the profile's slope so the collarette and the gutter at the root catch the light.
        const float emm = r / 0.012f * 0.001f; // metres per mm of a 12 mm eye
        const std::uint32_t ir0 = std::uint32_t(body.positions.size());
        const auto I = [&](int k, int i) { return k == 0 ? S(0, i) : ir0 + std::uint32_t((k - 1) * kSeg + (i % kSeg)); };
        const auto iris_rho = [&](int k) { return k == 0 ? e.limbus : e.limbus + (e.pupil - e.limbus) * kIrisT[k - 1]; };
        const auto iris_z = [&](int k) { return e.iris_z + (k == 0 ? 0.0f : kIrisZ[k - 1] * emm); };
        for (int k = 1; k <= kIrisRings; ++k) {
            const int kn = std::min(k + 1, kIrisRings);
            const float drho = iris_rho(kn) - iris_rho(k - 1), dz = iris_z(kn) - iris_z(k - 1);
            const float sl = std::abs(drho) > 1e-9f ? dz / std::abs(drho) : 0.0f; // rise per unit toward the pupil
            for (int i = 0; i < kSeg; ++i) {
                const Vec3 p = at(iris_rho(k), iris_z(k), ang(i));
                const Vec3 radial = ex * std::cos(ang(i)) + ey * std::sin(ang(i));
                add(p, unit(ez + radial * sl), uv(p), ej, ew); // facing up the slope (toward the limbus where it rises inward)
            }
        }
        for (int k = 0; k < kIrisRings; ++k)
            for (int i = 0; i < kSeg; ++i) {
                push(iris, I(k, i), I(k, i + 1), I(k + 1, i + 1));
                push(iris, I(k, i), I(k + 1, i + 1), I(k + 1, i));
            }
        // Pupil: the margin turns back into the ruff, then the anterior lens capsule closes it.
        const std::uint32_t pu0 = std::uint32_t(body.positions.size());
        const float zm = iris_z(kIrisRings), zl = zm + kPupilBack * emm; // margin, lens rim
        const float lens_r = kLensRadius * emm;
        const auto lens_z = [&](float rho) { // dome through (pupil, zl), convex toward the cornea
            const float pr = e.pupil;
            return zl + (std::sqrt(lens_r * lens_r - rho * rho) - std::sqrt(lens_r * lens_r - pr * pr));
        };
        for (int k = 0; k < kPupilRings; ++k) {
            const float rho = kPupilRho[k] * e.pupil;
            const float z = k == 0 ? zm + 0.6f * (zl - zm) : lens_z(rho);
            for (int i = 0; i < kSeg; ++i) {
                const Vec3 p = at(rho, z, ang(i));
                const Vec3 radial = ex * std::cos(ang(i)) + ey * std::sin(ang(i));
                add(p, k == 0 ? unit(radial * -1.0f + ez * 0.5f) : unit(ez * lens_r + radial * rho), uv(p), ej, ew);
            }
        }
        const std::uint32_t pc = add(c + ez * lens_z(0.0f), ez, uv(c), ej, ew);
        const auto Pu = [&](int k, int i) { return k < 0 ? I(kIrisRings, i) : pu0 + std::uint32_t(k * kSeg + (i % kSeg)); };
        for (int k = -1; k + 1 < kPupilRings; ++k)
            for (int i = 0; i < kSeg; ++i) {
                push(pupil, Pu(k, i), Pu(k, i + 1), Pu(k + 1, i + 1));
                push(pupil, Pu(k, i), Pu(k + 1, i + 1), Pu(k + 1, i));
            }
        for (int i = 0; i < kSeg; ++i) push(pupil, Pu(kPupilRings - 1, i), Pu(kPupilRings - 1, i + 1), pc);
        // Cornea: a closed lens (front cap, back disc) just in front of the iris.
        const std::uint32_t co0 = std::uint32_t(body.positions.size());
        const float a0 = std::asin(std::clamp(e.lens_rim / e.cornea_r, 0.0f, 1.0f));
        for (int k = 0; k <= kCorneaRings; ++k) {
            const float a = a0 * (1.0f - float(k) / float(kCorneaRings + 1));
            for (int i = 0; i < kSeg; ++i) {
                // The rim tucks onto the sclera just outside its limbus ring (ADR-1509), 0.04 mm off
                // its surface and 0.04 mm past the ring, as the cornea inserts into the sclera; no
                // slit opens between them through which the iris root would show from the side.
                const float pr = phl + 0.04f * emm / r;
                const Vec3 p = k == 0 ? at((r + 0.04f * emm) * std::sin(pr), (r + 0.04f * emm) * std::cos(pr), ang(i))
                                      : at(e.cornea_r * std::sin(a), e.cornea_z + e.cornea_r * std::cos(a), ang(i));
                add(p, unit(p - (c + ez * e.cornea_z)), uv(p), ej, ew);
            }
        }
        const std::uint32_t apex = add(c + ez * (e.cornea_z + e.cornea_r), ez, uv(c), ej, ew);
        const auto C = [&](int k, int i) { return co0 + std::uint32_t(k * kSeg + (i % kSeg)); };
        for (int k = 0; k < kCorneaRings; ++k)
            for (int i = 0; i < kSeg; ++i) {
                push(cornea, C(k, i), C(k, i + 1), C(k + 1, i + 1));
                push(cornea, C(k, i), C(k + 1, i + 1), C(k + 1, i));
            }
        for (int i = 0; i < kSeg; ++i) push(cornea, C(kCorneaRings, i), C(kCorneaRings, i + 1), apex);
        const std::uint32_t lb0 = std::uint32_t(body.positions.size());
        for (int i = 0; i < kSeg; ++i) {
            const Vec3 p = body.positions[C(0, i)];
            add(p, ez * -1.0f, uv(p), ej, ew);
        }
        // The back is a shallow cone from the rim to the lens-back plane at the centre, clear of the
        // iris relief and the pupil margin in front of the limbus plane.
        const std::uint32_t lbc = add(c + ez * e.lens_back, ez * -1.0f, uv(c), ej, ew);
        for (int i = 0; i < kSeg; ++i)
            push(cornea, lb0 + std::uint32_t((i + 1) % kSeg), lb0 + std::uint32_t(i), lbc);
    }
    body.indices = std::move(skin);
    const auto part = [&](std::string name, const std::vector<std::uint32_t>& idx, std::array<float, 4> color, float rough) {
        BodyPart p;
        p.name = std::move(name);
        p.first_index = std::uint32_t(body.indices.size());
        p.index_count = std::uint32_t(idx.size());
        p.base_color = color;
        p.roughness = rough;
        body.indices.insert(body.indices.end(), idx.begin(), idx.end());
        body.parts.push_back(std::move(p));
    };
    body.parts.clear();
    part("skin", {}, {1, 1, 1, 1}, 0.55f);
    body.parts[0].first_index = 0;
    body.parts[0].index_count = std::uint32_t(body.indices.size());
    // ADR-1551: the palpebral conjunctiva is a deep wet pink; the old salmon read lavender under the
    // occlusion bands and the cool fill, a pale rim round the whole eye.
    // ADR-1602: darker and matte (was 0.30/0.12/0.10 at 0.32): the strip between lid and globe sits in
    // the lid's contact shadow; glossy, it read as pink plastic tubing round the whole eye.
    part("eye_socket", socket_idx, {0.16f, 0.065f, 0.055f, 1}, 0.55f);
    // The tear film keeps the conjunctiva glossy (ADR-1509): a tighter highlight than bare tissue.
    part("eye_sclera", sclera, {0.86f, 0.83f, 0.78f, 1}, 0.14f);
    part("eye_iris", iris, {0.22f, 0.13f, 0.06f, 1}, 0.4f);
    part("eye_pupil", pupil, {0.01f, 0.01f, 0.01f, 1}, 0.15f); // the lens capsule is wet and smooth
    // A clear film: almost no diffuse of its own (a white base colour at 8 % alpha laid a grey
    // haze over every iris, ADR-0632); it shows as wet reflections over the iris.
    part("eye_cornea", cornea, {0.02f, 0.02f, 0.02f, 0.08f}, 0.02f);
}

// Expressions on a body with eyes: lid vertices stay outside the eye, and each socket follows
// its moved rim (its rings are recomputed, so no chord cuts through the eyeball).
void eye_expressions(const Body& body, std::vector<Expression>& out) {
    if (!has_eyes(body)) return;
    const EyeRig& R = eye_rig(body.genitals.ok);
    if (!R.ok) return;
    for (Expression& x : out) {
        const std::size_t n0 = x.indices.size(); // the skin rows; socket rows are appended below
        std::vector<Vec3> moved(n0);
        for (std::size_t k = 0; k < n0; ++k) moved[k] = body.positions[x.indices[k]] + x.position_deltas[k];
        for (int side = 0; side < 2; ++side) {
            std::uint32_t s0 = 0;
            const EyeShape e = body_eye(body, side, R, &s0);
            for (std::size_t k = 0; k < n0; ++k)
                if (conform(e, moved[k], kLidGap)) x.position_deltas[k] = moved[k] - body.positions[x.indices[k]];
            const std::vector<std::uint32_t>& rim = R.rim[std::size_t(side)];
            bool any = false;
            std::vector<Vec3> rp(rim.size());
            for (std::size_t i = 0; i < rim.size(); ++i) {
                rp[i] = body.positions[rim[i]];
                const auto end = x.indices.begin() + std::ptrdiff_t(n0);
                const auto it = std::lower_bound(x.indices.begin(), end, rim[i]);
                if (it != end && *it == rim[i]) {
                    rp[i] = moved[std::size_t(it - x.indices.begin())];
                    any = true;
                }
            }
            if (!any) continue;
            for (int k = 0; k <= kSocketRings; ++k) {
                const std::vector<Vec3> ring = socket_ring(e, rp, k);
                for (std::size_t i = 0; i < rim.size(); ++i) {
                    const std::uint32_t v = s0 + std::uint32_t(k) * std::uint32_t(rim.size()) + std::uint32_t(i);
                    const Vec3 d = ring[i] - body.positions[v];
                    if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-7f) continue;
                    x.indices.push_back(v);
                    x.position_deltas.push_back(d);
                    if (!x.normal_deltas.empty()) x.normal_deltas.push_back(Vec3{0, 0, 0});
                }
            }
        }
    }
}

// ARKit eye-look shapes turn the eyeball (all four eye parts) about the eye joint: up 22, down 25,
// in and out 28 degrees, inside the 30-degree cone the lids are kept clear of (ADR-0617). Rows are
// re-sorted afterwards.
void sort_rows(Expression& x) {
    if (std::is_sorted(x.indices.begin(), x.indices.end())) return;
    std::vector<std::size_t> order(x.indices.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return x.indices[a] < x.indices[b]; });
    Expression y;
    y.name = x.name;
    for (const std::size_t i : order) {
        y.indices.push_back(x.indices[i]);
        y.position_deltas.push_back(x.position_deltas[i]);
        if (!x.normal_deltas.empty()) y.normal_deltas.push_back(x.normal_deltas[i]);
    }
    x = std::move(y);
}

Vec3 rotate_axis(Vec3 v, Vec3 k, float a) { // Rodrigues, k unit
    return v * std::cos(a) + math::cross(k, v) * std::sin(a) + k * (math::dot(k, v) * (1 - std::cos(a)));
}

void eye_look_rows(const Body& body, std::vector<Expression>& out) {
    if (!has_eyes(body)) return;
    const EyeRig& R = eye_rig(body.genitals.ok);
    if (!R.ok) return;
    constexpr float deg = 3.14159265f / 180.0f;
    for (Expression& x : out) {
        if (!x.name.starts_with("eyeLook")) continue;
        const int side = x.name.ends_with("Left") ? 0 : 1;
        const float out_x = side == 0 ? 1.0f : -1.0f; // away from the nose
        Vec3 axis;
        float angle;
        if (x.name.find("Up") != std::string_view::npos) axis = {-1, 0, 0}, angle = 22 * deg;
        else if (x.name.find("Down") != std::string_view::npos) axis = {1, 0, 0}, angle = 25 * deg;
        else if (x.name.find("Out") != std::string_view::npos) axis = {0, out_x, 0}, angle = 28 * deg;
        else axis = {0, -out_x, 0}, angle = 28 * deg;
        std::uint32_t s0 = 0;
        const EyeShape e = body_eye(body, side, R, &s0);
        const std::uint32_t ball = s0 + socket_vertex_count(R.rim[std::size_t(side)].size());
        for (std::uint32_t v = ball; v < ball + kBallVertices; ++v) {
            const Vec3 p = e.pivot + rotate_axis(body.positions[v] - e.pivot, axis, angle);
            x.indices.push_back(v);
            x.position_deltas.push_back(p - body.positions[v]);
            if (!x.normal_deltas.empty()) x.normal_deltas.push_back(rotate_axis(body.normals[v], axis, angle) - body.normals[v]);
        }
        sort_rows(x);
    }
}

constexpr std::array<std::string_view, mimic::kFacsCount> kFacs = {
    "browLowerer_L", "browLowerer_R", "cheekPuff_L", "cheekPuff_R", "cheekRaiser_L", "cheekRaiser_R", "cheekSuck_L",
    "cheekSuck_R", "chinRaiser_B", "chinRaiser_T", "dimpler_L", "dimpler_R", "eyesClosed_L", "eyesClosed_R",
    "eyesLookDown_L", "eyesLookDown_R", "eyesLookLeft_L", "eyesLookLeft_R", "eyesLookRight_L", "eyesLookRight_R",
    "eyesLookUp_L", "eyesLookUp_R", "innerBrowRaiser_L", "innerBrowRaiser_R", "jawDrop", "jawSidewaysLeft",
    "jawSidewaysRight", "jawThrust", "lidTightener_L", "lidTightener_R", "lipCornerDepressor_L",
    "lipCornerDepressor_R", "lipCornerPuller_L", "lipCornerPuller_R", "lipFunneler_LB", "lipFunneler_LT",
    "lipFunneler_RB", "lipFunneler_RT", "lipPressor_L", "lipPressor_R", "lipPucker_L", "lipPucker_R",
    "lipStretcher_L", "lipStretcher_R", "lipSuck_LB", "lipSuck_LT", "lipSuck_RB", "lipSuck_RT", "lipTightener_L",
    "lipTightener_R", "lipsToward_LB", "lipsToward_LT", "lipsToward_RB", "lipsToward_RT", "lowerLipDepressor_L",
    "lowerLipDepressor_R", "mouthLeft", "mouthRight", "noseWrinkler_L", "noseWrinkler_R", "outerBrowRaiser_L",
    "outerBrowRaiser_R", "upperLidRaiser_L", "upperLidRaiser_R", "upperLipRaiser_L", "upperLipRaiser_R", "tongueOut",
    "tongueUp", "tongueDown", "tongueLeft", "tongueRight", "tongueWide",
};

constexpr std::array<std::string_view, mimic::kIdentityCount> kIdentity = {
    "body00", "body01", "body02", "body03", "body04", "body05", "body06", "body07", "body08", "body09",
    "body10", "body11", "body12", "body13", "body14", "body15", "body16", "body17", "body18", "body19",
    "head00", "head01", "head02", "head03", "head04", "head05", "head06", "head07", "head08", "head09",
    "head10", "head11", "head12", "head13", "head14", "head15", "head16", "head17", "head18", "head19",
    "hand00", "hand01", "hand02", "hand03", "hand04",
};

// ARKit name -> FACS terms. Left/Right are the character's sides (+X = left), matching MHR's _L/_R.
struct Recipe {
    std::string_view arkit;
    std::array<mimic::ArkitTerm, 4> t;
    std::size_t n;
};
constexpr Recipe kRecipes[] = {
    {"browDownLeft", {{{"browLowerer_L", 1}}}, 1},
    {"browDownRight", {{{"browLowerer_R", 1}}}, 1},
    {"browInnerUp", {{{"innerBrowRaiser_L", 1}, {"innerBrowRaiser_R", 1}}}, 2},
    {"browOuterUpLeft", {{{"outerBrowRaiser_L", 1}}}, 1},
    {"browOuterUpRight", {{{"outerBrowRaiser_R", 1}}}, 1},
    {"cheekPuff", {{{"cheekPuff_L", 1}, {"cheekPuff_R", 1}}}, 2},
    {"cheekSquintLeft", {{{"cheekRaiser_L", 1}}}, 1},
    {"cheekSquintRight", {{{"cheekRaiser_R", 1}}}, 1},
    {"eyeBlinkLeft", {{{"eyesClosed_L", 1}}}, 1},
    {"eyeBlinkRight", {{{"eyesClosed_R", 1}}}, 1},
    {"eyeSquintLeft", {{{"lidTightener_L", 1}}}, 1},
    {"eyeSquintRight", {{{"lidTightener_R", 1}}}, 1},
    {"eyeWideLeft", {{{"upperLidRaiser_L", 1}}}, 1},
    {"eyeWideRight", {{{"upperLidRaiser_R", 1}}}, 1},
    {"jawForward", {{{"jawThrust", 1}}}, 1},
    {"jawLeft", {{{"jawSidewaysLeft", 1}}}, 1},
    {"jawOpen", {{{"jawDrop", 1}}}, 1},
    {"jawRight", {{{"jawSidewaysRight", 1}}}, 1},
    // FACS AU8 "lips toward each other" closes the lips over an open jaw, as ARKit's mouthClose.
    {"mouthClose", {{{"lipsToward_LB", 1}, {"lipsToward_LT", 1}, {"lipsToward_RB", 1}, {"lipsToward_RT", 1}}}, 4},
    {"mouthDimpleLeft", {{{"dimpler_L", 1}}}, 1},
    {"mouthDimpleRight", {{{"dimpler_R", 1}}}, 1},
    {"mouthFrownLeft", {{{"lipCornerDepressor_L", 1}}}, 1},
    {"mouthFrownRight", {{{"lipCornerDepressor_R", 1}}}, 1},
    {"mouthFunnel", {{{"lipFunneler_LB", 1}, {"lipFunneler_LT", 1}, {"lipFunneler_RB", 1}, {"lipFunneler_RT", 1}}}, 4},
    {"mouthLeft", {{{"mouthLeft", 1}}}, 1},
    {"mouthLowerDownLeft", {{{"lowerLipDepressor_L", 1}}}, 1},
    {"mouthLowerDownRight", {{{"lowerLipDepressor_R", 1}}}, 1},
    {"mouthPressLeft", {{{"lipPressor_L", 1}}}, 1},
    {"mouthPressRight", {{{"lipPressor_R", 1}}}, 1},
    {"mouthPucker", {{{"lipPucker_L", 1}, {"lipPucker_R", 1}}}, 2},
    {"mouthRight", {{{"mouthRight", 1}}}, 1},
    {"mouthRollLower", {{{"lipSuck_LB", 1}, {"lipSuck_RB", 1}}}, 2},
    {"mouthRollUpper", {{{"lipSuck_LT", 1}, {"lipSuck_RT", 1}}}, 2},
    {"mouthShrugLower", {{{"chinRaiser_B", 1}}}, 1},
    {"mouthShrugUpper", {{{"chinRaiser_T", 1}}}, 1},
    {"mouthSmileLeft", {{{"lipCornerPuller_L", 1}}}, 1},
    {"mouthSmileRight", {{{"lipCornerPuller_R", 1}}}, 1},
    {"mouthStretchLeft", {{{"lipStretcher_L", 1}}}, 1},
    {"mouthStretchRight", {{{"lipStretcher_R", 1}}}, 1},
    {"mouthUpperUpLeft", {{{"upperLipRaiser_L", 1}}}, 1},
    {"mouthUpperUpRight", {{{"upperLipRaiser_R", 1}}}, 1},
    {"noseSneerLeft", {{{"noseWrinkler_L", 1}}}, 1},
    {"noseSneerRight", {{{"noseWrinkler_R", 1}}}, 1},
    // ADR-0617: lid follow from MHR's gaze FACS; the eyeballs turn in eye_look_rows().
    {"eyeLookDownLeft", {{{"eyesLookDown_L", 0.3f}}}, 1},
    {"eyeLookInLeft", {{{"eyesLookRight_L", 1}}}, 1},
    {"eyeLookOutLeft", {{{"eyesLookLeft_L", 1}}}, 1},
    {"eyeLookUpLeft", {{{"eyesLookUp_L", 0.6f}}}, 1},
    {"eyeLookDownRight", {{{"eyesLookDown_R", 0.3f}}}, 1},
    {"eyeLookInRight", {{{"eyesLookLeft_R", 1}}}, 1},
    {"eyeLookOutRight", {{{"eyesLookRight_R", 1}}}, 1},
    {"eyeLookUpRight", {{{"eyesLookUp_R", 0.6f}}}, 1},
    {"tongueOut", {{{"tongueOut", 1}}}, 1},
};

int facs_index(std::string_view n) {
    for (std::size_t i = 0; i < kFacs.size(); ++i)
        if (kFacs[i] == n) return int(i);
    return -1;
}

} // namespace

// GNM head identity (ADR-1361): one correspondence per template variant, built from the mean
// MIMIC head on first use.
namespace {
detail::GnmTransfer build_gnm(const Asset& a) {
    const int jh = layout_index("Head"), jj = layout_index("Jaw"), jl = layout_index("Eye.L"), jr = layout_index("Eye.R");
    std::vector<float> hw(a.np, 0.0f);
    for (std::uint32_t p = 0; p < a.np; ++p) {
        float w = 0;
        for (std::size_t k = 0; k < std::size_t(kSkinInfluences); ++k) {
            const int j = int(a.joints[p][k]);
            if (j == jh || j == jj || j == jl || j == jr) w += a.weights[p][k];
        }
        const float x = std::clamp(w / 0.8f, 0.0f, 1.0f);
        hw[p] = x * x * (3.0f - 2.0f * x);
    }
    std::vector<std::uint32_t> tri(a.tri.size());
    for (std::size_t i = 0; i < a.tri.size(); ++i) tri[i] = a.map[a.tri[i]];
    // Motion signatures from MHR's own jawDrop and eye closures (ADR-1362), over each shape's largest motion.
    std::vector<std::array<float, detail::kMotionFeatures>> motion(a.np);
    constexpr std::array<std::string_view, detail::kMotionFeatures> kMotion = {"jawDrop", "eyesClosed_L", "eyesClosed_R"};
    for (std::size_t j = 0; j < detail::kMotionFeatures; ++j) {
        const int f = facs_index(kMotion[j]);
        if (f < 0) continue;
        const Shape& sh = a.shapes[mimic::kIdentityCount + std::size_t(f)];
        float most = 0;
        for (std::size_t i = 0; i < sh.idx.size(); ++i) {
            const float m = sh.scale * len(Vec3{float(sh.d[i][0]), float(sh.d[i][1]), float(sh.d[i][2])});
            motion[sh.idx[i]][j] = m;
            most = std::max(most, m);
        }
        if (most > 0)
            for (auto& mv : motion) mv[j] = std::min(1.0f, mv[j] / most);
    }
    return detail::build_gnm_transfer(a.pos, hw, tri, regress(a, a.pos, std::size_t(jl)), regress(a, a.pos, std::size_t(jr)),
                                      motion);
}
const detail::GnmTransfer& gnm_transfer(bool genitals) {
    if (genitals) {
        static const detail::GnmTransfer g = build_gnm(asset(true));
        return g;
    }
    static const detail::GnmTransfer t = build_gnm(asset(false));
    return t;
}
// GNM's expression shapes on MIMIC's head (ADR-1362), per template variant, built on first use.
const std::vector<std::vector<Vec3>>& gnm_facs_offsets(bool genitals) {
    if (genitals) {
        static const std::vector<std::vector<Vec3>> g = detail::gnm_expression_offsets(gnm_transfer(true));
        return g;
    }
    static const std::vector<std::vector<Vec3>> t = detail::gnm_expression_offsets(gnm_transfer(false));
    return t;
}
// Which FACS shapes of a body come from GNM (ADR-1362), and their scale to this face.
struct GnmFacs {
    const detail::GnmTransfer* T{nullptr};
    const std::vector<std::vector<Vec3>>* off{nullptr};
    std::array<int, mimic::kFacsCount> of{}; // GNM expression per FACS shape, -1 = MHR's
    std::array<float, mimic::kFacsCount> k{};
    [[nodiscard]] bool ok() const noexcept { return off != nullptr; }
};
GnmFacs gnm_facs_of(const Body& body, const Asset& A) {
    GnmFacs g;
    if (body.facs_source != std::uint8_t(mimic::FacsSource::Gnm)) return g;
    g.T = &gnm_transfer(A.genital);
    if (!g.T->ok) return g;
    g.off = &gnm_facs_offsets(A.genital);
    // Scaled from the template's eye spacing to this face's (head size and height included).
    float ratio = 1.0f;
    const int jl = layout_index("Eye.L"), jr = layout_index("Eye.R");
    if (jl >= 0 && jr >= 0 && std::size_t(std::max(jl, jr)) < body.joints.size()) {
        const float now = len(body.joints[std::size_t(jl)].world_position - body.joints[std::size_t(jr)].world_position);
        if (now > 1e-4f && g.T->eye_spacing > 1e-4f) ratio = now / g.T->eye_spacing;
    }
    std::vector<int> shared(gnm::kExpressionCount, 0);
    for (std::size_t i = 0; i < mimic::kFacsCount; ++i) {
        // GNM's tongue shapes move its own tongue mesh, not skin; MIMIC's tongue keeps MHR's.
        int e = kFacs[i].starts_with("tongue") ? -1 : gnm::facs_index(kFacs[i]);
        if (e >= 0 && std::size_t(e) >= g.off->size()) e = -1;
        g.of[i] = e;
        if (e >= 0) ++shared[std::size_t(e)];
    }
    // MHR names several shapes GNM has once (lipsToward's four quadrants): each takes an equal
    // share, so the ARKit recipes that sum them get GNM's shape once.
    for (std::size_t i = 0; i < mimic::kFacsCount; ++i)
        g.k[i] = g.of[i] >= 0 ? ratio / float(shared[std::size_t(g.of[i])]) : 0.0f;
    return g;
}

// make_expression with each FACS term taken from GNM where `g` says so (ADR-1362) and from MHR's
// basis otherwise.
Expression make_sourced_expression(const Body& body, std::string_view name, std::span<const Term> terms, const GnmFacs& g,
                                   std::vector<Vec3>& dp, std::vector<char>& touched, std::vector<Vec3>& wp,
                                   std::span<const float> head_k) {
    if (!g.ok()) return make_expression(body, name, terms, dp, touched, wp, head_k);
    const Asset& A = asset_of(body);
    const float s = body.model_scale;
    std::vector<std::uint32_t> moved;
    const auto add = [&](std::uint32_t p, Vec3 d) {
        if (!touched[p]) {
            touched[p] = 1;
            moved.push_back(p);
        }
        dp[p] = dp[p] + d;
    };
    for (const Term& t : terms) {
        const int f = t.shape - int(mimic::kIdentityCount);
        if (f >= 0 && f < int(mimic::kFacsCount) && g.of[std::size_t(f)] >= 0) {
            const std::vector<Vec3>& off = (*g.off)[std::size_t(g.of[std::size_t(f)])];
            const float k = g.k[std::size_t(f)] * t.w;
            for (std::size_t q = 0; q < off.size(); ++q) {
                const Vec3 d = off[q] * k;
                if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 2e-5f) continue;
                add(g.T->pos[q], d);
            }
            continue;
        }
        const Shape& sh = A.shapes[std::size_t(t.shape)];
        const float k = sh.scale * t.w * s;
        for (std::size_t i = 0; i < sh.idx.size(); ++i) {
            const std::uint32_t p = sh.idx[i];
            add(p, Vec3{float(sh.d[i][0]), float(sh.d[i][1]), float(sh.d[i][2])} * (head_k.empty() ? k : k * head_k[p]));
        }
    }
    return finish_expression(body, name, moved, dp, touched, wp);
}
} // namespace

namespace detail {

std::span<const std::uint32_t> mimic_weld() { return asset().map; }
std::size_t mimic_position_count() { return asset().np; }
LashRig mimic_lash_rig(const Body& body) {
    if (!has_eyes(body) || !eye_rig(body.genitals.ok).ok) return {};
    return lash_rig(body);
}
std::vector<Expression> mimic_expressions(const Body& body) {
    std::vector<Expression> out;
    if (!compatible(body)) return out;
    const Asset& A = asset_of(body);
    std::vector<Vec3> dp(A.np, Vec3{0, 0, 0}), wp = welded_positions(body);
    std::vector<char> touched(A.np, 0);
    const auto names = expression_names();
    out.reserve(names.size());
    const std::vector<float> head_k = head_factors(body); // ADR-0681
    const GnmFacs gf = gnm_facs_of(body, A);             // ADR-1362
    for (const std::string_view n : names) {
        std::vector<Term> terms;
        for (const mimic::ArkitTerm& t : mimic::arkit_recipe(n)) terms.push_back({int(mimic::kIdentityCount) + facs_index(t.facs), t.weight});
        out.push_back(make_sourced_expression(body, n, terms, gf, dp, touched, wp, head_k));
    }
    eye_expressions(body, out);
    eye_look_rows(body, out);
    if (detail::mimic_has_mouth(body)) {
        detail::mimic_mouth_expressions(body, mouth_rig(body.genitals.ok), out);
        detail::mimic_tongue_out(body, mouth_rig(body.genitals.ok), out);
    }
    if (has_eyes(body) && eye_rig(body.genitals.ok).ok) {
        const detail::LashRig L = lash_rig(body);
        detail::mimic_lash_expressions(body, L, out);
        detail::mimic_adnexa_expressions(body, L, out);
        detail::mimic_brow_expressions(body, out);
    }
    detail::mimic_scalp_hair_expressions(body, out); // before the beard pass reads skin rows (ADR-1384)
    detail::mimic_beard_expressions(body, out); // beard cards ride their root skin (ADR-0638)
    return out;
}
} // namespace detail


namespace mimic {

std::span<const std::string_view> identity_names() noexcept { return kIdentity; }
std::span<const std::string_view> facs_names() noexcept { return kFacs; }

std::span<const ProportionInfo> proportions() {
    static const std::vector<ProportionInfo> list = [] {
        std::vector<ProportionInfo> v;
        for (const Proportion& p : asset().props) v.push_back({p.shape.name, p.min, p.max});
        return v;
    }();
    return list;
}

int proportion_index(std::string_view name) noexcept {
    try {
        const auto list = proportions();
        for (std::size_t i = 0; i < list.size(); ++i)
            if (list[i].name == name) return int(i);
    } catch (...) {
        return -1;
    }
    return -1;
}

std::span<const ArkitTerm> arkit_recipe(std::string_view arkit_name) noexcept {
    for (const Recipe& r : kRecipes)
        if (r.arkit == arkit_name) return {r.t.data(), r.n};
    return {};
}

const Info& info() {
    static const Info i = [] {
        const Asset& A = asset();
        Info r;
        r.vertices = A.nr;
        r.positions = A.np;
        r.triangles = A.nt;
        r.rest_height_m = A.rest_height;
        r.source = "MIMIC Human, derived from Meta Momentum Human Rig v1.2.2 (Apache-2.0)";
        return r;
    }();
    return i;
}

std::vector<Expression> facs(const Body& body) {
    std::vector<Expression> out;
    if (!compatible(body)) return out;
    const Asset& A = asset_of(body);
    std::vector<Vec3> dp(A.np, Vec3{0, 0, 0}), wp = welded_positions(body);
    std::vector<char> touched(A.np, 0);
    out.reserve(kFacsCount);
    const std::vector<float> head_k = head_factors(body); // ADR-0681
    const GnmFacs gf = gnm_facs_of(body, A); // ADR-1362
    for (std::size_t i = 0; i < kFacsCount; ++i) {
        const Term t{int(kIdentityCount + i), 1.0f};
        out.push_back(make_sourced_expression(body, kFacs[i], {&t, 1}, gf, dp, touched, wp, head_k));
    }
    eye_expressions(body, out);
    if (detail::mimic_has_mouth(body)) detail::mimic_mouth_expressions(body, mouth_rig(body.genitals.ok), out);
    if (has_eyes(body) && eye_rig(body.genitals.ok).ok) {
        const detail::LashRig L = lash_rig(body);
        detail::mimic_lash_expressions(body, L, out);
        detail::mimic_adnexa_expressions(body, L, out);
        detail::mimic_brow_expressions(body, out);
    }
    detail::mimic_scalp_hair_expressions(body, out); // before the beard pass reads skin rows (ADR-1384)
    detail::mimic_beard_expressions(body, out); // beard cards ride their root skin (ADR-0638)
    return out;
}

namespace {

// Local girths: P += k * w(p) * window(t) * (P - axis(t)), where t is the position along the
// bone a -> b, w(p) a smooth saturation of the vertex's skin weight on the limb's joints (full
// effect wherever the limb clearly owns the vertex) and window(t) a window over the tape
// measurement's span (a raised-cosine bump, or a plateau with cosine ramps). Both factors are C1, so the surface has no ledges; the cm
// sliders calibrate the resulting gain. Both sides, joints unchanged.
// Params::girth for one side (0 left, 1 right, -1 unsided), with girth_side applied and clamped.
float side_girth(const std::array<float, kGirthCount>& girth, const std::array<float, kGirthCount>& girth_side, std::size_t g,
                 int side) {
    const float k = std::isfinite(girth[g]) ? girth[g] : 0.0f;
    const float s = side < 0 || !std::isfinite(girth_side[g]) ? 0.0f : std::clamp(girth_side[g], -0.2f, 0.2f);
    return std::clamp(side == 1 ? k - s : k + s, -0.3f, 0.5f);
}

void apply_girths(const Asset& A, const std::array<float, kGirthCount>& girth, const std::array<float, kGirthCount>& girth_side,
                  std::vector<Vec3>& P, const std::array<Vec3, kLayoutJoints>& J) {
    struct Spec {
        const char* a;
        const char* b;
        std::array<const char*, 3> joints;
        float centre, flat, ramp; // plateau centre +/- flat, then a cosine ramp, in bone lengths
    };
    static constexpr Spec kSpecs[std::size_t(Girth::Bust)] = {
        {"Neck", "Head", {"Neck", nullptr, nullptr}, 0.5f, 0.35f, 0.3f},
        {"UpperArm", "LowerArm", {"UpperArm", "UpperArmTwist", nullptr}, 0.5f, 0.0f, 0.6f},
        {"LowerArm", "Hand", {"LowerArm", "LowerArmTwist", nullptr}, 0.4f, 0.0f, 0.5f},
        {"LowerArm", "Hand", {"LowerArm", "LowerArmTwist", "Hand"}, 0.9f, 0.0f, 0.3f},
        {"UpperLeg", "LowerLeg", {"UpperLeg", "UpperLegTwist", nullptr}, 0.5f, 0.0f, 0.45f},
        {"LowerLeg", "Foot", {"LowerLeg", nullptr, nullptr}, 0.35f, 0.0f, 0.5f},
        {"LowerLeg", "Foot", {"LowerLeg", "Foot", nullptr}, 0.85f, 0.0f, 0.25f},
    };
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    for (std::size_t g = 0; g < std::size(kSpecs); ++g) {
        const Spec& sp = kSpecs[g];
        const bool sided = g != std::size_t(Girth::Neck);
        for (int side = 0; side < (sided ? 2 : 1); ++side) {
            const float k = side_girth(girth, girth_side, g, sided ? side : -1);
            if (k == 0.0f) continue;
            const auto name = [&](const char* n) {
                return sided ? std::string(n) + (side == 0 ? ".L" : ".R") : std::string(n);
            };
            const Vec3 a = J[std::size_t(layout_index(name(sp.a)))], b = J[std::size_t(layout_index(name(sp.b)))];
            const Vec3 ab = b - a;
            const float len2 = math::dot(ab, ab);
            if (len2 < 1e-10f) continue;
            std::array<int, 3> js{-1, -1, -1};
            for (std::size_t i = 0; i < 3; ++i)
                if (sp.joints[i]) js[i] = layout_index(name(sp.joints[i]));
            for (std::uint32_t p = 0; p < A.np; ++p) {
                float w = 0;
                for (std::size_t s = 0; s < 4; ++s) {
                    const int j = int(A.joints[p][s]);
                    if (j == js[0] || j == js[1] || j == js[2]) w += A.weights[p][s];
                }
                if (w <= 0.0f) continue;
                const float t = math::dot(P[p] - a, ab) / len2;
                const float x = (std::abs(t - sp.centre) - sp.flat) / sp.ramp;
                if (x >= 1.0f) continue;
                const float win = x <= 0.0f ? 1.0f : 0.5f + 0.5f * std::cos(3.14159265f * x);
                const Vec3 axis = a + ab * std::clamp(t, 0.0f, 1.0f);
                P[p] = P[p] + (P[p] - axis) * (k * smooth(w / 0.6f) * win);
            }
        }
    }
}

// Bust (Gamut, not MHR): MHR's identity space moves the bust's projection by millimetres, so
// this adds two mounds. Each is found from the body's own bust point (the most forward surface
// point 5-14 cm off the midline, 2-16 cm above the Chest joint) and scaled to that point's distance
// from the midline. Positive values grow a breast (ADR-0644): a footprint narrower towards the
// sternum than towards the armpit, centred 1.5 cm below the bust point, with a straight upper pole,
// a convex lower pole that ends at an inframammary fold and falls slightly, and a little outward
// spread. Only the front of the torso moves: vertices skinned to the arms or the neck, or behind
// the Chest joint, fade out smoothly. Negative values push a (1 - r^2)^2 field back, more gently,
// to flatten the chest.
// kside is {left, right}, already clamped (side_girth).
// The bust point is searched on the nipple line: published inter-nipple distances are about
// 19-22 cm in women and 21-25 cm in men (ADR-0646), so 8.5-11.5 cm off the midline. The forward-most
// point 5-14 cm out (ADR-0644) found the pectoral's front at about 6.5 cm instead.
constexpr float kBustLineMin = 0.085f, kBustLineMax = 0.115f;
// ptosis (ADR-0657, -1 .. 1) moves volume between the poles of a growing mound: positive values flatten
// the upper pole, let the lower pole fall further and drop the apex (so the nipple points slightly
// down); negative values fill the upper pole and lift the apex. The inframammary fold stays put.
// Chest facets (ADR-0724). refine_torso (ADR-0687) puts every new position on an edge midpoint
// and the identity shapes are linear, so the refined chest still lies on MHR's 15-36 mm template
// facets: the midpoints' normals are flat-facet normals and, once the bust curves the surface,
// the old edges shade as ridges and creases across the lower pole. A Taubin smoothing (a shrinking
// and an inflating Laplacian step per pass, so the volume and the large-scale form stay) over the
// refined band, faded to nothing at its edges and towards the back, rounds those facets before
// the sculpt fields are added. The band matches refine_torso's (30 cm to 5 cm below the neck,
// 17 cm either side of the midline, in front of the spine).
void smooth_chest_facets(const Asset& A, std::vector<Vec3>& P) {
    std::vector<Vec3> step(A.chest_ids.size());
    constexpr int kPasses = 16;
    for (int pass = 0; pass < 2 * kPasses; ++pass) {
        const float lambda = pass % 2 == 0 ? 0.5f : -0.53f;
        for (std::size_t i = 0; i < A.chest_ids.size(); ++i) {
            const std::uint32_t b = A.chest_ring_start[i], e = A.chest_ring_start[i + 1];
            if (b == e) {
                step[i] = Vec3{0, 0, 0};
                continue;
            }
            Vec3 m{0, 0, 0};
            for (std::uint32_t r = b; r < e; ++r) m = m + P[A.chest_ring[r]];
            step[i] = (m * (1.0f / float(e - b)) - P[A.chest_ids[i]]) * (lambda * A.chest_w[i]);
        }
        for (std::size_t i = 0; i < A.chest_ids.size(); ++i) P[A.chest_ids[i]] = P[A.chest_ids[i]] + step[i];
    }
}

void apply_bust(const Asset& A, std::array<float, 2> kside, std::vector<Vec3>& P, const std::array<Vec3, kLayoutJoints>& J,
                float ptosis, float cleavage, float bust_height) {
    if (kside[0] == 0.0f && kside[1] == 0.0f) return;
    bust_height = std::isfinite(bust_height) ? std::clamp(bust_height, -1.0f, 1.0f) : 0.0f;
    ptosis = std::isfinite(ptosis) ? std::clamp(ptosis, -1.0f, 1.0f) : 0.0f;
    cleavage = std::isfinite(cleavage) ? std::clamp(cleavage, -1.0f, 1.0f) : 0.0f;
    const Vec3 chest = J[std::size_t(layout_index("Chest"))];
    const bool left_is_plus_x = J[std::size_t(layout_index("UpperArm.L"))].x > chest.x;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    static const std::array<int, 6> kExclude = {layout_index("UpperArm.L"), layout_index("UpperArm.R"),
                                                layout_index("UpperArmTwist.L"), layout_index("UpperArmTwist.R"),
                                                layout_index("Neck"), layout_index("Head")};
    // Surfaces that face down or sideways (the underside of a fold) move less, so a mound never
    // pushes a fold's underside through the skin below it.
    std::vector<Vec3> n;
    position_normals(A, P, n);
    for (int side = 0; side < 2; ++side) {
        const float sx = side == 0 ? 1.0f : -1.0f;
        const float k = kside[std::size_t((sx > 0.0f) == left_is_plus_x ? 0 : 1)];
        if (k == 0.0f) continue;
        // The mound is centred on this side's nipple (ADR-0646), so the nipple sits on the bust
        // point and faces forward; without a nipple site, on the forward-most point of the nipple line.
        const detail::MicroSite& nip = A.micro[std::size_t(sx > 0.0f ? 1 : 2)];
        std::uint32_t ci = nip.ok ? nip.anchor : A.np;
        for (std::uint32_t p = 0; p < A.np && !nip.ok; ++p) {
            const float ax = (P[p].x - chest.x) * sx;
            if (ax < kBustLineMin || ax > kBustLineMax || P[p].y < chest.y + 0.02f || P[p].y > chest.y + 0.16f)
                continue;
            if (ci == A.np || P[p].z > P[ci].z) ci = p;
        }
        if (ci == A.np) continue;
        const Vec3 c = P[ci];
        const float spread = std::clamp(std::fabs(c.x - chest.x) / 0.095f, 0.7f, 1.4f);
        // Footprint (ADR-0644): base width about 15 cm, narrower towards the sternum than towards
        // the armpit; the upper pole runs further up the chest than the lower pole runs down to
        // the inframammary fold.
        // ADR-0685: the base widens with volume (cup size grows the base, not only the projection);
        // a fixed base with a growing projection drew a cone.
        const float base = 1.0f + 0.5f * std::max(0.0f, k);
        const float r_med = 0.065f * spread * base, r_lat = 0.085f * spread * (1.0f + 0.25f * std::max(0.0f, k)), r_up = 0.095f * spread * base,
                    r_down = 0.07f * spread * base;
        // The cleavage and bust-height fields keep the unscaled footprint: scaled, the lift reached
        // the base of the neck.
        const float f_lat = 0.085f * spread, f_up = 0.095f * spread, f_down = 0.07f * spread;
        const float rx = 0.5f * (r_med + r_lat), rz = 0.2f * spread;
        const float cy = kside[0] > 0.0f || kside[1] > 0.0f ? c.y - 0.015f * spread : c.y;
        // The profile uses the straight elliptical distance (smooth). A surface distance in the same
        // metric (Dijkstra on mesh edges, cut at 1.5) gates it: skin below a fold is reachable only
        // through the fold's depth, so its surface distance is much longer than its straight one
        // and the belly under a full bust stays put.
        std::vector<float> dist(A.np, 1.5f);
        using Item = std::pair<float, std::uint32_t>;
        std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
        dist[ci] = 0.0f;
        open.emplace(0.0f, ci);
        while (!open.empty()) {
            const auto [d0, u] = open.top();
            open.pop();
            if (d0 > dist[u]) continue;
            for (std::uint32_t e = A.tri_start[u]; e < A.tri_start[u + 1]; ++e) {
                const std::uint32_t t = A.tri_of[e];
                for (std::size_t k3 = 0; k3 < 3; ++k3) {
                    const std::uint32_t v = A.map[A.tri[3 * t + k3]];
                    if (v == u) continue;
                    const Vec3 dv = P[v] - P[u];
                    const float ry = (P[v].y + P[u].y) * 0.5f > c.y ? r_up : r_down;
                    const float step = std::sqrt((dv.x / rx) * (dv.x / rx) + (dv.y / ry) * (dv.y / ry) + (dv.z / rz) * (dv.z / rz));
                    const float nd = d0 + step;
                    if (nd < dist[v]) {
                        dist[v] = nd;
                        open.emplace(nd, v);
                    }
                }
            }
        }
        // ADR-0652: the radius changes from one side of the centre to the other through a 2 cm
        // blend, and max(0, x) is a soft ramp. A hard switch on the lines through the centre gave
        // the surface a different slope on each side: a 45-58 degree ridge ran straight down from
        // the nipple to the fold (and a weaker one across it).
        const auto ndiv = [](float v, float r_neg, float r_pos) {
            constexpr float kBlend = 0.02f;
            return v / (0.5f * (r_pos + r_neg) + 0.5f * (r_pos - r_neg) * v / std::sqrt(v * v + kBlend * kBlend));
        };
        const auto ramp = [](float x) { return 0.5f * (x + std::sqrt(x * x + 0.15f * 0.15f)) - 0.075f; };
        for (std::uint32_t p = 0; p < A.np; ++p) {
            const Vec3 q = P[p];
            const float out = (q.x - c.x) * sx; // positive towards the armpit
            const float dx = ndiv(out, r_med, r_lat);
            // The gate compares against the straight distance from the bust point; the growing
            // profile is centred a little lower (cy), so the lower pole holds more of the volume.
            const float dyg = ndiv(q.y - c.y, r_down, r_up);
            const float dy = ndiv(q.y - cy, r_down, r_up);
            const float dz = (q.z - c.z) / rz;
            const float r2 = dx * dx + dy * dy;
            if (r2 >= 1.0f) continue;
            // Edge paths overestimate the distance by up to about a fifth off the mesh lines
            // through the centre and not at all along them; without an allowance for that the
            // gate took ~10% off the mound everywhere except one vertical line of edges, which
            // stood out as a ridge (ADR-0652). A fold's detour is far longer.
            const float straight = std::sqrt(dx * dx + dyg * dyg + dz * dz);
            // The allowance fades out over the outer footprint and round the side of the chest
            // (depth counts), so the mound still ends where it did.
            const float allow = (0.25f * straight + 0.04f) * (1.0f - smooth((r2 + dz * dz - 0.4f) / 0.4f));
            const float gate = 1.0f - smooth((dist[p] - straight - allow) / 0.3f);
            if (gate <= 0.0f) continue;
            float w = 0;
            for (std::size_t s = 0; s < 4; ++s) {
                const int j = int(A.joints[p][s]);
                if (std::find(kExclude.begin(), kExclude.end(), j) != kExclude.end()) w += A.weights[p][s];
            }
            const float mask = (1.0f - smooth(w / 0.35f)) * smooth((q.z - chest.z) / 0.06f) * smooth((n[p].z + 0.1f) / 0.6f);
            if (mask <= 0.0f) continue;
            float f;
            if (k > 0.0f) {
                // Volume profile (ADR-0685): each pole is the cap of an ellipsoid cut by the chest,
                // g(u) = (sqrt(1 - u^2 (1 - s^2)) - s) / (1 - s), so the breast reads as a round
                // volume sitting on the chest, not a cone. s is where the ellipsoid meets the chest:
                // small s gives a full pole that turns into the chest at a defined fold, large s a
                // shallow slope. The lower pole is full (s 0.3); the upper pole is shallower (s 0.5)
                // and blends into the chest over a wider band. Ptosis empties the upper pole
                // (s towards 0.85), lift fills it (s towards 0.2). The cap is multiplied by a C1 edge
                // fade so the fold is soft at the mesh's 1.5 cm spacing.
                const float r = std::sqrt(r2);
                const auto cap = [](float u2, float s0) {
                    return (std::sqrt(std::max(0.0f, 1.0f - u2 * (1.0f - s0 * s0))) - s0) / (1.0f - s0);
                };
                const float s_up = ptosis >= 0.0f ? 0.5f + 0.35f * ptosis : 0.5f + 0.3f * ptosis;
                const float low = cap(r2, 0.3f) * smooth((1.0f - r) / 0.22f);
                const float up = cap(r2, s_up) * smooth((1.0f - r) / 0.45f);
                const float dir_y = r > 1e-4f ? dy / r : 0.0f, dir_out = r > 1e-4f ? std::max(0.0f, ramp(dx)) / r : 0.0f;
                const float t = 0.5f + (smooth((dir_y + 0.35f + 0.45f * dir_out) / 0.7f) - 0.5f) * smooth(r / 0.5f);
                f = (low + (up - low) * t) * mask * gate;
            } else {
                f = (1.0f - r2) * (1.0f - r2) * mask * gate;
            }
            // 6 cm forward at the 0.5 clamp; flattening is gentler (1.8 cm back at -0.3).
            const float d = (k > 0.0f ? 0.13f : 0.06f) * k * f;
            // The lower pole also falls a little (up to a fifth of its projection), which rounds
            // its curve towards the fold; the fold itself (f = 0) does not move.
            // ADR-0657: ptosis adds to the fall of the lower pole and drops the whole mound by up to
            // a quarter of its local projection; lift raises it by up to a tenth.
            const float fall = k > 0.0f ? d * ((0.2f + 0.25f * ptosis) * smooth(-dy / 0.3f) +
                                               (ptosis >= 0.0f ? 0.25f : 0.1f) * ptosis * (1.0f - smooth(r2 / 0.9f)))
                                        : 0.0f;
            P[p] = q + Vec3{sx * 0.15f * std::max(0.0f, d) * std::max(0.0f, ramp(dx)), -fall, d};
        }
        // ADR-0680: cleavage, the shape a push-up top gives. A smooth field over the mound, its
        // footprint widened towards the sternum, moves the tissue towards the midline (3 cm at +1
        // on a 19 cm nipple spacing), up 1.8 cm and forward 1 cm; it fades to nothing within 6 cm of
        // the midline, so the sternum stays put and the inner slopes steepen into a cleft. Negative
        // values set the mounds apart instead (no lift). Its slope across x stays under 0.8, so the
        // skin never folds over itself.
        if (cleavage != 0.0f && k > 0.0f) {
            const float rm = r_med * 1.4f, gain = std::min(1.0f, k / 0.2f);
            for (std::uint32_t p = 0; p < A.np; ++p) {
                const Vec3 q = P[p];
                const float ax = (q.x - chest.x) * sx;
                if (ax <= 0.0f) continue;
                const float ex = ndiv((q.x - c.x) * sx, rm, f_lat), ey = ndiv(q.y - cy, f_down, f_up);
                const float e2 = ex * ex + ey * ey;
                if (e2 >= 1.0f) continue;
                float w = 0;
                for (std::size_t s = 0; s < 4; ++s) {
                    const int j = int(A.joints[p][s]);
                    if (std::find(kExclude.begin(), kExclude.end(), j) != kExclude.end()) w += A.weights[p][s];
                }
                const float mask = (1.0f - smooth(w / 0.35f)) * smooth((q.z - chest.z) / 0.06f) * smooth((n[p].z + 0.1f) / 0.6f);
                // ADR-0685: a plateau, so the mound moves as a whole; a peaked field pulled its centre
                // further than its edges and drew the breast into a cone.
                // The inward push is peaked (a plateau drove the inner slopes into each other); the
                // lift and forward push are a plateau so the mound rises as a whole (ADR-0685): the
                // peaked lift pulled the centre further than the edges and drew the breast into a cone.
                const float side_fade = mask * smooth(ax / 0.06f) * gain;
                const float h = (1.0f - e2) * (1.0f - e2) * side_fade;
                const float hp = (1.0f - smooth((std::sqrt(e2) - 0.55f) / 0.45f)) * side_fade;
                if (h <= 0.0f && hp <= 0.0f) continue;
                const float lift = std::max(0.0f, cleavage);
                P[p] = q + Vec3{-sx * cleavage * 0.03f * spread * h, lift * 0.018f * spread * hp, lift * 0.01f * hp};
            }
        }
        // ADR-0682: bust height. The mound with its inframammary fold moves up (or down) as a whole,
        // 2.5 cm at +1, over a footprint taller than the mound's (the fold travels with it); the
        // field fades within 4 cm of the midline and under the arm. Its vertical slope stays under
        // 0.6, so the upper pole compresses smoothly and never folds.
        if (bust_height != 0.0f && k > 0.0f) {
            const float gain = std::min(1.0f, k / 0.2f), ru = f_up * 1.25f, rd = f_down * 1.5f;
            for (std::uint32_t p = 0; p < A.np; ++p) {
                const Vec3 q = P[p];
                const float ax = (q.x - chest.x) * sx;
                if (ax <= 0.0f) continue;
                const float ex = ndiv((q.x - c.x) * sx, r_med * 1.3f, f_lat * 1.1f), ey = ndiv(q.y - cy, rd, ru);
                const float e2 = ex * ex + ey * ey;
                if (e2 >= 1.0f) continue;
                float w = 0;
                for (std::size_t s = 0; s < 4; ++s) {
                    const int j = int(A.joints[p][s]);
                    if (std::find(kExclude.begin(), kExclude.end(), j) != kExclude.end()) w += A.weights[p][s];
                }
                const float mask = (1.0f - smooth(w / 0.35f)) * smooth((q.z - chest.z) / 0.05f) * smooth((n[p].z + 0.3f) / 0.6f);
                const float h = (1.0f - smooth((std::sqrt(e2) - 0.55f) / 0.45f)) * mask * smooth(ax / 0.04f) * gain; // plateau (ADR-0685)
                if (h > 0.0f) P[p] = q + Vec3{0, bust_height * 0.025f * spread * h, 0};
            }
        }
    }
}

// Lower belly (ADR-0650). MHR's mean and its frame recipe carry the scan population's abdomen,
// which on the female side bulges ahead of the lower ribs. The front midline profile between the
// pubic mons (2 cm below the Hips joint) and the lower sternum (3 cm above the Chest joint) is
// sampled in 1 cm bins and compared with the straight chord between its ends. k < 0 removes that
// fraction of the bulge beyond a 4 mm allowance (a lean abdomen keeps a slight convexity), k > 0
// adds a rounded belly up to 3 cm forward, peaking just below the navel. The change fades across the
// front of the torso (full within 30 % of the hip joints' spacing, none beyond 1.25 times it), on
// surfaces that face forward and away from the arms, so the flanks, hips and back do not move.
void apply_belly(const Asset& A, float k, std::vector<Vec3>& P, const std::array<Vec3, kLayoutJoints>& J) {
    if (!std::isfinite(k) || k == 0.0f) return;
    k = std::clamp(k, -1.0f, 1.0f);
    const Vec3 hips = J[std::size_t(layout_index("Hips"))], chest = J[std::size_t(layout_index("Chest"))];
    const float spacing = std::fabs(J[std::size_t(layout_index("UpperLeg.L"))].x - J[std::size_t(layout_index("UpperLeg.R"))].x);
    const float y0 = hips.y - 0.02f, y1 = chest.y + 0.03f;
    if (y1 < y0 + 0.12f || spacing < 0.05f) return;
    const float bin = 0.01f;
    const int nb = int(std::ceil((y1 - y0) / bin)) + 1;
    std::vector<float> fz(std::size_t(nb), -kInf);
    for (std::uint32_t p = 0; p < A.np; ++p) {
        const Vec3 q = P[p];
        if (std::fabs(q.x - hips.x) > 0.025f || q.z < hips.z || q.y < y0 - 0.5f * bin || q.y > y1 + 0.5f * bin) continue;
        const int b = std::clamp(int(std::lround((q.y - y0) / bin)), 0, nb - 1);
        fz[std::size_t(b)] = std::max(fz[std::size_t(b)], q.z);
    }
    // The chord runs between the lowest and highest sampled bins (the midline below the navel is
    // sparse on some bodies); bins outside that span are left alone. Gaps inside it fill linearly.
    int lo = 0, hi = nb - 1;
    while (lo < nb && !std::isfinite(fz[std::size_t(lo)])) ++lo;
    while (hi > lo && !std::isfinite(fz[std::size_t(hi)])) --hi;
    if (hi - lo < 8 || float(lo) * bin > 0.10f) return;
    for (int b = 0; b < lo; ++b) fz[std::size_t(b)] = fz[std::size_t(lo)];
    for (int b = hi + 1; b < nb; ++b) fz[std::size_t(b)] = fz[std::size_t(hi)];
    for (int b = 1, last = 0; b < nb; ++b) {
        if (!std::isfinite(fz[std::size_t(b)])) continue;
        for (int m = last + 1; m < b; ++m)
            fz[std::size_t(m)] = fz[std::size_t(last)] + (fz[std::size_t(b)] - fz[std::size_t(last)]) * float(m - last) / float(b - last);
        last = b;
    }
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<float> t = fz;
        for (int b = 1; b + 1 < nb; ++b) t[std::size_t(b)] = 0.25f * fz[std::size_t(b - 1)] + 0.5f * fz[std::size_t(b)] + 0.25f * fz[std::size_t(b + 1)];
        fz = std::move(t);
    }
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    std::vector<float> move(std::size_t(nb), 0.0f); // forward (+) or back (-), per bin
    for (int b = 0; b < nb; ++b) {
        const float t = float(b) / float(nb - 1);
        if (k < 0.0f) {
            if (b < lo || b > hi) continue;
            const float chord = fz[std::size_t(lo)] + (fz[std::size_t(hi)] - fz[std::size_t(lo)]) * float(b - lo) / float(hi - lo);
            move[std::size_t(b)] = k * std::max(0.0f, fz[std::size_t(b)] - chord - 0.004f);
        } else {
            const float u = std::clamp((t - 0.05f) / 0.8f, 0.0f, 1.0f); // peak at t = 0.4
            move[std::size_t(b)] = k * 0.03f * std::pow(std::sin(3.14159265f * std::pow(u, 0.75f)), 2.0f);
        }
    }
    static const std::array<int, 8> kArms = {layout_index("UpperArm.L"), layout_index("UpperArm.R"), layout_index("UpperArmTwist.L"),
                                             layout_index("UpperArmTwist.R"), layout_index("LowerArm.L"), layout_index("LowerArm.R"),
                                             layout_index("Hand.L"), layout_index("Hand.R")};
    std::vector<Vec3> n;
    position_normals(A, P, n);
    for (std::uint32_t p = 0; p < A.np; ++p) {
        const Vec3 q = P[p];
        if (q.y <= y0 || q.y >= y1 || q.z <= hips.z) continue;
        const float fb = (q.y - y0) / bin;
        const int b = std::min(int(fb), nb - 2);
        const float d = move[std::size_t(b)] + (move[std::size_t(b + 1)] - move[std::size_t(b)]) * (fb - float(b));
        if (d == 0.0f) continue;
        const float lat = 1.0f - smooth((std::fabs(q.x - hips.x) / spacing - 0.3f) / 0.95f);
        if (lat <= 0.0f) continue;
        float arm = 0.0f;
        for (std::size_t s4 = 0; s4 < 4; ++s4)
            if (std::find(kArms.begin(), kArms.end(), int(A.joints[p][s4])) != kArms.end()) arm += A.weights[p][s4];
        const float w = lat * smooth((n[p].z + 0.2f) / 0.7f) * (1.0f - smooth(arm / 0.3f));
        P[p].z += d * w;
    }
}

// Buttock form (ADR-0732). MHR's mean averages the two cheeks into one mass: across the back of the
// pelvis the skin falls in a straight V, 10 cm wide, to the midline, and down the side the buttock
// is furthest back at the Hips joint's height and slopes forward in a straight ramp to the thigh,
// with no rounded underside and no crease. Two steps, per side, on back-facing skin away from the
// arms, scaled with the pelvis (the hip joints' spacing) and the torso's length:
// 1. Rounding: in 1 cm bins from 4 cm above to 15 cm below the Hips joint, the cheek's crown (its
//    most posterior point between 0.2 and 0.6 hip spacings out) and the cleft floor (the midline)
//    are measured. Skin medial to the crown is pulled back onto an ellipse from the crown to the
//    floor, so each cheek stays convex until it meets the other in a narrow crease; the cleft keeps
//    its depth. Only skin in front of the ellipse moves, and only backwards.
// 2. Projection: the cheek rises from the iliac crest to a peak 7.5 cm below the Hips joint, then
//    rounds under in 5.5 cm to the gluteal fold (the line ADR-0654 stamps), with the top of the
//    thigh just under the fold moved 4 mm forward so the fold reads as an undercut. The peak is
//    18 mm on the feminine form and 12 mm on the masculine one; `k` (SkinDetail::glutes) scales
//    it 0.4 .. 1.6 times and the rounding 0.5 .. 1 times.
void apply_glutes(const Asset& A, float k, float form, std::vector<Vec3>& P, const std::array<Vec3, kLayoutJoints>& J) {
    k = std::isfinite(k) ? std::clamp(k, -1.0f, 1.0f) : 0.0f;
    form = std::isfinite(form) ? std::clamp(form, -1.0f, 1.0f) : 0.0f;
    const Vec3 hips = J[std::size_t(layout_index("Hips"))], neck = J[std::size_t(layout_index("Neck"))];
    const float spacing = std::fabs(J[std::size_t(layout_index("UpperLeg.L"))].x - J[std::size_t(layout_index("UpperLeg.R"))].x);
    const float s = std::clamp((neck.y - hips.y) / 0.518f, 0.6f, 1.6f); // the mean torso is 0.518 m
    if (spacing < 0.05f) return;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    static const std::array<int, 8> kArms = {layout_index("UpperArm.L"), layout_index("UpperArm.R"), layout_index("UpperArmTwist.L"),
                                             layout_index("UpperArmTwist.R"), layout_index("LowerArm.L"), layout_index("LowerArm.R"),
                                             layout_index("Hand.L"), layout_index("Hand.R")};
    const float y_top = hips.y + 0.04f * s, y_bot = hips.y - 0.15f * s, bin = 0.01f * s;
    // Candidates: behind the Hips joint, within the band (and the thigh's top under the fold) and
    // within 1.2 hip spacings of the midline; normals from their own triangles only.
    std::vector<std::uint32_t> cand;
    std::vector<float> gate;
    for (std::uint32_t p = 0; p < A.np; ++p) {
        const Vec3 q = P[p];
        if (q.z >= hips.z || q.y < y_bot - 0.06f * s || q.y > y_top + bin || std::fabs(q.x - hips.x) > 1.2f * spacing) continue;
        float arm = 0.0f;
        for (std::size_t s4 = 0; s4 < 4; ++s4)
            if (std::find(kArms.begin(), kArms.end(), int(A.joints[p][s4])) != kArms.end()) arm += A.weights[p][s4];
        if (arm >= 0.2f) continue;
        Vec3 acc{0, 0, 0};
        for (std::uint32_t e = A.tri_start[p]; e < A.tri_start[p + 1]; ++e) {
            const std::uint32_t t = A.tri_of[e];
            const std::uint32_t a = A.map[A.tri[3 * t]], b = A.map[A.tri[3 * t + 1]], c = A.map[A.tri[3 * t + 2]];
            acc = acc + math::cross(P[b] - P[a], P[c] - P[a]);
        }
        const float l = len(acc);
        const float nz = l > 1e-12f ? acc.z / l : 0.0f;
        const float g = smooth((-nz + 0.1f) / 0.5f) * (1.0f - smooth(arm / 0.2f));
        if (g <= 0.0f) continue;
        cand.push_back(p);
        gate.push_back(g);
    }
    const int nb = int(std::ceil((y_top - y_bot) / bin)) + 1;
    const float round = 0.75f + 0.25f * k;
    for (int side = 0; side < 2; ++side) {
        const float sx = side == 0 ? 1.0f : -1.0f;
        // 1. Rounding.
        std::vector<float> crown_z(std::size_t(nb), kInf), crown_u(std::size_t(nb), 0.0f), floor_z(std::size_t(nb), -kInf);
        for (std::size_t ci = 0; ci < cand.size(); ++ci) {
            const std::uint32_t p = cand[ci];
            const Vec3 q = P[p];
            const float u = sx * (q.x - hips.x);
            if (u < -0.004f || q.y < y_bot - bin || q.y > y_top + bin) continue;
            const int b = std::clamp(int(std::lround((q.y - y_bot) / bin)), 0, nb - 1);
            if (u > 0.2f * spacing && u < 0.6f * spacing && q.z < crown_z[std::size_t(b)]) {
                crown_z[std::size_t(b)] = q.z;
                crown_u[std::size_t(b)] = u;
            }
            if (u < 0.006f * s) floor_z[std::size_t(b)] = std::max(floor_z[std::size_t(b)], q.z);
        }
        // Bins without a midline vertex take their neighbours' floor; bins without either stay put.
        for (int pass = 0; pass < 3; ++pass)
            for (int b = 0; b < nb; ++b) {
                if (std::isfinite(floor_z[std::size_t(b)])) continue;
                const float lo = b > 0 ? floor_z[std::size_t(b - 1)] : -kInf, hi = b + 1 < nb ? floor_z[std::size_t(b + 1)] : -kInf;
                if (std::isfinite(lo) && std::isfinite(hi)) floor_z[std::size_t(b)] = 0.5f * (lo + hi);
                else if (std::isfinite(lo)) floor_z[std::size_t(b)] = lo;
                else if (std::isfinite(hi)) floor_z[std::size_t(b)] = hi;
            }
        for (std::size_t ci = 0; ci < cand.size(); ++ci) {
            const std::uint32_t p = cand[ci];
            const float g = gate[ci];
            const Vec3 q = P[p];
            const float u = sx * (q.x - hips.x);
            if (u <= 0.0f || q.y < y_bot || q.y > y_top) continue;
            const float fb = (q.y - y_bot) / bin;
            const int b = std::min(int(fb), nb - 2);
            const float f = fb - float(b);
            const std::size_t b0 = std::size_t(b), b1 = std::size_t(b + 1);
            if (!std::isfinite(crown_z[b0]) || !std::isfinite(crown_z[b1]) || !std::isfinite(floor_z[b0]) || !std::isfinite(floor_z[b1])) continue;
            const float cz = crown_z[b0] + (crown_z[b1] - crown_z[b0]) * f, cu = crown_u[b0] + (crown_u[b1] - crown_u[b0]) * f;
            const float fz = floor_z[b0] + (floor_z[b1] - floor_z[b0]) * f;
            if (u >= cu || cu <= 0.0f || fz <= cz) continue;
            const float d = (cu - u) / cu;
            const float target = cz + (fz - cz) * (1.0f - std::sqrt(std::max(0.0f, 1.0f - d * d)));
            if (target >= q.z) continue;
            // Full from 3 cm below the Hips joint to 13 cm below; fades out above (the sacrum) and below (the thighs part).
            const float dy = (q.y - hips.y) / s;
            const float vert = smooth((0.04f - dy) / 0.07f) * smooth((dy + 0.15f) / 0.02f);
            P[p].z += (target - q.z) * vert * g * round;
        }
        // 2. Projection and fold.
        const float amp = (0.015f - 0.003f * form) * (1.0f + 0.6f * k);
        for (std::size_t ci = 0; ci < cand.size(); ++ci) {
            const std::uint32_t p = cand[ci];
            const float g = gate[ci];
            const Vec3 q = P[p];
            const float u = sx * (q.x - hips.x) / spacing;
            if (u <= 0.0f) continue;
            const float lat = smooth(u / 0.12f) * (1.0f - smooth((u - 0.55f) / 0.30f));
            if (lat <= 0.0f) continue;
            const float dy = (q.y - hips.y) / s;
            const float fold = -0.127f + 0.22f * std::max(0.0f, u * spacing / s - 0.025f); // ADR-0654's fold line
            const float peak = fold + 0.055f;
            float v = 0.0f;
            if (dy >= peak) v = smooth((0.03f - dy) / (0.03f - peak));
            else if (dy >= fold) {
                const float t = (peak - dy) / (peak - fold);
                v = std::sqrt(std::max(0.0f, 1.0f - t * t)); // rounds under: an ellipse quadrant down to the fold
                v = 1.0f - (1.0f - v) * 0.85f;
                v *= 1.0f - smooth((t - 0.75f) / 0.25f);
            } else if (dy > fold - 0.05f)
                v = -(0.004f / std::max(amp, 1e-4f)) * std::sin(3.14159265f * (fold - dy) / 0.05f); // the thigh's top, 4 mm forward
            P[p].z -= amp * v * lat * g;
        }
    }
}

// ADR-0722: landmark relief narrower than the mesh shows its triangles (a hard V and a ridge across
// the lower back, where MHR's rings around the sacrum change density). Where the mean edge to a
// vertex's neighbours is longer than 8 mm (full at 16 mm), the relief added there is blended with its neighbours'
// (three passes, up to half), so the coarse patches carry it as a smooth form. The face and hands,
// at 2-6 mm, and the front of the torso (whose ASIS and tendinous intersections are meant to be
// crisp) are untouched: only back-facing skin between 15 cm below the Hips joint and the Chest
// joint less 6 cm (clear of the chest tape) is blended.
void smooth_coarse_relief(const Asset& A, const std::vector<Vec3>& n, float y0, float y1, const std::vector<Vec3>& before,
                          std::vector<Vec3>& P) {
    const std::size_t np = std::min<std::size_t>(A.np, P.size());
    if (A.tri_start.size() < np + 1 || n.size() < np) return;
    std::vector<Vec3> d(np), tmp(np);
    std::vector<float> k(np, 0.0f);
    for (std::size_t p = 0; p < np; ++p) d[p] = P[p] - before[p];
    for (std::size_t p = 0; p < np; ++p) {
        float sum = 0;
        int cnt = 0;
        for (std::uint32_t i = A.tri_start[p]; i < A.tri_start[p + 1]; ++i) {
            const std::uint32_t t = A.tri_of[i];
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t q = A.map[A.tri[3 * t + std::uint32_t(e)]];
                if (q == p) continue;
                sum += len(before[q] - before[p]), ++cnt;
            }
        }
        if (cnt == 0) continue;
        const float x = std::clamp((sum / float(cnt) - 0.008f) / 0.008f, 0.0f, 1.0f);
        if (before[p].y < y0 || before[p].y > y1) continue;
        const float back = std::clamp((-n[p].z - 0.2f) / 0.4f, 0.0f, 1.0f); // back-facing skin only
        k[p] = 0.5f * x * x * (3.0f - 2.0f * x) * back * back * (3.0f - 2.0f * back);
    }
    for (int pass = 0; pass < 3; ++pass) {
        for (std::size_t p = 0; p < np; ++p) {
            tmp[p] = d[p];
            if (k[p] <= 0.0f) continue;
            Vec3 sum{0, 0, 0};
            int cnt = 0;
            for (std::uint32_t i = A.tri_start[p]; i < A.tri_start[p + 1]; ++i) {
                const std::uint32_t t = A.tri_of[i];
                for (int e = 0; e < 3; ++e) {
                    const std::uint32_t q = A.map[A.tri[3 * t + std::uint32_t(e)]];
                    if (q != p) sum = sum + d[q], ++cnt;
                }
            }
            if (cnt) tmp[p] = d[p] * (1.0f - k[p]) + sum * (k[p] / float(cnt));
        }
        d.swap(tmp);
    }
    for (std::size_t p = 0; p < np; ++p) P[p] = before[p] + d[p];
}

// Body landmarks (ADR-0645, mimic_body_detail.cpp): clavicles, neck tendons, spine, scapulae,
// elbows, knees and ankles, each region faded by this body's soft-tissue thickness against the
// mean body's.
std::array<float, 2> apply_landmarks(const Asset& A, float strength, float masculine, float muscle, std::vector<Vec3>& P,
                                     const std::array<Vec3, kLayoutJoints>& J, Body::LandmarkFade* fade = nullptr,
                                     const std::vector<Vec3>* probe = nullptr) {
    static const detail::BodyDetailRef ref = [&A] {
        std::array<Vec3, kLayoutJoints> J0{};
        for (int j = 0; j < kLayoutJoints; ++j)
            J0[std::size_t(j)] = regress(A, A.pos, std::size_t(j));
        return detail::BodyDetailRef{true, detail::detail_thickness(A.pos, J0)};
    }();
    std::array<float, 2> softness{1.0f, 1.0f};
    // ADR-0685: the soft-tissue probes read the torso before the bust was grown (probe), so breast
    // volume does not count as fat and fade the landmarks of the whole body.
    auto vis = detail::detail_visibility(ref, probe ? *probe : P, J, &softness);
    // The landmarks slider (ADR-0646): -1 none, +1 twice the default.
    const float gain = 1.0f + std::clamp(strength, -1.0f, 1.0f);
    for (auto& side : vis)
        for (float& v : side)
            v *= gain;
    if (fade) {
        static_assert(detail::kDetailRegions == 7);
        fade->ok = true;
        fade->masculine = masculine;
        for (std::size_t k = 0; k < 2; ++k)
            for (std::size_t r = 0; r < detail::kDetailRegions; ++r)
                fade->visibility[k][r] = vis[k][r];
    }
    if (gain > 0.0f) {
        std::vector<Vec3> n;
        position_normals(A, P, n);
        const std::vector<Vec3> before = P;
        detail::apply_body_detail(P, {n, A.joints, A.weights, J, masculine}, vis);
        smooth_coarse_relief(A, n, J[std::size_t(layout_index("Hips"))].y - 0.15f, J[std::size_t(layout_index("Chest"))].y - 0.06f, before, P);
        // ADR-0698: limb muscle bellies, on the same normals. They fade only with torso fat
        // (softness), not with the limb probes: those also follow the skeleton (narrow shoulders
        // read as a thicker elbow), which would move the tape measurements.
        detail::DetailVisibility mvis{};
        for (std::size_t k = 0; k < 2; ++k)
            for (float& v : mvis[k]) {
                const float x = std::clamp((1.4f - softness[k]) / 0.4f, 0.0f, 1.0f);
                v = x * x * (3.0f - 2.0f * x);
            }
        detail::apply_muscles(P, {n, A.joints, A.weights, J, masculine}, mvis, detail::muscle_definition(muscle) * std::min(gain, 1.5f));
    }
    return softness;
}

// External genitalia and perineum (ADR-0790) on the region refined at load. The refined
// positions are edge midpoints on MHR's 15-50 mm groin facets, so a Taubin pass (as for the chest,
// ADR-0724) first rounds the base surface; then every region position moves along a smoothed
// normal by the anatomical height field at its template (s, u), scaled with the hip-joint span.
// Surfaces that face sideways (the inner thighs that close in on the groin) are left alone.
void apply_genitals(const Asset& A, const mimic::Genitals& g, std::vector<Vec3>& P, const std::array<Vec3, kLayoutJoints>& J) {
    if (g.vulva <= 0.0f || A.gen_ids.empty() || A.gen_hip_span <= 0.0f) return;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    const std::size_t n = A.gen_ids.size();
    const float span = math::length(J[std::size_t(layout_index("UpperLeg.L"))] - J[std::size_t(layout_index("UpperLeg.R"))]);
    const float k = std::clamp(span / A.gen_hip_span, 0.7f, 1.4f);
    std::vector<Vec3> step(n);
    for (int pass = 0; pass < 2 * 8; ++pass) {
        const float lambda = pass % 2 == 0 ? 0.5f : -0.53f;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t b = A.gen_ring_start[i], e = A.gen_ring_start[i + 1];
            if (b == e) {
                step[i] = Vec3{0, 0, 0};
                continue;
            }
            Vec3 m{0, 0, 0};
            for (std::uint32_t r = b; r < e; ++r) m = m + P[A.gen_ring[r]];
            step[i] = (m * (1.0f / float(e - b)) - P[A.gen_ids[i]]) * (lambda * smooth(A.gen_w[i] * 1.5f) * g.vulva);
        }
        for (std::size_t i = 0; i < n; ++i) P[A.gen_ids[i]] = P[A.gen_ids[i]] + step[i];
    }
    std::vector<Vec3> all;
    position_normals(A, P, all);
    std::vector<Vec3> nrm(n), tmp(n);
    for (std::size_t i = 0; i < n; ++i) nrm[i] = all[A.gen_ids[i]];
    // Smooth the normals over the region (about 6 mm on the finest patch), so the height field is
    // laid over the large-scale form and cannot fold where the fine triangles turn.
    for (int pass = 0; pass < 10; ++pass) {
        for (std::size_t i = 0; i < n; ++i) {
            Vec3 m = nrm[i];
            for (std::uint32_t r = A.gen_ring_start[i]; r < A.gen_ring_start[i + 1]; ++r) {
                const std::uint32_t q = A.gen_ring[r];
                m = m + (A.gen_of[q] != ~0u ? nrm[A.gen_of[q]] : all[q]);
            }
            const float l = math::length(m);
            tmp[i] = l > 1e-9f ? m * (1.0f / l) : nrm[i];
        }
        std::swap(nrm, tmp);
    }
    detail::VulvaShape sh;
    sh.mons = 1.0f + 0.6f * g.mons;
    sh.majora = 1.0f + 0.5f * g.labia_majora;
    sh.minora = g.labia_minora;
    sh.hood = 1.0f + 0.5f * g.clitoral_hood;
    sh.clitoris = 1.0f + 0.5f * g.clitoris;
    sh.anus = 1.0f + 0.6f * g.anus;
    const float mm = 0.001f * k * g.vulva;
    std::vector<Vec3> off(n, Vec3{0, 0, 0});
    for (std::size_t i = 0; i < n; ++i) {
        // MHR's groin has a V groove along the midline (normals tilt about 40 degrees towards it
        // within a millimetre or two): displaced along those, the two labia minora crossed. Near
        // the midline the direction is turned into the sagittal plane, so both sides move in
        // parallel; from 6 mm out to 24 mm it returns to the smoothed surface normal.
        const float lateral = smooth((std::fabs(A.gen_su[i][1]) - 6.0f) / 18.0f);
        Vec3 dir = nrm[i];
        dir.x *= lateral;
        dir = math::normalize(dir);
        const float h = detail::vulva_height(A.gen_su[i][0], A.gen_su[i][1], sh);
        off[i] = dir * (h * mm * A.gen_w[i]);
    }
    // Fold guard: where a triangle of the region would turn over (its displaced normal more than
    // about 70 degrees from its base normal), the offsets at its corners are pulled back. The
    // height field is built not to fold on the scan template; this keeps extreme identities (a
    // narrow crotch, a very full mons) from doing so.
    std::vector<std::uint32_t> region_tris;
    for (std::size_t i = 0; i < n; ++i)
        for (std::uint32_t e = A.tri_start[A.gen_ids[i]]; e < A.tri_start[A.gen_ids[i] + 1]; ++e) {
            const std::uint32_t t = A.tri_of[e];
            bool all_in = true;
            for (std::uint32_t c = 0; c < 3; ++c) all_in = all_in && A.gen_of[A.map[A.tri[3 * t + c]]] != ~0u;
            if (all_in && A.map[A.tri[3 * t]] == A.gen_ids[i]) region_tris.push_back(t);
        }
    std::vector<char> bad(n, 0);
    for (int pass = 0; pass < 8; ++pass) {
        bool any = false;
        for (const std::uint32_t t : region_tris) {
            std::uint32_t g3[3];
            Vec3 b3[3], d3[3];
            for (std::uint32_t c = 0; c < 3; ++c) {
                g3[c] = A.gen_of[A.map[A.tri[3 * t + c]]];
                b3[c] = P[A.gen_ids[g3[c]]];
                d3[c] = b3[c] + off[g3[c]];
            }
            const Vec3 nb = math::cross(b3[1] - b3[0], b3[2] - b3[0]), nd = math::cross(d3[1] - d3[0], d3[2] - d3[0]);
            if (math::dot(nb, nd) < 0.35f * math::length(nb) * math::length(nd)) {
                for (const std::uint32_t c : g3) bad[c] = 1;
                any = true;
            }
        }
        if (!any) break;
        for (std::size_t i = 0; i < n; ++i)
            if (bad[i]) off[i] = off[i] * 0.6f, bad[i] = 0;
    }
    for (std::size_t i = 0; i < n; ++i) P[A.gen_ids[i]] = P[A.gen_ids[i]] + off[i];
}

// Navel and nipple-areola complexes (ADR-0646) on the sites refined at load.
Body::NippleMarks apply_micro(const Asset& A, const mimic::SkinDetail& sd, std::array<float, 2> softness, std::vector<Vec3>& P,
                 const std::array<Vec3, kLayoutJoints>& J) {
    const float torso = (J[std::size_t(layout_index("Neck"))].y - J[std::size_t(layout_index("Hips"))].y) / 0.518f;
    detail::MicroShape sh;
    sh.feminine = std::clamp(0.5f - 0.5f * sd.form, 0.0f, 1.0f);
    sh.areola = 1.0f + 0.3f * sd.areola;
    sh.nipple = 1.0f + 0.6f * sd.nipple;
    sh.navel = 1.0f + 0.5f * sd.navel;
    sh.softness = softness;
    sh.scale = std::clamp(torso, 0.5f, 1.5f);
    for (const detail::MicroSite& site : A.micro)
        detail::sculpt_micro(P, site, sh);
    // What the skin bake paints (ADR-0652): the same areola and nipple sizes as the sculpt, in
    // model units (generate scales them with the body), at the render vertex of each anchor.
    Body::NippleMarks m;
    const float f = sh.feminine, k = 0.001f * sh.scale;
    const auto mix = [f](float male, float female) { return male + (female - male) * f; };
    m.across = mix(13.5f, 20.0f) * sh.areola * k;
    m.up = mix(9.6f, 20.0f) * sh.areola * k;
    m.nipple = mix(3.5f, 6.5f) * k;
    m.feminine = f;
    for (std::size_t s = 0; s < 2 && s + 1 < A.micro.size(); ++s) {
        const detail::MicroSite& site = A.micro[s + 1];
        if (!site.ok || site.kind != detail::MicroKind::Nipple) continue;
        for (std::uint32_t v = 0; v < A.nr; ++v)
            if (A.map[v] == site.anchor) {
                m.vertex[P[site.anchor].x > 0.0f ? 0 : 1] = v;
                break;
            }
    }
    return m;
}

// Face shapes (ADR-0629): MHR's head components are global, so like the local girths these are
// Gamut sculpts layered on the identity. Each control is a displacement field d_k(p) * v_k,
// where the field is a C1 bump (1 - r^2)^2 over an ellipsoid centred on a landmark found on this
// face (nose tip, mouth rim, chin, cheekbone, jaw angle, brow) and sized in millimetres scaled by
// the face's eye spacing (63 mm adult). The field is gated by the vertex's skin weight on the
// head and jaw and by a keep-out around each eye (the eyeballs, lids, lashes and brows are fitted
// to the skin afterwards, so they follow the surface; the socket itself stays put). Mirrored
// pairs use one value for both sides. Displacements at +1 are FaceShapeInfo::mm.
// Ears (ADR-0733). MHR's ear is a refined patch about 60 mm tall, its helix 12-14 mm off the
// skull, centred 28 mm below and 82 mm behind each eye joint. Each ear's weight is an ellipse in
// the side view (38 mm high, 30 mm deep about that centre, full inside 85 % of it and none past
// 115 %) times how far the skin stands off the head (none 66 mm from the eyes' midline, full at
// 74 mm), so the skull behind it and the cheek in front stay put; offsets are in millimetres of
// this face (the eye spacing over 63 mm). The root is the front attachment, 20 mm ahead of the
// centre at 70 mm out.
//   EarSize: scales about the root by 1 + 0.15 k (past that the scalp triangles above the back
//   of the helix turn over).
//   EarProtrusion: k > 0 turns the ear out about the vertical axis through the root by 15 k
//   degrees; k < 0 pins it back, shrinking its offset from the skull plane (4 mm inside the root)
//   by up to half at the back of the helix and not at all at the root (a turn would shear the
//   ear's back surface against the skull).
// A pointed (elf) ear is not offered: the top of MHR's helix is a rim of 12 mm triangles that turn
// over under any lift large enough to read.
void apply_ears(const Asset& A, const std::array<float, kFaceShapeCount>& face, std::vector<Vec3>& P,
                const std::array<Vec3, kLayoutJoints>& J) {
    const auto val = [&](FaceShape f) {
        const float v = face[std::size_t(f)];
        return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
    };
    const float ks = val(FaceShape::EarSize), kp = val(FaceShape::EarProtrusion);
    if (ks == 0.0f && kp == 0.0f) return;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    const Vec3 eye[2] = {J[std::size_t(layout_index("Eye.L"))], J[std::size_t(layout_index("Eye.R"))]};
    const float cx = 0.5f * (eye[0].x + eye[1].x);
    const float mm = std::max(std::abs(eye[0].x - eye[1].x), 0.03f) / 63.0f;
    const int jh = layout_index("Head");
    const float ang = std::max(kp, 0.0f) * 15.0f * 3.14159265f / 180.0f, ca = std::cos(ang), sa = std::sin(ang);
    const float f = 1.0f + 0.15f * ks;
    for (std::uint32_t p = 0; p < A.np; ++p) {
        float head = 0;
        for (std::size_t s4 = 0; s4 < 4; ++s4)
            if (int(A.joints[p][s4]) == jh) head += A.weights[p][s4];
        if (head < 0.5f) continue;
        const Vec3 q = P[p];
        const int side = q.x >= cx ? 0 : 1;
        const float sx = side == 0 ? 1.0f : -1.0f;
        const Vec3& e = eye[side];
        const float y = (q.y - e.y) / mm + 28.0f, z = (q.z - e.z) / mm + 82.0f, out = sx * (q.x - cx) / mm;
        const float r = std::sqrt((y / 38.0f) * (y / 38.0f) + (z / 30.0f) * (z / 30.0f));
        const float w = (1.0f - smooth((r - 0.85f) / 0.3f)) * smooth((out - 66.0f) / 8.0f);
        if (w <= 0.0f) continue;
        // Ear-local millimetres from the root: u out from the head, v up, t forward.
        const float u0 = out - 70.0f, v0 = y, t0 = z - 20.0f;
        const float u1 = u0 * f, v1 = v0 * f, t1 = t0 * f;
        float u = u1, t = t1;
        if (kp > 0.0f) {
            u = u1 * ca - t1 * sa, t = u1 * sa + t1 * ca; // behind the root (t < 0) the skin turns out
        } else if (kp < 0.0f) {
            // Back against the head: the ear's offset from the skull plane (4 mm inside the root)
            // shrinks, most at the back of the helix, none at the root. A turn would shear the
            // ear's back surface against the skull.
            const float back = smooth(-t1 / 30.0f);
            u = (u1 + 4.0f) * (1.0f + 0.5f * kp * back) - 4.0f;
        }
        const Vec3 target{cx + sx * (u + 70.0f) * mm, e.y + (v1 - 28.0f) * mm, e.z + (t + 20.0f - 82.0f) * mm};
        P[p] = q + (target - q) * (w * head);
    }
}

// ADR-1641: Head Sculpt. Each handle with an offset moves the skin around its landmark, with a
// weight (1 - (d/r)^2)^2 of the distance d along the skin (Dijkstra over mesh edges from the
// landmark's nearest position), so the falloff follows the surface: the lips, lids and nostrils are
// separate sheets and do not pull each other. Paired handles act on the landmark nearest each side's
// mirror point. Offsets are mm at a 63 mm eye spacing, faded down the neck by the head weights.
void apply_sculpt(const Asset& A, const std::array<std::array<float, 3>, kSculptHandleCount>& sculpt,
                  const std::array<std::array<float, 3>, kSculptHandleCount>& side, std::vector<Vec3>& P,
                  const std::array<Vec3, kLayoutJoints>& J) {
    const auto lim = [](float v) { return std::isfinite(v) ? std::clamp(v, -kSculptLimitMm, kSculptLimitMm) : 0.0f; };
    bool any = false;
    for (std::size_t i = 0; i < kSculptHandleCount; ++i)
        for (int c = 0; c < 3; ++c) any |= lim(sculpt[i][std::size_t(c)]) != 0.0f || lim(side[i][std::size_t(c)]) != 0.0f;
    if (!any) return;
    const auto anchors = photo_landmarks();
    const auto at = [&](std::size_t k) {
        Vec3 q{0, 0, 0};
        const LandmarkAnchor& a = anchors[k];
        for (int c = 0; c < 3; ++c) {
            const std::uint32_t v = a.vertex[std::size_t(c)];
            if (v >= A.map.size()) return Vec3{kInf, kInf, kInf};
            q = q + P[A.map[v]] * a.weight[std::size_t(c)];
        }
        return q;
    };
    std::vector<Vec3> lm(anchors.size());
    for (std::size_t k = 0; k < anchors.size(); ++k) lm[k] = at(k);
    const Vec3 el = J[std::size_t(layout_index("Eye.L"))], er = J[std::size_t(layout_index("Eye.R"))];
    const float cx = 0.5f * (el.x + er.x);
    const float mm = std::max(std::abs(el.x - er.x), 0.03f) / 63.0f;
    const int jh = layout_index("Head"), jj = layout_index("Jaw"), jl = layout_index("Eye.L"), jr = layout_index("Eye.R");
    const auto head_w = [&](std::uint32_t p) {
        float w = 0;
        for (std::size_t s = 0; s < 4; ++s) {
            const int j = int(A.joints[p][s]);
            if (j == jh || j == jj || j == jl || j == jr) w += A.weights[p][s];
        }
        const float x = std::clamp(w / 0.8f, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    std::vector<Vec3> D(A.np, Vec3{0, 0, 0});
    std::vector<float> dist(A.np, kInf);
    std::vector<std::uint32_t> touched;
    const auto push = [&](std::size_t k, Vec3 off_mm, float radius_mm) {
        if (off_mm.x == 0.0f && off_mm.y == 0.0f && off_mm.z == 0.0f) return;
        if (!(lm[k].x < kInf)) return;
        // A flat core of 1.5 mm so the landmark itself moves by the full offset.
        const float r = radius_mm * mm, core = 1.5f * mm;
        using Item = std::pair<float, std::uint32_t>;
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
        for (int c = 0; c < 3; ++c) {
            const std::uint32_t v = A.map[anchors[k].vertex[std::size_t(c)]];
            const float d = math::length(P[v] - lm[k]);
            if (dist[v] == kInf) touched.push_back(v);
            if (d < dist[v]) dist[v] = d, q.push({d, v});
        }
        while (!q.empty()) {
            const auto [d, p] = q.top();
            q.pop();
            if (d > dist[p]) continue;
            const float t = std::max(d - core, 0.0f) / (r - core), w = (1 - t * t) * (1 - t * t) * head_w(p);
            D[p] = D[p] + off_mm * (mm * w);
            for (std::uint32_t e = A.tri_start[p]; e < A.tri_start[p + 1]; ++e)
                for (std::uint32_t corner = 0; corner < 3; ++corner) {
                    const std::uint32_t v = A.map[A.tri[3 * A.tri_of[e] + corner]];
                    if (v == p) continue;
                    const float nd = d + math::length(P[v] - P[p]);
                    if (nd < r && nd < dist[v]) {
                        if (dist[v] == kInf) touched.push_back(v);
                        dist[v] = nd;
                        q.push({nd, v});
                    }
                }
        }
        for (const std::uint32_t p : touched) dist[p] = kInf;
        touched.clear();
    };
    const auto handles = sculpt_handles();
    for (std::size_t i = 0; i < kSculptHandleCount; ++i) {
        const Vec3 a{lim(sculpt[i][0]), lim(sculpt[i][1]), lim(sculpt[i][2])};
        const Vec3 sd{lim(side[i][0]), lim(side[i][1]), lim(side[i][2])};
        const SculptHandleInfo& h = handles[i];
        const Vec3 l0 = lm[h.landmark];
        if (!h.paired) {
            push(h.landmark, a, h.radius_mm);
            continue;
        }
        // The landmark on the other side: the one nearest this one's mirror image.
        const Vec3 mirror{2 * cx - l0.x, l0.y, l0.z};
        std::size_t other = h.landmark;
        float best = kInf;
        for (std::size_t k = 0; k < lm.size(); ++k) {
            const float d = math::length(lm[k] - mirror);
            if (d < best) best = d, other = k;
        }
        const std::size_t left = l0.x > cx ? std::size_t(h.landmark) : other, right = l0.x > cx ? other : std::size_t(h.landmark);
        const Vec3 ol = a + sd, orr = a - sd;
        push(left, ol, h.radius_mm);
        push(right, Vec3{-orr.x, orr.y, orr.z}, h.radius_mm);
    }
    for (std::uint32_t p = 0; p < A.np; ++p) P[p] = P[p] + D[p];
    // Refined forefoot positions (>= base_np) are far from the head; nothing to propagate.
}

void apply_face(const Asset& A, const std::array<float, kFaceShapeCount>& face, std::vector<Vec3>& P,
                const std::array<Vec3, kLayoutJoints>& J) {
    std::array<float, kFaceShapeCount> v{};
    bool any = false;
    for (std::size_t i = 0; i < kFaceShapeCount; ++i) {
        v[i] = std::isfinite(face[i]) ? std::clamp(face[i], -1.0f, 1.0f) : 0.0f;
        any |= v[i] != 0.0f;
    }
    if (!any) return;
    const detail::MouthRim& M = mouth_rig(A.genital);
    if (!M.ok || M.rim.empty()) return;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    const Vec3 eye[2] = {J[std::size_t(layout_index("Eye.L"))], J[std::size_t(layout_index("Eye.R"))]};
    const Vec3 head = J[std::size_t(layout_index("Head"))];
    const float cx = 0.5f * (eye[0].x + eye[1].x);
    const float mm = std::max(std::abs(eye[0].x - eye[1].x), 0.03f) / 63.0f;
    const Vec3 ec = (eye[0] + eye[1]) * 0.5f;
    const int jh = layout_index("Head"), jj = layout_index("Jaw"), jl = layout_index("Eye.L"),
              jr = layout_index("Eye.R");
    std::vector<float> hw(A.np, 0.0f);
    for (std::uint32_t p = 0; p < A.np; ++p) {
        float w = 0;
        for (std::size_t s = 0; s < 4; ++s) {
            const int j = int(A.joints[p][s]);
            if (j == jh || j == jj || j == jl || j == jr) w += A.weights[p][s];
        }
        hw[p] = smooth(w / 0.8f);
    }
    // Landmarks on this face.
    Vec3 lo{kInf, kInf, kInf}, hi{-kInf, -kInf, -kInf};
    for (const std::uint32_t r : M.rim) {
        const Vec3 q = P[A.map[r]];
        lo = math::min(lo, q), hi = math::max(hi, q);
    }
    const Vec3 mouth = (lo + hi) * 0.5f;
    const float mouth_half = std::max(0.5f * (hi.x - lo.x), 15.0f * mm);
    // The most forward head vertex in a box (x, y in metres; tolerance in mm).
    const auto front = [&](float x, float y, float tx, float ty, float zmin) {
        Vec3 best{x, y, -kInf};
        for (std::uint32_t p = 0; p < A.np; ++p) {
            if (hw[p] < 0.5f) continue;
            const Vec3 q = P[p];
            if (std::abs(q.x - x) < tx * mm && std::abs(q.y - y) < ty * mm && q.z > zmin && q.z > best.z) best = q;
        }
        if (!std::isfinite(best.z)) best.z = ec.z;
        return best;
    };
    // The widest head vertex on one side in a slab (y in metres, z between z0 and z1).
    const auto widest = [&](float side, float y, float ty, float z0, float z1) {
        Vec3 best{cx, y, 0.5f * (z0 + z1)};
        float bx = -kInf;
        for (std::uint32_t p = 0; p < A.np; ++p) {
            if (hw[p] < 0.5f) continue;
            const Vec3 q = P[p];
            if (std::abs(q.y - y) > ty * mm || q.z < z0 || q.z > z1) continue;
            const float x = (q.x - cx) * side;
            if (x > bx) bx = x, best = q;
        }
        return best;
    };
    const Vec3 nose =
        front(cx, 0.5f * (ec.y + mouth.y), 10.0f, std::max(4.0f, 0.5f * (ec.y - mouth.y) / mm - 10.0f), head.z);
    const Vec3 chin = front(cx, mouth.y - 38.0f * mm, 8.0f, 14.0f, head.z);
    const Vec3 brow_mid = front(cx, ec.y + 18.0f * mm, 6.0f, 6.0f, head.z);
    std::array<Vec3, 2> zyg{}, gon{}, brow{};
    for (int s = 0; s < 2; ++s) {
        const float side = s == 0 ? 1.0f : -1.0f;
        gon[std::size_t(s)] = widest(side, mouth.y - 22.0f * mm, 6.0f, ec.z - 95.0f * mm, ec.z - 50.0f * mm);
        brow[std::size_t(s)] = front(cx + side * 26.0f * mm, ec.y + 20.0f * mm, 5.0f, 5.0f, head.z);
    }
    for (int s = 0; s < 2; ++s) // the malar point, on the cheek's front below the outer eye
        zyg[std::size_t(s)] = front(cx + (s == 0 ? 1.0f : -1.0f) * 46.0f * mm, ec.y - 26.0f * mm, 7.0f, 6.0f, head.z);
    // r^2 over an ellipsoid with radii (mm) about c, as the C1 bump (1 - r^2)^2.
    const auto bump = [&](Vec3 q, Vec3 c, Vec3 r) {
        const Vec3 d = q - c;
        const float x = d.x / (r.x * mm), y = d.y / (r.y * mm), z = d.z / (r.z * mm);
        const float r2 = x * x + y * y + z * z;
        return r2 >= 1.0f ? 0.0f : (1.0f - r2) * (1.0f - r2);
    };
    // Frontal features: the same bump over an ellipse in x, y (radii in mm), on the surface in
    // front of z0 (a smooth ramp `ramp` mm deep), so the field follows the face's curvature.
    const auto sheet = [&](Vec3 q, float x0, float y0, float rx, float ry, float z0, float ramp) {
        const float x = (q.x - x0) / (rx * mm), y = (q.y - y0) / (ry * mm);
        const float r2 = x * x + y * y;
        if (r2 >= 1.0f) return 0.0f;
        return (1.0f - r2) * (1.0f - r2) * smooth((q.z - z0) / (ramp * mm));
    };
    const auto at = [&](FaceShape f) { return v[std::size_t(f)]; };
    for (std::uint32_t p = 0; p < A.np; ++p) {
        if (hw[p] <= 0.0f) continue;
        const Vec3 q = P[p];
        // The back of the head never moves; the eye sockets stay put.
        const float keep = smooth((len(q - eye[q.x >= cx ? 0 : 1]) - 19.0f * mm) / (9.0f * mm)) *
                           smooth((q.z - head.z + 40.0f * mm) / (25.0f * mm));
        const float g = hw[p] * keep;
        if (g <= 0.0f) continue;
        const float sx = q.x >= cx ? 1.0f : -1.0f, ox = q.x - cx;
        const std::size_t si = q.x >= cx ? 0 : 1;
        Vec3 d{0, 0, 0};
        // Nose. Width moves each ala out; length draws the tip and columella down; projection
        // brings the tip and lower dorsum forward; bridge raises the dorsum between the eyes.
        if (const float k = at(FaceShape::NoseWidth); k != 0.0f)
            d.x += k * sx * 4.0f * mm *
                   sheet(q, cx + sx * 15.0f * mm, nose.y - 6.0f * mm, 14, 16, nose.z - 32.0f * mm, 10);
        if (const float k = at(FaceShape::NoseLength); k != 0.0f)
            d = d + Vec3{0, -5.0f * mm, 1.0f * mm} *
                        (k * sheet(q, cx, nose.y - 4.0f * mm, 15, 18, nose.z - 24.0f * mm, 10));
        if (const float k = at(FaceShape::NoseProjection); k != 0.0f)
            d.z += k * 5.0f * mm * sheet(q, cx, nose.y + 6.0f * mm, 17, 32, nose.z - 24.0f * mm, 10);
        if (const float k = at(FaceShape::NoseBridge); k != 0.0f)
            d.z += k * 4.0f * mm * sheet(q, cx, ec.y - 8.0f * mm, 11, 22, nose.z - 36.0f * mm, 8);
        // Cheeks: cheekbones push the malar prominence out and forward; fullness pads the
        // buccal area between the cheekbone and the jaw.
        if (const float k = at(FaceShape::Cheekbones); k != 0.0f) {
            const Vec3& z = zyg[si];
            d = d + Vec3{sx * 3.0f * mm, 0, 2.5f * mm} * (k * sheet(q, z.x, z.y, 24, 18, z.z - 28.0f * mm, 14));
        }
        if (const float k = at(FaceShape::CheekFullness); k != 0.0f) {
            const Vec3 c{cx + sx * 0.85f * std::abs(zyg[si].x - cx), mouth.y + 8.0f * mm, mouth.z - 24.0f * mm};
            const float b = bump(q, c, {24, 26, 30});
            Vec3 n{ox, 0, q.z - head.z};
            const float nl = len(n);
            if (nl > 1e-6f) d = d + n * (k * 5.0f * mm * b / nl);
        }
        // Jaw and chin.
        if (const float k = at(FaceShape::JawWidth); k != 0.0f)
            d.x += k * sx * 5.0f * mm * bump(q, gon[si] + Vec3{-sx * 8.0f * mm, 0, 6.0f * mm}, {26, 32, 40});
        if (const float k = at(FaceShape::ChinProjection); k != 0.0f)
            d.z += k * 5.0f * mm * sheet(q, cx, chin.y - 4.0f * mm, 26, 20, chin.z - 26.0f * mm, 12);
        if (const float k = at(FaceShape::ChinHeight); k != 0.0f)
            d.y -= k * 5.0f * mm * sheet(q, cx, chin.y - 14.0f * mm, 32, 26, chin.z - 40.0f * mm, 14);
        if (const float k = at(FaceShape::ChinWidth); k != 0.0f)
            d.x += k * 0.3f * ox * sheet(q, cx, chin.y - 4.0f * mm, 30, 22, chin.z - 26.0f * mm, 12);
        // Mouth: each lip pouts forward and away from the lip line; width moves the corners.
        const float mh = mouth_half / mm;
        if (const float k = at(FaceShape::UpperLip); k != 0.0f)
            d = d + Vec3{0, 0.8f * mm, 3.4f * mm} *
                        (k * sheet(q, cx, mouth.y + 2.5f * mm, mh + 4.0f, 7.5f, mouth.z - 14.0f * mm, 8));
        if (const float k = at(FaceShape::LowerLip); k != 0.0f)
            d = d + Vec3{0, -1.4f * mm, 3.2f * mm} *
                        (k * sheet(q, cx, mouth.y - 6.0f * mm, mh + 2.0f, 8, mouth.z - 14.0f * mm, 8));
        if (const float k = at(FaceShape::MouthWidth); k != 0.0f)
            d.x += k * 0.2f * ox * sheet(q, cx, mouth.y, mh + 24.0f, 14, mouth.z - 26.0f * mm, 10);
        // Brow ridge and forehead.
        if (const float k = at(FaceShape::BrowRidge); k != 0.0f) {
            const Vec3& b = brow[si];
            d.z += k * 3.0f * mm *
                   std::min(1.0f, sheet(q, b.x, b.y + 2.0f * mm, 22, 10, b.z - 20.0f * mm, 10) +
                                      0.7f * sheet(q, cx, brow_mid.y, 14, 10, brow_mid.z - 20.0f * mm, 10));
        }
        if (const float k = at(FaceShape::Forehead); k != 0.0f)
            d.z += k * 4.0f * mm * sheet(q, cx, ec.y + 52.0f * mm, 60, 30, brow_mid.z - 45.0f * mm, 15);
        // ADR-0686 stylization. Nose size scales the external nose about a point on the face plane
        // behind the tip (22 mm back, 4 mm below it), so the tip, alae and dorsum shrink together
        // and the bridge between the eyes blends out.
        if (const float k = at(FaceShape::NoseSize); k != 0.0f) {
            const Vec3 a{cx, nose.y - 4.0f * mm, nose.z - 22.0f * mm};
            const float sc = 0.35f * k;
            // A plateau over the nose (full to half the radii, out to the alae 17-20 mm off the
            // midline), on the surface in front of the cheeks' plane.
            const float ex = ox / (28.0f * mm), ey = (q.y - (nose.y - 2.0f * mm)) / (30.0f * mm);
            const float w = (1.0f - smooth((std::sqrt(ex * ex + ey * ey) - 0.5f) / 0.5f)) *
                            smooth((q.z - (nose.z - 30.0f * mm)) / (10.0f * mm));
            d = d + (q - a) * (sc * w);
        }
        // Lower face: everything from 10 mm below the lip line down (the chin, the jaw line and
        // under the chin) moves down (+) or up (-); the lips stay put, so the teeth stay covered.
        // Both jaw fields fade out on the neck (to nothing 15 cm below the eyes) and behind the jaw
        // angle (36 mm behind the head joint), which the face-shape contract keeps still.
        const auto jaw_mask_at = [&] {
            return smooth((q.y - (ec.y - 150.0f * mm)) / (22.0f * mm)) * smooth((q.z - (head.z - 36.0f * mm)) / (16.0f * mm));
        };
        if (const float k = at(FaceShape::LowerFace); k != 0.0f)
            d.y -= k * 9.0f * mm * smooth((mouth.y - 8.0f * mm - q.y) / (34.0f * mm)) * jaw_mask_at();
        // V jaw: from below the cheekbones down, the face's sides are drawn in towards the midline,
        // more towards the chin and towards the jaw's edge, so the jaw line runs straight to a
        // narrow chin (starting at the lips pinched the cheeks into a bulge).
        if (const float k = at(FaceShape::JawTaper); k != 0.0f) {
            const float below = smooth((ec.y - 22.0f * mm - q.y) / (55.0f * mm));
            const float lateral = smooth((std::abs(ox) - 6.0f * mm) / (30.0f * mm));
            d.x -= k * 0.16f * ox * below * lateral * jaw_mask_at();
        }
        // ADR-0735 micro controls (Character Creator 4 and MetaHuman have regional detail at this
        // scale). Nose: the alar base flares out; the tip rotates up (+) or down; a dorsal hump
        // rises on the middle of the bridge.
        if (const float k = at(FaceShape::NostrilFlare); k != 0.0f)
            d.x += k * sx * 2.4f * mm * sheet(q, cx + sx * 16.0f * mm, nose.y - 9.0f * mm, 9, 8, nose.z - 26.0f * mm, 8);
        if (const float k = at(FaceShape::NoseTip); k != 0.0f)
            d = d + Vec3{0, 2.6f * mm, -0.6f * mm} * (k * sheet(q, cx, nose.y - 3.0f * mm, 11, 10, nose.z - 14.0f * mm, 6));
        if (const float k = at(FaceShape::NoseHump); k != 0.0f)
            d.z += k * 3.0f * mm * sheet(q, cx, 0.5f * (nose.y + ec.y) - 2.0f * mm, 8, 10, nose.z - 30.0f * mm, 8);
        // Mouth: the corners turn up (+) or down; the whole mouth moves up (+) or down; the
        // philtrum's groove deepens (+) or fills.
        if (const float k = at(FaceShape::MouthCorners); k != 0.0f)
            d.y += k * 2.0f * mm * sheet(q, cx + sx * (mh + 2.0f) * mm, mouth.y, 15, 12, mouth.z - 22.0f * mm, 8);
        if (const float k = at(FaceShape::MouthHeight); k != 0.0f)
            d.y += k * 3.0f * mm * sheet(q, cx, mouth.y, mh + 12.0f, 16, mouth.z - 24.0f * mm, 10);
        if (const float k = at(FaceShape::Philtrum); k != 0.0f)
            d.z -= k * 1.0f * mm * sheet(q, cx, mouth.y + 9.0f * mm, 4.5f, 7, mouth.z - 12.0f * mm, 6);
        // Cheek hollows under the cheekbones (+ sinks, - fills); a chin cleft; temples (+ fuller,
        // - hollow); under-chin fullness (+, a double chin).
        if (const float k = at(FaceShape::CheekHollow); k != 0.0f) {
            const float b = sheet(q, cx + sx * 0.8f * std::abs(zyg[si].x - cx), zyg[si].y - 24.0f * mm, 17, 15,
                                  zyg[si].z - 34.0f * mm, 10);
            Vec3 n{ox, 0, q.z - head.z};
            const float nl = len(n);
            if (nl > 1e-6f) d = d - n * (k * 3.0f * mm * b / nl);
        }
        if (const float k = at(FaceShape::ChinCleft); k != 0.0f)
            d.z -= k * 1.2f * mm * sheet(q, cx, chin.y - 2.0f * mm, 4.0f, 9, chin.z - 10.0f * mm, 5);
        if (const float k = at(FaceShape::Temples); k != 0.0f) {
            const Vec3 t{cx + sx * 58.0f * mm, ec.y + 14.0f * mm, ec.z - 22.0f * mm};
            d.x += k * sx * 4.0f * mm * bump(q, t, {14, 22, 24});
        }
        if (const float k = at(FaceShape::DoubleChin); k != 0.0f) {
            const Vec3 c{cx, chin.y - 24.0f * mm, chin.z - 34.0f * mm};
            d = d + Vec3{0, -3.0f * mm, 1.2f * mm} * (k * bump(q, c, {30, 16, 22}) * jaw_mask_at());
        }
        // ADR-0793 structural ageing (Mendelson and Wong 2012; Coleman and Grover 2006): the
        // facial fat compartments deflate and descend while the retaining ligaments hold, so
        // tissue gathers in front of the mandibular ligament (jowls), the malar pad slides down
        // towards the nasolabial line, the lips lose volume and the upper lip lengthens, the
        // orbital fat bulges below the lower lid, the lateral brow and the nose tip drop and the
        // temples hollow. Each part is a small field; -1 runs them the other way (lifted, full).
        if (const float k = at(FaceShape::FaceAge); k != 0.0f) {
            // Jowls: down and out, beside the chin just above the jaw line.
            const float jw = sheet(q, cx + sx * (mh + 13.0f) * mm, mouth.y - 24.0f * mm, 15, 13, mouth.z - 34.0f * mm, 12);
            d = d + Vec3{sx * 1.8f * mm, -3.6f * mm, 0.8f * mm} * (k * jw * jaw_mask_at());
            // Malar descent: the cheek pad under the cheekbone slides down and slightly forward.
            const Vec3& z = zyg[si];
            const float ml = sheet(q, cx + sx * 0.75f * std::abs(z.x - cx), z.y - 12.0f * mm, 16, 14, z.z - 26.0f * mm, 10);
            d = d + Vec3{0, -3.0f * mm, 0.6f * mm} * (k * ml);
            // Lips: flatter and set back; the upper lip's skin lengthens; the corners turn down.
            const float lip = sheet(q, cx, mouth.y - 1.0f * mm, mh + 3.0f, 10, mouth.z - 12.0f * mm, 7);
            d = d + Vec3{0, -0.6f * mm, -1.4f * mm} * (k * lip);
            d.y -= k * 1.2f * mm * sheet(q, cx + sx * (mh + 2.0f) * mm, mouth.y, 12, 10, mouth.z - 22.0f * mm, 8);
            // Lower-lid bags: forward and down below each eye (the socket mask fades them at the lid).
            const Vec3& e = eye[si];
            const float bag = sheet(q, e.x + sx * 2.0f * mm, e.y - 21.0f * mm, 15, 8, e.z - 4.0f * mm, 8);
            d = d + Vec3{0, -0.8f * mm, 1.6f * mm} * (k * bag);
            // The outer brow drops; the temples hollow; the nose tip droops.
            const Vec3& b = brow[si];
            d.y -= k * 1.8f * mm * sheet(q, b.x + sx * 12.0f * mm, b.y, 16, 12, b.z - 22.0f * mm, 10);
            const Vec3 t{cx + sx * 58.0f * mm, ec.y + 14.0f * mm, ec.z - 22.0f * mm};
            d.x -= k * sx * 1.6f * mm * bump(q, t, {14, 22, 24});
            d.y -= k * 1.6f * mm * sheet(q, cx, nose.y - 3.0f * mm, 10, 10, nose.z - 14.0f * mm, 6);
        }
        P[p] = q + d * g;
    }
}

// ADR-0734: the upper-lid fold (and, ADR-2666, the supratarsal crease: see below). +1 is a full upper lid (more preaponeurotic fat under the skin
// between the lash line and the brow, so the lid's profile runs convex from the margin to the brow
// and the skin above the tarsal plate hangs over the crease) with an epicanthic fold: the upper
// lid's skin carried down and laterally over the medial canthus. -1 is a deep-set, hollow upper
// lid (the sulcus under the brow sinks). In face millimetres about each eye joint, after the eye
// region moves; the lid fit and conformance later keep the margins on the eyeball.
void apply_lid_fold(const Asset& A, const std::array<float, kFaceShapeCount>& face, std::vector<Vec3>& P,
                    const std::array<Vec3, kLayoutJoints>& J) {
    const float raw = face[std::size_t(FaceShape::LidFold)], raw_crease = face[std::size_t(FaceShape::LidCrease)];
    const float k = std::isfinite(raw) ? std::clamp(raw, -1.0f, 1.0f) : 0.0f;
    const float c = std::isfinite(raw_crease) ? std::clamp(raw_crease, -1.0f, 1.0f) : 0.0f;
    if (k == 0.0f && c == 0.0f) return;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    const auto bump = [](float x) { // (1 - x^2)^2 on |x| < 1
        const float a = 1.0f - x * x;
        return a > 0.0f ? a * a : 0.0f;
    };
    const int jl = layout_index("Eye.L"), jr = layout_index("Eye.R"), jh = layout_index("Head");
    const Vec3 eye[2] = {J[std::size_t(jl)], J[std::size_t(jr)]};
    const float cx = 0.5f * (eye[0].x + eye[1].x);
    const float mm = std::max(std::abs(eye[0].x - eye[1].x), 0.03f) / 63.0f;
    const float kf = std::max(k, 0.0f);
    for (std::uint32_t p = 0; p < A.np; ++p) {
        float head = 0;
        for (std::size_t s4 = 0; s4 < 4; ++s4)
            if (int(A.joints[p][s4]) == jh) head += A.weights[p][s4];
        const float hw = smooth(head / 0.8f);
        if (hw <= 0.0f) continue;
        const Vec3 q = P[p];
        const std::size_t s = q.x >= cx ? 0 : 1;
        const float sx = s == 0 ? 1.0f : -1.0f;
        // x lateral (+) / medial (-), y up, z forward, from the eye joint.
        const float x = sx * (q.x - eye[s].x) / mm, y = (q.y - eye[s].y) / mm, z = (q.z - eye[s].z) / mm;
        if (z < 6.0f || std::abs(x) > 24.0f || y < -8.0f || y > 26.0f) continue;
        // The upper lid margin's height across the opening (about 2 mm above the joint at the
        // middle, falling to the canthi 13 mm either side); skin above it, up to the brow.
        const float margin = 2.2f - 4.5f * (x / 13.0f) * (x / 13.0f);
        const float h = y - margin;
        Vec3 d{0, 0, 0};
        // Fullness: forward over the sulcus (peak 7.5 mm above the margin, gone at 2.5 mm and at
        // 15 mm), widest at mid-lid; at +1 also 1 mm down, so the fold hangs over the crease.
        const float across = bump(x / 19.0f);
        const float lid = h > 1.5f ? bump((h - 8.0f) / 6.5f) * smooth((h - 1.5f) / 2.5f) : 0.0f;
        d.z += (k > 0.0f ? 2.6f : 2.4f) * k * lid * across;
        d.y -= 1.6f * kf * lid * across;
        // Epicanthus (+ only): skin medial of the inner canthus (x -12, y -2.5) and above it
        // moves laterally and forward, so the upper lid's skin sweeps down over the canthus. The
        // field is wide and gentle (its slope stays under 0.25) and fades off the lid margin,
        // where the canthus's small triangles would turn under a steeper shear.
        if (kf > 0.0f) {
            const float ex = (x + 16.0f) / 9.0f, ey = (y - 1.0f) / 8.0f;
            const float web = bump(std::sqrt(ex * ex + ey * ey)) * smooth((h + 1.0f) / 3.0f);
            d.x += sx * 1.4f * kf * web;
            d.z += 1.0f * kf * web;
            d.y -= 0.6f * kf * web;
        }
        // ADR-2666: the supratarsal crease. Its height above the margin follows the baked crease
        // (mimic_skin.cpp, Shade::crease): 2.5 mm at the canthi, 6 mm at mid-lid, lower under a
        // full lid and higher over a hollow one, and it fades towards both canthi. The lid mesh is
        // about 2.3 mm between vertices, so the step is spread over 2 mm either side of the line.
        if (c != 0.0f) {
            const float t = (x + 13.0f) / 26.0f; // 0 medial .. 1 lateral canthus
            const float u = std::clamp(0.8f * t + 0.05f, 0.0f, 1.0f);
            const float crease = (2.5f + 3.5f * std::sin(3.14159265f * u)) * (k > 0.0f ? 1.0f - 0.45f * k : 1.0f - 0.25f * k);
            const float ends = smooth((t + 0.05f) / 0.17f) * smooth((1.08f - t) / 0.23f);
            const float sc = h - crease;            // above (+) or below (-) the crease line
            const float lid_skin = smooth((h - 1.0f) / 1.5f); // nothing moves at the lash line
            if (c > 0.0f) {
                // Defined: the fold above the line comes forward 0.4 mm and 0.15 mm down over it;
                // the pretarsal skin below sits 0.1 mm back on the tarsal plate. A deeper step
                // shows the skin shader's red scatter band along it, so the bake carries the rest.
                const float step = smooth((sc + 1.0f) / 2.0f);
                const float over = step * bump((sc - 1.5f) / 5.0f);
                const float pre = (1.0f - step) * lid_skin;
                d.z += c * (0.4f * over - 0.1f * pre) * ends;
                d.y -= c * 0.15f * over * ends;
            } else {
                // Hooded: the skin from 4.5 mm below the line to 5.5 mm above it drops 0.4 mm and
                // comes 0.18 mm forward, over the crease and the pretarsal lid.
                const float hood = bump((sc - 0.5f) / 5.0f) * lid_skin * ends;
                d.y += c * 0.4f * hood;
                d.z -= c * 0.18f * hood;
            }
        }
        P[p] = q + d * (mm * hw);
    }
}

// ADR-0631: eye-region controls. Each eye's region moves as one piece: a rigid core of 17 mm about
// the eye joint (the eyeball, lids, lid margins and the socket), blending to nothing at 30 mm (the
// nasal bridge, cheek and brow take up the change), gated by the head skin weight. Spacing moves
// each eye out (+) along x, height up, depth back (+, a deeper set eye); tilt turns the region about
// the eye's front axis so the lateral canthus rises (+). The eye joints move with their core,
// so everything fitted to them afterwards follows. Values at +1: 3 mm (tilt: 3 mm peak, 1/6 rad).
void apply_eye_region(const Asset& A, const std::array<float, kFaceShapeCount>& face, std::vector<Vec3>& P,
                      std::array<Vec3, kLayoutJoints>& J) {
    const auto at = [&](FaceShape f) {
        const float v = face[std::size_t(f)];
        return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
    };
    const float spacing = at(FaceShape::EyeSpacing), height = at(FaceShape::EyeHeight), depth = at(FaceShape::EyeDepth),
                tilt = at(FaceShape::EyeTilt),
                size = at(FaceShape::EyeSize) + at(FaceShape::EyeScale) * (kEyeScaleStep / kEyeSizeStep),
                open = at(FaceShape::EyeOpen);
    if (spacing == 0.0f && height == 0.0f && depth == 0.0f && tilt == 0.0f && size == 0.0f && open == 0.0f) return;
    const int jl = layout_index("Eye.L"), jr = layout_index("Eye.R"), jh = layout_index("Head"),
              jj = layout_index("Jaw");
    const Vec3 eye[2] = {J[std::size_t(jl)], J[std::size_t(jr)]};
    const float cx = 0.5f * (eye[0].x + eye[1].x);
    const float mm = std::max(std::abs(eye[0].x - eye[1].x), 0.03f) / 63.0f;
    const auto smooth = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    };
    // The move of a point at full weight on side s (x > cx is side 0, the body's left).
    const auto move = [&](std::size_t s, Vec3 q) {
        const float sx = s == 0 ? 1.0f : -1.0f;
        Vec3 d{sx * 3.0f * mm * spacing, 3.0f * mm * height, -3.0f * mm * depth};
        d = d + (q - eye[s]) * (kEyeSizeStep * size); // eye size: scale about the joint
        if (tilt != 0.0f) {
            // Rotate about the eye's z axis; the lateral side (sx * x > 0) goes up for +tilt.
            const float a = sx * tilt / 6.0f, c = std::cos(a), sn = std::sin(a);
            const float x = q.x - eye[s].x, y = q.y - eye[s].y;
            d.x += x * c - y * sn - x;
            d.y += x * sn + y * c - y;
        }
        return d;
    };
    for (std::uint32_t p = 0; p < A.np; ++p) {
        float w = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            const int j = int(A.joints[p][k]);
            if (j == jh || j == jj || j == jl || j == jr) w += A.weights[p][k];
        }
        const float hw = smooth(w / 0.8f);
        if (hw <= 0.0f) continue;
        const Vec3 q = P[p];
        const std::size_t s = q.x >= cx ? 0 : 1;
        const float r = len(q - eye[s]) / mm;
        const float g = hw * (1.0f - smooth((r - 17.0f) / 13.0f));
        if (g <= 0.0f) continue;
        P[p] = q + move(s, q) * g;
    }
    // Lid aperture (ADR-0679), on the rest positions before the region moves above: in front of
    // the eye joint, points above the joint's height go up and points below go down, by up to
    // 2.5 mm at +1 near the margin (tanh over 3 mm, so the opening's mid-line is not torn), fading
    // to nothing 17 mm across (the canthi stay put) and 14 mm above and below.
    if (open != 0.0f)
        for (std::uint32_t p = 0; p < A.np; ++p) {
            float w = 0;
            for (std::size_t k = 0; k < 4; ++k) {
                const int j = int(A.joints[p][k]);
                if (j == jh || j == jj || j == jl || j == jr) w += A.weights[p][k];
            }
            const float hw = smooth(w / 0.8f);
            if (hw <= 0.0f) continue;
            const Vec3 q = P[p];
            const std::size_t s = q.x >= cx ? 0 : 1;
            const Vec3 e0 = eye[s] + move(s, eye[s]);
            const float x = (q.x - e0.x) / mm, y = (q.y - e0.y) / mm, z = (q.z - e0.z) / mm;
            const float front = smooth((z - 2.0f) / 6.0f); // the face in front of the eyeball's equator
            const float across = 1.0f - smooth(std::abs(x) / 17.0f), updown = 1.0f - smooth((std::abs(y) - 4.0f) / 10.0f);
            const float g = hw * front * across * across * updown;
            if (g <= 0.0f) continue;
            // The upper lid does most of the opening (the levator); the lower lid moves a third as
            // much, as pushing it further down turns its skin as the lid fit lays it on the eyeball.
            P[p].y += 2.5f * mm * open * std::tanh(y / 3.0f) * (y > 0 ? 1.0f : 0.35f) * g;
        }
    for (const std::size_t s : {std::size_t(0), std::size_t(1)})
        J[std::size_t(s == 0 ? jl : jr)] = eye[s] + move(s, eye[s]);
}
// Rest contacts (ADR-0641): bodies far from the mean push the inner arm into the side of the chest
// and the inner thighs into each other (tools/anatomy/review/mimic_inspect found 22-80 intersecting
// triangle pairs on random seeds at the armpits and groin). Each intersecting pair of facing
// surfaces is pressed apart, both sides moving inward along their own normals 0.25 mm a step
// (soft tissue in contact flattens; it does not pass through), and a pair facing the same way (a
// crumple) is smoothed. Only the triangles involved and their rings are retested.
bool tri_tri(const std::array<Vec3, 3>& a, const std::array<Vec3, 3>& b) {
    const auto plane_side = [](const std::array<Vec3, 3>& p, const std::array<Vec3, 3>& q, std::array<float, 3>& d) {
        const Vec3 n = math::cross(p[1] - p[0], p[2] - p[0]);
        const float eps = len(n) * 1e-7f; // distances from p[0]: from the origin, float rounding flips them
        for (std::size_t i = 0; i < 3; ++i) {
            d[i] = math::dot(n, q[i] - p[0]);
            if (std::fabs(d[i]) < eps) d[i] = 0;
        }
        return n;
    };
    const auto one_side = [](const std::array<float, 3>& d) { return (d[0] > 0 && d[1] > 0 && d[2] > 0) || (d[0] < 0 && d[1] < 0 && d[2] < 0); };
    std::array<float, 3> db{}, da{};
    const Vec3 na = plane_side(a, b, db);
    if (one_side(db)) return false;
    const Vec3 nb = plane_side(b, a, da);
    if (one_side(da) || (da[0] == 0 && da[1] == 0 && da[2] == 0)) return false;
    // They straddle each other's planes, so they intersect if an edge of one passes through the
    // other. Projecting both onto the planes' intersection line instead (Moller's last step) is
    // unstable when neighbouring triangles are nearly parallel, where that line's direction is
    // noise: the refined navel and nipple patches (ADR-0646) read as false contacts.
    (void)na, (void)nb;
    const auto crosses = [](Vec3 p, Vec3 q, const std::array<Vec3, 3>& t) {
        const Vec3 e1 = t[1] - t[0], e2 = t[2] - t[0], d = q - p, h = math::cross(d, e2);
        const float det = math::dot(e1, h);
        if (std::fabs(det) < 1e-20f) return false;
        const Vec3 s = p - t[0];
        const float u = math::dot(s, h) / det;
        if (u <= 0 || u >= 1) return false;
        const Vec3 qv = math::cross(s, e1);
        const float v = math::dot(d, qv) / det;
        if (v <= 0 || u + v >= 1) return false;
        const float w = math::dot(e2, qv) / det;
        return w > 0 && w < 1;
    };
    for (std::size_t i = 0; i < 3; ++i)
        if (crosses(a[i], a[(i + 1) % 3], b) || crosses(b[i], b[(i + 1) % 3], a)) return true;
    return false;
}

// Intersecting pairs among triangles `ts` (indices into A.tri / 3) over positions P. Broad phase:
// each triangle's box goes into every 2 cm cell it touches (a counting sort over a dense grid); a pair is
// tested only in the cell holding the low corner of the two boxes' overlap, so once.
// Pairs of non-adjacent triangles of ts that intersect. With focus (indexed like ts), only pairs
// with at least one focused triangle are tested (the others are known not to have changed).
std::vector<std::array<std::uint32_t, 2>> intersecting_pairs(const Asset& A, const std::vector<Vec3>& P, const std::vector<std::uint32_t>& ts,
                                                             const std::vector<char>* focus = nullptr) {

    constexpr float kCell = 0.02f;
    struct Box {
        Vec3 lo, hi;
        std::array<std::uint32_t, 3> v;
        std::array<int, 3> c0, c1; // cell range
    };
    std::vector<Box> box(ts.size());
    Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
    for (std::size_t i = 0; i < ts.size(); ++i) {
        Box& b = box[i];
        for (std::size_t k = 0; k < 3; ++k) b.v[k] = A.map[A.tri[3 * ts[i] + k]];
        b.lo = math::min(P[b.v[0]], math::min(P[b.v[1]], P[b.v[2]]));
        b.hi = math::max(P[b.v[0]], math::max(P[b.v[1]], P[b.v[2]]));
        lo = math::min(lo, b.lo), hi = math::max(hi, b.hi);
    }
    const int nx = int((hi.x - lo.x) / kCell) + 1, ny = int((hi.y - lo.y) / kCell) + 1, nz = int((hi.z - lo.z) / kCell) + 1;
    const auto cell = [&](float v, float o, int n) { return std::clamp(int((v - o) * (1.0f / kCell)), 0, n - 1); };
    for (Box& b : box) {
        b.c0 = {cell(b.lo.x, lo.x, nx), cell(b.lo.y, lo.y, ny), cell(b.lo.z, lo.z, nz)};
        b.c1 = {cell(b.hi.x, lo.x, nx), cell(b.hi.y, lo.y, ny), cell(b.hi.z, lo.z, nz)};
    }
    const auto id = [&](int x, int y, int z) { return (std::size_t(y) * std::size_t(nz) + std::size_t(z)) * std::size_t(nx) + std::size_t(x); };
    if (focus) {
        // Only boxes sharing a cell with a focused box can pair with one: drop the rest (the
        // later rounds of resolve_rest_contacts retest a few moved patches against the whole body).
        std::vector<char> hot(std::size_t(nx) * std::size_t(ny) * std::size_t(nz), 0);
        for (std::size_t i = 0; i < box.size(); ++i)
            if ((*focus)[i])
                for (int y = box[i].c0[1]; y <= box[i].c1[1]; ++y)
                    for (int z = box[i].c0[2]; z <= box[i].c1[2]; ++z)
                        for (int x = box[i].c0[0]; x <= box[i].c1[0]; ++x)
                            hot[id(x, y, z)] = 1;
        std::vector<std::uint32_t> keep_ts;
        std::vector<char> keep_focus;
        for (std::size_t i = 0; i < box.size(); ++i) {
            bool near = (*focus)[i] != 0;
            for (int y = box[i].c0[1]; y <= box[i].c1[1] && !near; ++y)
                for (int z = box[i].c0[2]; z <= box[i].c1[2] && !near; ++z)
                    for (int x = box[i].c0[0]; x <= box[i].c1[0] && !near; ++x)
                        near = hot[id(x, y, z)] != 0;
            if (near) keep_ts.push_back(ts[i]), keep_focus.push_back((*focus)[i]);
        }
        if (keep_ts.size() < ts.size()) return intersecting_pairs(A, P, keep_ts, &keep_focus);
    }

    // Counting sort of (cell, box) entries.
    std::vector<std::uint32_t> start(std::size_t(nx) * std::size_t(ny) * std::size_t(nz) + 1, 0);
    for (const Box& b : box)
        for (int y = b.c0[1]; y <= b.c1[1]; ++y)
            for (int z = b.c0[2]; z <= b.c1[2]; ++z)
                for (int x = b.c0[0]; x <= b.c1[0]; ++x) ++start[id(x, y, z) + 1];
    for (std::size_t c = 1; c < start.size(); ++c) start[c] += start[c - 1];
    std::vector<std::uint32_t> fill(start.begin(), start.end() - 1), entry(start.back());
    for (std::uint32_t i = 0; i < std::uint32_t(box.size()); ++i) {
        const Box& b = box[i];
        for (int y = b.c0[1]; y <= b.c1[1]; ++y)
            for (int z = b.c0[2]; z <= b.c1[2]; ++z)
                for (int x = b.c0[0]; x <= b.c1[0]; ++x) entry[fill[id(x, y, z)]++] = i;
    }

    // Narrow phase over y slabs of cells, one thread per slab range; results concatenate in slab
    // order, so the pair list is identical to a serial sweep.
    const auto sweep = [&](int ya, int yb, std::vector<std::array<std::uint32_t, 2>>& out) {
        // Each cell's boxes are copied, sorted by low x, into flat arrays, so the sweep stops at
        // the first box past a.hi.x and tests the boxes before it without branches (the
        // overlapping ones are gathered, then checked one by one). The pairs found do not depend
        // on the order within a cell; resolve_rest_contacts treats them as a set.
        std::vector<std::pair<float, std::uint32_t>> key;
        std::vector<float> lx, hx, ly, hy, lz, hz;
        std::vector<int> cx, cy, cz;
        std::vector<std::array<std::uint32_t, 3>> vs;
        std::vector<std::uint32_t> hit;
        for (int y = ya; y < yb; ++y)
            for (int z = 0; z < nz; ++z)
                for (int x = 0; x < nx; ++x) {
                    const std::size_t c = id(x, y, z);
                    const std::uint32_t n = start[c + 1] - start[c];
                    if (n < 2) continue;
                    key.resize(n);
                    for (std::uint32_t k = 0; k < n; ++k) key[k] = {box[entry[start[c] + k]].lo.x, entry[start[c] + k]};
                    std::sort(key.begin(), key.end());
                    for (auto* v : {&lx, &hx, &ly, &hy, &lz, &hz}) v->resize(n);
                    for (auto* v : {&cx, &cy, &cz}) v->resize(n);
                    hit.resize(n);
                    vs.resize(n);
                    for (std::uint32_t k = 0; k < n; ++k) {
                        const Box& b = box[key[k].second];
                        vs[k] = b.v;
                        lx[k] = b.lo.x, hx[k] = b.hi.x, ly[k] = b.lo.y, hy[k] = b.hi.y, lz[k] = b.lo.z, hz[k] = b.hi.z;
                        cx[k] = b.c0[0], cy[k] = b.c0[1], cz[k] = b.c0[2];
                    }
                    for (std::uint32_t i = 0; i < n; ++i) {
                        const float ahx = hx[i], alx = lx[i], aly = ly[i], ahy = hy[i], alz = lz[i], ahz = hz[i];
                        std::uint32_t end = i + 1;
                        while (end < n && lx[end] <= ahx) ++end; // sorted by lo.x: no later box overlaps a
                        // Each overlapping pair is tested once: in the cell holding its overlap's
                        // low corner.
                        const int acx = cx[i], acy = cy[i], acz = cz[i];
                        std::uint32_t m = 0;
                        for (std::uint32_t j = i + 1; j < end; ++j) {
                            const unsigned overlap = unsigned(hx[j] >= alx) & unsigned(ahy >= ly[j]) & unsigned(hy[j] >= aly) & unsigned(ahz >= lz[j]) & unsigned(hz[j] >= alz);
                            const unsigned here = unsigned(std::max(acx, cx[j]) == x) & unsigned(std::max(acy, cy[j]) == y) & unsigned(std::max(acz, cz[j]) == z);
                            hit[m] = j;
                            m += std::uint32_t(overlap & here);
                        }
                        // Most overlapping boxes are neighbours sharing a vertex; the vertex ids
                        // are in the cell's copy, so rejecting them reads no other memory.
                        const std::uint32_t ea = key[i].second;
                        const std::array<std::uint32_t, 3> av = vs[i];
                        const bool fa = !focus || (*focus)[ea];
                        for (std::uint32_t h = 0; h < m; ++h) {
                            const std::array<std::uint32_t, 3>& bv = vs[hit[h]];
                            bool share = false;
                            for (const std::uint32_t u : av) share |= u == bv[0] || u == bv[1] || u == bv[2];
                            if (share) continue;
                            const std::uint32_t eb = key[hit[h]].second;
                            if (!fa && !(*focus)[eb]) continue;
                            if (tri_tri({P[av[0]], P[av[1]], P[av[2]]}, {P[bv[0]], P[bv[1]], P[bv[2]]})) out.push_back({ts[ea], ts[eb]});
                        }
                    }
                }
    };
    std::vector<std::array<std::uint32_t, 2>> out;
    const unsigned hw = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    if (hw <= 1 || box.size() < 8192 || ny < 2) {
        sweep(0, ny, out);
        return out;
    }
    // Balance the slabs by sweep work: a cell of n entries costs about n squared.
    std::vector<std::size_t> row(std::size_t(ny) + 1, 0);
    for (int y = 0; y < ny; ++y)
        for (std::size_t c = id(0, y, 0); c < id(0, y + 1, 0); ++c) {
            const std::size_t n = start[c + 1] - start[c];
            row[std::size_t(y) + 1] += n * n;
        }
    for (int y = 0; y < ny; ++y) row[std::size_t(y) + 1] += row[std::size_t(y)];
    const unsigned parts = std::min<unsigned>(hw, unsigned(ny));
    std::vector<int> cut(parts + 1, ny);
    cut[0] = 0;
    for (unsigned k = 1; k < parts; ++k) {
        const std::size_t goal = row.back() * k / parts;
        int y = cut[k - 1];
        while (y < ny && row[std::size_t(y)] < goal) ++y;
        cut[k] = y;
    }
    std::vector<std::vector<std::array<std::uint32_t, 2>>> part(parts);
    std::vector<std::thread> pool;
    for (unsigned k = 1; k < parts; ++k) pool.emplace_back([&, k] { sweep(cut[k], cut[k + 1], part[k]); });
    sweep(cut[0], cut[1], part[0]);
    for (auto& th : pool) th.join();
    for (const auto& v : part) out.insert(out.end(), v.begin(), v.end());

    return out;
}

void resolve_rest_contacts(const Asset& A, std::vector<Vec3>& P, const std::vector<char>& cover, bool genitals) {
    // The head is left to the mouth (seal_lips untangles the lips once the cavity frame exists).
    const int head = layout_index("Head"), jaw = layout_index("Jaw");
    const auto on_head = [&](std::uint32_t p) {
        float w = 0;
        for (std::size_t k = 0; k < 4; ++k)
            if (A.joints[p][k] == head || A.joints[p][k] == jaw) w += A.weights[p][k];
        return w > 0.5f;
    };
    std::vector<std::uint32_t> all;
    all.reserve(A.nt);
    for (std::uint32_t t = 0; t < A.nt; ++t)
        if ((t >= cover.size() || !cover[t]) && !on_head(A.map[A.tri[3 * t]])) all.push_back(t);
    auto pairs = intersecting_pairs(A, P, all);
    if (genitals) {
        // ADR-0790: the vulva's own folds (the labia minora, a fraction of a millimetre apart in
        // the cleft) touch by design and are kept from folding by apply_genitals; pushing them
        // apart here fought the sculpt and blew up. Contacts with the rest of the body stay.
        const auto in_region = [&](std::uint32_t t) {
            for (std::uint32_t c = 0; c < 3; ++c)
                if (A.gen_of[A.map[A.tri[3 * t + c]]] == ~0u) return false;
            return true;
        };
        std::erase_if(pairs, [&](const std::array<std::uint32_t, 2>& pr) { return in_region(pr[0]) && in_region(pr[1]); });
    }
    if (pairs.empty()) return;
    // Rings and incident triangles as flat (CSR) arrays, filled in the order the per-vertex
    // vectors used to be pushed (so every sum below runs in the same order): one allocation each
    // instead of ~60k small ones, which cost 5 ms per generate().
    struct Span {
        const std::uint32_t *b, *e;
        const std::uint32_t* begin() const { return b; }
        const std::uint32_t* end() const { return e; }
        std::size_t size() const { return std::size_t(e - b); }
    };
    std::vector<std::uint32_t> ring_at(A.np + 1, 0), tri_at(A.np + 1, 0);
    for (const std::uint32_t t : all)
        for (std::uint32_t k = 0; k < 3; ++k) {
            const std::uint32_t a = A.map[A.tri[3 * t + k]], b = A.map[A.tri[3 * t + (k + 1) % 3]];
            ++ring_at[a + 1], ++ring_at[b + 1], ++tri_at[a + 1];
        }
    for (std::uint32_t v = 0; v < A.np; ++v) ring_at[v + 1] += ring_at[v], tri_at[v + 1] += tri_at[v];
    std::vector<std::uint32_t> ring_v(ring_at.back()), tri_v(tri_at.back());
    {
        std::vector<std::uint32_t> rf(ring_at.begin(), ring_at.end() - 1), tf(tri_at.begin(), tri_at.end() - 1);
        for (const std::uint32_t t : all)
            for (std::uint32_t k = 0; k < 3; ++k) {
                const std::uint32_t a = A.map[A.tri[3 * t + k]], b = A.map[A.tri[3 * t + (k + 1) % 3]];
                ring_v[rf[a]++] = b, ring_v[rf[b]++] = a, tri_v[tf[a]++] = t;
            }
    }
    const auto ring = [&](std::uint32_t v) { return Span{ring_v.data() + ring_at[v], ring_v.data() + ring_at[v + 1]}; };
    const auto tris_of = [&](std::uint32_t v) { return Span{tri_v.data() + tri_at[v], tri_v.data() + tri_at[v + 1]}; };
    const auto verts = [&](std::uint32_t t) {
        return std::array<std::uint32_t, 3>{A.map[A.tri[3 * t]], A.map[A.tri[3 * t + 1]], A.map[A.tri[3 * t + 2]]};
    };
    // Per-iteration work is sparse: only the vertices of intersecting triangles (and their rings)
    // change, so the scratch arrays are allocated once and reset where they were written, and
    // `next` is kept equal to P outside the touched entries (the arithmetic, and so the result,
    // is the same as a full copy per iteration).
    std::vector<float> depth(A.np, 0);
    std::vector<char> smooth(A.np, 0), active(A.np, 0), in_ring(A.np, 0);
    std::vector<Vec3> next = P;
    std::vector<std::uint32_t> act, touched;
    for (int round = 0; round < 4 && !pairs.empty(); ++round) {
        const std::vector<Vec3> start_P = P;
        for (int it = 0; it < 40 && !pairs.empty(); ++it) {
            const auto normal_at = [&](std::uint32_t v) {
                Vec3 m{0, 0, 0};
                for (const std::uint32_t t : tris_of(v)) {
                    const auto tv = verts(t);
                    m = m + math::cross(P[tv[1]] - P[tv[0]], P[tv[2]] - P[tv[0]]);
                }
                return math::normalize(m);
            };
            // Per vertex: the deepest penetration behind a facing triangle (pushed back out half of
            // it, plus 0.1 mm, along its own inward normal), or a crumple to smooth.
            act.clear();
            for (const auto& [a, b] : pairs) {
                const auto va = verts(a), vb = verts(b);
                const Vec3 na = math::normalize(math::cross(P[va[1]] - P[va[0]], P[va[2]] - P[va[0]]));
                const Vec3 nb = math::normalize(math::cross(P[vb[1]] - P[vb[0]], P[vb[2]] - P[vb[0]]));
                const bool facing = math::dot(na, nb) < 0;
                const auto side = [&](const std::array<std::uint32_t, 3>& vs, Vec3 pn, Vec3 p0) {
                    for (const std::uint32_t u : vs) {
                        if (!active[u]) act.push_back(u);
                        active[u] = 1;
                        if (!facing) {
                            smooth[u] = 1;
                            continue;
                        }
                        const float d = math::dot(P[u] - p0, pn); // < 0: behind the other surface
                        depth[u] = std::max(depth[u], std::max(-d, 0.0f) * 0.5f + 1e-4f);
                    }
                };
                side(va, nb, P[vb[0]]);
                side(vb, na, P[va[0]]);
            }
            std::sort(act.begin(), act.end()); // ascending, as a full scan would visit them
            touched.clear();
            for (const std::uint32_t v : act) {
                touched.push_back(v);
                Vec3 c{0, 0, 0};
                for (const std::uint32_t u : ring(v)) c = c + P[u];
                c = c * (1.0f / float(std::max<std::size_t>(ring(v).size(), 1)));
                next[v] = (smooth[v] ? P[v] * 0.5f + c * 0.5f : P[v]) - (depth[v] > 0 ? normal_at(v) * std::min(depth[v], 0.004f) : Vec3{0, 0, 0});
            }
            // The ring of each moved vertex follows partway (no dents).
            for (const std::uint32_t v : act)
                for (const std::uint32_t u : ring(v))
                    if (!active[u]) {
                        next[u] = next[u] + (next[v] - P[v]) * (0.6f / float(std::max<std::size_t>(ring(u).size(), 1)));
                        if (!in_ring[u]) in_ring[u] = 1, touched.push_back(u);
                    }
            std::unordered_set<std::uint32_t> local;
            for (const std::uint32_t v : act)
                for (const std::uint32_t u : ring(v))
                    for (const std::uint32_t t : tris_of(u)) local.insert(t);
            for (const std::uint32_t u : touched) P[u] = next[u], in_ring[u] = 0;
            for (const std::uint32_t v : act) depth[v] = 0, smooth[v] = 0, active[v] = 0;
            pairs = intersecting_pairs(A, P, std::vector<std::uint32_t>(local.begin(), local.end()));
        }
        // Anything the local passes pushed into: only triangles that moved can have new contacts.
        std::vector<char> moved(all.size(), 0);
        for (std::size_t i = 0; i < all.size(); ++i)
            for (const std::uint32_t u : verts(all[i])) moved[i] |= char(P[u] != start_P[u]);
        pairs = intersecting_pairs(A, P, all, &moved);
    }
}

// generate() only (the measurement solve's skin-only bodies skip it): the template skin's welded
// positions, resolved, written back with fresh normals.
void resolve_body_contacts(Body& body) {
    const Asset& A = asset_of(body);
    std::vector<Vec3> P(A.np);
    for (std::uint32_t v = 0; v < A.nr; ++v) P[A.map[v]] = body.positions[v];
    const std::vector<Vec3> before = P;
    resolve_rest_contacts(A, P, mouth_rig(A.genital).cover, body.genitals.ok);
    if (P == before) return;
    std::vector<Vec3> pn;
    position_normals(A, P, pn);
    for (std::uint32_t v = 0; v < A.nr; ++v) body.positions[v] = P[A.map[v]], body.normals[v] = pn[A.map[v]];
}


} // namespace

} // namespace mimic

namespace {
// Natural asymmetry (ADR-0648). A seeded pattern of per-side offsets: face[i] is the left-minus-
// right face shape difference and girth[g] the girth_side offset (left minus right, halved, as
// girth_side is). Scaled by the clamped strength; all zero when the strength is 0.
struct Asymmetry {
    std::array<float, mimic::kFaceShapeCount> face{};
    std::array<float, mimic::kGirthCount> girth{};
    bool any{false};
};
// Face difference per shape at strength 1, in millimetres of the shape's peak (normal draws). Lower
// and lateral features are more asymmetric than the upper face in 3D surveys (ADR-0648).
constexpr float kAsymFaceMm = 1.2f;
Asymmetry asymmetry_pattern(float strength, std::uint32_t seed) {
    Asymmetry a;
    const float k = std::isfinite(strength) ? std::clamp(strength, 0.0f, 2.0f) : 0.0f;
    if (k <= 0.0f) return a;
    a.any = true;
    std::uint64_t s = 0xA5F1C3D2E4B60718ull ^ (std::uint64_t(seed) * 0x9E3779B97F4A7C15ull);
    const auto next = [&] { // splitmix64
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    const auto uniform = [&] { return double(next() >> 11) * (1.0 / 9007199254740992.0); };
    const auto normal = [&] {
        const double u = 1.0 - uniform(), v = uniform();
        return float(std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586 * v));
    };
    const auto shapes = mimic::face_shapes();
    for (std::size_t i = 0; i < mimic::kFaceShapeCount; ++i) {
        using F = mimic::FaceShape;
        const auto f = F(i);
        // The lower face (jaw, chin, mouth) and the cheeks vary more; eye size barely does.
        float mm = kAsymFaceMm;
        if (f == F::JawWidth || f == F::ChinWidth || f == F::MouthWidth || f == F::Cheekbones || f == F::CheekFullness) mm *= 1.3f;
        // Shapes added after the pattern was fixed take no draw, so older patterns are unchanged.
        if (f == F::EyeOpen || f >= F::NoseSize) continue;
        if (f == F::EyeSize) mm *= 0.3f;
        if (f == F::Forehead || f == F::BrowRidge) mm *= 0.6f;
        // Draws past 2.5 sigma are folded back so strength scales the pattern linearly.
        const float z = std::clamp(normal(), -2.5f, 2.5f);
        a.face[i] = std::clamp(z * mm / std::max(0.5f, shapes[i].mm), -0.6f, 0.6f) * k;
    }
    // Arms: the dominant side is larger (right in about 9 of 10 people); girth_side is left minus
    // right, so a right-dominant pattern is negative. Legs and the bust vary without a side bias.
    const float dominant = uniform() < 0.9 ? -1.0f : 1.0f;
    const float arm = std::fabs(normal()) * 0.010f + 0.004f;
    using G = mimic::Girth;
    a.girth[std::size_t(G::UpperArm)] = dominant * arm * k;
    a.girth[std::size_t(G::Forearm)] = dominant * (arm * 0.9f + 0.002f * normal()) * k;
    a.girth[std::size_t(G::Wrist)] = dominant * arm * 0.5f * k;
    a.girth[std::size_t(G::Thigh)] = normal() * 0.006f * k;
    a.girth[std::size_t(G::Calf)] = normal() * 0.006f * k;
    a.girth[std::size_t(G::Ankle)] = normal() * 0.003f * k;
    a.girth[std::size_t(G::Bust)] = normal() * 0.025f * k;
    return a;
}
} // namespace


static Body generate_skin_on(const Asset& A, const mimic::Params& params) {
    using namespace mimic;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Vec3> P = A.pos;
    for (std::size_t i = 0; i < kIdentityCount; ++i) {
        float c = params.identity[i];
        if (!std::isfinite(c) || c == 0.0f) continue;
        c = std::clamp(c, -5.0f, 5.0f);
        const Shape& sh = A.shapes[i];
        const float k = sh.scale * c;
        for (std::size_t n = 0; n < sh.idx.size(); ++n)
            P[sh.idx[n]] = P[sh.idx[n]] + Vec3{float(sh.d[n][0]), float(sh.d[n][1]), float(sh.d[n][2])} * k;
    }
    std::array<Vec3, kLayoutJoints> J{};
    for (int j = 0; j < kLayoutJoints; ++j)
        J[std::size_t(j)] = regress(A, P, std::size_t(j));
    // Skeletal proportions (MHR model parameters 136..203): exact linear bases for bone
    // lengths, widths and finger phalanges, clamped to MHR's validated limits ...
    std::array<float, kProportionCount> pv{};
    for (std::size_t k = 0; k < kProportionCount; ++k) {
        const float v = params.proportions[k];
        const Proportion& pr = A.props[k];
        pv[k] = std::isfinite(v) ? std::clamp(v, pr.min, pr.max) : 0.0f;
        if (pv[k] == 0.0f) continue;
        const float c = pr.shape.scale * pv[k];
        for (std::size_t n = 0; n < pr.shape.idx.size(); ++n) {
            const auto& d = pr.shape.d[n];
            P[pr.shape.idx[n]] = P[pr.shape.idx[n]] + Vec3{float(d[0]), float(d[1]), float(d[2])} * c;
        }
        for (int j = 0; j < kLayoutJoints; ++j) J[std::size_t(j)] = J[std::size_t(j)] + pr.joint[std::size_t(j)] * pv[k];
    }
    // ... and the hand scale (2^s at each wrist) applied exactly: the hand's joints scale about
    // the wrist and each position by its wrist-subtree skin weight (plus the blend-band residual).
    static const int kHandScale[2] = {proportion_index("l_hands"), proportion_index("r_hands")};
    for (std::size_t side = 0; side < 2; ++side) {
        const float v = kHandScale[side] >= 0 ? pv[std::size_t(kHandScale[side])] : 0.0f;
        if (v == 0.0f) continue;
        const float k = std::exp2(v) - 1.0f;
        const std::string_view suffix = side == 0 ? ".L" : ".R";
        const Vec3 wrist = J[std::size_t(layout_index(side == 0 ? "Hand.L" : "Hand.R"))];
        const std::vector<float>& hw = A.hand_w[side];
        for (std::uint32_t i = 0; i < A.np; ++i)
            if (hw[i] > 0.0f) P[i] = P[i] + (P[i] - wrist) * (k * hw[i]);
        for (std::size_t n = 0; n < A.hand_e_idx[side].size(); ++n)
            P[A.hand_e_idx[side][n]] = P[A.hand_e_idx[side][n]] + A.hand_e[side][n] * k;
        for (int j = 0; j < kLayoutJoints; ++j) {
            const std::string_view jn = kLayout[j].name;
            if (!jn.ends_with(suffix)) continue;
            if (jn.starts_with("Thumb") || jn.starts_with("Index") || jn.starts_with("Middle") || jn.starts_with("Ring") ||
                jn.starts_with("Pinky"))
                J[std::size_t(j)] = wrist + (J[std::size_t(j)] - wrist) * (1.0f + k);
        }
    }
    const Asymmetry asym = asymmetry_pattern(params.asymmetry, params.asymmetry_seed);
    std::array<float, kGirthCount> girth_side = params.girth_side;
    for (std::size_t g = 0; g < kGirthCount; ++g) {
        const float v = std::isfinite(girth_side[g]) ? girth_side[g] : 0.0f;
        girth_side[g] = v + asym.girth[g];
    }
    smooth_chest_facets(A, P);
    apply_girths(A, params.girth, girth_side, P, J);
    const std::vector<Vec3> before_bust = P;
    apply_bust(A, {side_girth(params.girth, girth_side, std::size_t(Girth::Bust), 0),
                   side_girth(params.girth, girth_side, std::size_t(Girth::Bust), 1)},
               P, J, params.detail.clamped().ptosis, params.detail.clamped().cleavage, params.detail.clamped().bust_height);
    apply_belly(A, params.belly, P, J);
    const mimic::SkinDetail sd = params.detail.clamped();
    apply_glutes(A, sd.glutes, sd.form, P, J);
    Body::LandmarkFade landmark_fade;
    const std::array<float, 2> softness =
        apply_landmarks(A, sd.landmarks, std::clamp(0.5f + 0.5f * sd.form, 0.0f, 1.0f), sd.muscle, P, J, &landmark_fade, &before_bust);
    const Body::NippleMarks nipples = apply_micro(A, sd, softness, P, J);
    // ADR-1361: GNM's head identity, before the face shapes so every face system fits the result.
    // The correspondence is built on first use only, so bodies without GNM values never pay for it.
    if (std::ranges::any_of(params.gnm, [](float v) { return std::isfinite(v) && v != 0.0f; }))
        detail::apply_gnm_identity(gnm_transfer(A.genital), params.gnm, P, J[std::size_t(layout_index("Eye.L"))],
                                   J[std::size_t(layout_index("Eye.R"))]);
    std::array<float, kFaceShapeCount> face_side{};
    bool sided = false;
    for (std::size_t i = 0; i < kFaceShapeCount; ++i) {
        const float s = params.face_side[i];
        face_side[i] = std::isfinite(s) ? std::clamp(s, -0.5f, 0.5f) : 0.0f;
        sided = sided || face_side[i] != 0.0f;
    }
    if (!asym.any && !sided) {
        apply_face(A, params.face, P, J);
        apply_ears(A, params.face, P, J);
        apply_eye_region(A, params.face, P, J);
        apply_lid_fold(A, params.face, P, J);
    } else {
        // ADR-0648: each half of the face takes its own face shapes (the symmetric value plus or
        // minus half the pattern's difference, plus or minus face_side, ADR-0723), blended across a
        // band at the facial midline. Each eye joint comes from its own side, so the eyes, lids
        // and sockets fitted later follow.
        std::array<float, kFaceShapeCount> fl{}, fr{};
        for (std::size_t i = 0; i < kFaceShapeCount; ++i) {
            const float v = std::isfinite(params.face[i]) ? std::clamp(params.face[i], -1.0f, 1.0f) : 0.0f;
            fl[i] = v + 0.5f * asym.face[i] + face_side[i];
            fr[i] = v - 0.5f * asym.face[i] - face_side[i];
        }
        const int jl = layout_index("Eye.L"), jr = layout_index("Eye.R");
        const float cx = 0.5f * (J[std::size_t(jl)].x + J[std::size_t(jr)].x);
        const float band = 0.5f * std::max(std::fabs(J[std::size_t(jl)].x - J[std::size_t(jr)].x), 0.03f); // half the eye spacing
        std::vector<Vec3> PL = P, PR = std::move(P);
        std::array<Vec3, kLayoutJoints> JL = J, JR = J;
        apply_face(A, fl, PL, JL);
        apply_ears(A, fl, PL, JL);
        apply_eye_region(A, fl, PL, JL);
        apply_lid_fold(A, fl, PL, JL);
        apply_face(A, fr, PR, JR);
        apply_ears(A, fr, PR, JR);
        apply_eye_region(A, fr, PR, JR);
        apply_lid_fold(A, fr, PR, JR);
        P = std::move(PR);
        for (std::uint32_t p = 0; p < A.np; ++p) {
            const Vec3 d = PL[p] - P[p];
            if (d.x == 0.0f && d.y == 0.0f && d.z == 0.0f) continue;
            float t = std::clamp(0.5f + (PL[p].x - cx) / band, 0.0f, 1.0f); // x > cx is the body's left
            t = t * t * (3.0f - 2.0f * t);
            P[p] = P[p] + d * t;
        }
        J[std::size_t(jl)] = JL[std::size_t(jl)];
        J[std::size_t(jr)] = JR[std::size_t(jr)];
    }
    apply_sculpt(A, params.sculpt, params.sculpt_side, P, J);
    float ymin = kInf, ymax = -kInf;
    for (const Vec3& p : P) {
        ymin = std::min(ymin, p.y);
        ymax = std::max(ymax, p.y);
    }
    const float natural = ymax - ymin;
    const bool pinned = params.height_cm > 0 && std::isfinite(params.height_cm);
    const float target = pinned ? std::clamp(params.height_cm, 50.0f, 250.0f) * 0.01f : natural;
    // ADR-2651: head_size later lifts the crown (fully skinned to the head) by (k - 1) times its
    // height above the Head joint; a pinned height that includes it leaves that room now.
    float rise = 0.0f;
    if (pinned && params.head_size_in_height && std::isfinite(params.head_size) && params.head_size != 0.0f)
        rise = 0.15f * std::clamp(params.head_size, -1.0f, 1.0f) * (ymax - J[std::size_t(layout_index("Head"))].y);
    const float s = natural + rise > 1e-6f ? target / (natural + rise) : 1.0f;
    // ADR-2403: the per-vertex residual, in mm of the finished body (so after the height scale).
    if (!params.residual.empty() && params.residual.size() == A.np && s > 0.0f) {
        const float k = 0.001f / s;
        for (std::uint32_t p = 0; p < A.np; ++p) {
            const auto& d = params.residual[p];
            if (d[0] == 0.0f && d[1] == 0.0f && d[2] == 0.0f) continue;
            const auto lim = [](float v) { return std::isfinite(v) ? std::clamp(v, -kResidualLimitMm, kResidualLimitMm) : 0.0f; };
            P[p] = P[p] + Vec3{lim(d[0]), lim(d[1]), lim(d[2])} * k;
        }
    }
    // ADR-0790: adult bodies only (MIMIC's identity space is adult; a body scaled below
    // kGenitalMinHeightCm keeps the smooth groin).
    const mimic::Genitals genitals = params.genitals.clamped();
    const bool with_genitals = genitals.vulva > 0.0f && target >= 0.01f * mimic::kGenitalMinHeightCm;
    if (with_genitals) apply_genitals(A, genitals, P, J);
    const auto place = [&](Vec3 p) { return Vec3{p.x * s, (p.y - ymin) * s, p.z * s}; };
    for (Vec3& p : P) p = place(p);
    for (Vec3& p : J) p = place(p);

    Body body;
    body.model = Model::Mimic;
    body.model_scale = s;
    body.joints.resize(kLayoutJoints);
    for (int j = 0; j < kLayoutJoints; ++j) {
        const LayoutJoint& L = kLayout[j];
        Joint& o = body.joints[std::size_t(j)];
        o.name = L.name;
        o.parent = L.parent;
        o.rotation = Quat{L.r[0], L.r[1], L.r[2], L.r[3]};
        o.world_position = J[std::size_t(j)];
        if (L.parent < 0) {
            o.world_rotation = o.rotation;
            o.translation = o.world_position;
        } else {
            const Joint& p = body.joints[std::size_t(L.parent)];
            o.world_rotation = math::normalize(p.world_rotation * o.rotation);
            o.translation = p.world_rotation.conjugate().rotate(o.world_position - p.world_position);
        }
    }
    body.positions.resize(A.nr);
    body.skin_joints.resize(A.nr);
    body.skin_weights.resize(A.nr);
    for (std::uint32_t v = 0; v < A.nr; ++v) {
        const std::uint32_t p = A.map[v];
        body.positions[v] = P[p];
        body.skin_joints[v] = A.joints[p];
        body.skin_weights[v] = A.weights[p];
    }
    body.uvs = A.uv;
    body.indices = A.tri;
    std::vector<Vec3> pn;
    position_normals(A, P, pn);
    body.normals.resize(A.nr);
    for (std::uint32_t v = 0; v < A.nr; ++v) body.normals[v] = pn[A.map[v]];

    // Sockets: the mannequin's sockets carried onto this body. Rotations are the mannequin's
    // (the rest frames are identical); positions are refitted to this surface.
    const StarterRig& S = starter();
    const auto J_of = [&](std::string_view n) { return J[std::size_t(layout_index(n))]; };
    const auto S_of = [&](std::string_view n) { return S.p[std::size_t(layout_index(n))]; };
    const int chest = layout_index("Chest"), hips = layout_index("Hips");
    Vec3 crown{0, -kInf, 0};
    for (const Vec3& p : P)
        if (p.y > crown.y) crown = p;
    const Vec3 eyes = (J_of("Eye.L") + J_of("Eye.R")) * 0.5f;
    const Vec3 eyes_m = (S_of("Eye.L") + S_of("Eye.R")) * 0.5f;
    struct Spec {
        const char* name;
        const char* parent;
        Vec3 t_m;
        Quat r;
    };
    static constexpr float kHeadQ = 0.020750f, kHeadW = 0.999785f;
    const Spec specs[] = {
        {"Socket.Root", nullptr, {0, 0, 0}, {0, 0, 0, 1}},
        {"Socket.Head", "Head", {0, 0.141171f, 0.005862f}, {kHeadQ, 0, 0, kHeadW}},
        {"Socket.Face", "Head", {0, 0.034874f, 0.106517f}, {kHeadQ, 0, 0, kHeadW}},
        {"Socket.Back", "Chest", {0, 0.071664f, -0.075951f}, {-0.058168f, 0, 0, 0.998307f}},
        {"Socket.Hand.L", "Hand.L", {-0.019151f, 0.087266f, -0.016070f}, {0, -0.906308f, 0, 0.422618f}},
        {"Socket.Hand.R", "Hand.R", {0.019151f, 0.087266f, -0.016070f}, {0, 0.906308f, 0, 0.422618f}},
        {"Socket.Hip.L", "Hips", {0.179503f, -0.018789f, -0.006855f}, {0.174019f, 0, 0, 0.984742f}},
        {"Socket.Hip.R", "Hips", {-0.179503f, -0.018789f, -0.006855f}, {0.174019f, 0, 0, 0.984742f}},
    };
    const float k_head = (crown.y - eyes.y) / std::max(1e-3f, (S_of("Head").y + 0.141171f) - eyes_m.y);
    const float k_body = target / 1.80f;
    for (const Spec& sp : specs) {
        Socket so;
        so.name = sp.name;
        so.rotation = sp.r;
        if (!sp.parent) {
            body.sockets.push_back(std::move(so));
            continue;
        }
        const int pj = layout_index(sp.parent);
        so.parent = pj;
        const Joint& pjnt = body.joints[std::size_t(pj)];
        const Vec3 m_world = S.p[std::size_t(pj)] + S.q[std::size_t(pj)].rotate(sp.t_m);
        Vec3 w;
        const std::string_view n = sp.name;
        if (n == "Socket.Head") {
            w = Vec3{0, crown.y, crown.z};
        } else if (n == "Socket.Face") {
            w = eyes + (m_world - eyes_m) * k_head;
            w.x = 0;
        } else if (n == "Socket.Back") {
            // On the back surface at the mannequin's relative height.
            const float y = pjnt.world_position.y + (m_world.y - S.p[std::size_t(chest)].y) * k_body;
            float zmin = kInf;
            for (std::uint32_t p = 0; p < A.np; ++p)
                if (std::fabs(P[p].x) < 0.06f * s && std::fabs(P[p].y - y) < 0.02f * s) zmin = std::min(zmin, P[p].z);
            w = Vec3{0, y, std::isfinite(zmin) ? zmin : pjnt.world_position.z - 0.1f * s};
        } else if (n.starts_with("Socket.Hand")) {
            const std::string side = std::string(n.substr(n.size() - 2)); // ".L" / ".R"
            const float k = len(J_of("Middle1" + side) - J_of("Hand" + side)) /
                            std::max(1e-4f, len(S_of("Middle1" + side) - S_of("Hand" + side)));
            w = pjnt.world_position + pjnt.world_rotation.rotate(sp.t_m * k);
        } else { // hips: on the side of the pelvis
            const float side = sp.t_m.x > 0 ? 1.0f : -1.0f;
            const float y = pjnt.world_position.y + (m_world.y - S.p[std::size_t(hips)].y) * k_body;
            float xmax = 0;
            for (std::uint32_t p = 0; p < A.np; ++p) {
                const int j = A.joints[p][0];
                const std::string_view jn = kLayout[j].name;
                if (jn != "Hips" && !jn.starts_with("UpperLeg")) continue;
                if (std::fabs(P[p].y - y) < 0.02f * s && P[p].x * side > xmax) xmax = P[p].x * side;
            }
            w = Vec3{side * xmax, y, pjnt.world_position.z + (m_world.z - S.p[std::size_t(hips)].z) * k_body};
        }
        so.translation = pjnt.world_rotation.conjugate().rotate(w - pjnt.world_position);
        body.sockets.push_back(std::move(so));
    }

    body.nipples = nipples;
    body.landmark_fade = landmark_fade;
    if (with_genitals) {
        body.genitals.ok = true;
        body.genitals.minora = genitals.labia_minora;
        body.genitals.pigment = 1.0f + genitals.pigment;
        body.genitals.su.assign(A.nr, {1e4f, 1e4f});
        for (std::uint32_t v = 0; v < A.nr; ++v)
            if (const std::uint32_t gi = A.gen_of[A.map[v]]; gi != ~0u) body.genitals.su[v] = A.gen_su[gi];
    }
    body.nipples.across *= s, body.nipples.up *= s, body.nipples.nipple *= s;
    body.height_m = target - s * rise; // apply_head_size adds the rise back
    body.params.height_cm = target * 100.0f;
    body.stats.vertices = A.nr;
    body.stats.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return body;
}

// ADR-0790: bodies with genitals are built on the refined-groin variant. The height gate is only
// known once the shape is applied, so a body that turns out too short is rebuilt on the default
// template (its genitals off), keeping body.genitals.ok equivalent to the variant topology.
Body detail::mimic_generate_skin(const mimic::Params& params) {
    const mimic::Genitals g = params.genitals.clamped();
    const bool tall_enough = !(params.height_cm > 0 && std::isfinite(params.height_cm)) ||
                             std::clamp(params.height_cm, 50.0f, 250.0f) >= mimic::kGenitalMinHeightCm;
    if (g.vulva > 0.0f && tall_enough) {
        Body b = generate_skin_on(asset(true), params);
        if (b.genitals.ok) return b;
    }
    return generate_skin_on(asset(false), params);
}

namespace mimic {

std::size_t residual_size() noexcept { return asset().np; }

// ADR-0681: head size. Every vertex moves away from (or towards) the Head joint by its skin weight on
// the Head joint and its descendants (jaw, eyes, ...), so the head itself, with its eyes, teeth,
// lashes and brows, is a similarity copy (every fit inside it holds) and the neck blends between the
// two scales where its weights do. Joints below Head and sockets on them scale with it; normals keep
// their directions (exact inside the head, a small error in the neck blend).
static void apply_head_size(Body& body, float k) {
    if (!std::isfinite(k) || k == 0.0f) return;
    const float s = 1.0f + 0.15f * std::clamp(k, -1.0f, 1.0f);
    int head = -1;
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        if (body.joints[j].name == "Head") head = int(j);
    if (head < 0) return;
    std::vector<char> in(body.joints.size(), 0);
    in[std::size_t(head)] = 1;
    // Joints are stored parents first, so one pass marks the whole subtree.
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        if (body.joints[j].parent >= 0 && in[std::size_t(body.joints[j].parent)]) in[j] = 1;
    const Vec3 h = body.joints[std::size_t(head)].world_position;
    float top0 = -kInf, top1 = -kInf;
    for (std::size_t v = 0; v < body.positions.size(); ++v) {
        Vec3& p = body.positions[v];
        top0 = std::max(top0, p.y);
        float w = 0;
        for (std::size_t i = 0; i < kSkinInfluences; ++i)
            if (body.skin_weights[v][i] > 0.0f && in[body.skin_joints[v][i]]) w += body.skin_weights[v][i];
        if (w > 0.0f) p = h + (p - h) * (1.0f + (s - 1.0f) * std::min(w, 1.0f));
        top1 = std::max(top1, p.y);
    }
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        if (!in[j] || int(j) == head) continue;
        Joint& J = body.joints[j];
        J.world_position = h + (J.world_position - h) * s;
        J.translation = J.translation * s;
    }
    for (Socket& so : body.sockets)
        if (so.parent >= 0 && in[std::size_t(so.parent)]) so.translation = so.translation * s;
    body.height_m += top1 - top0;
    body.head_scale *= s;
}

Body generate(const Params& design_params) {
    const auto t0 = std::chrono::steady_clock::now();
    // ADR-2490: a child design is built as its adult with the adult-only detail forced off and
    // the child face offsets, then retargeted to the child's proportions below.
    Params params = design_params;
    detail::mimic_child_params(params);
    Body body = detail::mimic_generate_skin(params);
    resolve_body_contacts(body);
    {
        const float es = params.face[std::size_t(FaceShape::EyeSize)], el = params.face[std::size_t(FaceShape::EyeScale)];
        add_eyes(body, 1.0f + kEyeSizeStep * (std::isfinite(es) ? std::clamp(es, -1.0f, 1.0f) : 0.0f) +
                           kEyeScaleStep * (std::isfinite(el) ? std::clamp(el, -1.0f, 1.0f) : 0.0f));
    }
    if (has_eyes(body)) detail::mimic_add_mouth(body, mouth_rig(body.genitals.ok));
    if (has_eyes(body) && eye_rig(body.genitals.ok).ok) {
        const detail::LashRig L = lash_rig(body);
        detail::mimic_add_lashes(body, L);
        detail::mimic_add_eye_adnexa(body, L);
        body.brows = params.brows.clamped();
        body.brow_side = params.brow_side.clamped();
        detail::mimic_add_brows(body);
        const auto fold = [&](float v) { return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f; };
        const float lf = fold(params.face[std::size_t(FaceShape::LidFold)]),
                    ls = fold(params.face_side[std::size_t(FaceShape::LidFold)]);
        body.lid_fold = {std::clamp(lf + ls, -1.0f, 1.0f), std::clamp(lf - ls, -1.0f, 1.0f)};
        const float lc = fold(params.face[std::size_t(FaceShape::LidCrease)]),
                    cs = fold(params.face_side[std::size_t(FaceShape::LidCrease)]);
        body.lid_crease = {std::clamp(lc + cs, -1.0f, 1.0f), std::clamp(lc - cs, -1.0f, 1.0f)};
    }
    apply_head_size(body, params.head_size);
    detail::mimic_apply_age(body, params);
    body.facs_source = params.facs_source == FacsSource::Gnm ? std::uint8_t(FacsSource::Gnm) : std::uint8_t(FacsSource::Mhr);
    body.stats.vertices = std::uint32_t(body.positions.size());
    body.stats.milliseconds += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return body;
}

} // namespace mimic

const mimic::GnmFit& mimic::gnm_fit() { return gnm_transfer(false).fit; }

std::span<const std::string> mimic::gnm_identity_names() { return gnm::identity_names(); }
mimic::NoseReport mimic::nose_report(bool genitals) { return asset(genitals).nose; }

detail::MimicTopology detail::mimic_topology(bool genitals) {
    const Asset& a = asset(genitals);
    return {a.np, a.map, a.tri, a.base_np, a.parents};
}

detail::MimicRest detail::mimic_rest() {
    const Asset& a = asset();
    return {a.pos, a.map, a.tri, a.toes, a.foot_joint, a.makehuman_feet, a.makehuman_delta};
}

void detail::mimic_skip_makehuman_feet() { g_skip_makehuman_feet = true; }

detail::MimicNails detail::mimic_nails(bool genitals) {
    const Asset& a = asset(genitals);
    return {a.nails, a.nail_pos, a.map};
}

detail::MimicNostrils detail::mimic_nostrils(bool genitals) {
    const Asset& a = asset(genitals);
    return {a.nostril_depth, a.nostril_rim, a.map};
}

} // namespace gamut::anatomy
