// SPDX-License-Identifier: Apache-2.0
// MIMIC Capture (ADR-0623): BVH and ARKit face tracks retargeted onto generated bodies.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <ostream>
#include <span>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Quat;
using math::Vec3;

namespace {

// RGB MoCap's 22-joint body layout (mocap/export.py: Mixamo names, SMPL-X order), in a T-pose
// facing +Z with the character's left on +X, positions in metres.
struct SrcJoint {
    const char* name;
    int parent;
    Vec3 pos;
};
const SrcJoint kSrc[] = {
    {"Hips", -1, {0, 0.95f, 0}},          {"LeftUpLeg", 0, {0.09f, 0.87f, 0}},   {"RightUpLeg", 0, {-0.09f, 0.87f, 0}},
    {"Spine", 0, {0, 1.05f, 0}},          {"LeftLeg", 1, {0.10f, 0.48f, 0}},     {"RightLeg", 2, {-0.10f, 0.48f, 0}},
    {"Spine1", 3, {0, 1.18f, 0}},         {"LeftFoot", 4, {0.10f, 0.08f, -0.02f}}, {"RightFoot", 5, {-0.10f, 0.08f, -0.02f}},
    {"Spine2", 6, {0, 1.30f, 0}},         {"LeftToeBase", 7, {0.10f, 0.02f, 0.12f}}, {"RightToeBase", 8, {-0.10f, 0.02f, 0.12f}},
    {"Neck", 9, {0, 1.52f, 0}},           {"LeftShoulder", 9, {0.07f, 1.45f, 0}}, {"RightShoulder", 9, {-0.07f, 1.45f, 0}},
    {"Head", 12, {0, 1.62f, 0.02f}},      {"LeftArm", 13, {0.17f, 1.45f, 0}},    {"RightArm", 14, {-0.17f, 1.45f, 0}},
    {"LeftForeArm", 16, {0.44f, 1.45f, 0}}, {"RightForeArm", 17, {-0.44f, 1.45f, 0}}, {"LeftHand", 18, {0.70f, 1.45f, 0}},
    {"RightHand", 19, {-0.70f, 1.45f, 0}},
};
constexpr int kSrcCount = int(sizeof kSrc / sizeof kSrc[0]);

// One frame: root position (m) and per-joint Z, X, Y degrees (the channel order RGB MoCap writes).
struct Frame {
    Vec3 root{0, 0.95f, 0};
    std::vector<Vec3> zxy = std::vector<Vec3>(kSrcCount);
};

// A BVH written the way RGB MoCap's export does: centimetres, depth-first, ZXY channels.
std::string make_bvh(const std::vector<Frame>& frames, std::string_view prefix = {}, double fps = 30) {
    std::string out = "HIERARCHY\n";
    std::vector<int> order;
    const auto visit = [&](auto&& self, int j, int depth) -> void {
        const std::string pad(std::size_t(depth) * 2, ' ');
        order.push_back(j);
        out += pad + (kSrc[j].parent < 0 ? "ROOT " : "JOINT ") + std::string(prefix) + kSrc[j].name + "\n" + pad + "{\n";
        const Vec3 o = kSrc[j].parent < 0 ? Vec3{} : (kSrc[j].pos - kSrc[kSrc[j].parent].pos) * 100.0f;
        out += std::format("{}  OFFSET {:.6f} {:.6f} {:.6f}\n", pad, o.x, o.y, o.z);
        out += pad + (kSrc[j].parent < 0 ? "  CHANNELS 6 Xposition Yposition Zposition Zrotation Xrotation Yrotation\n"
                                         : "  CHANNELS 3 Zrotation Xrotation Yrotation\n");
        bool child = false;
        for (int c = 0; c < kSrcCount; ++c)
            if (kSrc[c].parent == j) {
                self(self, c, depth + 1);
                child = true;
            }
        if (!child) out += pad + "  End Site\n" + pad + "  {\n" + pad + "    OFFSET 0 0 0\n" + pad + "  }\n";
        out += pad + "}\n";
    };
    visit(visit, 0, 0);
    out += std::format("MOTION\nFrames: {}\nFrame Time: {:.10f}\n", frames.size(), 1.0 / fps);
    for (const Frame& f : frames) {
        out += std::format("{:.6f} {:.6f} {:.6f}", f.root.x * 100, f.root.y * 100, f.root.z * 100);
        for (const int j : order) out += std::format(" {:.6f} {:.6f} {:.6f}", f.zxy[std::size_t(j)].x, f.zxy[std::size_t(j)].y, f.zxy[std::size_t(j)].z);
        out += "\n";
    }
    return out;
}

int joint(const Body& b, std::string_view name) {
    for (std::size_t i = 0; i < b.joints.size(); ++i)
        if (b.joints[i].name == name) return int(i);
    return -1;
}
float angle_deg(Vec3 a, Vec3 b) {
    const float c = math::dot(math::normalize(a), math::normalize(b));
    return std::acos(std::clamp(c, -1.0f, 1.0f)) * 57.29578f;
}
Vec3 bone(const Pose& p, const Body& b, std::string_view from, std::string_view to) {
    return p.world_position[std::size_t(joint(b, to))] - p.world_position[std::size_t(joint(b, from))];
}
std::vector<Quat> world_rotations(const Body& b, const Pose& p) {
    std::vector<Quat> w(b.joints.size());
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        w[j] = b.joints[j].parent < 0 ? p.rotation[j] : w[std::size_t(b.joints[j].parent)] * p.rotation[j];
    return w;
}
// Largest component difference of two rotations (sign-aligned); exact comparisons.
float quat_diff(Quat a, Quat b) {
    const float s = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -1.0f : 1.0f;
    return std::max({std::fabs(a.x - s * b.x), std::fabs(a.y - s * b.y), std::fabs(a.z - s * b.z), std::fabs(a.w - s * b.w)});
}
float quat_angle_deg(Quat a, Quat b) {
    const float d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * std::acos(std::clamp(d, 0.0f, 1.0f)) * 57.29578f;
}

std::vector<Frame> test_frames() {
    std::vector<Frame> f(4);
    // 1: both arms down at the sides (Z turns the T-pose arms onto -Y).
    f[1].zxy[16] = {-90, 0, 0};
    f[1].zxy[17] = {90, 0, 0};
    // 2: a step: the root 1 m forward and the left thigh 45 degrees forward.
    f[2].root = {0, 0.95f, 1.0f};
    f[2].zxy[1] = {0, -45, 0};
    // 3: the torso turned 30 degrees left about +Y at the lower spine.
    f[3].zxy[3] = {0, 0, 30};
    return f;
}

json::Value glb_json(const std::vector<std::uint8_t>& glb) {
    std::uint32_t jl = 0;
    std::memcpy(&jl, glb.data() + 12, 4);
    return json::parse(std::string_view(reinterpret_cast<const char*>(glb.data() + 20), jl)).value();
}

} // namespace

TEST_CASE("Capture: BVH files parse, and malformed ones report why") {
    const std::string text = make_bvh(test_frames());
    const capture::BvhResult r = capture::parse_bvh(text);
    REQUIRE(r.bvh);
    CHECK(r.error.empty());
    CHECK(r.bvh->joints.size() == std::size_t(kSrcCount));
    CHECK(r.bvh->channel_count == 6 + 3 * (kSrcCount - 1));
    CHECK(r.bvh->frames == 4);
    CHECK(r.bvh->frame_time == doctest::Approx(1.0 / 30.0));
    CHECK(r.bvh->joints[0].name == "Hips");
    CHECK(r.bvh->joints[1].parent == 0);
    // Frame 1 rotates LeftArm by -90 degrees about Z.
    std::vector<Quat> rot;
    std::vector<Vec3> tr;
    capture::evaluate_bvh(*r.bvh, 1, rot, tr);
    int left_arm = -1;
    for (std::size_t j = 0; j < r.bvh->joints.size(); ++j)
        if (r.bvh->joints[j].name == "LeftArm") left_arm = int(j);
    REQUIRE(left_arm >= 0);
    const Vec3 down = rot[std::size_t(left_arm)].rotate({1, 0, 0});
    CHECK(down.y == doctest::Approx(-1.0f).epsilon(1e-4));
    CHECK(tr[0].y == doctest::Approx(95.0f).epsilon(1e-4));

    CHECK_FALSE(capture::parse_bvh("hello").bvh);
    CHECK_FALSE(capture::parse_bvh("HIERARCHY\nROOT Hips\n{\nOFFSET 0 0\n").bvh);
    const auto bad_channel = capture::parse_bvh("HIERARCHY\nROOT Hips\n{\nOFFSET 0 0 0\nCHANNELS 1 Wrotation\n}\nMOTION\nFrames: 1\nFrame Time: 0.1\n0\n");
    CHECK_FALSE(bad_channel.bvh);
    CHECK(bad_channel.error.find("Wrotation") != std::string::npos);
    const auto short_motion = capture::parse_bvh(make_bvh(test_frames()).substr(0, text.size() - 40));
    CHECK_FALSE(short_motion.bvh);
    CHECK(short_motion.error.find("frame") != std::string::npos);
    // A tiny file claiming 30 million frames is rejected before its values are allocated (ADR-1416).
    const auto huge = capture::parse_bvh("HIERARCHY\nROOT Hips\n{\nOFFSET 0 0 0\nCHANNELS 6 Xposition Yposition Zposition "
                                         "Zrotation Xrotation Yrotation\n}\nMOTION\nFrames: 30000000\nFrame Time: 0.1\n0 0 0 0 0 0\n");
    CHECK_FALSE(huge.bvh);
    CHECK(huge.error.find("truncated") != std::string::npos);
    // Exactly enough single-character values still parse.
    const auto exact = capture::parse_bvh("HIERARCHY\nROOT Hips\n{\nOFFSET 0 0 0\nCHANNELS 1 Xposition\n}\nMOTION\nFrames: 2\nFrame Time: 0.1\n1 2");
    REQUIRE_MESSAGE(exact.bvh, exact.error);
    CHECK(exact.bvh->values.size() == 2);
}

TEST_CASE("Capture: retargeting a motion with a huge frame time stays bounded (ADR-1418)") {
    const Body b = mimic::generate();
    const auto bvh = [](const char* frame_time) {
        return capture::parse_bvh(std::string("HIERARCHY\nROOT Hips\n{\nOFFSET 0 0 0\nCHANNELS 6 Xposition Yposition Zposition "
                                              "Zrotation Xrotation Yrotation\n}\nMOTION\nFrames: 3\nFrame Time: ") +
                                  frame_time + "\n0 0 0 0 0 0\n0 0 0 0 0 90\n0 0 0 0 0 0\n");
    };
    // 200 000 s at 30 fps would be 6 million frames of every joint: resampled to fit instead.
    const auto slow = bvh("100000");
    REQUIRE_MESSAGE(slow.bvh, slow.error);
    capture::RetargetOptions o;
    o.fps = 30;
    capture::RetargetReport rep;
    const capture::Clip clip = capture::retarget(b, *slow.bvh, o, &rep);
    const std::size_t limit = std::clamp<std::size_t>((std::size_t{1} << 26) / b.joints.size(), 2, std::size_t{1} << 20);
    CHECK(clip.frames() == limit);
    REQUIRE(!clip.times.empty());
    CHECK(clip.times.back() == doctest::Approx(200000.0f));
    CHECK(rep.warning.find("resampled") != std::string::npos);
    // A duration past the float range is refused rather than cast.
    const auto absurd = bvh("1e300");
    REQUIRE_MESSAGE(absurd.bvh, absurd.error);
    const capture::Clip none = capture::retarget(b, *absurd.bvh, {}, &rep);
    CHECK(none.frames() == 0);
    CHECK(rep.warning.find("out of range") != std::string::npos);
}

TEST_CASE("Capture: a T-pose BVH drives a MIMIC body's limbs, spine and root") {
    const Body b = mimic::generate();
    const capture::BvhResult r = capture::parse_bvh(make_bvh(test_frames()));
    REQUIRE(r.bvh);
    capture::RetargetReport rep;
    const capture::Clip clip = capture::retarget(b, *r.bvh, {}, &rep);
    REQUIRE(clip.frames() == 4);
    CHECK(rep.unit_scale == doctest::Approx(0.01f));
    // 21 of 22: the body has Spine and Chest, the source three spine joints; the middle one
    // reaches the chest through its world rotation.
    CHECK(rep.mapped.size() == std::size_t(kSrcCount - 1));
    REQUIRE(rep.unused.size() == 1);
    CHECK(rep.unused[0] == "Spine1");
    CHECK(rep.warning.empty());
    MESSAGE("root scale " << rep.root_scale);
    CHECK(rep.root_scale > 0.7f);
    CHECK(rep.root_scale < 1.4f);

    // Frame 0: the source's T-pose arms are copied, not the body's A-pose.
    const Pose p0 = capture::pose_at(b, clip, 0);
    CHECK(angle_deg(bone(p0, b, "UpperArm.L", "LowerArm.L"), {1, 0, 0}) < 1.5f);
    CHECK(angle_deg(bone(p0, b, "UpperArm.R", "LowerArm.R"), {-1, 0, 0}) < 1.5f);
    CHECK(angle_deg(bone(p0, b, "LowerArm.L", "Hand.L"), {1, 0, 0}) < 1.5f);
    const Vec3 src_thigh = kSrc[4].pos - kSrc[1].pos;
    CHECK(angle_deg(bone(p0, b, "UpperLeg.L", "LowerLeg.L"), src_thigh) < 1.5f);
    // Spine copies the source's rotation away from rest, so at rest the body keeps its posture.
    const std::vector<Quat> w0 = world_rotations(b, p0);
    CHECK(quat_angle_deg(w0[std::size_t(joint(b, "Chest"))], b.joints[std::size_t(joint(b, "Chest"))].world_rotation) < 0.1f);
    CHECK(quat_angle_deg(w0[std::size_t(joint(b, "Head"))], b.joints[std::size_t(joint(b, "Head"))].world_rotation) < 0.1f);

    // Frame 1: arms down.
    const Pose p1 = capture::pose_at(b, clip, 1);
    CHECK(angle_deg(bone(p1, b, "UpperArm.L", "LowerArm.L"), {0, -1, 0}) < 1.5f);
    CHECK(angle_deg(bone(p1, b, "UpperArm.R", "LowerArm.R"), {0, -1, 0}) < 1.5f);

    // Frame 2: the thigh swings forward 45 degrees and the root travels 1 m times the leg ratio.
    const Pose p2 = capture::pose_at(b, clip, 2);
    const Vec3 fwd = Quat::axis_angle({1, 0, 0}, -45.0f * 3.14159265f / 180.0f).rotate(src_thigh);
    CHECK(angle_deg(bone(p2, b, "UpperLeg.L", "LowerLeg.L"), fwd) < 1.5f);
    const int hips = joint(b, "Hips");
    CHECK(p2.world_position[std::size_t(hips)].z - p0.world_position[std::size_t(hips)].z == doctest::Approx(rep.root_scale).epsilon(1e-3));

    // Frame 3: the chest turns 30 degrees about +Y with the source's spine.
    const Pose p3 = capture::pose_at(b, clip, 3);
    const std::vector<Quat> w3 = world_rotations(b, p3);
    const std::size_t chest = std::size_t(joint(b, "Chest"));
    const Quat delta = math::normalize(w3[chest] * b.joints[chest].world_rotation.conjugate());
    CHECK(quat_angle_deg(delta, Quat::axis_angle({0, 1, 0}, 30.0f * 3.14159265f / 180.0f)) < 0.5f);

    // Grounded: the lowest foot joint over the clip is at the body's rest foot height.
    float rest_low = 1e9f, clip_low = 1e9f;
    for (const char* n : {"Foot.L", "Foot.R", "Toe.L", "Toe.R"}) rest_low = std::min(rest_low, b.joints[std::size_t(joint(b, n))].world_position.y);
    for (std::size_t f = 0; f < clip.frames(); ++f) {
        const Pose p = capture::pose_at(b, clip, f);
        for (const char* n : {"Foot.L", "Foot.R", "Toe.L", "Toe.R"}) clip_low = std::min(clip_low, p.world_position[std::size_t(joint(b, n))].y);
    }
    CHECK(clip_low == doctest::Approx(rest_low).epsilon(1e-4));

    // Every frame skins to finite positions within the body's reach.
    std::vector<Vec3> pos, nrm;
    for (std::size_t f = 0; f < clip.frames(); ++f) {
        skin(b, capture::pose_at(b, clip, f), pos, nrm);
        bool finite = true;
        float top = -1e9f, low = 1e9f;
        for (const Vec3& v : pos) {
            finite = finite && std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
            top = std::max(top, v.y);
            low = std::min(low, v.y);
        }
        CHECK(finite);
        CHECK(top - low < b.height_m * 1.1f);
        CHECK(low > -0.05f);
    }

    // In place keeps the root over its rest spot.
    capture::RetargetOptions in_place;
    in_place.in_place = true;
    const capture::Clip still = capture::retarget(b, *r.bvh, in_place);
    CHECK(capture::pose_at(b, still, 2).world_position[std::size_t(hips)].z == doctest::Approx(b.joints[std::size_t(hips)].world_position.z));
    // Resampling to 60 fps doubles the keys (less one) and interpolates the arm halfway.
    capture::RetargetOptions sixty;
    sixty.fps = 60;
    const capture::Clip fine = capture::retarget(b, *r.bvh, sixty);
    CHECK(fine.frames() == 7);
    CHECK(angle_deg(bone(capture::pose_at(b, fine, 1), b, "UpperArm.L", "LowerArm.L"), {1, -1, 0}) < 2.0f);
}

TEST_CASE("Capture: Mixamo, SMPL and Unreal joint names map onto the starter layout") {
    const Body b = mimic::generate();
    const capture::BvhResult mixamo = capture::parse_bvh(make_bvh(test_frames(), "mixamorig:"));
    REQUIRE(mixamo.bvh);
    capture::RetargetReport rep;
    const capture::Clip a = capture::retarget(b, *mixamo.bvh, {}, &rep);
    CHECK(rep.mapped.size() == std::size_t(kSrcCount - 1));
    const capture::Clip ref = capture::retarget(b, *capture::parse_bvh(make_bvh(test_frames())).bvh);
    REQUIRE(a.rotations.size() == ref.rotations.size());
    float worst = 0;
    for (std::size_t i = 0; i < a.rotations.size(); ++i) worst = std::max(worst, quat_diff(a.rotations[i], ref.rotations[i]));
    CHECK(worst < 1e-5f);

    // SMPL-style names: spine1..3, left_collar, left_shoulder (the upper arm), left_foot (the toe).
    std::string smpl = make_bvh(test_frames());
    const std::pair<const char*, const char*> renames[] = {
        {"LeftUpLeg", "left_hip"}, {"RightUpLeg", "right_hip"}, {"Spine2", "spine3"}, {"Spine1", "spine2"}, {"Spine", "spine1"},
        {"LeftLeg", "left_knee"}, {"RightLeg", "right_knee"}, {"LeftFoot", "left_ankle"}, {"RightFoot", "right_ankle"},
        {"LeftToeBase", "left_foot"}, {"RightToeBase", "right_foot"}, {"Neck", "neck"}, {"LeftShoulder", "left_collar"},
        {"RightShoulder", "right_collar"}, {"Head", "head"}, {"LeftArm", "left_shoulder"}, {"RightArm", "right_shoulder"},
        {"LeftForeArm", "left_elbow"}, {"RightForeArm", "right_elbow"}, {"LeftHand", "left_wrist"}, {"RightHand", "right_wrist"},
        {"Hips", "pelvis"}};
    // Joint names sit at line ends; rename whole names only.
    for (const auto& [from, to] : renames) {
        const std::string f = std::string(from), t = std::string(to);
        for (const std::string kind : {"JOINT ", "ROOT "}) {
            std::string needle = kind + f, repl = kind + t;
            if (!needle.ends_with(' ')) needle += "\n", repl += "\n";
            std::size_t at = 0;
            while ((at = smpl.find(needle, at)) != std::string::npos) {
                smpl.replace(at, needle.size(), repl);
                at += repl.size();
            }
        }
    }
    const capture::BvhResult s = capture::parse_bvh(smpl);
    REQUIRE(s.bvh);
    const capture::Clip c = capture::retarget(b, *s.bvh, {}, &rep);
    CHECK(rep.mapped.size() == std::size_t(kSrcCount - 1));
    REQUIRE(rep.unused.size() == 1);
    CHECK(rep.unused[0] == "spine2");
    REQUIRE(c.rotations.size() == ref.rotations.size());
    worst = 0;
    for (std::size_t i = 0; i < c.rotations.size(); ++i) worst = std::max(worst, quat_diff(c.rotations[i], ref.rotations[i]));
    CHECK(worst < 1e-5f);
}

TEST_CASE("Capture: Live Link Face CSV and RGB MoCap face TXT become ARKit weights") {
    const auto names = expression_names();
    const auto index = [&](std::string_view n) {
        return std::size_t(std::find(names.begin(), names.end(), n) - names.begin());
    };
    // Live Link Face: capitalised names, HH:MM:SS:FF.sub timecodes (60 fps here), head rotations.
    const std::string csv =
        "Timecode,BlendShapeCount,EyeBlinkLeft,JawOpen,MouthSmileLeft,HeadYaw\n"
        "10:00:00:58.000,61,0.1,0.0,0.2,0\n"
        "10:00:00:59.000,61,0.3,0.5,0.2,0\n"
        "10:00:01:00.000,61,0.5,1.0,0.2,0\n";
    const capture::FaceResult lf = capture::parse_face(csv);
    REQUIRE(lf.track);
    CHECK(lf.track->format == "live_link_csv");
    CHECK(lf.track->matched == 3);
    REQUIRE(lf.track->times.size() == 3);
    CHECK(lf.track->times[1] == doctest::Approx(1.0 / 60.0).epsilon(1e-3));
    CHECK(lf.track->times[2] == doctest::Approx(2.0 / 60.0).epsilon(1e-3));
    const std::size_t E = names.size();
    CHECK(lf.track->weights[2 * E + index("jawOpen")] == doctest::Approx(1.0f));
    CHECK(lf.track->weights[1 * E + index("eyeBlinkLeft")] == doctest::Approx(0.3f));
    CHECK(lf.track->present[index("mouthSmileLeft")]);
    CHECK_FALSE(lf.track->present[index("browInnerUp")]);

    // RGB MoCap TXT: comments, tabs, seconds, and empty cells for frames without a face.
    const std::string txt =
        "# rgbmocap_face_v1\n# channels=ARKit52; tongueOut=unsupported_zero\n"
        "export_frame\texport_seconds\tsource_frame\tsource_seconds\tstate\tlast_detected_source_frame\tjawOpen\tbrowInnerUp\n"
        "0\t0.000000000\t\t\tmissing\t\t\t\n"
        "1\t0.033333333\t1\t0.03\ttracked\t1\t0.4000000\t0.1000000\n"
        "2\t0.066666667\t2\t0.06\tmissing\t\t\t\n"
        "3\t0.100000000\t3\t0.10\ttracked\t3\t0.8000000\t0.3000000\n";
    const capture::FaceResult rf = capture::parse_face(txt);
    REQUIRE(rf.track);
    CHECK(rf.track->format == "rgbmocap_face_v1");
    REQUIRE(rf.track->times.size() == 4);
    CHECK(rf.track->weights[0 * E + index("jawOpen")] == doctest::Approx(0.4f)); // before the first face: the first value
    CHECK(rf.track->weights[2 * E + index("jawOpen")] == doctest::Approx(0.4f)); // a missed face holds
    CHECK(rf.track->weights[3 * E + index("browInnerUp")] == doctest::Approx(0.3f));

    CHECK_FALSE(capture::parse_face("a,b\n1,2\n").track);
    CHECK_FALSE(capture::parse_face("").track);

    // Face-only clip: the track's own timeline; with a body clip: resampled onto its keys.
    capture::Clip face_only;
    capture::add_face(face_only, *rf.track);
    CHECK(face_only.frames() == 4);
    CHECK(capture::face_at(face_only, 3)[index("jawOpen")] == doctest::Approx(0.8f));
    capture::Clip timed;
    timed.times = {0.0f, 0.05f, 0.2f};
    capture::add_face(timed, *rf.track);
    CHECK(capture::face_at(timed, 1)[index("jawOpen")] == doctest::Approx(0.4f)); // between two held rows
    CHECK(capture::face_at(timed, 2)[index("jawOpen")] == doctest::Approx(0.8f)); // past the end holds
    timed.times = {0.083333333f};
    capture::add_face(timed, *rf.track);
    CHECK(capture::face_at(timed, 0)[index("jawOpen")] == doctest::Approx(0.6f).epsilon(1e-3));
}

TEST_CASE("Capture: a captured performance exports as a glTF animation with face weights") {
    Body b = mimic::generate();
    const capture::BvhResult r = capture::parse_bvh(make_bvh(test_frames()));
    REQUIRE(r.bvh);
    capture::Clip clip = capture::retarget(b, *r.bvh);
    clip.name = "Capture_Test";
    const capture::FaceResult face = capture::parse_face(
        "time,jawOpen,eyeBlinkLeft\n0,0,0\n0.1,1,0.5\n");
    REQUIRE(face.track);
    capture::add_face(clip, *face.track);
    REQUIRE(clip.face_weights.size() == clip.frames() * expression_names().size());
    const std::vector<capture::Clip> clips{clip};
    const auto glb = write_glb(b, "Captured", {}, {0.8f, 0.66f, 0.56f}, true, {}, true, {}, clips);
    // GAMUT_CAPTURE_GLB=path keeps the file for the Khronos glTF Validator.
    if (const char* keep = std::getenv("GAMUT_CAPTURE_GLB"))
        if (std::FILE* f = std::fopen(keep, "wb")) {
            std::fwrite(glb.data(), 1, glb.size(), f);
            std::fclose(f);
        }
    const json::Value doc = glb_json(glb);
    const json::Value* anim = nullptr;
    for (const json::Value& a : doc.find("animations")->as_array())
        if (a.find("name")->as_string() == "Capture_Test") anim = &a;
    REQUIRE(anim);
    std::size_t rotations = 0, translations = 0, weights = 0;
    const std::size_t targets = doc.find("meshes")->as_array()[0].find("extras")->find("targetNames")->as_array().size();
    for (const json::Value& ch : anim->find("channels")->as_array()) {
        const std::string path = ch.find("target")->find("path")->as_string();
        const json::Value& smp = anim->find("samplers")->as_array()[std::size_t(ch.find("sampler")->as_number())];
        const json::Value& in = doc.find("accessors")->as_array()[std::size_t(smp.find("input")->as_number())];
        const json::Value& out = doc.find("accessors")->as_array()[std::size_t(smp.find("output")->as_number())];
        CHECK(in.find("count")->as_number() == double(clip.frames()));
        if (path == "rotation") {
            ++rotations;
            CHECK(out.find("count")->as_number() == double(clip.frames()));
        } else if (path == "translation") {
            ++translations;
        } else if (path == "weights") {
            ++weights;
            CHECK(out.find("count")->as_number() == double(clip.frames() * targets));
        }
    }
    CHECK(rotations == b.joints.size());
    CHECK(translations == 1);
    CHECK(weights == 1 + b.lods.size());
    // Without face shapes the face channel is dropped, the joints stay.
    const auto plain = write_glb(b, "Captured", {}, {0.8f, 0.66f, 0.56f}, false, {}, false, {}, clips);
    const json::Value pdoc = glb_json(plain);
    REQUIRE(pdoc.find("animations"));
    CHECK(pdoc.find("animations")->as_array().size() == 1);
    for (const json::Value& ch : pdoc.find("animations")->as_array()[0].find("channels")->as_array())
        CHECK(ch.find("target")->find("path")->as_string() != "weights");
}

TEST_CASE("Capture: the mannequin shares the layout and takes the same clip") {
    const Body m = generate(BodyParams{});
    const capture::BvhResult r = capture::parse_bvh(make_bvh(test_frames()));
    REQUIRE(r.bvh);
    const capture::Clip clip = capture::retarget(m, *r.bvh);
    REQUIRE(clip.frames() == 4);
    const Pose p1 = capture::pose_at(m, clip, 1);
    CHECK(angle_deg(bone(p1, m, "UpperArm.L", "LowerArm.L"), {0, -1, 0}) < 1.5f);
}

// ---- FBX (ADR-1140) -------------------------------------------------------------------------

namespace {

// The same skeleton and frames as make_bvh(), as an ASCII FBX 7.4 the way DCC tools write a
// take: Y-up, centimetres, LimbNode models under an "Armature" null with Lcl Scaling 0.5 (all
// translations doubled to compensate), YXZ rotation order (BVH ZXY channels), one curve per
// animated channel keyed at every frame.
std::string make_fbx(const std::vector<Frame>& frames, double fps = 30) {
    constexpr long long kTicks = 46186158000LL;
    constexpr float kScale = 0.5f;
    std::string objects, conns;
    long long next_id = 1000;
    const auto key_times = [&] {
        std::string s;
        for (std::size_t f = 0; f < frames.size(); ++f)
            s += std::format("{}{}", f ? "," : "", (long long)std::llround(double(f) / fps * double(kTicks)));
        return s;
    }();
    const long long stack = next_id++, layer = next_id++;
    const auto curve = [&](long long owner, const char* channel, const std::vector<float>& v) {
        const long long id = next_id++;
        std::string vals;
        for (std::size_t i = 0; i < v.size(); ++i) vals += std::format("{}{:.6f}", i ? "," : "", v[i]);
        objects += std::format("\tAnimationCurve: {}, \"AnimCurve::\", \"\" {{\n\t\tDefault: 0\n\t\tKeyVer: 4009\n"
                               "\t\tKeyTime: *{} {{\n\t\t\ta: {}\n\t\t}}\n\t\tKeyValueFloat: *{} {{\n\t\t\ta: {}\n\t\t}}\n"
                               "\t\tKeyAttrFlags: *1 {{\n\t\t\ta: 4\n\t\t}}\n\t\tKeyAttrDataFloat: *4 {{\n\t\t\ta: 0,0,0,0\n\t\t}}\n"
                               "\t\tKeyAttrRefCount: *1 {{\n\t\t\ta: {}\n\t\t}}\n\t}}\n",
                               id, v.size(), key_times, v.size(), vals, v.size());
        conns += std::format("\tC: \"OP\",{},{}, \"{}\"\n", id, owner, channel);
    };
    const auto curve_node = [&](long long model, const char* prop, const char* tag, Vec3 v0,
                                const std::vector<Vec3>& keys) {
        const long long id = next_id++;
        objects += std::format("\tAnimationCurveNode: {}, \"AnimCurveNode::{}\", \"\" {{\n\t\tProperties70:  {{\n"
                               "\t\t\tP: \"d|X\", \"Number\", \"\", \"A\",{:.6f}\n\t\t\tP: \"d|Y\", \"Number\", \"\", \"A\",{:.6f}\n"
                               "\t\t\tP: \"d|Z\", \"Number\", \"\", \"A\",{:.6f}\n\t\t}}\n\t}}\n",
                               id, tag, v0.x, v0.y, v0.z);
        conns += std::format("\tC: \"OO\",{},{}\n\tC: \"OP\",{},{}, \"{}\"\n", id, layer, id, model, prop);
        std::vector<float> x, y, z;
        for (const Vec3& k : keys) {
            x.push_back(k.x);
            y.push_back(k.y);
            z.push_back(k.z);
        }
        curve(id, "d|X", x);
        curve(id, "d|Y", y);
        curve(id, "d|Z", z);
    };
    const long long armature = next_id++;
    objects += std::format("\tModel: {}, \"Model::Armature\", \"Null\" {{\n\t\tVersion: 232\n\t\tProperties70:  {{\n"
                           "\t\t\tP: \"Lcl Scaling\", \"Lcl Scaling\", \"\", \"A\",{},{},{}\n\t\t}}\n\t}}\n",
                           armature, kScale, kScale, kScale);
    conns += std::format("\tC: \"OO\",{},0\n", armature);
    std::vector<long long> model(kSrcCount);
    for (int j = 0; j < kSrcCount; ++j) {
        model[std::size_t(j)] = next_id++;
        const long long attr = next_id++;
        const Vec3 o = (kSrc[j].parent < 0 ? kSrc[j].pos : kSrc[j].pos - kSrc[kSrc[j].parent].pos) * (100.0f / kScale);
        objects += std::format("\tNodeAttribute: {}, \"NodeAttribute::{}\", \"LimbNode\" {{\n\t\tTypeFlags: \"Skeleton\"\n\t}}\n",
                               attr, kSrc[j].name);
        objects += std::format("\tModel: {}, \"Model::{}\", \"LimbNode\" {{\n\t\tVersion: 232\n\t\tProperties70:  {{\n"
                               "\t\t\tP: \"RotationOrder\", \"enum\", \"\", \"\",3\n"
                               "\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",{:.6f},{:.6f},{:.6f}\n\t\t}}\n\t}}\n",
                               model[std::size_t(j)], kSrc[j].name, o.x, o.y, o.z);
        conns += std::format("\tC: \"OO\",{},{}\n\tC: \"OO\",{},{}\n", attr, model[std::size_t(j)], model[std::size_t(j)],
                             kSrc[j].parent < 0 ? armature : model[std::size_t(kSrc[j].parent)]);
        std::vector<Vec3> rot;
        for (const Frame& f : frames) rot.push_back({f.zxy[std::size_t(j)].y, f.zxy[std::size_t(j)].z, f.zxy[std::size_t(j)].x});
        curve_node(model[std::size_t(j)], "Lcl Rotation", "R", {}, rot);
        if (kSrc[j].parent < 0) {
            std::vector<Vec3> pos;
            for (const Frame& f : frames) pos.push_back(f.root * (100.0f / kScale));
            curve_node(model[std::size_t(j)], "Lcl Translation", "T", o, pos);
        }
    }
    const long long stop = std::llround(double(frames.size() - 1) / fps * double(kTicks));
    std::string out = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXHeaderVersion: 1003\n\tFBXVersion: 7400\n}\n"
                      "GlobalSettings:  {\n\tVersion: 1000\n\tProperties70:  {\n"
                      "\t\tP: \"UpAxis\", \"int\", \"Integer\", \"\",1\n\t\tP: \"UpAxisSign\", \"int\", \"Integer\", \"\",1\n"
                      "\t\tP: \"FrontAxis\", \"int\", \"Integer\", \"\",2\n\t\tP: \"FrontAxisSign\", \"int\", \"Integer\", \"\",1\n"
                      "\t\tP: \"CoordAxis\", \"int\", \"Integer\", \"\",0\n\t\tP: \"CoordAxisSign\", \"int\", \"Integer\", \"\",1\n"
                      "\t\tP: \"UnitScaleFactor\", \"double\", \"Number\", \"\",1\n"
                      "\t\tP: \"TimeMode\", \"enum\", \"\", \"\",14\n"
                      + std::format("\t\tP: \"CustomFrameRate\", \"double\", \"Number\", \"\",{}\n\t}}\n}}\n", fps);
    out += std::format("Objects:  {{\n\tAnimationStack: {}, \"AnimStack::Take 001\", \"\" {{\n\t\tProperties70:  {{\n"
                       "\t\t\tP: \"LocalStart\", \"KTime\", \"Time\", \"\",0\n\t\t\tP: \"LocalStop\", \"KTime\", \"Time\", \"\",{}\n"
                       "\t\t\tP: \"ReferenceStart\", \"KTime\", \"Time\", \"\",0\n\t\t\tP: \"ReferenceStop\", \"KTime\", \"Time\", \"\",{}\n"
                       "\t\t}}\n\t}}\n\tAnimationLayer: {}, \"AnimLayer::BaseLayer\", \"\" {{\n\t}}\n",
                       stack, stop, stop, layer);
    out += objects + "}\nConnections:  {\n" + std::format("\tC: \"OO\",{},{}\n", layer, stack) + conns + "}\n";
    return out;
}

std::span<const std::uint8_t> bytes_of(const std::string& s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

// World positions of every joint of a parsed source at one frame, metres when `scale` converts.
std::vector<Vec3> source_world(const capture::Bvh& b, std::uint32_t frame, float scale) {
    std::vector<Quat> lr, wr(b.joints.size());
    std::vector<Vec3> lt, wt(b.joints.size());
    capture::evaluate_bvh(b, frame, lr, lt);
    for (std::size_t j = 0; j < b.joints.size(); ++j) {
        const int p = b.joints[j].parent;
        wr[j] = p < 0 ? lr[j] : wr[std::size_t(p)] * lr[j];
        wt[j] = p < 0 ? lt[j] * scale : wt[std::size_t(p)] + wr[std::size_t(p)].rotate(lt[j] * scale);
    }
    return wt;
}

int source_joint(const capture::Bvh& b, std::string_view name) {
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == name) return int(j);
    return -1;
}

} // namespace

TEST_CASE("Capture: zxy_degrees inverts BVH ZXY channels") {
    std::srand(7);
    for (int i = 0; i < 200; ++i) {
        const auto r = [] { return float(std::rand()) / float(RAND_MAX) * 340.0f - 170.0f; };
        const Vec3 e{r(), r() * 0.5f, r()};
        const Quat q = Quat::axis_angle({0, 0, 1}, e.x * 0.0174532925f) * Quat::axis_angle({1, 0, 0}, e.y * 0.0174532925f) *
                       Quat::axis_angle({0, 1, 0}, e.z * 0.0174532925f);
        const Vec3 d = capture::zxy_degrees(q);
        const Quat back = Quat::axis_angle({0, 0, 1}, d.x * 0.0174532925f) * Quat::axis_angle({1, 0, 0}, d.y * 0.0174532925f) *
                          Quat::axis_angle({0, 1, 0}, d.z * 0.0174532925f);
        CHECK(quat_diff(q, back) < 2e-5f);
    }
    // Gimbal lock: X at +-90 still round-trips.
    const Quat g = Quat::axis_angle({0, 0, 1}, 0.4f) * Quat::axis_angle({1, 0, 0}, 1.5707963f) * Quat::axis_angle({0, 1, 0}, 0.3f);
    const Vec3 d = capture::zxy_degrees(g);
    const Quat back = Quat::axis_angle({0, 0, 1}, d.x * 0.0174532925f) * Quat::axis_angle({1, 0, 0}, d.y * 0.0174532925f) *
                      Quat::axis_angle({0, 1, 0}, d.z * 0.0174532925f);
    CHECK(quat_diff(g, back) < 1e-3f);
}

TEST_CASE("Capture: an FBX take reads as the same motion as the equivalent BVH") {
    const std::vector<Frame> frames = test_frames();
    const std::string fbx = make_fbx(frames);
    const capture::BvhResult rf = capture::parse_fbx(bytes_of(fbx));
    REQUIRE_MESSAGE(rf.bvh, rf.error);
    const capture::BvhResult rb = capture::parse_bvh(make_bvh(frames));
    REQUIRE(rb.bvh);
    const capture::Bvh& f = *rf.bvh;
    const capture::Bvh& b = *rb.bvh;
    CHECK(f.frames == frames.size());
    CHECK(f.frame_time == doctest::Approx(1.0 / 30));
    // The Armature null is an ancestor of the bones, so it is a joint too; every bone is there.
    CHECK(f.joints.size() == std::size_t(kSrcCount) + 1);
    CHECK(f.joints[0].name == "Armature");
    for (int j = 0; j < kSrcCount; ++j) REQUIRE(source_joint(f, kSrc[j].name) >= 0);
    // Rest pose (identity rotations, offsets only) is the T-pose in metres.
    {
        capture::Bvh rest = f;
        rest.frames = 0;
        const std::vector<Vec3> w = source_world(rest, 0, 1.0f);
        float worst = 0;
        for (int j = 0; j < kSrcCount; ++j)
            worst = std::max(worst, math::length(w[std::size_t(source_joint(f, kSrc[j].name))] - kSrc[j].pos));
        CHECK(worst < 1e-4f);
    }
    // Every frame: the same world joint positions as the BVH (centimetres there).
    float worst = 0;
    for (std::uint32_t fr = 0; fr < f.frames; ++fr) {
        const std::vector<Vec3> wf = source_world(f, fr, 1.0f);
        const std::vector<Vec3> wb = source_world(b, fr, 0.01f);
        for (int j = 0; j < kSrcCount; ++j)
            worst = std::max(worst, math::length(wf[std::size_t(source_joint(f, kSrc[j].name))] - wb[std::size_t(source_joint(b, kSrc[j].name))]));
    }
    MESSAGE("worst joint difference FBX vs BVH: " << worst * 1000 << " mm");
    CHECK(worst < 1e-4f);
}

TEST_CASE("Capture: an FBX take retargets onto a MIMIC body like the BVH does") {
    const Body body = mimic::generate();
    const std::vector<Frame> frames = test_frames();
    const capture::BvhResult rf = capture::parse_fbx(bytes_of(make_fbx(frames)));
    const capture::BvhResult rb = capture::parse_bvh(make_bvh(frames));
    REQUIRE(rf.bvh);
    REQUIRE(rb.bvh);
    capture::RetargetReport rep_f, rep_b;
    const capture::Clip cf = capture::retarget(body, *rf.bvh, {}, &rep_f);
    const capture::Clip cb = capture::retarget(body, *rb.bvh, {}, &rep_b);
    REQUIRE(cf.frames() == cb.frames());
    CHECK(rep_f.mapped.size() == rep_b.mapped.size());
    CHECK(rep_f.unit_scale == doctest::Approx(1.0f));
    float worst = 0;
    for (std::size_t fr = 0; fr < cf.frames(); ++fr) {
        const Pose pf = capture::pose_at(body, cf, fr);
        const Pose pb = capture::pose_at(body, cb, fr);
        for (std::size_t j = 0; j < body.joints.size(); ++j)
            worst = std::max(worst, math::length(pf.world_position[j] - pb.world_position[j]));
    }
    MESSAGE("worst retargeted joint difference FBX vs BVH: " << worst * 1000 << " mm");
    CHECK(worst < 1e-3f);
    // Frame 1 has both arms down, as in the BVH tests.
    const Pose p1 = capture::pose_at(body, cf, 1);
    CHECK(angle_deg(bone(p1, body, "UpperArm.L", "LowerArm.L"), {0, -1, 0}) < 3.0f);
}

TEST_CASE("Capture: FBX takes are listed and chosen by name; files without a skeleton report why") {
    const std::string fbx = make_fbx(test_frames());
    const capture::FbxTakes takes = capture::list_fbx_takes(bytes_of(fbx));
    REQUIRE(takes.error.empty());
    REQUIRE(takes.names.size() == 1);
    CHECK(takes.names[0] == "Take 001");
    CHECK(takes.seconds[0] == doctest::Approx(0.1f).epsilon(0.01));
    capture::FbxOptions o;
    o.take = "Take 001";
    o.fps = 60;
    const capture::BvhResult r = capture::parse_fbx(bytes_of(fbx), o);
    REQUIRE(r.bvh);
    CHECK(r.bvh->frames == 7);
    o.take = "Missing";
    CHECK(capture::parse_fbx(bytes_of(fbx), o).error.find("no take named") != std::string::npos);
    std::ifstream in(GAMUT_SOURCE_DIR "/tests/data/fbx/maya_cube_7500_ascii.fbx", std::ios::binary);
    REQUIRE(in);
    const std::string cube((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(capture::parse_fbx(bytes_of(cube)).error.find("no skeleton") != std::string::npos);
    CHECK_FALSE(capture::parse_fbx(bytes_of(std::string("not an fbx file"))).error.empty());
}

// ---- Foot contacts (ADR-1142) ----------------------------------------------------------------

namespace {

// Two seconds at 30 fps of the body at rest with the root wandering `wander(t)`; the left thigh
// lifts 40 degrees between frames `lift_from` and `lift_to` (inclusive), if lift_to >= lift_from.
capture::Clip rest_clip(const Body& b, Vec3 (*wander)(float), int lift_from = 1, int lift_to = 0) {
    capture::Clip c;
    const std::size_t J = b.joints.size();
    const std::size_t F = 60;
    const int hips = joint(b, "Hips"), thigh = joint(b, "UpperLeg.L");
    const Quat qh = b.joints[std::size_t(hips)].rotation;
    const Quat lift = math::normalize(qh.conjugate() * Quat::axis_angle({1, 0, 0}, -0.698f) * qh *
                                      b.joints[std::size_t(thigh)].rotation);
    for (std::size_t f = 0; f < F; ++f) {
        const float t = float(f) / 30.0f;
        c.times.push_back(t);
        c.root_translation.push_back(b.joints[std::size_t(hips)].translation + wander(t));
        for (std::size_t j = 0; j < J; ++j) c.rotations.push_back(b.joints[j].rotation);
        if (int(f) >= lift_from && int(f) <= lift_to) c.rotations[f * J + std::size_t(thigh)] = lift;
    }
    return c;
}

Vec3 sway(float t) { return {0.015f * std::sin(6.2832f * t), 0, 0.010f * std::cos(6.2832f * t)}; }
Vec3 bob(float t) {
    const float s = std::sin(3.1416f * t);
    return {0, 0.03f * s * s, 0};
}
Vec3 run(float t) { return {0, 0, 2.0f * t}; }

} // namespace

TEST_CASE("Capture: planted feet are found, and a lifted foot splits its contact") {
    const Body b = mimic::generate();
    const capture::Clip clip = rest_clip(b, sway, 20, 34);
    const std::vector<capture::FootContact> cs = capture::detect_foot_contacts(b, clip);
    std::vector<capture::FootContact> left, right;
    for (const auto& c : cs) (c.foot == 0 ? left : right).push_back(c);
    REQUIRE(right.size() == 1);
    CHECK(right[0].first == 0);
    CHECK(right[0].last == 59);
    REQUIRE(left.size() == 2);
    CHECK(left[0].first == 0);
    CHECK(left[0].last <= 19);
    CHECK(left[0].last >= 17);
    CHECK(left[1].first >= 35);
    CHECK(left[1].first <= 37);
    CHECK(left[1].last == 59);
    // A running root: no foot is ever planted.
    CHECK(capture::detect_foot_contacts(b, rest_clip(b, run)).empty());
}

TEST_CASE("Capture: contact cleanup pins sliding feet and leaves the rest of the body alone") {
    const Body b = mimic::generate();
    capture::Clip clip = rest_clip(b, sway, 20, 34);
    const capture::Clip before = clip;
    const capture::ContactReport rep = capture::fix_foot_contacts(b, clip);
    MESSAGE("contacts " << rep.contacts << ", slide " << rep.slide_before * 1000 << " -> " << rep.slide_after * 1000
                        << " mm, hips drop " << rep.hips_drop * 1000 << " mm, miss " << rep.reach_miss * 1000 << " mm");
    CHECK(rep.contacts == 3);
    CHECK(rep.slide_before > 0.02f);
    CHECK(rep.slide_after < 0.001f);
    CHECK(rep.reach_miss < 0.001f);
    const std::size_t J = b.joints.size();
    REQUIRE(clip.rotations.size() == before.rotations.size());
    const int legs[] = {joint(b, "UpperLeg.L"), joint(b, "LowerLeg.L"), joint(b, "Foot.L"),
                        joint(b, "UpperLeg.R"), joint(b, "LowerLeg.R"), joint(b, "Foot.R")};
    float other = 0, foot_turn = 0;
    for (std::size_t f = 0; f < clip.frames(); ++f) {
        for (std::size_t j = 0; j < J; ++j)
            if (std::find(std::begin(legs), std::end(legs), int(j)) == std::end(legs))
                other = std::max(other, quat_diff(clip.rotations[f * J + j], before.rotations[f * J + j]));
        // Horizontal root travel is kept; only the height may drop.
        CHECK(clip.root_translation[f].x == before.root_translation[f].x);
        CHECK(clip.root_translation[f].z == before.root_translation[f].z);
        const std::vector<Quat> wa = world_rotations(b, capture::pose_at(b, clip, f));
        const std::vector<Quat> wb = world_rotations(b, capture::pose_at(b, before, f));
        for (const char* n : {"Foot.L", "Foot.R"})
            foot_turn = std::max(foot_turn, quat_diff(wa[std::size_t(joint(b, n))], wb[std::size_t(joint(b, n))]));
    }
    CHECK(other == 0.0f);
    MESSAGE("foot world rotation change " << foot_turn);
    CHECK(foot_turn < 1e-4f); // feet keep their animated world rotation
    // The lifted foot still lifts.
    const Pose lifted = capture::pose_at(b, clip, 27);
    const Pose rest = capture::pose_at(b, clip, 5);
    const std::size_t fl = std::size_t(joint(b, "Foot.L"));
    CHECK(lifted.world_position[fl].y - rest.world_position[fl].y > 0.15f);
    // Knees still bend forward (a two-bone solve can flip them).
    for (const std::size_t f : {std::size_t(5), std::size_t(50)}) {
        const Pose p = capture::pose_at(b, clip, f);
        for (const char* side : {"L", "R"}) {
            const Vec3 hip = p.world_position[std::size_t(joint(b, std::string("UpperLeg.") + side))];
            const Vec3 knee = p.world_position[std::size_t(joint(b, std::string("LowerLeg.") + side))];
            const Vec3 ankle = p.world_position[std::size_t(joint(b, std::string("Foot.") + side))];
            const Vec3 mid = (hip + ankle) * 0.5f;
            CHECK(knee.z - mid.z > -0.002f);
        }
    }
}

TEST_CASE("Capture: contact cleanup lowers the hips when a pin is out of reach") {
    const Body b = mimic::generate();
    capture::Clip clip = rest_clip(b, bob);
    capture::ContactReport rep = capture::fix_foot_contacts(b, clip);
    MESSAGE("hips drop " << rep.hips_drop * 1000 << " mm, miss " << rep.reach_miss * 1000 << " mm");
    CHECK(rep.contacts == 2);
    CHECK(rep.hips_drop > 0.005f);
    CHECK(rep.hips_drop < 0.03f);
    CHECK(rep.reach_miss < 0.001f);
    // Without the hips, the pin is missed by about the drop that was needed.
    capture::Clip stiff = rest_clip(b, bob);
    capture::ContactOptions o;
    o.adjust_hips = false;
    rep = capture::fix_foot_contacts(b, stiff, o);
    CHECK(rep.hips_drop == 0.0f);
    CHECK(rep.reach_miss > 0.005f);
}

TEST_CASE("Capture: a stationary-root clip may omit its root translation track") {
    const Body b = mimic::generate();
    capture::Clip clip = rest_clip(b, [](float) { return Vec3{}; });
    clip.root_translation.clear();
    CHECK(capture::detect_foot_contacts(b, clip).size() == 2);
    capture::ContactOptions options;
    options.adjust_hips = false;
    const capture::ContactReport rep = capture::fix_foot_contacts(b, clip, options);
    CHECK(rep.contacts == 2);
    CHECK(clip.root_translation.empty());
}

TEST_CASE("Capture: a clip with no planted feet, or no joints, is left as it is") {
    const Body b = mimic::generate();
    capture::Clip clip = rest_clip(b, run);
    const capture::Clip before = clip;
    const capture::ContactReport rep = capture::fix_foot_contacts(b, clip);
    CHECK(rep.contacts == 0);
    CHECK(clip.rotations == before.rotations);
    capture::Clip face_only;
    face_only.times = {0.0f, 0.5f};
    CHECK(capture::fix_foot_contacts(b, face_only).contacts == 0);
    CHECK(capture::detect_foot_contacts(b, face_only).empty());
}

// ---- Toe pins (ADR-1164) ---------------------------------------------------------------------

namespace {

// Turns thigh and shin (world rotations wu, wk) so the ankle at pf reaches `target`, keeping the
// knee in its bend plane: a test-side copy of the textbook two-bone solve.
void leg_ik(Vec3 pu, Vec3 pk, Vec3 pf, Vec3 target, Quat& wu, Quat& wk) {
    const float a = math::length(pk - pu), bl = math::length(pf - pk);
    const float c = std::clamp(math::length(target - pu), std::abs(a - bl) + 1e-4f, a + bl - 1e-4f);
    const auto ang = [](Vec3 x, Vec3 y) {
        return std::acos(std::clamp(math::dot(math::normalize(x), math::normalize(y)), -1.0f, 1.0f));
    };
    const Vec3 ac = pf - pu, ab = pk - pu, at = target - pu;
    const float ac_ab_1 = std::acos(std::clamp((bl * bl - a * a - c * c) / (-2.0f * a * c), -1.0f, 1.0f));
    const float ba_bc_1 = std::acos(std::clamp((c * c - a * a - bl * bl) / (-2.0f * a * bl), -1.0f, 1.0f));
    Vec3 bend = math::cross(ac, ab);
    if (math::length(bend) < 1e-7f) bend = math::cross(ac, Vec3{0, 0, 1});
    bend = math::normalize(bend);
    const Quat r0 = Quat::axis_angle(bend, ac_ab_1 - ang(ac, ab));
    const Quat r1 = Quat::axis_angle(bend, ba_bc_1 - ang(pu - pk, pf - pk));
    Quat r2{};
    const Vec3 aim = math::cross(ac, at);
    if (math::length(aim) > 1e-9f) r2 = Quat::axis_angle(math::normalize(aim), ang(ac, at));
    wk = math::normalize(r2 * r0 * r1 * wk);
    wu = math::normalize(r2 * r0 * wu);
}

// Two seconds at 30 fps of the body at rest swaying 3 cm sideways (a capture whose feet slide);
// from frame 25 the left heel rolls up 40 degrees about the ball of the foot, as at heel-off.
// The roll is clean (the ball does not move relative to the body); only the sway slides it.
capture::Clip heel_off_clip(const Body& b) {
    capture::Clip c;
    const std::size_t J = b.joints.size(), F = 60;
    const std::size_t hips = std::size_t(joint(b, "Hips")), u = std::size_t(joint(b, "UpperLeg.L")),
                      k = std::size_t(joint(b, "LowerLeg.L")), ft = std::size_t(joint(b, "Foot.L")),
                      toe = std::size_t(joint(b, "Toe.L"));
    for (std::size_t f = 0; f < F; ++f) {
        const float t = float(f) / 30.0f;
        c.times.push_back(t);
        c.root_translation.push_back(b.joints[hips].translation + Vec3{0.03f * std::sin(3.1416f * t), 0, 0});
        for (std::size_t j = 0; j < J; ++j) c.rotations.push_back(b.joints[j].rotation);
        if (f < 25) continue;
        const float x = std::clamp(float(f - 25) / 15.0f, 0.0f, 1.0f);
        const Quat roll = Quat::axis_angle({1, 0, 0}, 0.698f * x * x * (3 - 2 * x));
        const Pose p = capture::pose_at(b, c, f);
        const std::vector<Quat> wr = world_rotations(b, p);
        const Vec3 ball = p.world_position[toe];
        const Vec3 ankle = ball + roll.rotate(p.world_position[ft] - ball);
        Quat wu = wr[u], wk = wr[k];
        leg_ik(p.world_position[u], p.world_position[k], p.world_position[ft], ankle, wu, wk);
        const Quat foot = math::normalize(roll * wr[ft]);
        c.rotations[f * J + u] = math::normalize(wr[std::size_t(b.joints[u].parent)].conjugate() * wu);
        c.rotations[f * J + k] = math::normalize(wu.conjugate() * wk);
        c.rotations[f * J + ft] = math::normalize(wk.conjugate() * foot);
    }
    return c;
}

} // namespace

TEST_CASE("Capture: toe pins hold the ball of the foot through heel-off") {
    const Body b = mimic::generate();
    const std::size_t ft = std::size_t(joint(b, "Foot.L")), toe = std::size_t(joint(b, "Toe.L"));
    const capture::Clip raw = heel_off_clip(b);
    // The clip does what it says: the heel rises well clear, the ball stays at its height.
    const Pose p0 = capture::pose_at(b, raw, 0), p59 = capture::pose_at(b, raw, 59);
    REQUIRE(p59.world_position[ft].y - p0.world_position[ft].y > 0.07f);
    REQUIRE(std::abs(p59.world_position[toe].y - p0.world_position[toe].y) < 0.003f);

    const std::vector<capture::FootContact> ankles = capture::detect_foot_contacts(b, raw);
    const std::vector<capture::FootContact> balls = capture::detect_toe_contacts(b, raw);
    const auto left = [](const std::vector<capture::FootContact>& cs) {
        std::vector<capture::FootContact> l;
        for (const auto& c : cs) if (c.foot == 0) l.push_back(c);
        return l;
    };
    REQUIRE(left(ankles).size() == 1);
    CHECK(left(ankles)[0].last < 40); // the heel-off ends the ankle's contact ...
    REQUIRE(left(balls).size() == 1);
    CHECK(left(balls)[0].last == 59); // ... while the ball stays planted

    // Ball slide and depth over the frames the ball is planted.
    const auto ball_error = [&](const capture::Clip& c, float& slide, float& sink) {
        slide = sink = 0;
        const Vec3 start = capture::pose_at(b, c, 0).world_position[toe];
        for (std::size_t f = 0; f < c.frames(); ++f) {
            const Vec3 q = capture::pose_at(b, c, f).world_position[toe];
            slide = std::max(slide, std::sqrt((q.x - start.x) * (q.x - start.x) + (q.z - start.z) * (q.z - start.z)));
            sink = std::max(sink, start.y - q.y);
        }
    };
    capture::Clip ankle_only = raw;
    capture::ContactOptions o;
    o.toes = false;
    capture::fix_foot_contacts(b, ankle_only, o);
    capture::Clip pinned = raw;
    const capture::ContactReport rep = capture::fix_foot_contacts(b, pinned);
    float slide_raw, sink_raw, slide_ankle, sink_ankle, slide_toe, sink_toe;
    ball_error(raw, slide_raw, sink_raw);
    ball_error(ankle_only, slide_ankle, sink_ankle);
    ball_error(pinned, slide_toe, sink_toe);
    MESSAGE("ball slide raw " << slide_raw * 1000 << " mm, ankle pins " << slide_ankle * 1000 << " mm (sinks "
                              << sink_ankle * 1000 << " mm), toe pins " << slide_toe * 1000 << " mm (sinks "
                              << sink_toe * 1000 << " mm); report toe slide " << rep.toe_slide_before * 1000 << " -> "
                              << rep.toe_slide_after * 1000 << " mm, miss " << rep.reach_miss * 1000 << " mm");
    CHECK(rep.toe_contacts == 2);
    CHECK(slide_raw > 0.02f);
    CHECK(slide_ankle > 0.01f);  // ankle pins alone let the ball slide (or push it into the floor)
    CHECK(slide_toe < 0.002f);
    CHECK(sink_toe < 0.002f);
    CHECK(rep.toe_slide_after < 0.002f);
    CHECK(rep.reach_miss < 0.001f);
    // The heel still lifts, and the foot keeps its animated world rotation.
    const Pose e = capture::pose_at(b, pinned, 59);
    CHECK(e.world_position[ft].y - capture::pose_at(b, pinned, 0).world_position[ft].y > 0.07f);
    float turn = 0;
    for (std::size_t f = 0; f < raw.frames(); ++f)
        turn = std::max(turn, quat_diff(world_rotations(b, capture::pose_at(b, pinned, f))[ft],
                                        world_rotations(b, capture::pose_at(b, raw, f))[ft]));
    CHECK(turn < 1e-4f);
}

// ---- Root motion (ADR-1161) -----------------------------------------------------------------

namespace {

// Two seconds at 30 fps of a walk-like root: forward at 1.2 m/s with 5 cm of side sway once a
// second and the pelvis twisting 8 degrees either way; the hips turn by `turn(t)` radians and the
// travel follows the heading.
capture::Clip walk_clip(const Body& b, float (*turn)(float)) {
    capture::Clip c;
    const std::size_t J = b.joints.size();
    const std::size_t F = 60;
    const std::size_t hips = std::size_t(joint(b, "Hips"));
    const Vec3 rest = b.joints[hips].translation;
    Vec3 ground{rest.x, 0, rest.z};
    for (std::size_t f = 0; f < F; ++f) {
        const float t = float(f) / 30.0f;
        c.times.push_back(t);
        const float heading = turn(t);
        if (f > 0) ground = ground + Quat::axis_angle({0, 1, 0}, heading).rotate({0, 0, 1.2f / 30.0f});
        const Vec3 sway_local{0.05f * std::sin(6.2832f * t), rest.y, 0};
        c.root_translation.push_back(ground + Quat::axis_angle({0, 1, 0}, heading).rotate(sway_local));
        const float twist = 0.14f * std::sin(6.2832f * t);
        for (std::size_t j = 0; j < J; ++j) c.rotations.push_back(b.joints[j].rotation);
        c.rotations[f * J + hips] = math::normalize(Quat::axis_angle({0, 1, 0}, heading + twist) * b.joints[hips].rotation);
    }
    return c;
}

float straight(float) { return 0.0f; }
float quarter(float t) { return 0.7854f * t; }      // 90 degrees over 2 s
float three_quarters(float t) { return 2.3562f * t; } // 270 degrees over 2 s

float max_world_change(const Body& b, const capture::Clip& x, const capture::Clip& y) {
    float worst = 0;
    for (std::size_t f = 0; f < x.frames(); ++f) {
        const Pose px = capture::pose_at(b, x, f), py = capture::pose_at(b, y, f);
        const std::vector<Quat> rx = world_rotations(b, px), ry = world_rotations(b, py);
        for (std::size_t j = 0; j < b.joints.size(); ++j) {
            worst = std::max(worst, math::length(px.world_position[j] - py.world_position[j]));
            worst = std::max(worst, quat_diff(rx[j], ry[j]));
        }
    }
    return worst;
}

} // namespace

TEST_CASE("Capture: root motion splits a walk into a smooth floor trajectory and the hips' sway") {
    const Body b = mimic::generate();
    capture::Clip clip = walk_clip(b, straight);
    const capture::Clip before = clip;
    const capture::RootMotionReport rep = capture::extract_root_motion(b, clip);
    MESSAGE("distance " << rep.distance << " m, travel " << rep.travel << " m, sway " << rep.sway * 1000 << " mm");
    REQUIRE(rep.extracted);
    CHECK(rep.warning.empty());
    REQUIRE(clip.has_trajectory());
    // Every joint stays where it was.
    const float moved = max_world_change(b, clip, before);
    MESSAGE("largest world change " << moved);
    CHECK(moved < 1e-4f);
    // On the floor, with the ends kept exactly and the sway mostly left on the hips.
    float side = 0, yaw = 0;
    for (std::size_t f = 0; f < clip.frames(); ++f) {
        CHECK(clip.trajectory[f].y == 0.0f);
        side = std::max(side, std::abs(clip.trajectory[f].x - clip.trajectory[0].x));
        yaw = std::max(yaw, std::abs(clip.trajectory_yaw[f]));
    }
    MESSAGE("trajectory side sway " << side * 1000 << " mm, heading wobble " << yaw * 57.3f << " deg");
    CHECK(side < 0.015f); // the hips sway 50 mm
    CHECK(yaw < 0.05f);   // the pelvis twists 0.14 rad
    // The ends stay under the hips, and steady forward travel comes out exactly.
    CHECK(clip.trajectory.front().x == doctest::Approx(before.root_translation.front().x));
    CHECK(clip.trajectory.back().x == doctest::Approx(before.root_translation.back().x));
    for (std::size_t f = 0; f < clip.frames(); ++f)
        CHECK(clip.trajectory[f].z == doctest::Approx(before.root_translation[f].z).epsilon(0.001));
    CHECK(rep.travel == doctest::Approx(1.2 * 59.0 / 30.0).epsilon(0.01));
    CHECK(rep.distance >= rep.travel);
    CHECK(rep.distance < rep.travel * 1.01f);
    CHECK(rep.sway > 0.03f);
    CHECK(rep.sway < 0.06f);
    // Smooth: no frame-to-frame jump in speed.
    for (std::size_t f = 2; f < clip.frames(); ++f) {
        const float v1 = math::length(clip.trajectory[f] - clip.trajectory[f - 1]);
        const float v0 = math::length(clip.trajectory[f - 1] - clip.trajectory[f - 2]);
        CHECK(std::abs(v1 - v0) < 0.004f);
    }
}

TEST_CASE("Capture: root motion follows turns past half a revolution") {
    const Body b = mimic::generate();
    for (float (*turn)(float) : {quarter, three_quarters}) {
        capture::Clip clip = walk_clip(b, turn);
        const capture::Clip before = clip;
        const capture::RootMotionReport rep = capture::extract_root_motion(b, clip);
        REQUIRE(rep.extracted);
        // The last frame keeps the hips' own heading, pelvis twist included.
        const float expected = turn(clip.times.back()) + 0.14f * std::sin(6.2832f * clip.times.back());
        MESSAGE("turn " << rep.turn * 57.3f << " deg, expected " << expected * 57.3f);
        CHECK(rep.turn == doctest::Approx(expected).epsilon(0.005));
        CHECK(max_world_change(b, clip, before) < 1e-4f);
        // Headings are continuous, so keys never jump by a turn.
        for (std::size_t f = 1; f < clip.frames(); ++f)
            CHECK(std::abs(clip.trajectory_yaw[f] - clip.trajectory_yaw[f - 1]) < 0.1f);
        // The runtime reads yaw as 2 atan2(q.y, q.w) of the root node (animator.cpp yaw_of);
        // the exported key gives that heading back.
        const float half = 0.5f * clip.trajectory_yaw.back();
        CHECK(2.0f * std::atan2(std::sin(half), std::cos(half)) == doctest::Approx(clip.trajectory_yaw.back()));
    }
}

TEST_CASE("Capture: root motion bakes back, re-extracts, and can leave the heading alone") {
    const Body b = mimic::generate();
    capture::Clip clip = walk_clip(b, quarter);
    const capture::Clip before = clip;
    REQUIRE(capture::extract_root_motion(b, clip).extracted);
    capture::Clip baked = clip;
    capture::bake_root_motion(b, baked);
    CHECK_FALSE(baked.has_trajectory());
    CHECK(baked.trajectory.empty());
    float worst = 0;
    for (std::size_t f = 0; f < before.frames(); ++f)
        worst = std::max(worst, math::length(baked.root_translation[f] - before.root_translation[f]));
    CHECK(worst < 1e-5f);
    CHECK(max_world_change(b, baked, before) < 1e-4f);
    // Running it again replaces the trajectory rather than stacking a second one.
    capture::RootMotionOptions o;
    o.heading = false;
    const capture::RootMotionReport rep = capture::extract_root_motion(b, clip, o);
    REQUIRE(rep.extracted);
    CHECK(rep.turn == 0.0f);
    for (const float y : clip.trajectory_yaw) CHECK(y == 0.0f);
    CHECK(max_world_change(b, clip, before) < 1e-4f);
    // Nothing to extract from a face-only clip.
    capture::Clip face_only;
    face_only.times = {0.0f, 0.5f};
    const capture::RootMotionReport none = capture::extract_root_motion(b, face_only);
    CHECK_FALSE(none.extracted);
    CHECK_FALSE(none.warning.empty());
    CHECK_FALSE(face_only.has_trajectory());
}

TEST_CASE("Capture: contact cleanup and GLB export work on a clip with a trajectory") {
    const Body b = mimic::generate();
    // Feet pinned with and without a trajectory end up in the same places.
    capture::Clip plain = rest_clip(b, sway, 20, 34);
    capture::Clip split = plain;
    REQUIRE(capture::extract_root_motion(b, split).extracted);
    const capture::ContactReport a = capture::fix_foot_contacts(b, plain);
    const capture::ContactReport c = capture::fix_foot_contacts(b, split);
    CHECK(c.contacts == a.contacts);
    CHECK(c.slide_before == doctest::Approx(a.slide_before).epsilon(0.01));
    CHECK(c.slide_after < 0.001f);
    CHECK(max_world_change(b, plain, split) < 1e-3f);
    // The trajectory is written on the character root (node 0) as translation and rotation.
    capture::Clip walk = walk_clip(b, quarter);
    walk.name = "Walk_Turn";
    REQUIRE(capture::extract_root_motion(b, walk).extracted);
    const std::vector<std::uint8_t> glb = write_glb(b, "Hero", {}, {0.6f, 0.6f, 0.6f}, false, {}, false, {},
                                                    std::span<const capture::Clip>(&walk, 1));
    const json::Value doc = glb_json(glb);
    const json::Value* anim = nullptr;
    for (const json::Value& a2 : doc["animations"].as_array())
        if (a2["name"].as_string() == "Walk_Turn") anim = &a2;
    REQUIRE(anim != nullptr);
    int root_channels = 0;
    for (const json::Value& ch : (*anim)["channels"].as_array())
        if (ch["target"]["node"].as_number() == 0) ++root_channels;
    CHECK(root_channels == 2);
    CHECK(doc["nodes"][0]["name"].as_string() == "Hero");
}
