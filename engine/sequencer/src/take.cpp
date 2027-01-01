// SPDX-License-Identifier: Apache-2.0
// Take recorder (ADR-2509): records entities' transforms and properties into a Sequence.
#include "gamut/sequencer/sequencer.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>

namespace gamut::sequencer {
namespace {

float distance(math::Vec3 a, math::Vec3 b) { return math::length(a - b); }
float distance(math::Vec4 a, math::Vec4 b) {
    return std::max({std::abs(a.x - b.x), std::abs(a.y - b.y), std::abs(a.z - b.z), std::abs(a.w - b.w)});
}
float distance(math::Quat a, math::Quat b) { // degrees between the rotations
    const float d = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * std::acos(std::clamp(d, 0.0f, 1.0f)) * 180.0f / std::numbers::pi_v<float>;
}
math::Vec3 lerp_value(math::Vec3 a, math::Vec3 b, float u) { return a + (b - a) * u; }
math::Vec4 lerp_value(math::Vec4 a, math::Vec4 b, float u) { return a + (b - a) * u; }
math::Quat lerp_value(math::Quat a, math::Quat b, float u) { return math::slerp(a, b, u); }

// Greedy: from each kept key, reach as far as a straight segment stays within tolerance of every
// sample it skips.
template <class T> std::vector<Key<T>> reduce(const std::vector<Key<T>>& keys, float tolerance) {
    std::vector<Key<T>> out;
    if (keys.empty()) return out;
    const float tol = std::isfinite(tolerance) ? std::max(tolerance, 0.0f) : 0.0f;
    const auto covers = [&](std::size_t from, std::size_t to) {
        const float span = keys[to].time - keys[from].time;
        for (std::size_t k = from + 1; k < to; ++k) {
            const float u = span > 0.0f ? (keys[k].time - keys[from].time) / span : 0.0f;
            if (distance(lerp_value(keys[from].value, keys[to].value, u), keys[k].value) > tol) return false;
        }
        return true;
    };
    std::size_t i = 0;
    out.push_back(keys[0]);
    while (i + 1 < keys.size()) {
        std::size_t j = i + 1;
        while (j + 1 < keys.size() && covers(i, j + 1)) ++j;
        out.push_back(keys[j]);
        i = j;
    }
    for (auto& k : out) {
        k.interp = Interp::Linear;
        k.tangent = Tangent::Auto;
    }
    // A channel that never moved: one key holds it.
    if (out.size() == 2 && distance(out[0].value, out[1].value) <= tol) out.pop_back();
    return out;
}

} // namespace

std::vector<Key<math::Vec3>> reduce_keys(const std::vector<Key<math::Vec3>>& keys, float tolerance) { return reduce(keys, tolerance); }
std::vector<Key<math::Quat>> reduce_keys(const std::vector<Key<math::Quat>>& keys, float tolerance_degrees) {
    // Keep successive rotations in one hemisphere so slerp takes the short way between samples.
    std::vector<Key<math::Quat>> k = keys;
    for (std::size_t i = 1; i < k.size(); ++i) {
        const math::Quat a = k[i - 1].value, b = k[i].value;
        if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) k[i].value = {-b.x, -b.y, -b.z, -b.w};
    }
    return reduce(k, tolerance_degrees);
}
std::vector<Key<math::Vec4>> reduce_keys(const std::vector<Key<math::Vec4>>& keys, float tolerance) { return reduce(keys, tolerance); }

TakeRecorder::TakeRecorder(TakeOptions options) : options_(options) {}

Status TakeRecorder::add(scene::Scene& scene, Entity e, std::string target) {
    if (!scene.world().alive(e) || !scene.world().get<scene::Transform>(e))
        return make_error(ErrorCode::InvalidArgument, "the take recorder needs a live entity with a transform");
    if (target.empty()) {
        const auto* n = scene.world().get<scene::Name>(e);
        target = n ? n->value : std::string{};
    }
    if (target.empty()) return make_error(ErrorCode::InvalidArgument, "a recorded entity needs a name or a target path");
    if (tracks_.size() >= Sequence::kMaxTracks) return make_error(ErrorCode::LimitExceeded, "too many recorded tracks");
    Recorded r;
    r.entity = e;
    r.target = std::move(target);
    tracks_.push_back(std::move(r));
    return {};
}

Status TakeRecorder::add_property(scene::Scene& scene, Entity e, std::string_view component, std::string_view property,
                                  std::string target) {
    if (!scene.world().alive(e)) return make_error(ErrorCode::InvalidArgument, "the take recorder needs a live entity");
    std::uint8_t channels = 0;
    for (const AnimatableProperty& p : animatable_properties(scene, e))
        if (p.component == component && p.property == property) channels = p.channels;
    if (channels == 0)
        return make_error(ErrorCode::NotFound, std::format("'{}.{}' is not an animatable property of this entity", component, property));
    if (target.empty()) {
        const auto* n = scene.world().get<scene::Name>(e);
        target = n ? n->value : std::string{};
    }
    if (target.empty()) return make_error(ErrorCode::InvalidArgument, "a recorded entity needs a name or a target path");
    if (tracks_.size() >= Sequence::kMaxTracks) return make_error(ErrorCode::LimitExceeded, "too many recorded tracks");
    Recorded r;
    r.entity = e;
    r.target = std::move(target);
    r.component = std::string(component);
    r.property = std::string(property);
    r.channels = channels;
    tracks_.push_back(std::move(r));
    return {};
}

void TakeRecorder::sample(scene::Scene& scene, float time) {
    for (Recorded& r : tracks_) {
        if (!r.alive) continue;
        if (!scene.world().alive(r.entity)) {
            r.alive = false;
            continue;
        }
        if (r.channels == 0) {
            const auto* t = scene.world().get<scene::Transform>(r.entity);
            if (!t) {
                r.alive = false;
                continue;
            }
            if (r.position.size() >= Sequence::kMaxKeysPerChannel) continue;
            r.position.push_back({.time = time, .value = t->position});
            r.rotation.push_back({.time = time, .value = t->rotation});
            r.scale.push_back({.time = time, .value = t->scale});
        } else if (r.values.size() < Sequence::kMaxKeysPerChannel) {
            if (auto v = read_property(scene, r.entity, r.component, r.property)) r.values.push_back({.time = time, .value = *v});
        }
    }
    ++samples_;
    last_ = time;
}

void TakeRecorder::capture(scene::Scene& scene, float time) {
    if (!std::isfinite(time)) return;
    const float rate = std::isfinite(options_.sample_rate) && options_.sample_rate > 0.0f ? options_.sample_rate : 30.0f;
    if (last_ && time < *last_ + 1.0f / rate - 1e-6f) return;
    sample(scene, time);
}

Sequence TakeRecorder::finish(scene::Scene& scene, float time) {
    if (std::isfinite(time) && (!last_ || time > *last_)) sample(scene, time);
    Sequence seq;
    seq.name = "take";
    seq.duration = last_ ? std::max(*last_, 0.0f) : 0.0f;
    const bool reduce_on = options_.reduce;
    for (const Recorded& r : tracks_) {
        Track t;
        t.target = r.target;
        t.name = r.channels == 0 ? r.target : std::format("{} {}.{}", r.target, r.component, r.property);
        if (r.channels == 0) {
            if (r.position.empty()) continue;
            t.type = TrackType::Transform;
            t.position = reduce_on ? reduce_keys(r.position, options_.position_tolerance) : r.position;
            t.rotation = reduce_on ? reduce_keys(r.rotation, options_.rotation_tolerance) : r.rotation;
            t.scale = reduce_on ? reduce_keys(r.scale, options_.scale_tolerance) : r.scale;
        } else {
            if (r.values.empty()) continue;
            t.type = TrackType::Property;
            t.component = r.component;
            t.property = r.property;
            t.channels = r.channels;
            t.values = reduce_on ? reduce_keys(r.values, options_.property_tolerance) : r.values;
        }
        seq.tracks.push_back(std::move(t));
    }
    return seq;
}

} // namespace gamut::sequencer
