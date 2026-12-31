// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the character and world text formats under AddressSanitizer and UBSan
// (ADR-1424): BVH motion, MIMIC conform OBJ meshes (ADR-2402), ARKit / rgbmocap face CSV, MIMIC designs and looks, body parameters,
// tissue profiles and masks, MakeHuman .obj / .mhm / .target / .mhclo, road networks, gameplay
// attribute definitions, emotion specs and retarget bone maps. Every mutated input goes to every
// parser; parsed results are exercised (BVH evaluated and retargeted, OBJ written back, proxies
// fitted, road networks turned into lane graphs). Built and run by tools/fuzz/run.sh; usage:
// character_formats_fuzz <iterations> <seed>, or character_formats_fuzz --replay all <file>
// (tools/fuzz/fuzz_harness.hpp). GAMUT_ROOT is the repository (for the .gbody seeds).
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include "gamut/anatomy/tissue.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/animation/retarget.hpp"
#include "gamut/core/json.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/human/human.hpp"
#include "gamut/traffic/traffic.hpp"
#include "fuzz_harness.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

// run.sh passes the repository root; a hand build from the repository root works without it.
#ifndef GAMUT_ROOT
#define GAMUT_ROOT "."
#endif

using namespace gamut;
using namespace gamut::anatomy;

namespace {

std::string slurp(const char* p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

const char* const kTokens[] = {"1e300", "-1e300", "nan", "inf", "-1", "0", "4294967295", "4294967296", "-4294967295", "-2147483648",
                               "999999999999", "1e-320", "65536", "\n", " ", "\t", ":", ",", ";", "/", "=", "[", "]", "..", "{",
                               "}", "\"", "#", "end", "Frames:", "f ", "v ", "vt ", "verts"};

void mutate(std::string& s, std::mt19937_64& rng) {
    const int muts = 1 + int(rng() % 6);
    for (int m = 0; m < muts && !s.empty(); ++m) {
        const std::size_t at = rng() % s.size();
        switch (rng() % 6) {
        case 0: s[at] = char(rng()); break;
        case 1: s.erase(at, std::min<std::size_t>(s.size() - at, 1 + rng() % 16)); break;
        case 2: s.insert(at, kTokens[rng() % std::size(kTokens)]); break;
        case 3: { // replace a number with an extreme one
            const std::size_t b = s.find_first_of("0123456789", at);
            if (b == std::string::npos) break;
            const std::size_t e = s.find_first_not_of("0123456789.e-+", b);
            s.replace(b, (e == std::string::npos ? s.size() : e) - b, kTokens[rng() % 13]);
            break;
        }
        case 4: { // duplicate a span
            const std::size_t n = std::min<std::size_t>(s.size() - at, 1 + rng() % 64);
            s.insert(at, s.substr(at, n));
            break;
        }
        default: s.insert(at, 1, char('0' + rng() % 10)); break;
        }
    }
}

// Runs one input through every parser. The choices made on parsed data come from a hash of the
// input, so a saved input replays exactly.
std::size_t run(const Body& body, const std::string& s) {
    std::mt19937_64 rng(std::hash<std::string>{}(s));
    std::size_t n = 0;
    if (const auto b = capture::parse_bvh(s); b.bvh) {
        ++n;
        std::vector<math::Quat> r;
        std::vector<math::Vec3> t;
        capture::evaluate_bvh(*b.bvh, std::uint32_t(rng() % (b.bvh->frames + 2)), r, t);
        if (b.bvh->frames < 2000) {
            capture::RetargetOptions o;
            o.fps = (rng() % 3) ? 0.0f : float(rng() % 240);
            const auto clip = capture::retarget(body, *b.bvh, o);
            if (clip.frames()) (void)capture::pose_at(body, clip, rng() % clip.frames());
        }
    }
    if (capture::parse_face(s).track) ++n;
    (void)mimic::parse_text(s);
    if (mimic::parse_look(s).any) ++n;
    (void)parse_params(s);
    if (tissue::parse_profile(s).profile) ++n;
    if (tissue::parse_mask(s).mask) ++n;
    {
        // Mesh conform input (ADR-2402): read, guess units, and measure against the body.
        mimic::ConformMesh m;
        std::string why;
        if (mimic::read_obj(s, m, why)) {
            ++n;
            (void)mimic::guess_units_per_metre(m, rng() % 2 ? mimic::ConformRegion::Body : mimic::ConformRegion::Head);
            if (m.indices.size() < 3000) (void)mimic::conform_distance_mm(m, body, mimic::ConformRegion::Body, 64);
        }
    }
    if (auto o = human::parse_obj(s)) {
        ++n;
        (void)human::write_obj(*o, o->positions, rng() % 2 ? "" : "body");
        (void)human::face_vertices(*o, o->faces_in(""));
    }
    if (auto m = human::parse_mhm(s)) {
        ++n;
        (void)human::macro_targets(m->phenotype);
        (void)human::write_mhm(*m);
    }
    if (human::parse_target(s)) ++n;
    if (auto p = human::parse_mhclo(s)) {
        ++n;
        const std::vector<math::Vec3> base(8, math::Vec3{1, 2, 3});
        (void)human::fit_proxy(*p, base);
    }
    if (auto r = traffic::parse_road_network(std::string_view(s))) {
        ++n;
        if (r->nodes.size() < 200 && r->roads.size() < 200) (void)traffic::build_lane_graph(*r);
    }
    if (gameplay::parse_attributes(s)) ++n;
    (void)animation::parse_emotion(s);
    (void)animation::parse_bone_map(s);
    return n;
}

} // namespace

int main(int argc, char** argv) {
    fuzz::Harness h("character_formats_fuzz", argc, argv);
    const long iters = h.iterations();
    std::mt19937_64 rng(h.seed());
    std::vector<std::string> seeds;
    seeds.push_back(slurp(GAMUT_ROOT "/tools/anatomy/fit/nova.gbody"));
    seeds.push_back(slurp(GAMUT_ROOT "/tools/anatomy/fit/replica_face.gbody"));
    seeds.push_back("HIERARCHY\nROOT Hips\n{\nOFFSET 0 95 0\nCHANNELS 6 Xposition Yposition Zposition Zrotation Xrotation Yrotation\n"
                    "JOINT Spine\n{\nOFFSET 0 10 0\nCHANNELS 3 Zrotation Xrotation Yrotation\nEnd Site\n{\nOFFSET 0 5 0\n}\n}\n}\n"
                    "MOTION\nFrames: 3\nFrame Time: 0.0333333\n0 95 0 0 0 0 0 0 0\n0 95 0 10 0 0 5 0 0\n0 95 0 0 20 0 0 5 0\n");
    seeds.push_back("Timecode,BlendShapeCount,EyeBlinkLeft,JawOpen,MouthSmileLeft\n00:00:01:00.000,3,0.1,0.2,0.3\n"
                    "00:00:01:01.000,3,0.4,0.5,0.6\n00:00:01:35.500,3,1,0,0.5\n");
    seeds.push_back("# rgbmocap_face_v1\ntime\teyeBlinkLeft\tjawOpen\n0\t0.1\t0.2\n0.033\t0.3\t0.4\n");
    seeds.push_back(tissue::to_text(tissue::default_profile()));
    seeds.push_back(tissue::to_text(tissue::Mask{"belly", {1, 5, 9}, {0.1f, 0.5f, 1.0f}}));
    seeds.push_back(write_params(find_preset("heroic")->params));
    seeds.push_back("v 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 1 1\ng body\nf 1/1 2/2 3/3\nf 2/2 4/3 3/1\ng helper\n"
                    "f -1/-1 -2/-2 -3/-3\n");
    human::HumanSpec spec;
    spec.name = "Fuzz";
    spec.modifiers["head/head-age-decr|incr"] = 0.3f;
    seeds.push_back(human::write_mhm(spec));
    seeds.push_back("# target\n0 0.1 0.2 0.3\n5 -0.1 0 1\n4294967295 1 1 1\n");
    seeds.push_back("name shirt\nobj_file shirt.obj\nx_scale 1 2 0.5\nverts 0\n0 1 2 0.3 0.3 0.4 0 0 0\n3\ndelete_verts\n");
    seeds.push_back(json::stringify(traffic::road_network_to_json(traffic::grid_network(2, 2, 50.0f))));
    seeds.push_back("hp = 100 [0..max_hp]; max_hp = 100 [1..]\nstamina = 5 [..10]");
    seeds.push_back("happy 0.6, surprised 0.3; angry+sad");
    seeds.push_back("Hips=pelvis; Spine = spine_01\nHead=head");
    for (std::size_t i = 0; i < 2; ++i)
        if (seeds[i].empty()) {
            std::fprintf(stderr, "character_formats_fuzz: cannot read the .gbody seeds under %s\n", GAMUT_ROOT);
            return 1;
        }
    const Body body = generate(find_preset("average_female")->params);
    if (h.replaying()) {
        std::printf("character_formats_fuzz: replay, %zu parses\n", run(body, h.replay_data()));
        return 0;
    }
    std::size_t parsed = 0;
    for (long it = 0; it < iters && !h.time_up(); ++it) {
        std::string s = seeds[rng() % seeds.size()];
        mutate(s, rng);
        h.input("all", s);
        parsed += run(body, s);
    }
    std::printf("character_formats_fuzz: %llu inputs, %zu parses, no sanitizer reports\n", h.inputs_run(), parsed);
    return 0;
}
