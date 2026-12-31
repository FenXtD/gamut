// SPDX-License-Identifier: Apache-2.0
// Face performance: captured face weights played on a character (ADR-1165). See
// face_performance.hpp.
#include "gamut/animation/face_performance.hpp"

#include "gamut/animation/animation.hpp"
#include "face_channels.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace gamut::animation {

using scene::Entity;
using scene::Scene;

namespace {

float clamp01(float v) noexcept { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; }

struct PerfTarget {
    std::uint32_t index; // morph target on the mesh
    std::uint32_t slot;  // entry of the performance's names
};
struct PerfMesh {
    Entity mesh, holder;
    std::vector<PerfTarget> targets;
};

bool is_mouth(std::string_view n) noexcept {
    return n.starts_with("mouth") || n.starts_with("jaw") || n.starts_with("cheekPuff") || n.starts_with("tongue");
}

} // namespace

struct FacePerformanceState {
    // The latest frame.
    std::vector<std::string> names;
    std::vector<float> values;
    std::uint64_t frames{0};
    float age{0};
    bool names_changed{true};
    // Meshes and the slots their targets read.
    bool scanned{false};
    std::uint32_t rescan{0};
    Uuid model;
    std::vector<PerfMesh> meshes;
    float fade{0};
};

namespace {

void scan(Scene& scene, AnimationSystem& sys, Entity root, FacePerformanceState& st) {
    st.meshes.clear();
    std::vector<std::vector<std::string>> wanted;
    wanted.reserve(st.names.size());
    for (const std::string& n : st.names) wanted.push_back(face_performance_targets(n));
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        for (const Entity ch : scene.children(e)) stack.push_back(ch);
        const auto* mr = scene.world().get<scene::MeshRendererComponent>(e);
        if (!mr || mr->mesh_asset.is_nil()) continue;
        const auto ms = sys.set(mr->mesh_asset);
        if (!ms || mr->mesh_index >= ms->mesh_morphs.size()) continue;
        const auto& names = ms->mesh_morphs[mr->mesh_index].names;
        PerfMesh m;
        m.mesh = e;
        for (std::uint32_t slot = 0; slot < wanted.size(); ++slot)
            for (const std::string& want : wanted[slot]) {
                const auto it = std::find(names.begin(), names.end(), want);
                if (it == names.end()) continue;
                const auto index = static_cast<std::uint32_t>(it - names.begin());
                const bool taken = std::any_of(m.targets.begin(), m.targets.end(), [&](const PerfTarget& t) { return t.index == index; });
                if (!taken) m.targets.push_back({index, slot});
                break;
            }
        if (m.targets.empty()) continue;
        const auto* h = scene.world().get<scene::Hierarchy>(e);
        const Entity parent = h ? h->parent : Entity{};
        m.holder = e;
        if (!scene.world().has<MorphWeightsComponent>(e) && !parent.is_null() && scene.world().has<MorphWeightsComponent>(parent) &&
            !scene.world().has<scene::MeshRendererComponent>(parent))
            m.holder = parent;
        // Issue #38 (ADR-2416): sibling primitives of one glTF mesh share their parent's weights;
        // drive a shared holder once (see expression.cpp's scan).
        if (const auto same = std::find_if(st.meshes.begin(), st.meshes.end(), [&](const PerfMesh& o) { return o.holder == m.holder; });
            same != st.meshes.end()) {
            for (const PerfTarget& t : m.targets)
                if (std::none_of(same->targets.begin(), same->targets.end(), [&](const PerfTarget& o) { return o.index == t.index; }))
                    same->targets.push_back(t);
            continue;
        }
        st.meshes.push_back(std::move(m));
    }
    const auto* a = scene.world().get<AnimatorComponent>(root);
    st.model = a ? a->model : Uuid{};
    st.scanned = true;
    st.names_changed = false;
}

} // namespace

std::vector<std::string> face_performance_targets(std::string_view name) {
    std::vector<std::string> out;
    if (name.empty()) return out;
    const auto cap = [](std::string_view s) {
        std::string r(s);
        r[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(r[0])));
        return r;
    };
    out.emplace_back(name);
    out.push_back(cap(name));
    // "mouthLeft" and "mouthRight" are shapes of their own (the mouth moved sideways), not sides.
    if (name == "mouthLeft" || name == "mouthRight") return out;
    for (const auto& [suffix, short_suffix] : {std::pair<std::string_view, std::string_view>{"Left", "_L"}, {"Right", "_R"}})
        if (name.size() > suffix.size() && name.ends_with(suffix)) {
            const std::string_view base = name.substr(0, name.size() - suffix.size());
            out.push_back(std::string(base) + std::string(short_suffix));
            out.push_back(cap(base) + std::string(short_suffix));
        }
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void register_face_performance_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<FacePerformanceComponent>("FacePerformance", "Animation")
            .field(&FacePerformanceComponent::enabled, "enabled")
            .field(&FacePerformanceComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Blend over the animated face"})
            .field(&FacePerformanceComponent::hold, "hold", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Seconds a frame is kept before the face eases back (0 = forever)"})
            .field(&FacePerformanceComponent::mouth, "mouth", {.tooltip = "Drive mouth, jaw, cheek-puff and tongue shapes (off: leave them to animation and lip sync)"})
            .commit();
    });
}

bool set_face_performance(Scene& scene, Entity e, std::span<const std::string_view> names, std::span<const float> weights) {
    ecs::World& world = scene.world();
    if (!world.alive(e)) return false;
    if (!world.has<FacePerformanceComponent>(e)) world.add<FacePerformanceComponent>(e);
    if (!world.has<FacePerformanceState>(e)) world.add<FacePerformanceState>(e);
    auto* st = world.get<FacePerformanceState>(e);
    const std::size_t n = std::min(names.size(), weights.size());
    bool same = st->names.size() == n;
    for (std::size_t i = 0; same && i < n; ++i) same = st->names[i] == names[i];
    if (!same) {
        st->names.assign(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(n));
        st->names_changed = true;
    }
    st->values.resize(n);
    for (std::size_t i = 0; i < n; ++i) st->values[i] = clamp01(weights[i]);
    st->age = 0;
    ++st->frames;
    return true;
}

FacePerformanceStatus face_performance_status(Scene& scene, Entity e) {
    FacePerformanceStatus s;
    if (!scene.world().alive(e)) return s;
    const auto* c = scene.world().get<FacePerformanceComponent>(e);
    const auto* st = scene.world().get<FacePerformanceState>(e);
    if (!c || !st) return s;
    s.age = st->age;
    s.frames = st->frames;
    s.meshes = static_cast<std::uint32_t>(st->meshes.size());
    for (const PerfMesh& m : st->meshes) s.targets += static_cast<std::uint32_t>(m.targets.size());
    s.fade = st->fade;
    s.active = c->enabled && st->frames > 0 && (c->hold <= 0 || st->age <= c->hold);
    return s;
}

FacePerformanceStats apply_face_performance(Scene& scene, AnimationSystem& sys, float dt, std::uint32_t frame) {
    FacePerformanceStats stats;
    ecs::World& world = scene.world();
    std::vector<Entity> orphans;
    world.each_excluding<FacePerformanceState>(ecs::World::Exclude<FacePerformanceComponent>{}, [&](Entity e, FacePerformanceState&) { orphans.push_back(e); });
    for (const Entity e : orphans) world.remove<FacePerformanceState>(e);
    if (!std::isfinite(dt) || dt < 0) dt = 0;

    // Scans, then the structural adds the meshes need, before writing any weight.
    std::vector<std::pair<Entity, std::vector<float>>> add_weights;
    world.each<FacePerformanceComponent, FacePerformanceState>([&](Entity e, FacePerformanceComponent&, FacePerformanceState& st) {
        ++st.rescan;
        const auto* a = world.get<AnimatorComponent>(e);
        const bool model_changed = a && a->model != st.model;
        if (st.frames > 0 && (!st.scanned || st.names_changed || model_changed || (st.meshes.empty() && st.rescan % 10 == 0) || st.rescan >= 120)) {
            st.rescan = 1;
            scan(scene, sys, e, st);
        }
        for (const PerfMesh& m : st.meshes)
            if (!world.has<MorphWeightsComponent>(m.holder)) {
                std::vector<float> defaults;
                if (const auto* mr = world.get<scene::MeshRendererComponent>(m.mesh); mr && !mr->mesh_asset.is_nil())
                    if (const auto ms = sys.set(mr->mesh_asset); ms && mr->mesh_index < ms->mesh_morphs.size())
                        defaults = ms->mesh_morphs[mr->mesh_index].defaults;
                add_weights.emplace_back(m.holder, std::move(defaults));
            }
    });
    for (auto& [h, w] : add_weights)
        if (!world.has<MorphWeightsComponent>(h)) world.add<MorphWeightsComponent>(h).weights = std::move(w);
    std::vector<Entity> holders;
    world.each<FacePerformanceComponent, FacePerformanceState>([&](Entity, FacePerformanceComponent&, FacePerformanceState& st) {
        for (const PerfMesh& m : st.meshes)
            if (!world.has<FaceChannelsState>(m.holder)) holders.push_back(m.holder);
    });
    for (const Entity h : holders) ensure_face_channels(world, h);

    world.each<FacePerformanceComponent, FacePerformanceState>([&](Entity e, FacePerformanceComponent& c, FacePerformanceState& st) {
        st.age += dt;
        const bool fresh = st.frames > 0 && (c.hold <= 0 || st.age <= c.hold);
        const float target = c.enabled && fresh ? std::clamp(sys.detail(scene, e), 0.0f, 1.0f) : 0.0f;
        st.fade = dt > 0 ? st.fade + (target - st.fade) * (1.0f - std::exp(-dt / 0.1f)) : target;
        if (target <= 0.0f && st.fade < 1e-3f) {
            st.fade = 0;
            return; // the face channels hand the weights back
        }
        ++stats.characters;
        const float blend = clamp01(c.weight) * st.fade;
        if (blend <= 0.0f) return;
        for (const PerfMesh& m : st.meshes)
            for (const PerfTarget& t : m.targets) {
                if (t.slot >= st.values.size()) continue;
                if (!c.mouth && is_mouth(st.names[t.slot])) continue;
                const FaceChannel ch = face_channel(world, m.holder, t.index, frame);
                if (!ch) continue;
                *ch.weight = clamp01(*ch.weight + (st.values[t.slot] - *ch.weight) * blend);
                ++stats.weights;
            }
    });
    return stats;
}

} // namespace gamut::animation
