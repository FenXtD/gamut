// SPDX-License-Identifier: Apache-2.0
// Motion matching: pose database, search and the per-character runtime (ADR-0366).
#include "gamut/animation/motion_matching.hpp"
#include "gamut/core/charconv.hpp"
#include "motion_matching_run.hpp"
#include "gamut/animation/spring.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <charconv>
#include <limits>
#include <map>
#include <mutex>

namespace gamut::animation {

using namespace math;

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr std::size_t kSmallBlock = 16, kLargeBlock = 64;
// Feature groups (normalised together): begin index, size.
constexpr std::array<std::pair<std::size_t, std::size_t>, 5> kGroups{{{0, 6}, {6, 6}, {12, 3}, {15, 6}, {21, 6}}};
constexpr std::size_t kTrajectoryBegin = 15;

float wrap_angle(float a) noexcept {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

// Rotates about +Y by `a` radians (maps +Z to (sin a, 0, cos a)).
Vec3 rot_y(Vec3 v, float a) noexcept {
    const float c = std::cos(a), s = std::sin(a);
    return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::int32_t find_node(const AnimationSet& set, std::string_view name) {
    for (std::size_t i = 0; i < set.nodes.size(); ++i)
        if (set.nodes[i].name == name) return static_cast<std::int32_t>(i);
    return -1;
}

struct Global {
    Vec3 p;
    Quat r;
};

// Model-space position and rotation of `node` for `pose` (chains are short: walk to the root).
Global global_of(const AnimationSet& set, std::span<const NodePose> pose, std::int32_t node) {
    Global g{};
    std::array<std::int32_t, 64> chain{};
    std::size_t n = 0;
    for (std::int32_t i = node; i >= 0 && n < chain.size(); i = set.nodes[static_cast<std::size_t>(i)].parent)
        chain[n++] = i;
    for (std::size_t k = n; k-- > 0;) {
        const NodePose& p = pose[static_cast<std::size_t>(chain[k])];
        const Vec3 t{p.translation.x, p.translation.y, p.translation.z};
        g.p = g.p + g.r.rotate(t);
        g.r = normalize(g.r * p.rotation);
    }
    return g;
}

float yaw_of(Quat delta) noexcept {
    const Vec3 f = delta.rotate({0, 0, 1});
    if (f.x * f.x + f.z * f.z < 1e-8f) return 0.0f;
    return std::atan2(f.x, f.z);
}

float box_distance(std::span<const float> q, const float* lo, const float* hi) noexcept {
    float d = 0;
    for (std::size_t i = 0; i < kMotionFeatureCount; ++i) {
        const float v = q[i] < lo[i] ? lo[i] - q[i] : (q[i] > hi[i] ? q[i] - hi[i] : 0.0f);
        d += v * v;
    }
    return d;
}

} // namespace

std::string motion_mirror_name(std::string_view name) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 5> kSuffix{
        {{".L", ".R"}, {"_L", "_R"}, {".l", ".r"}, {"_l", "_r"}, {" L", " R"}}};
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kPrefix{
        {{"L_", "R_"}, {"l_", "r_"}, {"L.", "R."}, {"l.", "r."}}};
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kWord{
        {{"Left", "Right"}, {"left", "right"}, {"LEFT", "RIGHT"}}};
    std::string s(name);
    for (const auto& [a, b] : kSuffix) {
        if (s.ends_with(a)) return s.substr(0, s.size() - a.size()) + std::string(b);
        if (s.ends_with(b)) return s.substr(0, s.size() - b.size()) + std::string(a);
    }
    for (const auto& [a, b] : kPrefix) {
        if (s.starts_with(a)) return std::string(b) + s.substr(a.size());
        if (s.starts_with(b)) return std::string(a) + s.substr(b.size());
    }
    for (const auto& [a, b] : kWord) {
        if (const auto i = s.find(a); i != std::string::npos) return s.replace(i, a.size(), b);
        if (const auto i = s.find(b); i != std::string::npos) return s.replace(i, b.size(), a);
    }
    return {};
}

std::vector<std::int32_t> motion_mirror_pairs(const AnimationSet& set) {
    std::vector<std::int32_t> out(set.nodes.size());
    for (std::size_t i = 0; i < set.nodes.size(); ++i) {
        out[i] = static_cast<std::int32_t>(i);
        if (const std::string other = motion_mirror_name(set.nodes[i].name); !other.empty())
            if (const std::int32_t j = find_node(set, other); j >= 0) out[i] = j;
    }
    // Pairs must be symmetric; a one-sided match maps to itself.
    for (std::size_t i = 0; i < out.size(); ++i)
        if (out[static_cast<std::size_t>(out[i])] != static_cast<std::int32_t>(i)) out[i] = static_cast<std::int32_t>(i);
    return out;
}

namespace {

// Reflection across x = 0 of a rotation (M R M with M = diag(-1, 1, 1)).
Quat reflect(Quat q) noexcept { return {q.x, -q.y, -q.z, q.w}; }
Vec3 reflect(Vec3 v) noexcept { return {-v.x, v.y, v.z}; }

void globals_of(const AnimationSet& set, std::span<const NodePose> pose, std::vector<Global>& out) {
    const std::size_t n = set.nodes.size();
    out.assign(n, Global{});
    std::vector<std::uint8_t> done(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        // Walk up to the first computed ancestor, then down.
        std::array<std::int32_t, 64> chain{};
        std::size_t c = 0;
        for (auto k = static_cast<std::int32_t>(i); k >= 0 && !done[static_cast<std::size_t>(k)] && c < chain.size();
             k = set.nodes[static_cast<std::size_t>(k)].parent)
            chain[c++] = k;
        while (c-- > 0) {
            const auto k = static_cast<std::size_t>(chain[c]);
            const std::int32_t parent = set.nodes[k].parent;
            const Global g = parent >= 0 && static_cast<std::size_t>(parent) < n ? out[static_cast<std::size_t>(parent)] : Global{};
            const NodePose& p = pose[k];
            out[k].p = g.p + g.r.rotate({p.translation.x, p.translation.y, p.translation.z});
            out[k].r = normalize(g.r * p.rotation);
            done[k] = 1;
        }
    }
}

} // namespace

void mirror_motion_pose(const AnimationSet& set, std::span<const std::int32_t> pairs, std::span<NodePose> pose) {
    const std::size_t n = set.nodes.size();
    if (pose.size() < n || pairs.size() < n) return;
    thread_local std::vector<NodePose> rest;
    thread_local std::vector<Global> rest_g, cur_g, out_g;
    rest.resize(n);
    for (std::size_t i = 0; i < n; ++i) rest[i] = set.nodes[i].rest;
    globals_of(set, rest, rest_g);
    globals_of(set, pose.first(n), cur_g);
    out_g.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto j = static_cast<std::size_t>(pairs[i]);
        out_g[i].p = reflect(cur_g[j].p);
        out_g[i].r = normalize(reflect(cur_g[j].r) * reflect(rest_g[j].r).conjugate() * rest_g[i].r);
    }
    std::vector<Vec3> scale(n);
    for (std::size_t i = 0; i < n; ++i) scale[i] = pose[static_cast<std::size_t>(pairs[i])].scale;
    for (std::size_t i = 0; i < n; ++i) {
        const std::int32_t parent = set.nodes[i].parent;
        const Global g = parent >= 0 && static_cast<std::size_t>(parent) < n ? out_g[static_cast<std::size_t>(parent)] : Global{};
        const Quat inv = g.r.conjugate();
        const Vec3 t = inv.rotate(out_g[i].p - g.p);
        pose[i].translation = {t.x, t.y, t.z};
        pose[i].rotation = normalize(inv * out_g[i].r);
        pose[i].scale = scale[i];
    }
}

bool motion_clip_loops_by_name(std::string_view name) {
    const std::string n = lower(name);
    if (n.find("start") != std::string::npos || n.find("stop") != std::string::npos) return false;
    // Turn and Pivot only as words (Turn_Left_90, TurnLeft, Pivot), so Return or Saturn loop.
    std::size_t i = 0;
    while (i < name.size()) {
        if (!std::isalpha(static_cast<unsigned char>(name[i]))) {
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < name.size() && std::isalpha(static_cast<unsigned char>(name[j])) &&
               !(std::isupper(static_cast<unsigned char>(name[j])) && std::islower(static_cast<unsigned char>(name[j - 1]))))
            ++j;
        const std::string word = lower(name.substr(i, j - i));
        if (word == "turn" || word == "pivot") return false;
        i = j;
    }
    return true;
}

std::vector<std::string> default_motion_clips(const AnimationSet& set) {
    std::vector<std::string> out;
    for (const Clip& c : set.clips) {
        const std::string n = lower(c.name);
        for (const char* prefix : {"idle", "walk", "run", "sprint", "jog"})
            if (n.starts_with(prefix)) {
                out.push_back(c.name);
                break;
            }
    }
    return out;
}

Result<std::shared_ptr<const MotionDatabase>> MotionDatabase::build(const AnimationSet& set,
                                                                     const MotionDatabaseSettings& settings) {
    const std::int32_t foot[2] = {find_node(set, settings.left_foot), find_node(set, settings.right_foot)};
    const std::int32_t hips = find_node(set, settings.hips);
    if (foot[0] < 0 || foot[1] < 0 || hips < 0)
        return make_error(ErrorCode::NotFound, std::format("motion matching: the model has no '{}', '{}' or '{}' joint",
                                                           settings.left_foot, settings.right_foot, settings.hips));
    const std::vector<std::string> names = settings.clips.empty() ? default_motion_clips(set) : settings.clips;
    auto db = std::make_shared<MotionDatabase>();
    const float rate = std::clamp(settings.sample_rate, 5.0f, 120.0f);
    db->frame_dt_ = 1.0f / rate;
    db->animated_.assign(set.nodes.size(), 0);
    db->hips_ = hips;
    // Root motion's travel node (ADR-1600): a named root bone, else the hips.
    const std::int32_t travel = settings.root.empty() ? hips : find_node(set, settings.root);
    if (travel < 0)
        return make_error(ErrorCode::NotFound, std::format("motion matching: the model has no root node '{}'", settings.root));
    db->travel_ = travel;

    std::vector<NodePose> rest(set.nodes.size()), pose(set.nodes.size());
    for (std::size_t i = 0; i < set.nodes.size(); ++i) rest[i] = set.nodes[i].rest;
    const Quat travel_rest = global_of(set, rest, travel).r;

    if (settings.mirror) db->mirror_pairs_ = motion_mirror_pairs(set);
    std::vector<float> raw;
    for (std::size_t pass = 0; pass < names.size() * (settings.mirror ? 2 : 1); ++pass) {
        const bool mirrored = settings.mirror && (pass % 2) == 1;
        const std::string& name = names[settings.mirror ? pass / 2 : pass];
        const std::int32_t ci = set.find_clip(name);
        if (ci < 0) continue;
        const Clip& clip = set.clips[static_cast<std::size_t>(ci)];
        for (const Channel& ch : clip.channels)
            if (ch.node < set.nodes.size()) db->animated_[ch.node] = 1;
        // Loop clips: the last key equals the first, so it is not a frame of its own. The clip's
        // own loop flag decides (ADR-1588; ping-pong plays forward as a loop); without one, names
        // with Start, Stop, Turn or Pivot play once.
        const bool loop = clip_loops(clip, motion_clip_loops_by_name(name));
        const float dur = std::max(clip.duration, 0.0f);
        std::size_t count = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(dur * rate)));
        if (!loop) ++count;
        const float step = count > 1 ? (loop ? dur / static_cast<float>(count) : dur / static_cast<float>(count - 1)) : db->frame_dt_;
        // Per-frame model-space samples.
        std::vector<Vec3> fp[2], hp, travel_p(count);
        std::vector<float> yaw;
        for (auto& v : fp) v.resize(count);
        hp.resize(count);
        yaw.resize(count);
        for (std::size_t f = 0; f < count; ++f) {
            pose = rest;
            sample(clip, std::min(static_cast<float>(f) * step, dur), pose);
            if (mirrored) mirror_motion_pose(set, db->mirror_pairs_, pose);
            for (int s = 0; s < 2; ++s) fp[s][f] = global_of(set, pose, foot[s]).p;
            hp[f] = global_of(set, pose, hips).p;
            const Global tr = global_of(set, pose, travel);
            travel_p[f] = tr.p;
            yaw[f] = yaw_of(math::normalize(tr.r * travel_rest.conjugate()));
        }
        auto at = [&](std::ptrdiff_t f) -> std::size_t {
            const auto c = static_cast<std::ptrdiff_t>(count);
            if (loop) return static_cast<std::size_t>(((f % c) + c) % c);
            return static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(f, 0, c - 1));
        };
        auto velocity = [&](const std::vector<Vec3>& v, std::size_t f) {
            if (count < 2) return Vec3{};
            const auto i = static_cast<std::ptrdiff_t>(f);
            const std::size_t a = at(i - 1), b = at(i + 1);
            const float span = static_cast<float>((loop ? 2 : static_cast<std::ptrdiff_t>(b) - static_cast<std::ptrdiff_t>(a))) * step;
            return span > 0 ? (v[b] - v[a]) * (1.0f / span) : Vec3{};
        };
        // Implied in-place velocity: the planted (lower) foot stays put in the world.
        std::vector<Vec3> fv[2], hv(count), implied(count), root(count);
        for (auto& v : fv) v.resize(count);
        for (std::size_t f = 0; f < count; ++f) {
            for (int s = 0; s < 2; ++s) fv[s][f] = velocity(fp[s], f);
            hv[f] = velocity(hp, f);
            const int planted = fp[0][f].y <= fp[1][f].y ? 0 : 1;
            implied[f] = {-fv[planted][f].x, 0.0f, -fv[planted][f].z};
        }
        // Smooth the root over ~0.2 s: contacts alternate, the body sways.
        const auto half = static_cast<std::ptrdiff_t>(std::max(1.0f, std::round(0.1f / step)));
        std::vector<Vec3> implied_s(count);
        float speed_sum = 0;
        for (std::size_t f = 0; f < count; ++f) {
            Vec3 a{}, b{};
            for (std::ptrdiff_t k = -half; k <= half; ++k) {
                a = a + implied[at(static_cast<std::ptrdiff_t>(f) + k)];
                b = b + Vec3{hv[at(static_cast<std::ptrdiff_t>(f) + k)].x, 0, hv[at(static_cast<std::ptrdiff_t>(f) + k)].z};
            }
            const float inv = 1.0f / static_cast<float>(2 * half + 1);
            implied_s[f] = a * inv;
            root[f] = (a + b) * inv;
            speed_sum += length(root[f]);
        }
        Range r;
        r.clip = ci;
        r.first = static_cast<std::uint32_t>(db->frame_range_.size());
        r.count = static_cast<std::uint32_t>(count);
        r.loop = loop;
        r.speed = speed_sum / static_cast<float>(count);
        r.step = step;
        r.duration = dur;
        r.mirrored = mirrored;
        r.root_end = travel_p[count - 1];
        r.root_end_yaw = yaw[count - 1];
        if (loop) { // the closing key: where one cycle ends
            pose = rest;
            sample(clip, dur, pose);
            if (mirrored) mirror_motion_pose(set, db->mirror_pairs_, pose);
            const Global h = global_of(set, pose, travel);
            r.root_end = h.p;
            r.root_end_yaw = yaw[0] + wrap_angle(yaw_of(math::normalize(h.r * travel_rest.conjugate())) - yaw[0]);
        }
        r.root_end_height = r.root_end.y;
        db->root_pos_.insert(db->root_pos_.end(), travel_p.begin(), travel_p.end());
        db->root_yaw_.insert(db->root_yaw_.end(), yaw.begin(), yaw.end());
        const auto range_index = static_cast<std::uint32_t>(db->ranges_.size());
        db->ranges_.push_back(r);
        for (std::size_t f = 0; f < count; ++f) {
            const float y0 = yaw[f];
            const Vec3 origin{hp[f].x, 0.0f, hp[f].z};
            std::array<float, kMotionFeatureCount> x{};
            std::size_t k = 0;
            for (int s = 0; s < 2; ++s) {
                const Vec3 p = rot_y(fp[s][f] - origin, -y0);
                x[k++] = p.x, x[k++] = p.y, x[k++] = p.z;
            }
            for (int s = 0; s < 2; ++s) {
                const Vec3 v = rot_y(fv[s][f] + implied_s[f], -y0);
                x[k++] = v.x, x[k++] = v.y, x[k++] = v.z;
            }
            const Vec3 h = rot_y(hv[f] + implied_s[f], -y0);
            x[k++] = h.x, x[k++] = h.y, x[k++] = h.z;
            std::array<Vec3, 3> tp{}, td{};
            for (std::size_t t = 0; t < 3; ++t) {
                const auto frames = static_cast<std::ptrdiff_t>(std::lround(kMotionTrajectoryTimes[t] / step));
                Vec3 p{};
                const auto f0 = static_cast<std::ptrdiff_t>(f);
                for (std::ptrdiff_t j = 0; j < frames; ++j) p = p + root[at(f0 + j)] * step;
                const std::size_t end = at(f0 + frames);
                tp[t] = rot_y(p, -y0);
                const float dy = wrap_angle(yaw[end] - y0);
                td[t] = {std::sin(dy), 0, std::cos(dy)};
            }
            for (std::size_t t = 0; t < 3; ++t) x[k++] = tp[t].x, x[k++] = tp[t].z;
            for (std::size_t t = 0; t < 3; ++t) x[k++] = td[t].x, x[k++] = td[t].z;
            raw.insert(raw.end(), x.begin(), x.end());
            db->frame_range_.push_back(range_index);
            // One-shots near their end are not entered (they would end at once).
            const bool near_end = !loop && count > 1 && static_cast<float>(count - 1 - f) * step < 0.2f && f > 0;
            db->searchable_.push_back(near_end ? 0 : 1);
        }
    }
    const std::size_t n = db->frame_range_.size();
    if (n == 0) return make_error(ErrorCode::NotFound, "motion matching: no clip of the database is in the model");

    // Normalisation: per-dimension mean, per-group deviation (dimensions of a group share a scale
    // so their relative sizes are kept), then the group weight.
    std::array<float, kMotionFeatureCount> sd{};
    for (std::size_t d = 0; d < kMotionFeatureCount; ++d) {
        double m = 0;
        for (std::size_t f = 0; f < n; ++f) m += raw[f * kMotionFeatureCount + d];
        m /= static_cast<double>(n);
        double v = 0;
        for (std::size_t f = 0; f < n; ++f) {
            const double e = raw[f * kMotionFeatureCount + d] - m;
            v += e * e;
        }
        db->mean_[d] = static_cast<float>(m);
        sd[d] = static_cast<float>(std::sqrt(v / static_cast<double>(n)));
    }
    for (std::size_t g = 0; g < kGroups.size(); ++g) {
        const auto [b, c] = kGroups[g];
        float s = 0;
        for (std::size_t d = b; d < b + c; ++d) s += sd[d];
        s /= static_cast<float>(c);
        const float w = (g < 3 ? settings.pose_weight : settings.trajectory_weight) / std::max(s, 1e-3f);
        for (std::size_t d = b; d < b + c; ++d) db->scale_[d] = w;
    }
    db->features_ = std::move(raw);
    for (std::size_t f = 0; f < n; ++f) db->normalize({db->features_.data() + f * kMotionFeatureCount, kMotionFeatureCount});

    // Bounding boxes of 16 and 64 consecutive frames (searchable ones only).
    auto boxes = [&](std::size_t block, std::vector<float>& lo, std::vector<float>& hi) {
        const std::size_t blocks = (n + block - 1) / block;
        lo.assign(blocks * kMotionFeatureCount, std::numeric_limits<float>::max());
        hi.assign(blocks * kMotionFeatureCount, -std::numeric_limits<float>::max());
        for (std::size_t f = 0; f < n; ++f) {
            if (!db->searchable_[f]) continue;
            const std::size_t b = f / block;
            for (std::size_t d = 0; d < kMotionFeatureCount; ++d) {
                const float v = db->features_[f * kMotionFeatureCount + d];
                lo[b * kMotionFeatureCount + d] = std::min(lo[b * kMotionFeatureCount + d], v);
                hi[b * kMotionFeatureCount + d] = std::max(hi[b * kMotionFeatureCount + d], v);
            }
        }
    };
    boxes(kSmallBlock, db->small_min_, db->small_max_);
    boxes(kLargeBlock, db->large_min_, db->large_max_);
    return std::shared_ptr<const MotionDatabase>(std::move(db));
}

float MotionDatabase::time_of(std::size_t frame) const noexcept {
    const Range& r = range_of(frame);
    return std::min(static_cast<float>(frame - r.first) * r.step, r.duration);
}

std::int32_t MotionDatabase::frame_at(std::int32_t clip, float time) const noexcept {
    for (const Range& r : ranges_) {
        if (r.clip != clip) continue;
        auto i = static_cast<std::int64_t>(std::lround(time / std::max(r.step, 1e-6f)));
        const auto c = static_cast<std::int64_t>(r.count);
        i = r.loop ? ((i % c) + c) % c : std::clamp<std::int64_t>(i, 0, c - 1);
        return static_cast<std::int32_t>(r.first + static_cast<std::uint32_t>(i));
    }
    return -1;
}

std::int32_t MotionDatabase::frame_in(std::size_t range, float time) const noexcept {
    if (range >= ranges_.size()) return -1;
    const Range& r = ranges_[range];
    auto i = static_cast<std::int64_t>(std::lround(time / std::max(r.step, 1e-6f)));
    const auto c = static_cast<std::int64_t>(r.count);
    i = r.loop ? ((i % c) + c) % c : std::clamp<std::int64_t>(i, 0, c - 1);
    return static_cast<std::int32_t>(r.first + static_cast<std::uint32_t>(i));
}

MotionDatabase::RootSample MotionDatabase::root_at(std::size_t range, float time) const noexcept {
    if (range >= ranges_.size()) return {};
    const Range& r = ranges_[range];
    if (r.count == 0 || root_pos_.size() < r.first + r.count) return {};
    const float t = std::clamp(std::isfinite(time) ? time : 0.0f, 0.0f, r.duration);
    const float fi = r.step > 0 ? t / r.step : 0.0f;
    auto i0 = static_cast<std::uint32_t>(std::floor(fi));
    i0 = std::min(i0, r.count - 1);
    const float u = std::clamp(fi - static_cast<float>(i0), 0.0f, 1.0f);
    const Vec3 p0 = root_pos_[r.first + i0];
    const float y0 = root_yaw_[r.first + i0];
    Vec3 p1 = p0;
    float y1 = y0;
    if (i0 + 1 < r.count) {
        p1 = root_pos_[r.first + i0 + 1];
        y1 = y0 + wrap_angle(root_yaw_[r.first + i0 + 1] - y0);
    } else if (r.loop) {
        p1 = r.root_end;
        y1 = y0 + wrap_angle(r.root_end_yaw - y0);
    }
    const Vec3 p = p0 + (p1 - p0) * u;
    return {{p.x, 0.0f, p.z}, y0 + (y1 - y0) * u, p.y};
}

std::array<float, kMotionFeatureCount> MotionDatabase::raw_features(std::size_t frame) const noexcept {
    std::array<float, kMotionFeatureCount> out{};
    for (std::size_t d = 0; d < kMotionFeatureCount; ++d)
        out[d] = features_[frame * kMotionFeatureCount + d] / scale_[d] + mean_[d];
    return out;
}

void MotionDatabase::normalize(std::span<float> raw) const noexcept {
    for (std::size_t d = 0; d < kMotionFeatureCount && d < raw.size(); ++d) raw[d] = (raw[d] - mean_[d]) * scale_[d];
}

float MotionDatabase::cost(std::span<const float> query, std::size_t frame) const noexcept {
    const float* x = features_.data() + frame * kMotionFeatureCount;
    float d = 0;
    for (std::size_t i = 0; i < kMotionFeatureCount; ++i) {
        const float e = query[i] - x[i];
        d += e * e;
    }
    return d;
}

MotionDatabase::Match MotionDatabase::search_brute(std::span<const float> query, std::int32_t exclude_begin,
                                                   std::int32_t exclude_end) const noexcept {
    return search_brute(query, exclude_begin, exclude_end, {});
}

MotionDatabase::Match MotionDatabase::search(std::span<const float> query, std::int32_t exclude_begin,
                                             std::int32_t exclude_end) const noexcept {
    return search(query, exclude_begin, exclude_end, {});
}

MotionDatabase::Match MotionDatabase::search_brute(std::span<const float> query, std::int32_t exclude_begin, std::int32_t exclude_end,
                                                   std::span<const std::uint8_t> allowed) const noexcept {
    const bool filter = allowed.size() == ranges_.size() || allowed.size() == frames();
    Match best{-1, std::numeric_limits<float>::max()};
    for (std::size_t f = 0; f < frames(); ++f) {
        if (!searchable_[f]) continue;
        if (filter && !allows(allowed, f)) continue;
        const auto fi = static_cast<std::int32_t>(f);
        if (fi >= exclude_begin && fi < exclude_end) continue;
        const float c = cost(query, f);
        if (c < best.cost) best = {fi, c};
    }
    return best;
}

MotionDatabase::Match MotionDatabase::search(std::span<const float> query, std::int32_t exclude_begin, std::int32_t exclude_end,
                                             std::span<const std::uint8_t> allowed) const noexcept {
    const bool filter = allowed.size() == ranges_.size() || allowed.size() == frames();
    Match best{-1, std::numeric_limits<float>::max()};
    const std::size_t n = frames();
    const std::size_t large_blocks = (n + kLargeBlock - 1) / kLargeBlock;
    auto scan_large = [&](std::size_t lb) {
        const std::size_t s_end = std::min((lb + 1) * kLargeBlock, n);
        for (std::size_t sb = lb * kLargeBlock; sb < s_end; sb += kSmallBlock) {
            const std::size_t b = sb / kSmallBlock;
            if (box_distance(query, &small_min_[b * kMotionFeatureCount], &small_max_[b * kMotionFeatureCount]) >= best.cost)
                continue;
            const std::size_t f_end = std::min(sb + kSmallBlock, n);
            for (std::size_t f = sb; f < f_end; ++f) {
                if (!searchable_[f]) continue;
                if (filter && !allows(allowed, f)) continue;
                const auto fi = static_cast<std::int32_t>(f);
                if (fi >= exclude_begin && fi < exclude_end) continue;
                // Early-out accumulation: stop once this frame cannot win.
                const float* x = features_.data() + f * kMotionFeatureCount;
                float d = 0;
                std::size_t i = 0;
                for (; i < kMotionFeatureCount && d < best.cost; ++i) {
                    const float e = query[i] - x[i];
                    d += e * e;
                }
                if (i == kMotionFeatureCount && d < best.cost) best = {fi, d};
            }
        }
    };
    // Nearest large blocks first (ADR-0475): a good match found early prunes most of the rest,
    // and the scan stops at the first block whose box is no closer than the best frame.
    constexpr std::size_t kOrderedBlocks = 2048; // 131,072 frames; larger databases scan in order
    if (large_blocks <= kOrderedBlocks) {
        std::array<std::pair<float, std::uint32_t>, kOrderedBlocks> order;
        for (std::size_t lb = 0; lb < large_blocks; ++lb)
            order[lb] = {box_distance(query, &large_min_[lb * kMotionFeatureCount], &large_max_[lb * kMotionFeatureCount]),
                         static_cast<std::uint32_t>(lb)};
        std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(large_blocks));
        for (std::size_t k = 0; k < large_blocks && order[k].first < best.cost; ++k) scan_large(order[k].second);
        return best;
    }
    for (std::size_t lb = 0; lb < large_blocks; ++lb) {
        if (box_distance(query, &large_min_[lb * kMotionFeatureCount], &large_max_[lb * kMotionFeatureCount]) >= best.cost)
            continue;
        scan_large(lb);
    }
    return best;
}

std::array<float, kMotionFeatureCount> motion_query(const MotionDatabase& db, std::size_t pose_frame,
                                                    std::span<const Vec3, 3> positions,
                                                    std::span<const Vec3, 3> directions) {
    std::array<float, kMotionFeatureCount> q = db.raw_features(pose_frame);
    std::size_t k = kTrajectoryBegin;
    for (std::size_t t = 0; t < 3; ++t) q[k++] = positions[t].x, q[k++] = positions[t].z;
    for (std::size_t t = 0; t < 3; ++t) q[k++] = directions[t].x, q[k++] = directions[t].z;
    return q;
}

void predict_trajectory(Vec3 velocity, Vec3 desired, float halflife, bool face_movement, std::span<Vec3, 3> positions,
                        std::span<Vec3, 3> directions) {
    constexpr int kSteps = 30;
    constexpr float h = 1.0f / kSteps;
    Vec3 v{velocity.x, 0, velocity.z}, a{}, p{};
    const Vec3 goal{desired.x, 0, desired.z};
    const float speed = length(goal);
    float yaw = 0, yaw_v = 0;
    const float target = face_movement && speed > 0.2f ? std::atan2(goal.x, goal.z) : 0.0f;
    std::size_t t = 0;
    for (int i = 1; i <= kSteps && t < 3; ++i) {
        spring_toward(v, a, goal, halflife, h);
        p = p + v * h;
        float off = wrap_angle(yaw - target);
        decay_spring(off, yaw_v, halflife, h);
        yaw = target + off;
        if (std::abs(static_cast<float>(i) * h - kMotionTrajectoryTimes[t]) < 0.5f * h) {
            positions[t] = p;
            directions[t] = {std::sin(yaw), 0, std::cos(yaw)};
            ++t;
        }
    }
    for (; t < 3; ++t) positions[t] = p, directions[t] = {std::sin(yaw), 0, std::cos(yaw)};
}

bool motion_clip_pattern_match(std::string_view pattern, std::string_view name) noexcept {
    // Iterative glob with backtracking to the last '*'.
    auto eq = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
    std::size_t p = 0, n = 0, star = std::string_view::npos, mark = 0;
    while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = n;
        } else if (p < pattern.size() && eq(pattern[p], name[n])) {
            ++p;
            ++n;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            n = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

namespace {

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

template <class F>
void each_item(std::string_view list, char sep, F&& f) {
    std::size_t i = 0;
    while (i <= list.size()) {
        const std::size_t j = std::min(list.find(sep, i), list.size());
        if (const std::string_view item = trim_view(list.substr(i, j - i)); !item.empty()) f(item);
        i = j + 1;
    }
}

} // namespace

std::vector<std::uint8_t> motion_tag_filter(const MotionDatabase& db, const AnimationSet& set, std::string_view tags,
                                            std::string_view active_tags) {
    struct Pattern {
        std::string text;
        float from{-std::numeric_limits<float>::infinity()}, to{std::numeric_limits<float>::infinity()};
        bool timed{false};
    };
    struct Tag {
        std::string name;
        std::vector<Pattern> patterns;
    };
    bool timed = false;
    // `Walk*@0.5..1.2`: a clip pattern and seconds into the clip (ADR-1599).
    const auto pattern = [&](std::string_view text) {
        Pattern p;
        const std::size_t at = text.rfind('@');
        const std::size_t dots = at == std::string_view::npos ? std::string_view::npos : text.find("..", at);
        if (dots != std::string_view::npos) {
            const auto number = [](std::string_view v, float& out) {
                v = trim_view(v);
                if (v.empty()) return true;
                const auto r = gamut::from_chars_float(v.data(), v.data() + v.size(), out);
                return r.ec == std::errc{} && r.ptr == v.data() + v.size();
            };
            float lo = p.from, hi = p.to;
            if (number(text.substr(at + 1, dots - at - 1), lo) && number(text.substr(dots + 2), hi)) {
                p.from = lo;
                p.to = hi;
                p.timed = true;
                timed = true;
                text = trim_view(text.substr(0, at));
            }
        }
        p.text = std::string(text);
        return p;
    };
    std::vector<Tag> defs;
    each_item(tags, ';', [&](std::string_view entry) {
        const std::size_t colon = entry.find(':');
        if (colon == std::string_view::npos) return;
        const std::string name = lower(trim_view(entry.substr(0, colon)));
        if (name.empty()) return;
        auto it = std::find_if(defs.begin(), defs.end(), [&](const Tag& t) { return t.name == name; });
        if (it == defs.end()) {
            if (defs.size() >= 32) return;
            defs.push_back({name, {}});
            it = std::prev(defs.end());
        }
        each_item(entry.substr(colon + 1), ',', [&](std::string_view pat) { it->patterns.push_back(pattern(pat)); });
    });
    if (defs.empty()) return {};
    std::uint32_t active = 0;
    each_item(active_tags, ',', [&](std::string_view t) {
        const std::string name = lower(t);
        for (std::size_t k = 0; k < defs.size(); ++k)
            if (defs[k].name == name) active |= 1u << k;
    });
    // All of the frame's tags are active, and it has one of them (or both are empty).
    const auto ok = [&](std::uint32_t mask) { return (mask & ~active) == 0 && (active == 0 ? mask == 0 : (mask & active) != 0); };
    const auto ranges = db.ranges();
    std::vector<std::uint8_t> allowed(timed ? db.frames() : ranges.size(), 0);
    bool any = false;
    for (std::size_t r = 0; r < ranges.size(); ++r) {
        const std::int32_t ci = ranges[r].clip;
        if (ci < 0 || static_cast<std::size_t>(ci) >= set.clips.size()) continue;
        const std::string_view clip = set.clips[static_cast<std::size_t>(ci)].name;
        // Tags of the whole clip, and the timed patterns that match it.
        std::uint32_t mask = 0;
        std::vector<std::pair<std::size_t, const Pattern*>> parts;
        for (std::size_t k = 0; k < defs.size(); ++k)
            for (const Pattern& pat : defs[k].patterns)
                if (motion_clip_pattern_match(pat.text, clip)) {
                    if (pat.timed) parts.emplace_back(k, &pat);
                    else mask |= 1u << k;
                }
        if (!timed) {
            allowed[r] = ok(mask) ? 1 : 0;
            any = any || allowed[r] != 0;
            continue;
        }
        const auto& range = ranges[r];
        for (std::uint32_t i = 0; i < range.count; ++i) {
            const float t = static_cast<float>(i) * range.step;
            std::uint32_t m = mask;
            for (const auto& [k, pat] : parts)
                if (t >= pat->from - 1e-4f && t <= pat->to + 1e-4f) m |= 1u << k;
            const bool pass = ok(m);
            allowed[range.first + i] = pass ? 1 : 0;
            any = any || pass;
        }
    }
    if (!any) return {};
    return allowed;
}

void register_motion_matching_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<MotionMatchingComponent>("MotionMatching", "Animation")
            .field(&MotionMatchingComponent::enabled, "enabled")
            .field(&MotionMatchingComponent::clips, "clips",
                   {.tooltip = "Comma-separated clips of the pose database; empty = Idle*, Walk*, Run*, Sprint*, Jog*"})
            .field(&MotionMatchingComponent::follow_movement, "follow_movement",
                   {.tooltip = "Desired velocity from how the entity moves (else desired_velocity)"})
            .field(&MotionMatchingComponent::desired_velocity, "desired_velocity", {.speed = 0.01f, .tooltip = "World m/s"})
            .field(&MotionMatchingComponent::face_movement, "face_movement",
                   {.tooltip = "The character turns to face where it goes"})
            .field(&MotionMatchingComponent::search_interval, "search_interval",
                   {.min = 0.016f, .max = 1, .speed = 0.005f, .tooltip = "seconds between searches"})
            .field(&MotionMatchingComponent::transition, "transition",
                   {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Inertialized switch duration (seconds)"})
            .field(&MotionMatchingComponent::trajectory_halflife, "trajectory_halflife",
                   {.min = 0.01f, .max = 2, .speed = 0.01f, .tooltip = "Responsiveness of the predicted trajectory"})
            .field(&MotionMatchingComponent::pose_weight, "pose_weight", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&MotionMatchingComponent::trajectory_weight, "trajectory_weight", {.min = 0, .max = 10, .speed = 0.01f})
            .field(&MotionMatchingComponent::switch_cost, "switch_cost",
                   {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "How much better a new frame must be than continuing"})
            .field(&MotionMatchingComponent::speed_warp, "speed_warp",
                   {.tooltip = "Adapt the playback rate to the actual speed (0.8..1.25) so feet do not slide"})
            .field(&MotionMatchingComponent::tags, "tags",
                   {.tooltip = "Clip groups by pattern, e.g. crouch: Crouch*; armed: *Rifle* (ADR-1582)"})
            .field(&MotionMatchingComponent::active_tags, "active_tags",
                   {.tooltip = "Tags in force, e.g. crouch: only clips with these tags are searched"})
            .field(&MotionMatchingComponent::mirror, "mirror",
                   {.tooltip = "Also search every clip mirrored left to right (joints paired by .L/.R, Left/Right names)"})
            .field(&MotionMatchingComponent::root_motion, "root_motion",
                   {.tooltip = "The clips' hips travel moves and turns this entity; use with a scripted desired velocity"})
            .field(&MotionMatchingComponent::root_node, "root_node",
                   {.tooltip = "Node whose travel root motion reads (empty: the hips), for rigs with a root bone"})
            .field(&MotionMatchingComponent::root_vertical, "root_vertical",
                   {.tooltip = "Root motion also moves this entity up and down with the clip (steps, climbs)"})
            .commit();
    });
}

// ---- runtime ----

namespace {

struct DbKey {
    const AnimationSet* set;
    std::string clips;
    float pose, trajectory;
    bool mirror;
    std::string root;
    auto operator<=>(const DbKey&) const = default;
};
struct DbEntry {
    std::weak_ptr<const AnimationSet> set;
    std::shared_ptr<const MotionDatabase> db;
    std::string error;
};
std::mutex g_db_mutex;
std::map<DbKey, DbEntry> g_dbs;

std::vector<std::string> split_clips(std::string_view list) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i <= list.size()) {
        const std::size_t j = std::min(list.find(',', i), list.size());
        std::string_view s = list.substr(i, j - i);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
        if (!s.empty()) out.emplace_back(s);
        i = j + 1;
    }
    return out;
}

} // namespace

bool attach_motion_database(MotionMatchRun& run, const MotionMatchingComponent& c,
                            const std::shared_ptr<const AnimationSet>& set) {
    if (!set) return false;
    if (run.set.lock() == set && run.clips == c.clips && run.pose_weight == c.pose_weight &&
        run.trajectory_weight == c.trajectory_weight && run.mirror == c.mirror && run.root_node == c.root_node)
        return run.db != nullptr;
    run = MotionMatchRun{};
    run.set = set;
    run.clips = c.clips;
    run.pose_weight = c.pose_weight;
    run.trajectory_weight = c.trajectory_weight;
    run.mirror = c.mirror;
    run.root_node = c.root_node;
    const DbKey key{set.get(), c.clips, c.pose_weight, c.trajectory_weight, c.mirror, c.root_node};
    std::lock_guard lock(g_db_mutex);
    // Forget databases of unloaded models.
    for (auto it = g_dbs.begin(); it != g_dbs.end();) it = it->second.set.expired() ? g_dbs.erase(it) : std::next(it);
    auto it = g_dbs.find(key);
    if (it == g_dbs.end() || it->second.set.lock() != set) {
        MotionDatabaseSettings s;
        s.clips = split_clips(c.clips);
        s.pose_weight = c.pose_weight;
        s.trajectory_weight = c.trajectory_weight;
        s.mirror = c.mirror;
        s.root = c.root_node;
        auto built = MotionDatabase::build(*set, s);
        DbEntry e;
        e.set = set;
        if (built) e.db = *built;
        else e.error = built.error().message;
        it = g_dbs.insert_or_assign(key, std::move(e)).first;
    }
    run.db = it->second.db;
    run.error = it->second.error;
    return run.db != nullptr;
}

namespace {

// Root motion (ADR-1589): keeps the hips at the range's start (horizontal position and yaw) so
// the entity carries the travel.
void pin_motion_root(const AnimationSet& set, const MotionDatabase& db, std::size_t range, float time, bool vertical,
                     std::vector<NodePose>& pose) {
    const std::int32_t hips = db.travel_node(); // the hips, or the root bone (ADR-1600)
    if (hips < 0 || static_cast<std::size_t>(hips) >= pose.size()) return;
    const MotionDatabase::RootSample start = db.root_at(range, 0.0f), now = db.root_at(range, time);
    const Global h = global_of(set, pose, hips);
    const Quat turn = Quat::axis_angle({0, 1, 0}, -(now.yaw - start.yaw));
    const Quat g_rot = normalize(turn * h.r);
    // With vertical travel the entity carries the height change too, so the node keeps its start height.
    const Vec3 g_pos{start.position.x, vertical ? h.p.y - (now.height - start.height) : h.p.y, start.position.z};
    const std::int32_t parent = set.nodes[static_cast<std::size_t>(hips)].parent;
    const Global pg = parent >= 0 ? global_of(set, pose, parent) : Global{};
    const Quat inv = pg.r.conjugate();
    NodePose& p = pose[static_cast<std::size_t>(hips)];
    p.rotation = normalize(inv * g_rot);
    p.translation = inv.rotate(g_pos - pg.p);
}

} // namespace

MotionStep step_motion_matching(MotionMatchRun& run, const MotionMatchingComponent& c, const AnimationSet& set,
                                const Mat4& world, float dt, std::vector<NodePose>& pose, std::uint8_t max_lod) {
    MotionStep out;
    const MotionDatabase& db = *run.db;
    const float adt = std::abs(dt);
    // Where the character is and faces.
    const Vec3 pos = world.transform_point({0, 0, 0});
    const Vec3 fwd = world.transform_vector({0, 0, 1});
    const float yaw = (fwd.x * fwd.x + fwd.z * fwd.z) > 1e-8f ? std::atan2(fwd.x, fwd.z) : 0.0f;
    if (run.has_last && adt > 0) {
        Vec3 v = (pos - run.last_pos) * (1.0f / adt);
        v.y = 0;
        if (length(v) > 30.0f) v = run.velocity; // teleport: keep the last estimate
        const float k = 1.0f - std::exp(-adt / 0.06f);
        run.velocity = run.velocity + (v - run.velocity) * k;
    }
    run.last_pos = pos;
    run.has_last = true;
    const Vec3 desired_world = c.follow_movement ? run.velocity : Vec3{c.desired_velocity.x, 0, c.desired_velocity.z};
    // Scripted desire: the character's own velocity follows it with the trajectory spring (the
    // entity may not move at all, e.g. a preview), so the prediction starts where it is heading.
    if (!c.follow_movement) spring_toward(run.simulated, run.simulated_acc, desired_world, c.trajectory_halflife, adt);
    const Vec3 desired = rot_y(desired_world, -yaw);
    const Vec3 current = rot_y(c.follow_movement ? run.velocity : run.simulated, -yaw);
    run.speed = length(desired);

    // Tagged subset (ADR-1582), recomputed when the tags change.
    if (run.tags != c.tags || run.active_tags != c.active_tags || !run.filter_built) {
        run.tags = c.tags;
        run.active_tags = c.active_tags;
        run.allowed = motion_tag_filter(db, set, c.tags, c.active_tags);
        run.filter_built = true;
        run.search_timer = 0.0f; // apply the new subset at once
    }

    // Advance playback.
    bool ended = false;
    if (run.frame >= 0) {
        const auto& r = db.range_of(static_cast<std::size_t>(run.frame));
        const std::size_t ri = db.range_index(static_cast<std::size_t>(run.frame));
        const float before = run.time;
        run.time += adt * run.rate;
        float cycles = 0;
        if (r.loop && r.duration > 0) {
            cycles = std::floor(run.time / r.duration);
            run.time -= cycles * r.duration;
        } else if (run.time >= r.duration - 0.5f * r.step) {
            run.time = std::min(run.time, r.duration);
            ended = true;
        }
        run.frame = db.frame_in(ri, run.time);
        if (c.root_motion) { // the playing clip's hips travel moves the entity (ADR-1589)
            const MotionDatabase::RootSample start = db.root_at(ri, 0.0f), p0 = db.root_at(ri, before),
                                             p1 = db.root_at(ri, run.time);
            Vec3 d = p1.position - p0.position;
            float turn = p1.yaw - p0.yaw;
            float rise = p1.height - p0.height;
            if (cycles != 0.0f) {
                const MotionDatabase::RootSample end = db.root_at(ri, r.duration);
                d = d + (end.position - start.position) * cycles;
                turn += wrap_angle(end.yaw - start.yaw) * cycles;
                rise += (end.height - start.height) * cycles;
            }
            d.y = c.root_vertical ? rise : 0.0f; // vertical travel only when asked (ADR-1600)
            out.root_active = true;
            out.root_delta = rot_y(d, -(p0.yaw - start.yaw)); // in the frame the entity faced at p0
            out.root_yaw = turn;
        }
    }

    run.search_timer -= adt;
    bool switched = false;
    if (run.frame < 0 || ended || run.search_timer <= 0.0f) {
        run.search_timer = std::max(c.search_interval, 0.016f);
        std::array<Vec3, 3> tp{}, td{};
        predict_trajectory(current, desired, c.trajectory_halflife, c.face_movement, tp, td);
        const std::size_t pose_frame = run.frame >= 0 ? static_cast<std::size_t>(run.frame) : 0;
        auto q = motion_query(db, pose_frame, tp, td);
        db.normalize(q);
        float current_cost = std::numeric_limits<float>::max();
        std::int32_t ex_b = -1, ex_e = -1;
        // A clip outside the active subset is not continued (ADR-1582).
        const bool outside = run.frame >= 0 && !db.allows(run.allowed, static_cast<std::size_t>(run.frame));
        if (outside) ended = true;
        if (run.frame >= 0 && !ended) {
            current_cost = db.cost(q, static_cast<std::size_t>(run.frame));
            // Frames of the playing clip near now are "continue", not a switch.
            const auto& r = db.range_of(static_cast<std::size_t>(run.frame));
            const auto near = static_cast<std::int32_t>(std::lround(0.2f / std::max(r.step, 1e-4f)));
            ex_b = std::max(run.frame - near, static_cast<std::int32_t>(r.first));
            ex_e = std::min(run.frame + near + 1, static_cast<std::int32_t>(r.first + r.count));
        }
        const MotionDatabase::Match m = db.search(q, ex_b, ex_e, run.allowed);
        out.searched = true;
        run.cost = std::min(current_cost, m.cost);
        if (m.frame >= 0 && (run.frame < 0 || ended || m.cost < current_cost - c.switch_cost)) {
            switched = run.frame >= 0;
            run.frame = m.frame;
            run.time = db.time_of(static_cast<std::size_t>(m.frame));
            run.cost = m.cost;
            if (switched) ++run.switches;
        }
    }
    out.switched = switched;

    // Speed warp toward the actual speed.
    const auto& r = db.range_of(static_cast<std::size_t>(run.frame));
    float target_rate = 1.0f;
    if (c.speed_warp && r.speed > 0.3f && run.speed > 0.3f) target_rate = std::clamp(run.speed / r.speed, 0.8f, 1.25f);
    run.rate += (target_rate - run.rate) * (1.0f - std::exp(-adt / 0.15f));

    const Clip& clip = set.clips[static_cast<std::size_t>(r.clip)];
    pose.resize(set.nodes.size());
    for (std::size_t i = 0; i < set.nodes.size(); ++i) pose[i] = set.nodes[i].rest;
    out.channels = sample(clip, run.time, pose, set.nodes, max_lod);
    if (r.mirrored) mirror_motion_pose(set, db.mirror_pairs(), pose);
    if (c.root_motion) pin_motion_root(set, db, db.range_index(static_cast<std::size_t>(run.frame)), run.time, c.root_vertical, pose);
    if (switched && !run.hist_last.empty() && c.transition > 0.0f)
        run.inertia.begin(run.hist_prev, run.hist_last, run.hist_dt, pose, c.transition);
    if (run.inertia.active()) run.inertia.apply(pose, adt);
    std::swap(run.hist_prev, run.hist_last);
    run.hist_last = pose;
    run.hist_dt = adt;
    return out;
}

} // namespace gamut::animation
