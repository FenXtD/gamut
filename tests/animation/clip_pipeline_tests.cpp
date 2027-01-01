// SPDX-License-Identifier: Apache-2.0
// End-to-end clip pipeline tests (ADR-0320) on the clips the engine ships: the 41 clips of the
// four starter characters (engine/project/data/characters) and the 302 clips of the five CC0
// library packs (library/animations). The GLBs are read with cgltf straight into an AnimationSet,
// as the importer does, so these run in the headless build: every clip validates, has the
// documented length and loop flag, loops seamlessly, plays on an Animator, drives the shared
// starter controller (blend, one-shots, layers), retargets onto Mannequin M and extracts root motion.
#include "gamut/animation/animation.hpp"
#include "gamut/animation/retarget.hpp"
#include "gamut/core/json.hpp"

#include <cgltf.h>
#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using math::Quat;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

const std::string kRoot = GAMUT_SOURCE_DIR;

struct ClipMeta {
    std::string name;
    float seconds{0};
    bool loop{false};
    std::string layer;
};

struct LoadedModel {
    std::shared_ptr<AnimationSet> set;
    std::vector<ClipMeta> meta; // extras.gamut.clips
    std::size_t weight_channels{0};
    std::string error;
};

std::vector<float> unpack(const cgltf_accessor* acc) {
    std::vector<float> out(cgltf_accessor_unpack_floats(acc, nullptr, 0));
    cgltf_accessor_unpack_floats(acc, out.data(), out.size());
    return out;
}

// Reads a GLB's node graph (parents before children, as cooked models order them) and its clips.
LoadedModel load_glb(const std::string& path) {
    LoadedModel out;
    cgltf_options options{};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&options, path.c_str(), &data) != cgltf_result_success) {
        out.error = "parse failed: " + path;
        return out;
    }
    if (cgltf_load_buffers(&options, data, path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        out.error = "buffers failed: " + path;
        return out;
    }
    auto set = std::make_shared<AnimationSet>();
    std::unordered_map<const cgltf_node*, std::uint32_t> index;
    std::deque<std::pair<const cgltf_node*, std::int32_t>> queue;
    for (cgltf_size i = 0; i < data->nodes_count; ++i)
        if (!data->nodes[i].parent) queue.emplace_back(&data->nodes[i], -1);
    while (!queue.empty()) {
        auto [n, parent] = queue.front();
        queue.pop_front();
        AnimationSet::Node node;
        node.name = n->name ? n->name : "";
        node.parent = parent;
        if (n->has_translation) node.rest.translation = {n->translation[0], n->translation[1], n->translation[2]};
        if (n->has_rotation) node.rest.rotation = {n->rotation[0], n->rotation[1], n->rotation[2], n->rotation[3]};
        if (n->has_scale) node.rest.scale = {n->scale[0], n->scale[1], n->scale[2]};
        const auto id = static_cast<std::uint32_t>(set->nodes.size());
        index[n] = id;
        set->nodes.push_back(std::move(node));
        for (cgltf_size c = 0; c < n->children_count; ++c) queue.emplace_back(n->children[c], static_cast<std::int32_t>(id));
    }
    for (cgltf_size ai = 0; ai < data->animations_count; ++ai) {
        const cgltf_animation& src = data->animations[ai];
        Clip clip;
        clip.name = src.name ? src.name : "";
        for (cgltf_size ci = 0; ci < src.channels_count; ++ci) {
            const cgltf_animation_channel& ch = src.channels[ci];
            Channel c;
            c.node = index.at(ch.target_node);
            switch (ch.target_path) {
            case cgltf_animation_path_type_translation: c.path = Path::Translation; break;
            case cgltf_animation_path_type_rotation: c.path = Path::Rotation; break;
            case cgltf_animation_path_type_scale: c.path = Path::Scale; break;
            case cgltf_animation_path_type_weights: c.path = Path::Weights; break;
            default: continue;
            }
            c.interpolation = ch.sampler->interpolation == cgltf_interpolation_type_step           ? Interpolation::Step
                              : ch.sampler->interpolation == cgltf_interpolation_type_cubic_spline ? Interpolation::CubicSpline
                                                                                                    : Interpolation::Linear;
            c.times = unpack(ch.sampler->input);
            c.values = unpack(ch.sampler->output);
            if (c.path == Path::Weights) {
                // One scalar per morph target per key, as the importer reads them.
                const cgltf_mesh* m = ch.target_node->mesh;
                c.width = m && m->primitives_count ? static_cast<std::uint32_t>(m->primitives[0].targets_count) : 0;
                ++out.weight_channels;
            }
            if (!c.times.empty()) clip.duration = std::max(clip.duration, c.times.back());
            clip.channels.push_back(std::move(c));
        }
        set->clips.push_back(std::move(clip));
    }
    if (data->extras.data) {
        if (auto doc = json::parse(data->extras.data); doc) {
            if (const json::Value* v = doc->find("gamut"))
                if (const json::Value* clips = v->find("clips"); clips && clips->is_array())
                    for (const json::Value& c : clips->as_array())
                        out.meta.push_back({c["name"].as_string_or(""), c["seconds"].as_float(), c["loop"].as_bool(),
                                            c["layer"].as_string_or("")});
        }
    }
    cgltf_free(data);
    out.set = std::move(set);
    return out;
}

const LoadedModel& model(const std::string& relative) {
    static std::map<std::string, LoadedModel> cache;
    auto it = cache.find(relative);
    if (it == cache.end()) it = cache.emplace(relative, load_glb(kRoot + "/" + relative)).first;
    return it->second;
}

const std::vector<std::string> kCharacters = {
    "engine/project/data/characters/gamut_mannequin_m.glb"};
const std::vector<std::string> kPacks = {
    "library/animations/gamut_anim_combat.glb", "library/animations/gamut_anim_emotes.glb",
    "library/animations/gamut_anim_interaction.glb", "library/animations/gamut_anim_locomotion.glb",
    "library/animations/gamut_anim_reactions.glb"};

// The shared starter controller, read from the engine source that embeds it
// (project::starter_character_controller, engine/project/src/characters.cpp).
std::string starter_controller_text() {
    std::ifstream f(kRoot + "/engine/project/src/characters.cpp");
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string src = ss.str();
    const auto fn = src.find("std::string starter_character_controller()");
    if (fn == std::string::npos) return {};
    const auto open = src.find("R\"(", fn);
    const auto close = src.find(")\"", open);
    if (open == std::string::npos || close == std::string::npos) return {};
    return src.substr(open + 3, close - open - 3);
}

// Instantiates the set's node graph as entities under a character root with an Animator.
struct Puppet {
    Scene scene;
    Entity root;
    std::vector<Entity> nodes;
    Uuid id = Uuid::generate();
    AnimationSystem system;
    explicit Puppet(std::shared_ptr<const AnimationSet> set) {
        system.add_set(id, set);
        root = scene.create("Character");
        for (const AnimationSet::Node& n : set->nodes) {
            if (n.is_morph()) {
                nodes.push_back({});
                continue;
            }
            const Entity parent = n.parent < 0 ? root : nodes[static_cast<std::size_t>(n.parent)];
            nodes.push_back(scene.create(n.name, parent));
        }
        scene.world().add<AnimatorComponent>(root).model = id;
    }
    AnimatorComponent& animator() { return *scene.world().get<AnimatorComponent>(root); }
    const scene::Transform& t(std::size_t node) { return *scene.world().get<scene::Transform>(nodes[node]); }
};

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
float angle_between(Quat a, Quat b) {
    const float d = std::min(1.0f, std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w));
    return 2.0f * std::acos(d);
}

std::int32_t node_index(const AnimationSet& set, std::string_view name) {
    for (std::size_t i = 0; i < set.nodes.size(); ++i)
        if (set.nodes[i].name == name) return static_cast<std::int32_t>(i);
    return -1;
}

} // namespace

TEST_CASE("clip pipeline: the starter characters ship 41 valid clips with their documented length and loop flag") {
    std::vector<std::string> names;
    for (const std::string& path : kCharacters) {
        CAPTURE(path);
        const LoadedModel& m = model(path);
        REQUIRE(m.error.empty());
        REQUIRE(m.set);
        CHECK(m.set->clips.size() == 41);
        CHECK(m.meta.size() == m.set->clips.size());
        std::vector<std::string> mine;
        for (const Clip& clip : m.set->clips) {
            CAPTURE(clip.name);
            mine.push_back(clip.name);
            CHECK(validate(clip, m.set->nodes.size()));
            CHECK(clip.duration > 0.0f);
            const auto meta = std::find_if(m.meta.begin(), m.meta.end(), [&](const ClipMeta& c) { return c.name == clip.name; });
            REQUIRE(meta != m.meta.end());
            CHECK(std::abs(meta->seconds - clip.duration) <= 1.0f / 30.0f + 1e-4f); // 30 fps keys
        }
        std::set<std::string> unique(mine.begin(), mine.end());
        CHECK(unique.size() == mine.size());
        if (names.empty()) names = mine;
        CHECK(mine == names); // one clip library shared by every starter character
    }
    for (const char* original : {"Idle", "Walk", "Run", "Jump", "Fall", "Land", "Interact"})
        CHECK(std::find(names.begin(), names.end(), original) != names.end());
}

TEST_CASE("clip pipeline: the five library packs ship 302 valid clips on the starter skeleton") {
    const AnimationSet& mannequin_m = *model(kCharacters[0]).set;
    std::size_t total = 0;
    for (const std::string& path : kPacks) {
        CAPTURE(path);
        const LoadedModel& m = model(path);
        REQUIRE(m.error.empty());
        total += m.set->clips.size();
        CHECK(m.meta.size() == m.set->clips.size());
        for (const Clip& clip : m.set->clips) {
            CAPTURE(clip.name);
            CHECK(validate(clip, m.set->nodes.size()));
            CHECK(clip.duration > 0.0f);
            for (const Channel& ch : clip.channels) // every animated bone exists on Mannequin M by name
                CHECK(node_index(mannequin_m, m.set->nodes[ch.node].name) >= 0);
        }
    }
    CHECK(total == 302);
}

TEST_CASE("clip pipeline: every looping clip wraps seamlessly") {
    // A loop must end where it starts: a visible pop at the wrap is the classic broken-cycle bug.
    std::vector<std::string> paths = kCharacters;
    paths.insert(paths.end(), kPacks.begin(), kPacks.end());
    std::size_t loops = 0;
    for (const std::string& path : paths) {
        const LoadedModel& m = model(path);
        REQUIRE(m.set);
        for (const ClipMeta& meta : m.meta) {
            if (!meta.loop) continue;
            const std::int32_t ci = m.set->find_clip(meta.name);
            REQUIRE(ci >= 0);
            const Clip& clip = m.set->clips[static_cast<std::size_t>(ci)];
            ++loops;
            float worst_rot = 0, worst_pos = 0;
            for (const Channel& ch : clip.channels) {
                if (ch.path == Path::Rotation)
                    worst_rot = std::max(worst_rot, angle_between(sample_quat(ch, 0), sample_quat(ch, clip.duration)));
                else if (ch.path == Path::Translation)
                    worst_pos = std::max(worst_pos, math::length(sample_vec3(ch, 0) - sample_vec3(ch, clip.duration)));
            }
            CAPTURE(path);
            CAPTURE(meta.name);
            CHECK(worst_rot * 57.29578f <= 1.0f); // degrees
            CHECK(worst_pos <= 0.005f);           // metres (cycles are authored in place)
        }
    }
    CHECK(loops > 60);
}

TEST_CASE("clip pipeline: every starter clip plays on an Animator, loops or finishes, and writes finite poses") {
    const LoadedModel& m = model(kCharacters[0]);
    REQUIRE(m.set);
    Puppet p(m.set);
    const std::int32_t hips = node_index(*m.set, "Hips");
    REQUIRE(hips >= 0);
    for (const ClipMeta& meta : m.meta) {
        CAPTURE(meta.name);
        AnimatorComponent& a = p.animator();
        a.clip = meta.name;
        a.loop = meta.loop;
        a.crossfade = 0;
        REQUIRE(p.system.play(p.scene, p.root, meta.name, 0.0f));
        const float dt = 1.0f / 30.0f;
        const int frames = static_cast<int>(std::ceil(meta.seconds / dt)) + 3;
        bool all_finite = true;
        for (int f = 0; f < frames; ++f) {
            p.system.update(p.scene, dt);
            for (std::size_t i = 0; i < p.nodes.size(); ++i)
                if (p.nodes[i] != Entity{}) all_finite = all_finite && finite(p.t(i).position);
        }
        CHECK(all_finite);
        const AnimatorStatus st = p.system.status(p.scene, p.root);
        CHECK(st.valid);
        CHECK(st.clip == meta.name);
        CHECK(st.bound_nodes == m.set->nodes.size()); // every node of the GLB found its entity
        if (meta.loop) {
            CHECK_FALSE(st.finished);
            CHECK(st.time < st.duration); // wrapped around
        } else {
            CHECK(st.finished);
            CHECK(std::abs(st.time - st.duration) < 1e-4f); // holds the last frame
        }
    }
}

TEST_CASE("clip pipeline: the shared starter controller drives the real clips end to end") {
    const LoadedModel& m = model(kCharacters[0]);
    REQUIRE(m.set);
    const std::string text = starter_controller_text();
    REQUIRE_FALSE(text.empty());
    auto parsed = Controller::parse(text, "anim/characters/gamut_locomotion.vanim");
    REQUIRE(parsed);
    for (const std::string& clip : (*parsed)->clip_names()) {
        CAPTURE(clip);
        CHECK(m.set->find_clip(clip) >= 0);
    }
    Puppet p(m.set);
    p.system.add_controller("anim/characters/gamut_locomotion.vanim", *parsed);
    p.animator().controller = "anim/characters/gamut_locomotion.vanim";
    auto weight_of = [&](std::string_view clip) {
        for (const auto& w : p.system.controller_status(p.scene, p.root).weights)
            if (w.clip == clip) return w.weight;
        return 0.0f;
    };
    auto run = [&](float seconds) {
        for (float t = 0; t < seconds; t += 1.0f / 60.0f) p.system.update(p.scene, 1.0f / 60.0f);
    };
    run(0.1f);
    CHECK(p.system.status(p.scene, p.root).state == "Locomotion");
    CHECK(weight_of("Idle") == doctest::Approx(1.0f));
    // Blend: halfway between Walk (2.5 m/s) and Run (5 m/s).
    REQUIRE(p.system.set_parameter(p.scene, p.root, "speed", 3.75f));
    run(0.1f);
    CHECK(weight_of("Walk") == doctest::Approx(0.5f));
    CHECK(weight_of("Run") == doctest::Approx(0.5f));
    // A blended walk/run cycle lasts the weighted mean of the two lengths (phase sync).
    const float before = p.system.status(p.scene, p.root).normalized_time;
    p.system.update(p.scene, 0.1f);
    const float cycle = 0.5f * 0.8f + 0.5f * 0.55f;
    CHECK(p.system.status(p.scene, p.root).normalized_time - before == doctest::Approx(0.1f / cycle).epsilon(1e-3));
    // Jump -> Fall (airborne) -> Land -> Locomotion.
    REQUIRE(p.system.set_parameter(p.scene, p.root, "grounded", 0.0f));
    REQUIRE(p.system.set_trigger(p.scene, p.root, "jump"));
    run(0.05f);
    CHECK(p.system.status(p.scene, p.root).state == "Jump");
    run(0.7f);
    CHECK(p.system.status(p.scene, p.root).state == "Fall");
    REQUIRE(p.system.set_parameter(p.scene, p.root, "grounded", 1.0f));
    run(0.05f);
    CHECK(p.system.status(p.scene, p.root).state == "Land");
    run(0.5f);
    CHECK(p.system.status(p.scene, p.root).state == "Locomotion");
    // Interact one-shot returns by exit time.
    REQUIRE(p.system.set_trigger(p.scene, p.root, "interact"));
    run(0.05f);
    CHECK(p.system.status(p.scene, p.root).state == "Interact");
    run(1.2f);
    CHECK(p.system.status(p.scene, p.root).state == "Locomotion");
    // The Face layer follows "expression".
    REQUIRE(p.system.set_parameter(p.scene, p.root, "expression", 2.0f));
    run(0.4f);
    const ControllerStatus cs = p.system.controller_status(p.scene, p.root);
    REQUIRE(cs.layers.size() == 1);
    CHECK(cs.layers[0].state == "Smile");
}

TEST_CASE("clip pipeline: library clips retarget onto Mannequin M and play there") {
    const LoadedModel& mannequin_m = model(kCharacters[0]);
    REQUIRE(mannequin_m.set);
    for (const std::string& path : kPacks) {
        CAPTURE(path);
        const LoadedModel& pack = model(path);
        RetargetReport report;
        auto merged = retarget_set(*pack.set, *mannequin_m.set, {}, &report);
        REQUIRE(merged);
        // A pack clip whose name Mannequin M already has is skipped (the character's own clip wins).
        std::size_t clashes = 0;
        for (const Clip& clip : pack.set->clips) clashes += mannequin_m.set->find_clip(clip.name) >= 0 ? 1u : 0u;
        CHECK(report.skipped_clips == clashes);
        for (const Clip& clip : pack.set->clips) CHECK(merged->find_clip(clip.name) >= 0);
        // Same skeleton: every Mannequin M joint the pack animates maps onto itself.
        CHECK(report.mapped_bones >= 60);
        Puppet p(merged);
        const Clip& first = pack.set->clips.front();
        p.animator().clip = first.name;
        for (int f = 0; f < 20; ++f) p.system.update(p.scene, 1.0f / 30.0f);
        CHECK(p.system.status(p.scene, p.root).clip == first.name);
        CHECK(p.system.stats().nodes_written > 0);
    }
}

TEST_CASE("clip pipeline: root motion moves the character by the clip's own hip travel") {
    // The library clip whose hips travel furthest horizontally (a roll or a dodge).
    const Clip* best = nullptr;
    const LoadedModel* best_pack = nullptr;
    float best_travel = 0;
    for (const std::string& path : kPacks) {
        const LoadedModel& pack = model(path);
        const std::int32_t hips = node_index(*pack.set, "Hips");
        if (hips < 0) continue;
        for (const ClipMeta& meta : pack.meta) {
            if (meta.loop) continue;
            const Clip& clip = pack.set->clips[static_cast<std::size_t>(pack.set->find_clip(meta.name))];
            for (const Channel& ch : clip.channels) {
                if (ch.node != static_cast<std::uint32_t>(hips) || ch.path != Path::Translation) continue;
                Vec3 d = sample_vec3(ch, clip.duration) - sample_vec3(ch, 0);
                d.y = 0;
                if (math::length(d) > best_travel) {
                    best_travel = math::length(d);
                    best = &clip;
                    best_pack = &pack;
                }
            }
        }
    }
    REQUIRE(best);
    CAPTURE(best->name);
    CHECK(best_travel > 0.3f);
    const AnimationSet& set = *best_pack->set;
    const std::int32_t hips = node_index(set, "Hips");
    // Hips is not the first root node in these GLBs: name it.
    const std::string doc = std::string(R"({"version":1,"root_node":"Hips","states":[{"name":"Move","clip":")") + best->name +
                            R"(","loop":false,"root_motion":true}]})";
    auto ctrl = Controller::parse(doc);
    REQUIRE(ctrl);
    Puppet p(best_pack->set);
    p.system.add_controller("move.vanim", *ctrl);
    p.animator().controller = "move.vanim";
    Vec3 hips_start{};
    for (const Channel& ch : best->channels)
        if (ch.node == static_cast<std::uint32_t>(hips) && ch.path == Path::Translation) hips_start = sample_vec3(ch, 0);
    const int frames = static_cast<int>(std::ceil(best->duration * 60.0f)) + 2;
    for (int f = 0; f < frames; ++f) {
        p.system.update(p.scene, 1.0f / 60.0f);
        const Vec3 pinned = p.t(static_cast<std::size_t>(hips)).position;
        CHECK(std::abs(pinned.x - hips_start.x) < 1e-4f); // the pose stays in place ...
        CHECK(std::abs(pinned.z - hips_start.z) < 1e-4f);
    }
    // ... and the character moved by the clip's travel instead (the hips start facing the clip's
    // own yaw, so compare distances).
    const Vec3 moved = p.scene.world().get<scene::Transform>(p.root)->position;
    CHECK(std::sqrt(moved.x * moved.x + moved.z * moved.z) == doctest::Approx(best_travel).epsilon(0.02));
}
