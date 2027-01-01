// MIMIC soft tissue baked onto jiggle joints (ADR-1752).
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/tissue.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

std::vector<std::uint8_t> mannequin_glb() {
    std::ifstream f(std::string(GAMUT_SOURCE_DIR) + "/engine/project/data/characters/gamut_mannequin_m.glb",
                    std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

Body preset(std::string_view id) { return mimic::generate(mimic::find_preset(id)->design.resolve()); }

float max_diff(const std::vector<Vec3>& a, const std::vector<Vec3>& b) {
    float m = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) m = std::max(m, math::length(a[i] - b[i]));
    return m;
}

int joint(const Body& b, std::string_view n) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == n) return int(j);
    return -1;
}

} // namespace

TEST_CASE("Tissue: jiggle joints take the breasts and buttocks without changing the skinned body (ADR-1752)") {
    const Body base = preset("average_female");
    const tissue::CharacterTissue ct = tissue::character_tissue(base);
    Body b = base;
    const tissue::JiggleRig rig = tissue::rig_jiggle(b, ct);
    REQUIRE(rig.joints.size() == 4);
    for (const char* n : {"Breast.L", "Breast.R", "Glute.L", "Glute.R"}) CHECK_MESSAGE(joint(b, n) >= 0, n);
    CHECK(b.joints[std::size_t(joint(b, "Breast.L"))].parent == joint(b, "Chest"));
    CHECK(b.joints[std::size_t(joint(b, "Glute.R"))].parent == joint(b, "Hips"));
    CHECK(b.joints[std::size_t(joint(b, "Breast.L"))].world_position.x > 0); // .L is the body's left, +x
    CHECK(b.joints[std::size_t(joint(b, "Breast.L"))].world_position.z > b.joints[std::size_t(joint(b, "Chest"))].world_position.z);
    CHECK(b.joints[std::size_t(joint(b, "Glute.L"))].world_position.z < b.joints[std::size_t(joint(b, "Hips"))].world_position.z);
    CHECK(anatomy::validate(b).empty());
    for (std::size_t v = 0; v < b.skin_weights.size(); ++v) {
        float s = 0;
        for (const float w : b.skin_weights[v]) s += w;
        REQUIRE(std::fabs(s - 1.0f) < 1e-4f);
        for (std::size_t k = 1; k < b.skin_weights[v].size(); ++k) REQUIRE(b.skin_weights[v][k] <= b.skin_weights[v][k - 1]);
    }
    for (std::size_t k = 0; k < rig.joints.size(); ++k) {
        CHECK(rig.vertices[k].size() > 50);
        CHECK(*std::max_element(rig.share[k].begin(), rig.share[k].end()) <= 1.0f);
    }
    // A second rig adds nothing.
    Body again = b;
    CHECK(tissue::rig_jiggle(again, ct).joints.empty());
    // Off: nothing to rig.
    tissue::Physique off;
    off.enabled = false;
    Body plain = base;
    CHECK(tissue::rig_jiggle(plain, tissue::character_tissue(base, off)).joints.empty());
    // With the jiggle joints at rest the rigged body skins as before: identical at rest, and within
    // a few millimetres through the run (the share now rides the Chest or Hips joint rigidly).
    const std::vector<MotionClip> src = read_clips(base, mannequin_glb(), 60.0f, std::vector<std::string_view>{"Run"});
    REQUIRE(src.size() == 1);
    std::vector<MotionClip> rigged_clips = read_clips(b, mannequin_glb(), 60.0f, std::vector<std::string_view>{"Run"});
    REQUIRE(rigged_clips.size() == 1);
    std::vector<Vec3> p0, n0, p1, n1;
    float worst = 0;
    for (std::size_t f = 0; f < src[0].frames(); f += 4) {
        skin(base, capture::pose_at(base, src[0], f), p0, n0);
        skin(b, capture::pose_at(b, rigged_clips[0], f), p1, n1);
        worst = std::max(worst, max_diff(p0, p1));
    }
    MESSAGE("rigged vs original skinning through the run: " << worst * 1000 << " mm");
    CHECK(worst < 0.004f);
}

TEST_CASE("Tissue: a baked run moves the jiggle joints as the simulator moves the tissue, and exports (ADR-1752)") {
    const Body base = preset("average_female");
    const tissue::CharacterTissue ct = tissue::character_tissue(base);
    Body b = base;
    const tissue::JiggleRig rig = tissue::rig_jiggle(b, ct);
    REQUIRE(rig.joints.size() == 4);
    std::vector<MotionClip> clips = read_clips(b, mannequin_glb(), 60.0f, std::vector<std::string_view>{"Run"});
    REQUIRE(clips.size() == 1);
    MotionClip run = clips[0];
    const MotionClip raw = run;
    const tissue::JiggleBake bk = tissue::bake_jiggle(b, ct, rig, run);
    MESSAGE("run: " << bk.frames << " frames, travel " << bk.travel_mm << " mm, fit RMS " << bk.fit_rms_mm << " mm");
    CHECK(bk.frames == raw.frames());
    CHECK(bk.travel_mm > 25.0f);
    CHECK(bk.fit_rms_mm < 6.0f);
    REQUIRE(run.translations.size() == run.frames() * b.joints.size());
    REQUIRE(run.rotations.size() == run.frames() * b.joints.size());
    // Body joints keep their motion; only the jiggle joints change.
    for (std::size_t j = 0; j < b.joints.size(); ++j) {
        if (std::find(rig.joints.begin(), rig.joints.end(), std::uint32_t(j)) != rig.joints.end()) continue;
        const math::Quat a = run.rotations[5 * b.joints.size() + j], c = raw.rotations[5 * b.joints.size() + j];
        REQUIRE(std::fabs(a.x * c.x + a.y * c.y + a.z * c.z + a.w * c.w) > 0.99999f);
    }
    // Replayed through plain skinning, the nipple bounces as in the simulation: vertical travel
    // of the left nipple relative to the Chest joint, simulated vs baked.
    const std::uint32_t nip = ct.nipple[0];
    REQUIRE(nip < b.positions.size());
    const int chest = joint(b, "Chest");
    tissue::Simulator sim(base, ct); // on the unrigged weights, as the simulator binds by them
    std::vector<Vec3> pos, nrm, bp, bn;
    float slo = 1e9f, shi = -1e9f, blo = 1e9f, bhi = -1e9f;
    const std::size_t F = raw.frames();
    for (int pass = 0; pass < 5; ++pass)
        for (std::size_t f = pass > 0 ? 1 : 0; f < F; ++f) {
            const Pose P = capture::pose_at(b, raw, f);
            skin(base, P, pos, nrm);
            const float before = pos[nip].y;
            sim.step(pass == 0 && f == 0 ? 0.0f : 1.0f / 60.0f, pos, nrm);
            if (pass < 4) continue;
            const float sy = sim.offsets()[nip].y;
            const Pose Q = capture::pose_at(b, run, f);
            skin(b, Q, bp, bn);
            const float by = bp[nip].y - before;
            (void)chest;
            slo = std::min(slo, sy), shi = std::max(shi, sy), blo = std::min(blo, by), bhi = std::max(bhi, by);
        }
    MESSAGE("nipple vertical offset range: simulated " << (shi - slo) * 100 << " cm, baked " << (bhi - blo) * 100 << " cm");
    CHECK(shi - slo > 0.03f);
    CHECK((bhi - blo) > 0.7f * (shi - slo));
    CHECK((bhi - blo) < 1.3f * (shi - slo));
    // The loop closes.
    for (const std::uint32_t ji : rig.joints)
        CHECK(math::length(run.translations[ji] - run.translations[(F - 1) * b.joints.size() + ji]) < 1e-6f);
    // Export: the jiggle joints are nodes with translation and rotation channels.
    const std::vector<std::uint8_t> glb = write_glb(b, "jiggle", {}, {0.6f, 0.6f, 0.6f}, false, {}, false, {}, std::vector<MotionClip>{run});
    const std::string text(glb.begin(), glb.end());
    CHECK(text.find("\"Breast.L\"") != std::string::npos);
    CHECK(text.find("\"Glute.R\"") != std::string::npos);
    CHECK(text.find("\"translation\"") != std::string::npos);
    // And they read back as clips on the rigged body.
    const std::vector<MotionClip> back = read_clips(b, glb);
    REQUIRE(back.size() == 1);
    CHECK(back[0].rotations.size() == back[0].frames() * b.joints.size());
}

TEST_CASE("Tissue: a flat chest bakes a small response (ADR-1752)") {
    const Body base = preset("average_male");
    const tissue::CharacterTissue ct = tissue::character_tissue(base);
    Body b = base;
    const tissue::JiggleRig rig = tissue::rig_jiggle(b, ct);
    std::vector<MotionClip> clips = read_clips(b, mannequin_glb(), 60.0f, std::vector<std::string_view>{"Run"});
    REQUIRE(clips.size() == 1);
    const tissue::JiggleBake bk = tissue::bake_jiggle(b, ct, rig, clips[0]);
    MESSAGE("male run: " << rig.joints.size() << " joints, travel " << bk.travel_mm << " mm, fit " << bk.fit_rms_mm << " mm");
    CHECK(anatomy::validate(b).empty());
    CHECK(bk.travel_mm < 30.0f);
}

TEST_CASE("Tissue: a face clip stays a layer through the jiggle bake and export (ADR-1752)") {
    const Body base = preset("average_female");
    const tissue::CharacterTissue ct = tissue::character_tissue(base);
    Body b = base;
    const tissue::JiggleRig rig = tissue::rig_jiggle(b, ct);
    REQUIRE(!rig.joints.empty());
    std::vector<MotionClip> clips = read_clips(b, mannequin_glb(), 30.0f, std::vector<std::string_view>{"Walk", "Face_Blink"});
    REQUIRE(clips.size() == 2);
    const auto keyed = [](const MotionClip& c) { return std::count(c.keyed.begin(), c.keyed.end(), std::uint8_t(1)); };
    REQUIRE(clips[1].keyed.size() == b.joints.size());
    const auto face_keys = keyed(clips[1]), walk_keys = keyed(clips[0]);
    CHECK(face_keys == 1);
    CHECK(walk_keys < std::ptrdiff_t(b.joints.size()) - std::ptrdiff_t(rig.joints.size()));
    for (MotionClip& c : clips) (void)tissue::bake_jiggle(b, ct, rig, c);
    CHECK(keyed(clips[1]) == face_keys);                                       // still only the face joint
    CHECK(keyed(clips[0]) == walk_keys + std::ptrdiff_t(rig.joints.size())); // plus the jiggle joints
    const std::vector<MotionClip> back = read_clips(b, write_glb(b, "layer", {}, {0.6f, 0.6f, 0.6f}, false, {}, false, {}, clips));
    REQUIRE(back.size() == 2);
    CHECK(keyed(back[1]) == face_keys);
    CHECK(keyed(back[0]) == walk_keys + std::ptrdiff_t(rig.joints.size()));
    CHECK(back[0].keyed[std::size_t(joint(b, "Breast.L"))] == 1);
}
