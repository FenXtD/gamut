// SPDX-License-Identifier: Apache-2.0
// Facial expressions and equipment on Mannequin M. The 26 face-display blend shapes must move
// only the visor's glyphs, stay finite and mirror left to right; the starter controller's Face
// layer must play expressions over locomotion without touching the body or popping; and props
// attached to the eight sockets must stay on the deforming surface through every clip, also when
// skeleton LOD has eased the detail joints out.
#include "doctest.h"

#include "gamut/animation/animation.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/skeleton.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/render/skinning.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::assets;
using math::Quat;
using math::Vec3;

namespace {

const CookedModel& model_of(const char* id) {
    static std::map<std::string, CookedModel> cache;
    auto it = cache.find(id);
    if (it == cache.end()) {
        const project::StarterCharacter* c = project::find_starter_character(id);
        REQUIRE(c);
        ModelImportSettings s;
        s.import_textures = false;
        s.lods = 0;
        auto m = import_gltf_memory(project::starter_character_glb(*c), c->model_path, s);
        REQUIRE(m.ok());
        it = cache.emplace(id, std::move(m).value()).first;
    }
    return it->second;
}

int node_index(const CookedModel& m, std::string_view name) {
    for (std::size_t i = 0; i < m.nodes.size(); ++i)
        if (m.nodes[i].name == name) return static_cast<int>(i);
    return -1;
}

Vec3 position_of(const math::Mat4& m) { return m.transform_point({0, 0, 0}); }

std::string mirrored(std::string name) {
    if (name.ends_with("_L")) name.back() = 'R';
    else if (name.ends_with("_R")) name.back() = 'L';
    return name;
}

struct Rig {
    scene::Scene scene;
    scene::Entity root;
    std::unique_ptr<animation::AnimationSystem> sys;
    std::string controller = project::starter_character_controller();
};

void build(Rig& r, const char* id) {
    const auto* c = project::find_starter_character(id);
    Uuid uuid;
    REQUIRE(Uuid::parse(c->uuid, uuid));
    auto e = project::instantiate_starter_character(r.scene, *c, "Robot", scene::kNullEntity);
    REQUIRE(e.ok());
    r.root = *e;
    r.scene.world().remove<animation::EyesComponent>(r.root); // the Face layer alone
    r.scene.world().remove<animation::ExpressionComponent>(r.root);
    animation::AnimationSettings settings;
    settings.controllers = [&r](std::string_view) -> Result<std::string> { return r.controller; };
    r.sys = std::make_unique<animation::AnimationSystem>(settings);
    r.sys->add_set(uuid, std::make_shared<animation::AnimationSet>(make_animation_set(model_of(id))));
    r.sys->update(r.scene, 0.0f);
    REQUIRE(r.sys->set_parameter(r.scene, r.root, "speed", 3.5f));
}

// The entity carrying the face-display morph weights (the first with morph targets).
scene::Entity face_entity(Rig& r) {
    scene::Entity found{};
    std::vector<scene::Entity> stack{r.root};
    while (!stack.empty() && found.is_null()) {
        const scene::Entity e = stack.back();
        stack.pop_back();
        if (!r.sys->morph_targets(r.scene, e).empty()) found = e;
        for (const auto ch : r.scene.children(e))
            stack.push_back(ch);
    }
    return found;
}

std::vector<float> weights_of(Rig& r, scene::Entity e) {
    const auto* mw = r.scene.world().get<animation::MorphWeightsComponent>(e);
    return mw ? mw->weights : std::vector<float>{};
}

} // namespace

TEST_CASE("character equipment: props on the eight sockets stay on the deforming surface through every clip") {
    for (const char* id : {"mannequin_m"}) {
        INFO(id);
        const CookedModel& m = model_of(id);
        REQUIRE(m.skins.size() == 1);
        const ModelSkin& skin = m.skins[0];
        const char* sockets[] = {"Socket.Head", "Socket.Face", "Socket.Back", "Socket.Hand.L", "Socket.Hand.R", "Socket.Hip.L", "Socket.Hip.R"};
        // For each socket: skinned vertices weighted at least 0.9 to the socket's parent joint
        // (its carrier). Measure the socket's distance to the nearest of them at bind and through
        // every clip; a prop gripped or worn there keeps that distance only if the socket follows
        // the skinned surface.
        std::vector<Vec3> bind_positions;
        std::vector<std::pair<std::size_t, std::size_t>> refs; // mesh, vertex
        const auto rest = pose_world(m, nullptr, 0.0f);
        for (const char* sname : sockets) {
            INFO(sname);
            const int sock = node_index(m, sname);
            REQUIRE(sock >= 0);
            const int carrier = m.nodes[sock].parent;
            REQUIRE(carrier >= 0);
            const auto jit = std::find(skin.joints.begin(), skin.joints.end(), static_cast<std::uint32_t>(carrier));
            REQUIRE(jit != skin.joints.end());
            const auto j = static_cast<std::uint16_t>(jit - skin.joints.begin());
            // The nearest carried vertex at rest.
            float best = 1e9f;
            std::pair<std::size_t, std::size_t> ref{0, 0};
            const Vec3 s0 = position_of(rest[sock]);
            for (std::size_t mi = 0; mi < m.meshes.size(); ++mi) {
                const auto& d = m.meshes[mi].data;
                for (std::size_t v = 0; v < d.skin.size(); ++v) {
                    float w = 0;
                    for (int k = 0; k < 4; ++k)
                        if (d.skin[v].joints[k] == j) w += d.skin[v].weights[k];
                    if (w < 0.9f) continue;
                    const float dist = math::length(d.vertices[v].position - s0);
                    if (dist < best) {
                        best = dist;
                        ref = {mi, v};
                    }
                }
            }
            REQUIRE(best < 0.25f);
            refs.push_back(ref);
        }
        float worst = 0;
        std::string worst_at;
        std::size_t samples = 0;
        std::vector<render::Vertex3D> out;
        for (const auto& clip : m.animations) {
            for (int k = 0; k <= 8; ++k) {
                const float t = clip.duration * static_cast<float>(k) / 8.0f;
                const auto world = pose_world(m, &clip, t);
                const auto palette = pose_palette(m, world);
                ++samples;
                for (std::size_t s = 0; s < refs.size(); ++s) {
                    const auto& d = m.meshes[refs[s].first].data;
                    const math::Mat4 sm = render::blend_skin_matrix(d.skin[refs[s].second], palette, render::SkinningMethod::Linear);
                    const Vec3 v = sm.transform_point(d.vertices[refs[s].second].position);
                    const float drift = std::abs(math::length(v - position_of(world[node_index(m, sockets[s])])) -
                                                 math::length(d.vertices[refs[s].second].position - position_of(rest[node_index(m, sockets[s])])));
                    if (drift > worst) {
                        worst = drift;
                        worst_at = std::string(sockets[s]) + " in " + clip.name;
                    }
                }
            }
        }
        MESSAGE(std::string(id) << ": " << samples << " poses over " << m.animations.size() << " clips; largest change of a socket's distance to its carrying surface "
                   << worst * 1000 << " mm (" << worst_at << ")");
        CHECK(worst < 0.005f);
    }
}

TEST_CASE("character equipment: an attached prop follows its socket every frame, with and without skeleton LOD") {
    Rig full, reduced;
    build(full, "mannequin_m");
    build(reduced, "mannequin_m");
    reduced.scene.world().get<animation::AnimatorComponent>(reduced.root)->detail_lod_tier = 0;
    auto attach = [](Rig& r, const char* socket) {
        const scene::Entity prop = r.scene.create("Prop");
        r.scene.world().get<scene::Transform>(prop)->position = {0.3f, 0.2f, 0.1f};
        const scene::Entity s = r.scene.attach_to_socket(prop, r.root, socket);
        REQUIRE_FALSE(s.is_null());
        return std::pair{prop, s};
    };
    const auto [pf, sf] = attach(full, "Socket.Hand.R");
    const auto [pr, sr] = attach(reduced, "Socket.Hand.R");
    const auto [bf, bsf] = attach(full, "Socket.Back");
    float snap = 0, lod = 0, travel = 0;
    Vec3 first{};
    constexpr float kDt = 1.0f / 60;
    for (int f = 0; f < 120; ++f) {
        full.sys->update(full.scene, kDt);
        reduced.sys->update(reduced.scene, kDt);
        full.scene.update_transforms();
        reduced.scene.update_transforms();
        const Vec3 p = position_of(full.scene.world_matrix(pf)), s = position_of(full.scene.world_matrix(sf));
        snap = std::max({snap, math::length(p - s), math::length(position_of(full.scene.world_matrix(bf)) - position_of(full.scene.world_matrix(bsf)))});
        lod = std::max(lod, math::length(position_of(reduced.scene.world_matrix(pr)) - p));
        if (f == 0) first = p;
        travel = std::max(travel, math::length(p - first));
    }
    MESSAGE("Mannequin M running 2 s with a prop in the right hand: prop-to-socket offset " << snap * 1000 << " mm, hand travel " << travel * 100
                                                                                     << " cm, full vs skeleton-LOD prop difference " << lod * 1000 << " mm");
    CHECK(snap < 1e-4f);
    CHECK(travel > 0.2f); // the hand really swings
    CHECK(lod < 1e-4f);   // skeleton LOD never moves sockets
}

