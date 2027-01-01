// SPDX-License-Identifier: Apache-2.0
// Issue #38 (ADR-2416): every Expression emotion, resolved through the layer's own channel ->
// target mapping and fallbacks on a MIMIC face, leaves the mouth interior inside the skin. The
// face is posed with the exact weights the Expression layer writes to the MIMIC skin's morph
// targets, then two things are measured around the mouth:
//   - exposed cavity: mouth-bag vertices (those not shared with the skin) seen from the front
//     (no skin in front of them along +Z) and outside the lip opening (the deformed lip rim,
//     projected on the face plane). Inside the opening the cavity is meant to show.
//   - folded skin: skin triangles near the mouth whose normal turns past 90 degrees from rest.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::animation;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

const anatomy::BodyPart* part(const anatomy::Body& b, std::string_view n) {
    for (const anatomy::BodyPart& p : b.parts)
        if (p.name == n) return &p;
    return nullptr;
}

using math::cross;
using math::dot;
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }

// The weights the Expression layer writes to a MIMIC skin, by ARKit name, after settling.
struct Rig {
    Scene scene;
    Entity character, skin;
    std::vector<std::string> names;
    Uuid model = Uuid::generate();
    AnimationSystem system;
    // primitives > 0: the layout write_glb + instantiate_model give a MIMIC body: one glTF mesh
    // whose primitives (skin, mouth bag, teeth, ...) are child entities of the mesh node, sharing
    // its morph weights (the Animator's weight channels put a MorphWeightsComponent there).
    explicit Rig(const anatomy::Body& body, std::uint32_t primitives = 0) {
        for (const anatomy::Expression& e : anatomy::expressions(body))
            if (!e.indices.empty()) names.emplace_back(e.name);
        auto set = std::make_shared<AnimationSet>();
        set->nodes.push_back({.name = "Skin", .parent = -1, .rest = {}});
        for (std::uint32_t i = 0; i < std::max(primitives, 1u); ++i)
            set->mesh_morphs.push_back({.names = names, .defaults = std::vector<float>(names.size(), 0.0f)});
        system.add_set(model, set);
        character = scene.create("Character");
        skin = scene.create("Skin", character);
        if (primitives == 0) {
            scene.world().add<scene::MeshRendererComponent>(skin).mesh_asset = model;
        } else {
            scene.world().add<MorphWeightsComponent>(skin).weights.assign(names.size(), 0.0f);
            for (std::uint32_t i = 0; i < primitives; ++i) {
                auto& mr = scene.world().add<scene::MeshRendererComponent>(scene.create("Skin[" + std::to_string(i) + "]", skin));
                mr.mesh_asset = model;
                mr.mesh_index = i;
            }
        }
        auto& c = scene.world().add<ExpressionComponent>(character);
        c.idle_motion = false;
    }
    std::map<std::string, float> settle(std::string_view emotion, float intensity) {
        REQUIRE(set_emotion(scene, character, emotion, intensity));
        for (int i = 0; i < 120; ++i) system.update(scene, 1.0f / 60.0f);
        std::map<std::string, float> w;
        const auto* holder = scene.world().get<MorphWeightsComponent>(skin);
        for (std::size_t i = 0; i < names.size(); ++i)
            w[names[i]] = holder && i < holder->weights.size() ? holder->weights[i] : system.morph_weight(scene, skin, names[i]).value_or(0.0f);
        return w;
    }
};

struct Face {
    const anatomy::Body& body;
    std::vector<anatomy::Expression> shapes;
    std::vector<std::uint32_t> cavity, rim;  // bag-only vertices; bag vertices shared with the skin
    std::vector<std::uint32_t> tris;         // skin triangles around the mouth (3 indices each)
    explicit Face(const anatomy::Body& b) : body(b), shapes(anatomy::expressions(b)) {
        const anatomy::BodyPart* skin = part(b, "skin");
        const anatomy::BodyPart* bag = part(b, "mouth_bag");
        REQUIRE(skin);
        REQUIRE(bag);
        std::vector<std::uint8_t> on_skin(b.positions.size(), 0), on_bag(b.positions.size(), 0);
        for (std::uint32_t k = skin->first_index; k < skin->first_index + skin->index_count; ++k) on_skin[b.indices[k]] = 1;
        for (std::uint32_t k = bag->first_index; k < bag->first_index + bag->index_count; ++k) on_bag[b.indices[k]] = 1;
        for (std::uint32_t v = 0; v < b.positions.size(); ++v)
            if (on_bag[v]) (on_skin[v] ? rim : cavity).push_back(v);
        REQUIRE(!rim.empty());
        REQUIRE(!cavity.empty());
        Vec3 c{0, 0, 0};
        for (const std::uint32_t v : rim) c = {c.x + b.positions[v].x, c.y + b.positions[v].y, c.z + b.positions[v].z};
        c = {c.x / float(rim.size()), c.y / float(rim.size()), c.z / float(rim.size())};
        float half = 0;
        for (const std::uint32_t v : rim) half = std::max(half, std::sqrt(dot(sub(b.positions[v], c), sub(b.positions[v], c))));
        const float reach = 3.0f * half; // lips, chin, cheeks and the nose base
        for (std::uint32_t k = skin->first_index; k + 2 < skin->first_index + skin->index_count; k += 3) {
            bool near = false;
            for (int i = 0; i < 3; ++i) {
                const Vec3 d = sub(b.positions[b.indices[k + std::uint32_t(i)]], c);
                near |= dot(d, d) < reach * reach;
            }
            if (near)
                for (int i = 0; i < 3; ++i) tris.push_back(b.indices[k + std::uint32_t(i)]);
        }
    }

    struct Result {
        int exposed{0}, folded{0};
    };
    Result measure(const std::map<std::string, float>& by_name) const {
        const auto names = anatomy::expression_names();
        std::vector<float> w(names.size(), 0.0f);
        for (std::size_t i = 0; i < names.size(); ++i)
            if (const auto it = by_name.find(std::string(names[i])); it != by_name.end()) w[i] = it->second;
        std::vector<Vec3> p, n;
        anatomy::apply_expressions(body, shapes, w, p, n);
        Result r;
        // The lip opening: the deformed rim, ordered by angle around its centre on the face plane.
        float cx = 0, cy = 0;
        for (const std::uint32_t v : rim) cx += p[v].x, cy += p[v].y;
        cx /= float(rim.size()), cy /= float(rim.size());
        std::vector<std::pair<float, std::uint32_t>> ring;
        for (const std::uint32_t v : rim) ring.push_back({std::atan2(p[v].y - cy, p[v].x - cx), v});
        std::sort(ring.begin(), ring.end());
        const auto in_opening = [&](Vec3 q) {
            bool in = false;
            for (std::size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++) {
                const Vec3 a = p[ring[i].second], b = p[ring[j].second];
                if ((a.y > q.y) != (b.y > q.y) && q.x < (b.x - a.x) * (q.y - a.y) / (b.y - a.y) + a.x) in = !in;
            }
            return in;
        };
        const float eps = 1e-5f * std::max(1.0f, body.model_scale);
        for (const std::uint32_t v : cavity) {
            const Vec3 o = p[v];
            bool covered = false;
            for (std::size_t t = 0; t + 2 < tris.size() && !covered; t += 3) {
                // Moeller-Trumbore along +Z.
                const Vec3 a = p[tris[t]], b = p[tris[t + 1]], c = p[tris[t + 2]];
                if (tris[t] == v || tris[t + 1] == v || tris[t + 2] == v) continue;
                const Vec3 e1 = sub(b, a), e2 = sub(c, a), dir{0, 0, 1};
                const Vec3 h = cross(dir, e2);
                const float det = dot(e1, h);
                if (std::fabs(det) < 1e-12f) continue;
                const float f = 1.0f / det;
                const Vec3 s = sub(o, a);
                const float u = f * dot(s, h);
                if (u < 0 || u > 1) continue;
                const Vec3 q = cross(s, e1);
                const float vv = f * dot(dir, q);
                if (vv < 0 || u + vv > 1) continue;
                covered = f * dot(e2, q) > eps;
            }
            if (!covered && !in_opening(o)) ++r.exposed;
        }
        for (std::size_t t = 0; t + 2 < tris.size(); t += 3) {
            const Vec3 r0 = cross(sub(body.positions[tris[t + 1]], body.positions[tris[t]]), sub(body.positions[tris[t + 2]], body.positions[tris[t]]));
            const Vec3 d0 = cross(sub(p[tris[t + 1]], p[tris[t]]), sub(p[tris[t + 2]], p[tris[t]]));
            if (dot(r0, d0) < 0) ++r.folded;
        }
        return r;
    }
};

std::string describe(const std::map<std::string, float>& w) {
    std::string s;
    for (const auto& [n, v] : w)
        if (v > 0.005f) s += n + "=" + std::to_string(v).substr(0, 5) + " ";
    return s;
}

} // namespace

TEST_CASE("MIMIC expression: every emotion keeps the mouth interior inside the skin on MIMIC faces (#38, ADR-2416)") {
    register_components();
    struct Subject {
        std::string label;
        anatomy::Body body;
    };
    std::vector<Subject> subjects;
    subjects.push_back({"mean", anatomy::mimic::generate(anatomy::mimic::Params{})});
    for (const char* id : {"average_female", "average_male"})
        if (const auto* pr = anatomy::mimic::find_preset(id)) subjects.push_back({id, anatomy::mimic::generate(pr->design.resolve())});
    REQUIRE(subjects.size() == 3);
    for (const Subject& s : subjects) {
        const Face face(s.body);
        Rig rig(s.body, 15);
        const Face::Result rest = face.measure({});
        CHECK(rest.exposed == 0);
        CHECK(rest.folded == 0);
        // The base shapes themselves fold a few sliver triangles at the lip corners (mouthSmile alone
        // at 0.36 folds 5 to 7 of about 5000) and the lip-opening outline is approximate at the
        // corners, so the limits are 1 % of the cavity vertices and 0.8 % of the mouth triangles (the
        // worst emotion on the three faces folds 37 of 5166). The face torn by #38 (each channel
        // added once per primitive, the happy channels saturated) is past them on every face.
        const int exposed_limit = int(face.cavity.size() / 100), folded_limit = int(face.tris.size() / 3 * 8 / 1000);
        int worst_exposed = 0, worst_folded = 0;
        MESSAGE(s.label << ": rest exposed " << rest.exposed << ", folded " << rest.folded << " (" << face.cavity.size()
                        << " cavity vertices, " << face.tris.size() / 3 << " mouth triangles)");
        for (const std::string_view emotion : emotion_names())
            for (const float intensity : {0.25f, 0.5f, 0.75f, 1.0f}) {
                const auto w = rig.settle(emotion, intensity);
                const Face::Result r = face.measure(w);
                worst_exposed = std::max(worst_exposed, r.exposed);
                worst_folded = std::max(worst_folded, r.folded);
                if (r.exposed > rest.exposed || r.folded > rest.folded)
                    MESSAGE(s.label << " " << std::string(emotion) << " " << intensity << ": exposed " << r.exposed << ", folded " << r.folded << " | " << describe(w));
                CHECK_MESSAGE(r.exposed <= exposed_limit, s.label << " " << std::string(emotion) << " " << intensity);
                CHECK_MESSAGE(r.folded <= folded_limit, s.label << " " << std::string(emotion) << " " << intensity);
            }
        MESSAGE(s.label << ": worst exposed " << worst_exposed << " (limit " << exposed_limit << "), worst folded " << worst_folded
                        << " (limit " << folded_limit << ")");
        // What #38 looked like: every channel happy uses at full weight, as the per-primitive
        // stacking left them. The measure has to see it.
        std::map<std::string, float> torn;
        for (const auto& [n, v] : rig.settle("happy", 0.5f))
            if (v > 0.005f) torn[n] = 1.0f;
        const Face::Result t = face.measure(torn);
        MESSAGE(s.label << ": saturated happy exposed " << t.exposed << ", folded " << t.folded);
        CHECK((t.exposed > exposed_limit || t.folded > folded_limit));
        // The issue's own case, shape by shape, so a regression names its culprit.
        const auto happy = rig.settle("happy", 0.5f);
        for (const auto& [n, v] : happy) {
            if (v <= 0.005f) continue;
            const Face::Result r = face.measure({{n, v}});
            if (r.exposed > rest.exposed || r.folded > rest.folded)
                MESSAGE(s.label << " happy 0.5, " << n << " alone at " << v << ": exposed " << r.exposed << ", folded " << r.folded);
        }
    }
}

TEST_CASE("MIMIC expression: primitives sharing one weight holder are driven once (#38, ADR-2416)") {
    register_components();
    const anatomy::Body body = anatomy::mimic::generate(anatomy::mimic::Params{});
    Rig single(body), split(body, 15);
    single.scene.world().get<ExpressionComponent>(single.character)->asymmetry = 0.0f;
    split.scene.world().get<ExpressionComponent>(split.character)->asymmetry = 0.0f;
    for (const char* emotion : {"happy", "amused", "disgusted", "afraid"})
        for (const float intensity : {0.3f, 0.5f, 0.73f}) {
            const auto a = single.settle(emotion, intensity), b = split.settle(emotion, intensity);
            for (const auto& [n, v] : a) CHECK_MESSAGE(b.at(n) == doctest::Approx(v).epsilon(1e-4), std::string(emotion) << " " << n);
        }
}

TEST_CASE("MIMIC child: each ARKit shape at weight 1 keeps the mouth interior inside the skin (#37, ADR-2490)") {
    const auto names = anatomy::expression_names();
    const anatomy::mimic::Preset* pr = anatomy::mimic::find_preset("average_female");
    REQUIRE(pr);
    const anatomy::Body adult = anatomy::mimic::generate(pr->design.resolve());
    const Face adult_face(adult);
    for (const float age : {6.0f, 9.0f, 12.0f}) {
        anatomy::mimic::Params params = pr->design.resolve();
        params.age_years = age;
        const anatomy::Body child = anatomy::mimic::generate(params);
        REQUIRE(child.age_years == age);
        const Face face(child);
        REQUIRE(face.shapes.size() == adult_face.shapes.size());
        const Face::Result rest = face.measure({});
        CHECK(rest.exposed == 0);
        CHECK(rest.folded == 0);
        int worst = 0, worst_folded = 0;
        for (const std::string_view n : names) {
            const Face::Result r = face.measure({{std::string(n), 1.0f}});
            const Face::Result base = adult_face.measure({{std::string(n), 1.0f}});
            worst = std::max(worst, r.exposed);
            worst_folded = std::max(worst_folded, r.folded - base.folded);
            // The child mouth shows about as little of its interior as the adult it was made from: the
            // child face shapes move a few lip-corner slivers (at most 3 of 419 cavity vertices exposed,
            // and 11 more folded triangles of about 5,100, were measured at 6, 9 and 12), so the margins are 0.5 % of
            // the cavity and 0.4 % of the mouth triangles.
            const int exposed_margin = int(face.cavity.size() / 200), folded_margin = int(face.tris.size() / 3 / 250);
            CHECK_MESSAGE(r.exposed <= base.exposed + exposed_margin, age << " " << std::string(n) << ": exposed " << r.exposed << " (adult " << base.exposed << ")");
            CHECK_MESSAGE(r.folded <= base.folded + folded_margin, age << " " << std::string(n) << ": folded " << r.folded << " (adult " << base.folded << ")");
        }
        MESSAGE("age " << age << ": " << names.size() << " shapes, worst exposed " << worst << ", worst extra folded " << worst_folded << " ("
                        << face.cavity.size() << " cavity vertices, " << face.tris.size() / 3 << " mouth triangles)");
    }
}
