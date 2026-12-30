// SPDX-License-Identifier: Apache-2.0
// Garment drape solver (ADR-1700). Extended position-based dynamics (Macklin et al. 2016, small
// steps as in Macklin et al. 2019: one constraint pass per substep) over the garment's own mesh:
//  - stretch: every edge keeps its pattern rest length (rest() may be longer than the fitted
//    shell's edge: that slack is what buckles into folds);
//  - bending: the two vertices opposite each interior edge keep their pattern distance, so the
//    cloth resists folding with a compliance per fabric (soft jersey, stiff leather);
//  - tethers: each particle stays within `tether` of where the fitted shell put it (long-range
//    attachments), so waistbands, cuffs and collars hold and loose parts sag a bounded amount;
//  - contact: particles are pushed out of the body and the garments under them each collision
//    pass, with position-based friction that removes part of the tangential slide.
// Gravity and damping make it a short settle (90 steps of 1/60 s by default), not a run-time
// simulation; the result is a rest shape with natural sag and compression folds.
#include "drape_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>

namespace gamut::anatomy::detail {

using math::Vec3;

namespace {
struct Pair {
    std::uint32_t a, b;
    float rest;
    float lambda;
};
} // namespace

DrapeStats drape(DrapeProblem& p, const DrapeParams& params) {
    DrapeStats st;
    const std::size_t n = p.x.size();
    st.particles = std::uint32_t(n);
    if (n == 0 || p.tris.empty()) return st;
    p.inv_mass.resize(n, 1.0f);
    p.anchor.resize(n);
    p.tether.resize(n, -1.0f);
    p.seed.resize(n, Vec3{});
    p.floor.resize(n, Vec3{});
    const std::vector<Vec3> x0 = p.x;
    const auto rest_of = [&](std::uint32_t a, std::uint32_t b) {
        const float len = math::length(x0[a] - x0[b]);
        return p.rest ? p.rest(a, b, len) : len;
    };

    // Edges and the vertices opposite each interior edge.
    std::unordered_map<std::uint64_t, std::uint32_t> opp; // edge key -> first opposite vertex
    std::vector<Pair> stretch, bend;
    stretch.reserve(n * 3), bend.reserve(n * 3);
    for (const auto& t : p.tris)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t a = t[std::size_t(e)], b = t[std::size_t((e + 1) % 3)], c = t[std::size_t((e + 2) % 3)];
            if (a == b) continue;
            const std::uint64_t k = std::uint64_t(std::min(a, b)) << 32 | std::max(a, b);
            const auto [it, fresh] = opp.try_emplace(k, c);
            if (fresh) {
                stretch.push_back({a, b, rest_of(a, b), 0});
            } else if (it->second != ~0u && it->second != c) {
                const std::uint32_t o = it->second;
                float r = rest_of(o, c);
                if (params.flat_bend) {
                    // The distance the two opposite vertices have with the two triangles unfolded
                    // flat (from their rest edge lengths): woven and knitted cloth is flat when
                    // unloaded, so bending pulls the drape smooth over small hollows of the body.
                    const float L = std::max(rest_of(a, b), 1e-6f);
                    const auto place = [&](std::uint32_t q) {
                        const float da = rest_of(a, q), db = rest_of(b, q);
                        const float px = (L * L + da * da - db * db) / (2 * L);
                        return std::array<float, 2>{px, std::sqrt(std::max(da * da - px * px, 0.0f))};
                    };
                    const auto pc = place(c), po = place(o);
                    r = std::hypot(pc[0] - po[0], pc[1] + po[1]);
                }
                bend.push_back({o, c, r, 0});
                it->second = ~0u; // a third triangle on the edge adds no more pairs
            }
        }
    st.stretch = std::uint32_t(stretch.size()), st.bend = std::uint32_t(bend.size());

    std::vector<Vec3>& x = p.x;
    for (std::size_t i = 0; i < n; ++i)
        if (p.inv_mass[i] > 0) x[i] = x[i] + p.seed[i] * (params.seed_mm * 0.001f);
    std::vector<Vec3> v(n, Vec3{}), xp(n);
    std::vector<char> contact(n, 0);
    const int sub = std::max(params.substeps, 1);
    const float h = params.dt / float(sub);
    const float keep = std::clamp(1.0f - params.damping, 0.0f, 1.0f);

    const auto solve = [&](std::vector<Pair>& pairs, float alpha) {
        for (Pair& c : pairs) {
            const float wa = p.inv_mass[c.a], wb = p.inv_mass[c.b];
            const float w = wa + wb;
            if (w <= 0) continue;
            const Vec3 d = x[c.a] - x[c.b];
            const float len = math::length(d);
            if (len < 1e-9f) continue;
            const float C = len - c.rest;
            const float dl = (-C - alpha * c.lambda) / (w + alpha);
            c.lambda += dl;
            const Vec3 g = d * (dl / len);
            x[c.a] = x[c.a] + g * wa;
            x[c.b] = x[c.b] - g * wb;
        }
    };
    const auto collide = [&] {
        for (std::size_t i = 0; i < n; ++i) {
            contact[i] = 0;
            if (p.inv_mass[i] <= 0 || !p.distance) continue;
            Vec3 nrm{};
            const float d = p.distance(std::uint32_t(i), x[i], nrm);
            if (d >= params.clearance) continue;
            x[i] = x[i] + nrm * std::min(params.clearance - d, params.max_push);
            contact[i] = 1;
            // Friction: remove part of this substep's slide along the surface; the velocity
            // loses its component into the surface and the same share of its slide.
            const Vec3 mv = x[i] - xp[i];
            const Vec3 tang = mv - nrm * math::dot(mv, nrm);
            x[i] = x[i] - tang * params.friction;
            const float vn = math::dot(v[i], nrm);
            Vec3 vt = v[i] - nrm * vn;
            v[i] = vt * (1.0f - params.friction) + nrm * std::max(vn, 0.0f);
        }
    };

    int count = 0;
    for (int s = 0; s < params.steps; ++s)
        for (int q = 0; q < sub; ++q, ++count) {
            for (std::size_t i = 0; i < n; ++i) {
                xp[i] = x[i];
                if (p.inv_mass[i] <= 0) continue;
                v[i] = (v[i] + params.gravity * h) * keep;
                x[i] = x[i] + v[i] * h;
            }
            for (Pair& c : stretch) c.lambda = 0;
            for (Pair& c : bend) c.lambda = 0;
            solve(stretch, params.stretch_compliance);
            solve(bend, params.bend_compliance);
            // Tethers (unilateral): pull back onto the sphere about the anchor.
            for (std::size_t i = 0; i < n; ++i) {
                if (p.tether[i] < 0 || p.inv_mass[i] <= 0) continue;
                const Vec3 d = x[i] - p.anchor[i];
                const float l = math::length(d);
                if (l > p.tether[i]) x[i] = p.anchor[i] + d * (p.tether[i] / l);
                const float below = math::dot(x[i] - p.anchor[i], p.floor[i]);
                if (below < 0) x[i] = x[i] - p.floor[i] * below;
            }
            // Velocities come from the constraint solve; contact pushes and friction then move
            // positions only (a push that also set the velocity would pump energy into the cloth).
            for (std::size_t i = 0; i < n; ++i) {
                v[i] = (x[i] - xp[i]) * (1.0f / h);
                const float sp = math::length(v[i]);
                if (sp > params.max_speed) v[i] = v[i] * (params.max_speed / sp);
            }
            if (count % std::max(params.collide_every, 1) == 0 || (s == params.steps - 1 && q == sub - 1)) collide();
        }
    double sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const float m = math::length(x[i] - x0[i]) * 1000.0f;
        st.max_move_mm = std::max(st.max_move_mm, m);
        sum += double(m);
        st.contacts += contact[i] ? 1u : 0u;
    }
    st.mean_move_mm = float(sum / double(n));
    return st;
}

} // namespace gamut::anatomy::detail
