// SPDX-License-Identifier: Apache-2.0
// Soft tissue baked onto jiggle joints (ADR-1752). The spring-handle simulator (tissue.cpp) moves
// vertices, which only Gamut's CPU path could replay. Games and DCC tools play secondary motion of
// breasts and buttocks as extra joints, so each region gets one: its skin-weight share follows the
// simulator's own mobility, and per frame the joint takes the rigid motion (a translation and a
// small rotation about the mound's centre, in the parent's frame) that best reproduces the
// simulated offsets of its vertices in the least-squares sense. The result is ordinary skeletal
// animation that every glTF viewer and Gamut's skinning play.
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/tissue.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace gamut::anatomy::tissue {

using math::Quat;
using math::Vec3;

namespace {

int joint_named(const Body& b, std::string_view n) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == n) return int(j);
    return -1;
}

struct Target {
    std::string_view region, joint, parent;
};
constexpr std::array<Target, 4> kTargets{{
    {"breast_l", "Breast.L", "Chest"},
    {"breast_r", "Breast.R", "Chest"},
    {"glute_l", "Glute.L", "Hips"},
    {"glute_r", "Glute.R", "Hips"},
}};

// Solves the 6x6 system A x = b in place (Gaussian elimination with partial pivoting).
bool solve6(std::array<std::array<double, 6>, 6> A, std::array<double, 6> b, std::array<double, 6>& x) {
    for (int c = 0; c < 6; ++c) {
        int piv = c;
        for (int r = c + 1; r < 6; ++r)
            if (std::fabs(A[std::size_t(r)][std::size_t(c)]) > std::fabs(A[std::size_t(piv)][std::size_t(c)])) piv = r;
        if (std::fabs(A[std::size_t(piv)][std::size_t(c)]) < 1e-14) return false;
        std::swap(A[std::size_t(c)], A[std::size_t(piv)]);
        std::swap(b[std::size_t(c)], b[std::size_t(piv)]);
        for (int r = c + 1; r < 6; ++r) {
            const double f = A[std::size_t(r)][std::size_t(c)] / A[std::size_t(c)][std::size_t(c)];
            for (int k = c; k < 6; ++k) A[std::size_t(r)][std::size_t(k)] -= f * A[std::size_t(c)][std::size_t(k)];
            b[std::size_t(r)] -= f * b[std::size_t(c)];
        }
    }
    for (int r = 5; r >= 0; --r) {
        double v = b[std::size_t(r)];
        for (int k = r + 1; k < 6; ++k) v -= A[std::size_t(r)][std::size_t(k)] * x[std::size_t(k)];
        x[std::size_t(r)] = v / A[std::size_t(r)][std::size_t(r)];
    }
    return true;
}

// The vertex's Jacobian rows for u = (t, w): s * (t + w x r) = s * (t - [r]x w).
std::array<std::array<double, 6>, 3> jac(Vec3 r, float s) {
    const double S = s;
    return {{{S, 0, 0, 0, S * r.z, -S * r.y}, {0, S, 0, -S * r.z, 0, S * r.x}, {0, 0, S, S * r.y, -S * r.x, 0}}};
}

Quat exp_rot(Vec3 w) {
    const float a = math::length(w);
    if (a < 1e-9f) return Quat{};
    return Quat::axis_angle(w * (1.0f / a), std::min(a, 0.6f));
}

} // namespace

JiggleRig rig_jiggle(Body& body, const CharacterTissue& tissue) {
    JiggleRig rig;
    if (tissue.profile.quality == Quality::Off) return rig;
    const std::size_t nv = body.positions.size();
    if (body.skin_weights.size() != nv || body.skin_joints.size() != nv) return rig;
    for (const Target& tg : kTargets)
        if (joint_named(body, tg.joint) >= 0) return rig; // already rigged
    // The simulator's mobility shapes each joint's share, so the joint moves the mound the way the
    // spring handles do (most at the apex, nothing at the base pinned to the chest wall or pelvis).
    const Simulator probe(body, tissue);
    const std::vector<float> mob = probe.mobility();
    for (const Target& tg : kTargets) {
        const Mask* mask = nullptr;
        for (const Mask& m : tissue.masks)
            if (m.name == tg.region) mask = &m;
        bool region_on = false;
        for (const Region& r : tissue.profile.regions)
            if (r.name == tg.region && r.enabled && r.max_offset > 0) region_on = true;
        const int parent = joint_named(body, tg.parent);
        if (!mask || !region_on || parent < 0 || body.joints.size() >= kMaxBodyJoints) continue;
        std::vector<std::uint32_t> verts;
        std::vector<float> share;
        float top = 0;
        for (std::size_t k = 0; k < mask->vertices.size(); ++k) {
            const std::uint32_t v = mask->vertices[k];
            if (v >= nv) continue;
            // Only the parent joint's own weight is moved, so with the joint at rest the vertex
            // skins exactly as before (a share of a thigh or arm influence moved onto the pelvis
            // or chest would change how the body bends).
            float wp = 0;
            for (int q = 0; q < kSkinInfluences; ++q)
                if (body.skin_joints[v][std::size_t(q)] == std::uint16_t(parent)) wp += body.skin_weights[v][std::size_t(q)];
            const float s = mask->weights[k] * (v < mob.size() ? mob[v] : 0.0f) * wp;
            if (s <= 1e-3f) continue;
            verts.push_back(v), share.push_back(s), top = std::max(top, s);
        }
        if (verts.size() < 8 || top <= 0) continue;
        Vec3 centre{};
        double wsum = 0;
        // Scaled so the most mobile vertex moves all of its parent weight.
        float top_ratio = 0;
        for (std::size_t k = 0; k < verts.size(); ++k) {
            float wp = 0;
            for (int q = 0; q < kSkinInfluences; ++q)
                if (body.skin_joints[verts[k]][std::size_t(q)] == std::uint16_t(parent)) wp += body.skin_weights[verts[k]][std::size_t(q)];
            top_ratio = std::max(top_ratio, share[k] / wp);
        }
        for (std::size_t k = 0; k < verts.size(); ++k) {
            share[k] /= top_ratio;
            centre = centre + body.positions[verts[k]] * share[k];
            wsum += share[k];
        }
        centre = centre * float(1.0 / wsum);
        const Joint& pj = body.joints[std::size_t(parent)];
        Joint j;
        j.name = std::string(tg.joint);
        j.parent = parent;
        j.translation = pj.world_rotation.conjugate().rotate(centre - pj.world_position);
        j.rotation = Quat{};
        j.world_position = centre;
        j.world_rotation = pj.world_rotation;
        const auto ji = std::uint32_t(body.joints.size());
        body.joints.push_back(std::move(j));
        // Move the share onto the joint: every existing influence scales by (1 - s) and the
        // joint takes s; when all eight slots are used, the lightest is dropped first.
        for (std::size_t k = 0; k < verts.size(); ++k) {
            SkinJoints& sj = body.skin_joints[verts[k]];
            SkinWeights& sw = body.skin_weights[verts[k]];
            // share[k] is an absolute weight taken off the parent's slot(s).
            float take = share[k];
            for (std::size_t q = 0; q < sw.size() && take > 0; ++q)
                if (sj[q] == std::uint16_t(parent) && sw[q] > 0) {
                    const float d = std::min(take, sw[q]);
                    sw[q] -= d, take -= d;
                }
            // An empty slot if there is one; else the lightest influence that is not the parent,
            // whose weight goes to the parent (every slot used is rare and its weight is tiny).
            std::size_t slot = sw.size();
            for (std::size_t q = 0; q < sw.size() && slot == sw.size(); ++q)
                if (sw[q] <= 0) slot = q;
            if (slot == sw.size()) {
                std::size_t par = sw.size();
                for (std::size_t q = 0; q < sw.size(); ++q)
                    if (sj[q] == std::uint16_t(parent)) par = q;
                for (std::size_t q = 0; q < sw.size(); ++q)
                    if (q != par && (slot == sw.size() || sw[q] < sw[slot])) slot = q;
                if (par < sw.size()) sw[par] += sw[slot];
                sw[slot] = 0;
            }
            sw[slot] = share[k];
            sj[slot] = std::uint16_t(ji);
            float total = 0;
            for (const float w : sw) total += w;
            for (float& w : sw) w /= total;
            // Heaviest first, as the rest of the pipeline expects.
            std::array<std::size_t, kSkinInfluences> ord{};
            for (std::size_t q = 0; q < ord.size(); ++q) ord[q] = q;
            std::stable_sort(ord.begin(), ord.end(), [&](std::size_t a, std::size_t b) { return sw[a] > sw[b]; });
            const SkinJoints oj = sj;
            const SkinWeights ow = sw;
            for (std::size_t q = 0; q < ord.size(); ++q) sj[q] = ow[ord[q]] > 0 ? oj[ord[q]] : 0, sw[q] = ow[ord[q]];
        }
        rig.joints.push_back(ji);
        rig.regions.emplace_back(tg.region);
        rig.vertices.push_back(std::move(verts));
        rig.share.push_back(std::move(share));
    }
    return rig;
}

JiggleBake bake_jiggle(const Body& body, const CharacterTissue& tissue, const JiggleRig& rig, MotionClip& clip) {
    JiggleBake out;
    const std::size_t F = clip.times.size(), J = body.joints.size(), nv = body.positions.size();
    if (F == 0 || rig.joints.empty()) return out;
    // Grow the clip to the rigged body's joints (new joints at rest).
    const std::size_t J0 = F > 0 ? clip.rotations.size() / F : 0;
    if (clip.rotations.size() != F * J) {
        std::vector<Quat> rot(F * J);
        for (std::size_t f = 0; f < F; ++f)
            for (std::size_t j = 0; j < J; ++j)
                rot[f * J + j] = j < J0 && clip.rotations.size() == F * J0 ? clip.rotations[f * J0 + j] : body.joints[j].rotation;
        clip.rotations = std::move(rot);
    }
    if (clip.translations.size() != F * J) {
        const std::size_t T0 = clip.translations.size() / F;
        std::vector<Vec3> tr(F * J);
        for (std::size_t f = 0; f < F; ++f)
            for (std::size_t j = 0; j < J; ++j)
                tr[f * J + j] = j < T0 && clip.translations.size() == F * T0 ? clip.translations[f * T0 + j] : body.joints[j].translation;
        clip.translations = std::move(tr);
    }
    if (!clip.keyed.empty() && clip.keyed.size() != J) clip.keyed.resize(J, 0); // new joints unkeyed
    for (const std::uint32_t j : rig.joints) {
        if (j >= J) return out;
        for (std::size_t f = 0; f < F; ++f) clip.rotations[f * J + j] = Quat{}, clip.translations[f * J + j] = body.joints[j].translation;
    }
    // Rest-frame lever arms and the constant normal matrix of each joint's fit.
    const std::size_t R = rig.joints.size();
    std::vector<std::vector<Vec3>> lever(R);
    std::vector<std::array<std::array<double, 6>, 6>> A(R);
    for (std::size_t k = 0; k < R; ++k) {
        const Joint& jj = body.joints[rig.joints[k]];
        const Joint& pj = body.joints[std::size_t(jj.parent)];
        auto& M = A[k];
        for (auto& row : M) row.fill(0);
        for (std::size_t i = 0; i < rig.vertices[k].size(); ++i) {
            const std::uint32_t v = rig.vertices[k][i];
            const Vec3 r = pj.world_rotation.conjugate().rotate(body.positions[v] - pj.world_position) - jj.translation;
            lever[k].push_back(r);
            const auto Jv = jac(r, rig.share[k][i]);
            for (int a = 0; a < 6; ++a)
                for (int b = 0; b < 6; ++b)
                    for (int c = 0; c < 3; ++c) M[std::size_t(a)][std::size_t(b)] += Jv[std::size_t(c)][std::size_t(a)] * Jv[std::size_t(c)][std::size_t(b)];
        }
        // A little rotation damping keeps a nearly flat region's rotation well posed.
        for (int a = 3; a < 6; ++a) M[std::size_t(a)][std::size_t(a)] += 1e-9 + 1e-6 * M[0][0];
    }
    // A cycle ends where it starts: simulate it once to settle, then record.
    bool cyclic = F > 2;
    for (std::size_t j = 0; j < J && cyclic; ++j) {
        const Quat a = clip.rotations[j], b = clip.rotations[(F - 1) * J + j];
        cyclic = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) > 0.9995f;
    }
    if (clip.root_translation.size() == F && cyclic)
        cyclic = std::fabs(clip.root_translation.front().y - clip.root_translation.back().y) < 0.01f;
    // The simulator binds regions by skin weight to Chest, Spine and Hips, so it runs on a copy
    // with the jiggle joints' weight given back to their parents (the same deformation).
    Body source = body;
    for (std::size_t v = 0; v < nv; ++v)
        for (int q = 0; q < kSkinInfluences; ++q) {
            const std::uint16_t jq = source.skin_joints[v][std::size_t(q)];
            if (std::find(rig.joints.begin(), rig.joints.end(), std::uint32_t(jq)) == rig.joints.end()) continue;
            if (source.skin_weights[v][std::size_t(q)] <= 0) continue;
            source.skin_joints[v][std::size_t(q)] = std::uint16_t(source.joints[jq].parent);
        }
    Simulator sim(source, tissue);
    std::vector<Vec3> pos, nrm, before;
    std::vector<Quat> wr(J);
    double err2 = 0;
    std::size_t err_n = 0;
    const auto dt_of = [&](std::size_t f) {
        return f == 0 ? 1.0f / 60.0f : std::clamp(clip.times[f] - clip.times[f - 1], 1e-4f, 0.1f);
    };
    const float length_s = std::max(clip.times.back(), 1e-3f);
    const int passes = cyclic ? 1 + std::max(1, int(std::ceil(2.5f / length_s))) : 1;
    bool first = true;
    for (int pass = 0; pass < passes; ++pass)
        for (std::size_t f = 0; f < F; ++f) {
            if (cyclic && pass > 0 && f == 0) continue; // frame 0 repeats the previous pass's last frame
            const Pose P = capture::pose_at(body, clip, f);
            skin(source, P, pos, nrm);
            before = pos;
            sim.step(first ? 0.0f : dt_of(f), pos, nrm);
            first = false;
            if (pass + 1 < passes) continue;
            for (std::size_t j = 0; j < J; ++j) {
                const int p = body.joints[j].parent;
                wr[j] = p < 0 ? P.rotation[j] : wr[std::size_t(p)] * P.rotation[j];
            }
            for (std::size_t k = 0; k < R; ++k) {
                const std::uint32_t ji = rig.joints[k];
                const Quat pr = wr[std::size_t(body.joints[ji].parent)];
                std::array<double, 6> b{};
                std::vector<Vec3> ol(rig.vertices[k].size());
                for (std::size_t i = 0; i < rig.vertices[k].size(); ++i) {
                    const std::uint32_t v = rig.vertices[k][i];
                    if (v >= nv) continue;
                    ol[i] = pr.conjugate().rotate(pos[v] - before[v]);
                    out.travel_mm = std::max(out.travel_mm, 1000.0f * math::length(ol[i]));
                    const auto Jv = jac(lever[k][i], rig.share[k][i]);
                    const std::array<double, 3> o{ol[i].x, ol[i].y, ol[i].z};
                    for (int a = 0; a < 6; ++a)
                        for (int c = 0; c < 3; ++c) b[std::size_t(a)] += Jv[std::size_t(c)][std::size_t(a)] * o[std::size_t(c)];
                }
                std::array<double, 6> u{};
                if (!solve6(A[k], b, u)) continue;
                const Vec3 t{float(u[0]), float(u[1]), float(u[2])}, w{float(u[3]), float(u[4]), float(u[5])};
                clip.translations[f * J + ji] = body.joints[ji].translation + t;
                clip.rotations[f * J + ji] = exp_rot(w);
                for (std::size_t i = 0; i < ol.size(); ++i) {
                    const Vec3 d = (t + math::cross(w, lever[k][i])) * rig.share[k][i] - ol[i];
                    err2 += double(math::dot(d, d)), ++err_n;
                }
            }
        }
    if (cyclic) // the first key repeats the last, so the loop closes
        for (const std::uint32_t ji : rig.joints)
            clip.rotations[ji] = clip.rotations[(F - 1) * J + ji], clip.translations[ji] = clip.translations[(F - 1) * J + ji];
    // A clip that leaves the tissue still (a face layer) keeps the jiggle joints unkeyed.
    if (!clip.keyed.empty() && out.travel_mm > 0.05f)
        for (const std::uint32_t ji : rig.joints) clip.keyed[ji] = 1;
    out.frames = std::uint32_t(F);
    out.fit_rms_mm = err_n ? float(1000.0 * std::sqrt(err2 / double(err_n))) : 0.0f;
    return out;
}

} // namespace gamut::anatomy::tissue
