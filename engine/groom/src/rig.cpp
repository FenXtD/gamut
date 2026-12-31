// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/rig.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

namespace gamut::groom {
namespace {

using math::Quat;
using math::Vec3;

float len(Vec3 v) noexcept { return std::sqrt(math::dot(v, v)); }

Error bad(const std::string& what) { return make_error(ErrorCode::InvalidArgument, std::format("hair rig: {}", what)); }

// Shortest rotation taking unit `a` to unit `b`.
Quat between(Vec3 a, Vec3 b) noexcept {
    const float d = math::dot(a, b);
    if (d > 0.999999f) return {};
    if (d < -0.999999f) {
        Vec3 axis = math::cross(Vec3{1, 0, 0}, a);
        if (math::dot(axis, axis) < 1e-6f) axis = math::cross(Vec3{0, 1, 0}, a);
        return Quat::axis_angle(axis, 3.14159265f);
    }
    const Vec3 c = math::cross(a, b);
    return math::normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

std::uint32_t points_of(const Layer& layer) { return layer.guides.empty() ? 0u : static_cast<std::uint32_t>(layer.guides[0].points.size()); }

// Guide point j as GuideSim lays it out (short guides repeat their last point).
Vec3 guide_point(const Guide& g, std::uint32_t j) { return g.points[std::min<std::size_t>(j, g.points.size() - 1)]; }

// A polyline sampled at `n` equal arc-length fractions.
std::vector<Vec3> resample(std::span<const Vec3> pts, std::uint32_t n) {
    std::vector<Vec3> out(n);
    if (pts.empty()) return out;
    std::vector<float> s(pts.size(), 0.0f);
    for (std::size_t i = 1; i < pts.size(); ++i) s[i] = s[i - 1] + len(pts[i] - pts[i - 1]);
    const float total = s.back();
    std::size_t k = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const float u = n > 1 ? total * static_cast<float>(i) / static_cast<float>(n - 1) : 0.0f;
        while (k + 2 < pts.size() && s[k + 1] < u) ++k;
        if (pts.size() == 1 || !(total > 0)) {
            out[i] = pts[std::min<std::size_t>(i, pts.size() - 1)];
            continue;
        }
        const float seg = s[k + 1] - s[k];
        const float t = seg > 0 ? std::clamp((u - s[k]) / seg, 0.0f, 1.0f) : 0.0f;
        out[i] = pts[k] + (pts[k + 1] - pts[k]) * t;
    }
    return out;
}

// Arc-length fraction of every point of a polyline (0 at the root, 1 at the tip).
std::vector<float> fractions(std::span<const Vec3> pts) {
    std::vector<float> u(pts.size(), 0.0f);
    for (std::size_t i = 1; i < pts.size(); ++i) u[i] = u[i - 1] + len(pts[i] - pts[i - 1]);
    const float total = u.empty() ? 0.0f : u.back();
    for (std::size_t i = 0; i < u.size(); ++i)
        u[i] = total > 0 ? u[i] / total : (pts.size() > 1 ? static_cast<float>(i) / static_cast<float>(pts.size() - 1) : 0.0f);
    return u;
}

constexpr std::uint32_t kSamples = 8; // arc-length samples for guide-to-chain distances

float shape_distance(std::span<const Vec3> a, std::span<const Vec3> b) {
    float d = 0;
    for (std::size_t i = 0; i < a.size(); ++i) d += len(a[i] - b[i]);
    return a.empty() ? 0.0f : d / static_cast<float>(a.size());
}

} // namespace

Result<void> bind_rig(HairRig& rig, const Layer& layer, const RigSpec& spec) {
    const std::uint32_t per = points_of(layer);
    if (layer.guides.empty() || per == 0) return bad("the layer has no guides");
    for (const Guide& g : layer.guides)
        if (g.points.empty()) return bad("a guide has no points");
    const std::size_t nj = rig.joints.size();
    if (nj == 0) return bad("the rig has no joints");
    for (std::size_t j = 0; j < nj; ++j) {
        const HairJoint& jt = rig.joints[j];
        if (jt.parent != kNoJoint && jt.parent >= j) return bad(std::format("joint {} comes before its parent", j));
        if (!(std::isfinite(jt.position.x) && std::isfinite(jt.position.y) && std::isfinite(jt.position.z)))
            return bad(std::format("joint {} is not finite", j));
    }
    // Root-to-leaf paths.
    std::vector<std::uint8_t> has_child(nj, 0);
    for (const HairJoint& jt : rig.joints)
        if (jt.parent != kNoJoint) has_child[jt.parent] = 1;
    rig.chains.clear();
    for (std::size_t j = 0; j < nj; ++j) {
        if (has_child[j]) continue;
        std::vector<std::uint32_t> path;
        for (std::uint32_t k = static_cast<std::uint32_t>(j); k != kNoJoint; k = rig.joints[k].parent) path.push_back(k);
        std::reverse(path.begin(), path.end());
        rig.chains.push_back(std::move(path));
    }
    // Each path sampled at equal arc-length fractions, and its joints' fractions along it.
    std::vector<std::vector<Vec3>> chain_s(rig.chains.size());
    std::vector<std::vector<float>> chain_u(rig.chains.size());
    for (std::size_t c = 0; c < rig.chains.size(); ++c) {
        std::vector<Vec3> pts;
        for (std::uint32_t k : rig.chains[c]) pts.push_back(rig.joints[k].position);
        chain_s[c] = resample(pts, kSamples);
        chain_u[c] = fractions(pts);
    }
    const std::uint32_t want = std::clamp(spec.chains_per_guide, 1u, 2u);
    const float falloff = std::max(spec.falloff, 0.0f);
    rig.guides = static_cast<std::uint32_t>(layer.guides.size());
    rig.points_per_guide = per;
    rig.influences.assign(std::size_t(rig.guides) * per, JointInfluence{});
    std::vector<Vec3> pts(per);
    for (std::uint32_t g = 0; g < rig.guides; ++g) {
        for (std::uint32_t j = 0; j < per; ++j) pts[j] = guide_point(layer.guides[g], j);
        const std::vector<Vec3> gs = resample(pts, kSamples);
        const std::vector<float> gu = fractions(pts);
        // The nearest one or two paths.
        std::uint32_t best[2]{0, 0};
        float bd[2]{std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
        for (std::uint32_t c = 0; c < rig.chains.size(); ++c) {
            const float d = shape_distance(gs, chain_s[c]);
            if (d < bd[0])
                bd[1] = bd[0], best[1] = best[0], bd[0] = d, best[0] = c;
            else if (d < bd[1])
                bd[1] = d, best[1] = c;
        }
        const std::uint32_t use = rig.chains.size() >= 2 ? want : 1u;
        float cw[2]{1.0f, 0.0f};
        if (use == 2) {
            // Inverse-distance weights; a guide on a chain takes that chain alone.
            const float eps = 1e-6f;
            const float w0 = 1.0f / std::pow(bd[0] * bd[0] + eps * eps, falloff);
            const float w1 = 1.0f / std::pow(bd[1] * bd[1] + eps * eps, falloff);
            cw[0] = w0 / (w0 + w1), cw[1] = w1 / (w0 + w1);
        }
        for (std::uint32_t j = 0; j < per; ++j) {
            JointInfluence& inf = rig.influences[std::size_t(g) * per + j];
            std::uint32_t n = 0;
            for (std::uint32_t c = 0; c < use; ++c) {
                const std::vector<std::uint32_t>& path = rig.chains[best[c]];
                const std::vector<float>& u = chain_u[best[c]];
                // The joints either side of the point's fraction along the path.
                std::size_t k = 0;
                while (k + 2 < u.size() && u[k + 1] <= gu[j]) ++k;
                std::uint32_t ja = path[k], jb = path[std::min(k + 1, path.size() - 1)];
                float t = 0;
                if (path.size() > 1 && u[k + 1] > u[k]) t = std::clamp((gu[j] - u[k]) / (u[k + 1] - u[k]), 0.0f, 1.0f);
                // A point past the last joint rides it.
                if (k + 1 == path.size() - 1 && t >= 1.0f) ja = jb, t = 0;
                const float wa = cw[c] * (1.0f - t), wb = cw[c] * t;
                const auto add = [&](std::uint32_t jt, float w) {
                    if (!(w > 0)) return;
                    for (std::uint32_t q = 0; q < n; ++q)
                        if (inf.joint[q] == jt) {
                            inf.weight[q] += w;
                            return;
                        }
                    if (n < 4) inf.joint[n] = jt, inf.weight[n] = w, ++n;
                };
                add(ja, wa), add(jb, wb);
            }
            float sum = 0;
            for (std::uint32_t q = 0; q < 4; ++q) sum += inf.weight[q];
            if (!(sum > 0)) inf = {}, inf.joint[0] = rig.chains[best[0]].front(), inf.weight[0] = 1.0f, sum = 1.0f;
            for (float& w : inf.weight) w /= sum;
        }
    }
    return {};
}

Result<HairRig> auto_rig(const Layer& layer, const RigSpec& spec) {
    const std::uint32_t per = points_of(layer);
    if (layer.guides.empty() || per == 0) return bad("the layer has no guides");
    for (const Guide& g : layer.guides)
        if (g.points.empty()) return bad("a guide has no points");
    const std::size_t ng = layer.guides.size();
    const std::uint32_t k = std::clamp<std::uint32_t>(spec.chains, 1u, static_cast<std::uint32_t>(ng));
    const std::uint32_t joints = std::max(spec.joints_per_chain, 2u);
    // Every guide sampled at equal arc-length fractions.
    std::vector<std::vector<Vec3>> gs(ng);
    std::vector<Vec3> pts(per);
    for (std::size_t g = 0; g < ng; ++g) {
        for (std::uint32_t j = 0; j < per; ++j) pts[j] = guide_point(layer.guides[g], j);
        gs[g] = resample(pts, joints);
    }
    // Farthest-point seeds from guide 0, then k-means.
    std::vector<std::vector<Vec3>> centre;
    std::vector<float> nearest(ng, std::numeric_limits<float>::max());
    std::size_t next = 0;
    for (std::uint32_t c = 0; c < k; ++c) {
        centre.push_back(gs[next]);
        float far = -1;
        for (std::size_t g = 0; g < ng; ++g) {
            nearest[g] = std::min(nearest[g], shape_distance(gs[g], centre.back()));
            if (nearest[g] > far) far = nearest[g], next = g;
        }
    }
    std::vector<std::uint32_t> member(ng, 0);
    for (std::uint32_t it = 0; it <= spec.iterations; ++it) {
        for (std::size_t g = 0; g < ng; ++g) {
            float bd = std::numeric_limits<float>::max();
            for (std::uint32_t c = 0; c < k; ++c) {
                const float d = shape_distance(gs[g], centre[c]);
                if (d < bd) bd = d, member[g] = c;
            }
        }
        if (it == spec.iterations) break;
        std::vector<std::vector<Vec3>> sum(k, std::vector<Vec3>(joints));
        std::vector<std::uint32_t> count(k, 0);
        for (std::size_t g = 0; g < ng; ++g) {
            ++count[member[g]];
            for (std::uint32_t j = 0; j < joints; ++j) sum[member[g]][j] = sum[member[g]][j] + gs[g][j];
        }
        for (std::uint32_t c = 0; c < k; ++c)
            if (count[c] > 0)
                for (std::uint32_t j = 0; j < joints; ++j) centre[c][j] = sum[c][j] * (1.0f / static_cast<float>(count[c]));
    }
    // Chains along the cluster centres; each joint's +Y axis points down the chain, its frame
    // transported from the previous joint's so chains do not twist.
    HairRig rig;
    for (std::uint32_t c = 0; c < k; ++c) {
        const std::vector<Vec3>& p = centre[c];
        Quat q{};
        Vec3 axis{0, 1, 0};
        for (std::uint32_t j = 0; j < joints; ++j) {
            if (j + 1 < joints) {
                const Vec3 d = p[j + 1] - p[j];
                if (len(d) > 1e-9f) {
                    const Vec3 t = d * (1.0f / len(d));
                    q = math::normalize(between(axis, t) * q);
                    axis = t;
                }
            }
            HairJoint jt;
            jt.position = p[j];
            jt.rotation = q;
            jt.parent = j == 0 ? kNoJoint : static_cast<std::uint32_t>(rig.joints.size() - 1);
            rig.joints.push_back(jt);
        }
    }
    if (auto r = bind_rig(rig, layer, spec); !r) return r.error();
    return rig;
}

std::vector<JointPose> forward_kinematics(const HairRig& rig, std::span<const Quat> local, const JointPose& root) {
    std::vector<JointPose> out(rig.joints.size());
    for (std::size_t j = 0; j < rig.joints.size(); ++j) {
        const HairJoint& jt = rig.joints[j];
        const Quat d = j < local.size() ? math::normalize(local[j]) : Quat{};
        if (jt.parent == kNoJoint || jt.parent >= j) {
            out[j].position = root.position + root.rotation.rotate(jt.position);
            out[j].rotation = math::normalize(root.rotation * jt.rotation * d);
            continue;
        }
        const HairJoint& pj = rig.joints[jt.parent];
        const JointPose& pp = out[jt.parent];
        const Quat inv_p = pj.rotation.conjugate();
        out[j].position = pp.position + pp.rotation.rotate(inv_p.rotate(jt.position - pj.position));
        out[j].rotation = math::normalize(pp.rotation * (inv_p * jt.rotation) * d);
    }
    return out;
}

bool pose_guides(const HairRig& rig, const Layer& layer, std::span<const JointPose> pose, std::span<Vec3> out, bool keep_lengths) {
    const std::uint32_t per = rig.points_per_guide;
    const std::size_t n = std::size_t(rig.guides) * per;
    if (rig.guides != layer.guides.size() || per != points_of(layer) || rig.influences.size() != n || out.size() != n ||
        pose.size() < rig.joints.size())
        return false;
    // Each joint's move from its bind pose as a 3x4 matrix (rotation columns, translation).
    struct Skin {
        Vec3 c0, c1, c2, t;
    };
    thread_local std::vector<Skin> skin;
    skin.resize(rig.joints.size());
    for (std::size_t j = 0; j < rig.joints.size(); ++j) {
        const Quat d = math::normalize(pose[j].rotation * rig.joints[j].rotation.conjugate());
        Skin& m = skin[j];
        m.c0 = d.rotate({1, 0, 0}), m.c1 = d.rotate({0, 1, 0}), m.c2 = d.rotate({0, 0, 1});
        const Vec3 b = rig.joints[j].position;
        m.t = pose[j].position - (m.c0 * b.x + m.c1 * b.y + m.c2 * b.z);
    }
    for (std::uint32_t g = 0; g < rig.guides; ++g) {
        const Guide& gd = layer.guides[g];
        Vec3* o = out.data() + std::size_t(g) * per;
        for (std::uint32_t j = 0; j < per; ++j) {
            const Vec3 x = guide_point(gd, j);
            const JointInfluence& inf = rig.influences[std::size_t(g) * per + j];
            Vec3 p{};
            for (std::uint32_t q = 0; q < 4; ++q) {
                const float w = inf.weight[q];
                if (!(w > 0)) continue;
                const Skin& m = skin[inf.joint[q]];
                p = p + (m.c0 * x.x + m.c1 * x.y + m.c2 * x.z + m.t) * w;
            }
            o[j] = p;
        }
        // Roots belong to the skin: the posed guide is moved back onto its root.
        const Vec3 shift = guide_point(gd, 0) - o[0];
        for (std::uint32_t j = 0; j < per; ++j) o[j] = o[j] + shift;
        if (keep_lengths)
            for (std::uint32_t j = 1; j < per; ++j) {
                const float rl = len(guide_point(gd, j) - guide_point(gd, j - 1));
                const Vec3 d = o[j] - o[j - 1];
                const float l = len(d);
                o[j] = l > 1e-12f ? o[j - 1] + d * (rl / l) : o[j - 1] + (guide_point(gd, j) - guide_point(gd, j - 1));
            }
    }
    return true;
}

std::vector<float> ramp_weights(const Layer& layer, float root, float tip, float curve) {
    const std::uint32_t per = points_of(layer);
    std::vector<float> w;
    w.reserve(layer.guides.size() * per);
    std::vector<Vec3> pts(per);
    const float c = curve > 0 ? curve : 1.0f;
    for (const Guide& g : layer.guides) {
        if (g.points.empty()) {
            w.insert(w.end(), per, std::clamp(root, 0.0f, 1.0f));
            continue;
        }
        for (std::uint32_t j = 0; j < per; ++j) pts[j] = guide_point(g, j);
        const std::vector<float> u = fractions(pts);
        for (std::uint32_t j = 0; j < per; ++j) w.push_back(std::clamp(root + (tip - root) * std::pow(u[j], c), 0.0f, 1.0f));
    }
    return w;
}

bool sample_rig_clip(const RigClip& clip, float time, std::size_t joints, std::vector<Quat>& local) {
    if (clip.keys.empty()) return false;
    for (const RigKey& k : clip.keys)
        if (k.local.size() != joints) return false;
    float t = std::isfinite(time) ? time : 0.0f;
    const float d = clip.duration > 0 && std::isfinite(clip.duration) ? clip.duration : 0.0f;
    // A looping clip wraps from its last key back to its first over the time left to `duration`.
    if (clip.loop && d > 0) {
        t = std::fmod(t, d);
        if (t < 0) t += d;
    }
    local.resize(joints);
    const auto& keys = clip.keys;
    const auto copy = [&](const RigKey& k) { std::copy(k.local.begin(), k.local.end(), local.begin()); };
    if (keys.size() == 1 || t <= keys.front().time) {
        if (clip.loop && keys.size() > 1 && t < keys.front().time && d > keys.back().time) {
            // Between the last key (wrapped) and the first.
            const float span = d - keys.back().time + keys.front().time;
            const float f = span > 0 ? (t + d - keys.back().time) / span : 0.0f;
            for (std::size_t j = 0; j < joints; ++j) local[j] = slerp(keys.back().local[j], keys.front().local[j], f);
            return true;
        }
        copy(keys.front());
        return true;
    }
    if (t >= keys.back().time) {
        if (clip.loop && d > keys.back().time) {
            const float span = d - keys.back().time + keys.front().time;
            const float f = span > 0 ? (t - keys.back().time) / span : 0.0f;
            for (std::size_t j = 0; j < joints; ++j) local[j] = slerp(keys.back().local[j], keys.front().local[j], f);
            return true;
        }
        copy(keys.back());
        return true;
    }
    const auto hi = std::upper_bound(keys.begin(), keys.end(), t, [](float v, const RigKey& k) { return v < k.time; });
    const RigKey& b = *hi;
    const RigKey& a = *(hi - 1);
    const float f = b.time > a.time ? (t - a.time) / (b.time - a.time) : 0.0f;
    for (std::size_t j = 0; j < joints; ++j) local[j] = slerp(a.local[j], b.local[j], f);
    return true;
}

const RigClip* find_rig_clip(const LayerRig& rig, std::string_view name) noexcept {
    if (rig.clips.empty()) return nullptr;
    if (name.empty()) return &rig.clips.front();
    for (const RigClip& c : rig.clips)
        if (c.name == name) return &c;
    return nullptr;
}

Result<void> set_rig_key(LayerRig& rig, std::string_view clip, float time, std::uint32_t joint, Quat local) {
    if (clip.empty()) return make_error(ErrorCode::InvalidArgument, "name the clip to key");
    if (joint >= rig.joints.size())
        return make_error(ErrorCode::InvalidArgument, std::format("the rig has no joint {} (it has {})", joint, rig.joints.size()));
    if (!std::isfinite(time) || time < 0.0f) return make_error(ErrorCode::InvalidArgument, "a key needs a time of 0 s or later");
    const float len2 = local.x * local.x + local.y * local.y + local.z * local.z + local.w * local.w;
    if (!std::isfinite(len2) || !(len2 > 1e-12f)) return make_error(ErrorCode::InvalidArgument, "the rotation has no length");
    local = math::normalize(local);
    const std::size_t n = rig.joints.size();
    auto it = std::find_if(rig.clips.begin(), rig.clips.end(), [&](const RigClip& c) { return c.name == clip; });
    if (it == rig.clips.end()) {
        RigClip c;
        c.name = std::string(clip);
        c.duration = std::max(1.0f, time);
        c.loop = true;
        rig.clips.push_back(std::move(c));
        it = rig.clips.end() - 1;
    }
    RigClip& c = *it;
    for (RigKey& k : c.keys) // a key from an older rig with another joint count
        k.local.resize(n, Quat{});
    if (time > c.duration) c.duration = time;
    auto at = std::find_if(c.keys.begin(), c.keys.end(), [&](const RigKey& k) { return std::abs(k.time - time) <= kRigKeyEpsilon; });
    if (at == c.keys.end()) {
        RigKey k;
        k.time = time;
        if (!sample_rig_clip(c, time, n, k.local)) k.local.assign(n, Quat{});
        at = c.keys.insert(std::upper_bound(c.keys.begin(), c.keys.end(), time, [](float t, const RigKey& x) { return t < x.time; }),
                           std::move(k));
    }
    at->local[joint] = local;
    return {};
}

bool remove_rig_key(LayerRig& rig, std::string_view clip, float time) {
    for (RigClip& c : rig.clips) {
        if (c.name != clip) continue;
        const auto at = std::find_if(c.keys.begin(), c.keys.end(), [&](const RigKey& k) { return std::abs(k.time - time) <= kRigKeyEpsilon; });
        if (at == c.keys.end()) return false;
        c.keys.erase(at);
        return true;
    }
    return false;
}

Result<LayerRig> make_layer_rig(const Layer& layer, const RigSpec& spec) {
    auto rig = auto_rig(layer, spec);
    if (!rig) return std::move(rig).error();
    LayerRig out;
    out.joints = std::move(rig->joints);
    out.chains_per_guide = spec.chains_per_guide;
    out.falloff = spec.falloff;
    return out;
}

} // namespace gamut::groom
