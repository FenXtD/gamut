// SPDX-License-Identifier: Apache-2.0
// MIMIC Human (ADR-0610): creator presets, seeded Generate and the .gbody text form.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

namespace gamut::anatomy::mimic {

namespace {

constexpr std::string_view kGirthNames[kGirthCount] = {"neck", "upper_arm", "forearm", "wrist", "thigh", "calf", "ankle", "bust"};
// FaceShape order (ADR-0629); mm is the peak displacement at +1 (see apply_face in mimic.cpp).
constexpr FaceShapeInfo kFaceShapes[kFaceShapeCount] = {
    {"nose_width", "Nose width", "Nose", 4.0f},
    {"nose_length", "Nose length", "Nose", 5.0f},
    {"nose_projection", "Nose projection", "Nose", 5.0f},
    {"nose_bridge", "Nose bridge", "Nose", 4.0f},
    {"cheekbones", "Cheekbones", "Cheeks", 3.9f},
    {"cheek_fullness", "Cheek fullness", "Cheeks", 3.0f},
    {"jaw_width", "Jaw width", "Jaw", 5.0f},
    {"chin_projection", "Chin projection", "Jaw", 5.0f},
    {"chin_height", "Chin height", "Jaw", 5.0f},
    {"chin_width", "Chin width", "Jaw", 2.6f},
    {"upper_lip", "Upper lip fullness", "Mouth", 3.6f},
    {"lower_lip", "Lower lip fullness", "Mouth", 3.5f},
    {"mouth_width", "Mouth width", "Mouth", 2.6f},
    {"brow_ridge", "Brow ridge", "Brow", 2.9f},
    {"forehead", "Forehead slope", "Brow", 4.0f},
    {"eye_spacing", "Eye spacing", "Eyes", 3.0f},
    {"eye_height", "Eye height", "Eyes", 3.0f},
    {"eye_depth", "Eye depth", "Eyes", 3.0f},
    {"eye_tilt", "Canthal tilt", "Eyes", 3.0f},
    {"eye_size", "Eye size", "Eyes", 1.4f},
    {"eye_open", "Eye opening", "Eyes", 2.5f},
    {"nose_size", "Nose size", "Stylize", 8.0f},
    {"lower_face", "Lower face length", "Stylize", 9.0f},
    {"jaw_taper", "V jaw", "Stylize", 8.0f},
    {"eye_scale", "Eye scale", "Stylize", 3.4f},
    {"ear_size", "Ear size", "Ears", 6.4f},
    {"ear_protrusion", "Ear protrusion", "Ears", 10.4f},
    {"lid_fold", "Lid fold", "Eyelids", 3.0f},
    {"nostril_flare", "Nostril flare", "Nose detail", 2.4f},
    {"nose_tip", "Nose tip rotation", "Nose detail", 2.6f},
    {"nose_hump", "Nose hump", "Nose detail", 3.0f},
    {"mouth_corners", "Mouth corners", "Mouth detail", 2.0f},
    {"mouth_height", "Mouth height", "Mouth detail", 3.0f},
    {"philtrum", "Philtrum depth", "Mouth detail", 1.0f},
    {"cheek_hollow", "Cheek hollows", "Face detail", 3.0f},
    {"chin_cleft", "Chin cleft", "Face detail", 1.2f},
    {"temples", "Temples", "Face detail", 2.8f},
    {"double_chin", "Under-chin fullness", "Face detail", 3.2f},
    {"face_age", "Facial ageing", "Age", 4.2f},
    {"lid_crease", "Lid crease", "Eyelids", 0.43f},
};

// Head Sculpt handles (ADR-1641): MediaPipe canonical landmark, falloff radius (mm at a 63 mm eye
// spacing), paired. Radii follow the feature's size: small on the lids, lips and nostrils, wide on
// the jaw and cheeks.
constexpr SculptHandleInfo kSculptHandles[kSculptHandleCount] = {
    {"forehead", "Forehead", "Forehead", 151, 30.0f, false},
    {"glabella", "Glabella", "Forehead", 9, 14.0f, false},
    {"nasion", "Nasion (nose root)", "Nose", 168, 10.0f, false},
    {"nose_bridge", "Nose bridge", "Nose", 6, 10.0f, false},
    {"nose_dorsum", "Nose dorsum", "Nose", 197, 9.0f, false},
    {"nose_tip", "Nose tip", "Nose", 1, 8.0f, false},
    {"columella", "Columella", "Nose", 2, 5.0f, false},
    {"upper_lip", "Upper lip (Cupid's bow)", "Mouth", 0, 7.0f, false},
    {"lower_lip", "Lower lip", "Mouth", 17, 7.0f, false},
    {"mentolabial", "Below the lower lip", "Jaw", 18, 9.0f, false},
    {"chin_front", "Chin front", "Jaw", 175, 14.0f, false},
    {"chin", "Chin bottom", "Jaw", 152, 16.0f, false},
    {"brow_inner", "Brow inner", "Forehead", 107, 10.0f, true},
    {"brow_mid", "Brow middle", "Forehead", 105, 10.0f, true},
    {"brow_outer", "Brow outer", "Forehead", 70, 10.0f, true},
    {"temple", "Temple", "Forehead", 21, 18.0f, true},
    {"forehead_side", "Forehead side", "Forehead", 54, 22.0f, true},
    {"eye_inner", "Inner eye corner", "Eyes", 133, 5.0f, true},
    {"eye_outer", "Outer eye corner", "Eyes", 33, 6.0f, true},
    {"upper_lid", "Upper lid", "Eyes", 159, 6.0f, true},
    {"lower_lid", "Lower lid", "Eyes", 145, 6.0f, true},
    {"under_eye", "Under the eye", "Cheeks", 118, 10.0f, true},
    {"cheekbone", "Cheekbone", "Cheeks", 116, 16.0f, true},
    {"cheek", "Cheek", "Cheeks", 50, 15.0f, true},
    {"cheek_lower", "Lower cheek", "Cheeks", 207, 15.0f, true},
    {"face_side", "Face side", "Cheeks", 234, 22.0f, true},
    {"nose_wing", "Nose wing", "Nose", 129, 6.0f, true},
    {"nostril", "Nostril", "Nose", 98, 5.0f, true},
    {"mouth_corner", "Mouth corner", "Mouth", 61, 7.0f, true},
    {"upper_lip_side", "Upper lip side", "Mouth", 40, 6.0f, true},
    {"lower_lip_side", "Lower lip side", "Mouth", 91, 6.0f, true},
    {"jaw_angle", "Jaw angle", "Jaw", 172, 20.0f, true},
    {"jaw", "Jaw line", "Jaw", 136, 18.0f, true},
    {"jaw_front", "Jaw front", "Jaw", 148, 14.0f, true},
};

struct SliderValue {
    Slider s;
    float v;
};
Design make(float height_cm, std::initializer_list<SliderValue> values) {
    Design d;
    d.raw.height_cm = height_cm;
    for (const SliderValue& x : values) d.sliders.value[std::size_t(x.s)] = x.v;
    return d;
}

// ADR-0665: designed, conventionally attractive leading man and woman. The head identity and face shapes
// started from a photo fit (tools/anatomy/fit) of a generated, non-identifiable reference portrait
// and were then tuned by eye on gray clay renders; the body sliders give a lean athletic V-shape.
struct HeadValue {
    int component; // 0..19 (head00..head19)
    float v;
};
struct FaceValue {
    std::string_view name;
    float v;
};
Design with_face(Design d, std::initializer_list<HeadValue> head, std::initializer_list<FaceValue> face) {
    for (const HeadValue& h : head) d.raw.identity[std::size_t(20 + h.component)] = h.v;
    for (const FaceValue& f : face)
        for (std::size_t i = 0; i < kFaceShapeCount; ++i)
            if (kFaceShapes[i].name == f.name) d.raw.face[i] = f.v;
    return d;
}

std::vector<Preset> build_presets() {
    using S = Slider;
    return {
        {"mean", "Mean (MHR average)", make(0, {})},
        {"average_male", "Average male", make(177, {{S::Frame, 0.6f}})},
        {"average_female", "Average female", make(164, {{S::FaceCharacter, -0.5f}, {S::Frame, -0.6f}, {S::Belly, -0.5f}})},
        {"athletic_male", "Athletic male", make(183, {{S::Frame, 0.7f}, {S::Muscle, 0.8f}, {S::Fullness, -0.3f}, {S::ShoulderWidth, 2}})},
        {"leading_male", "Leading man",
         with_face(make(183, {{S::Frame, 0.7f}, {S::Fullness, -0.5f}, {S::Muscle, 1.0f}, {S::FaceCharacter, 1}, {S::Neck, 2},
                              {S::Chest, 6}, {S::Waist, -6}, {S::ShoulderWidth, 3}, {S::Belly, -0.7f}, {S::UpperArm, 2},
                              {S::Thigh, 3}, {S::Calf, 1}}),
                   {{0, -1.55f}, {1, -1.5f}, {2, -0.87f}, {3, -0.42f}, {4, -0.1f}, {5, -0.9f}, {6, -0.68f}, {7, -0.56f},
                    {9, 0.04f}, {10, 0.99f}, {11, -0.03f}, {14, -0.05f}, {15, 0.05f}},
                   {{"nose_width", -1.0f}, {"nose_length", -0.2f}, {"nose_bridge", 0.59f}, {"cheekbones", 1.0f},
                    {"cheek_fullness", -0.68f}, {"jaw_width", 0.7f}, {"chin_projection", 0.9f}, {"chin_height", 0.5f},
                    {"chin_width", 1.0f}, {"upper_lip", 1.0f}, {"lower_lip", 1.0f}, {"mouth_width", 0.2f},
                    {"brow_ridge", 0.4f}, {"forehead", -0.1f}, {"eye_spacing", -0.3f}, {"eye_height", 0.8f},
                    {"eye_depth", 0.8f}, {"eye_tilt", 0.28f}, {"eye_size", 1.0f}, {"eye_open", 0.9f}})},
        // ADR-1601: head components 6 (-1.2), 8 and 12 (+0.6) taper the lower face (the old values gave a
        // broad, round jaw); less cheek fullness and a little more cheekbone.
        {"leading_female", "Leading woman",
         with_face(make(170, {{S::Frame, -0.7f}, {S::Fullness, -0.3f}, {S::Muscle, 0.3f}, {S::FaceCharacter, -0.8f}, {S::Belly, -0.8f},
                              {S::Waist, -5}, {S::Seat, 0.2f}, {S::Bust, -0.5f}, {S::Neck, 3}}),
                   {{0, -0.31f}, {1, -0.95f}, {2, -0.09f}, {3, 0.2f}, {4, -0.1f}, {5, -0.39f}, {6, -1.2f}, {8, 0.6f}, {9, 0.13f},
                    {11, 0.07f}, {12, 0.6f}, {13, -0.05f}, {14, -0.04f}, {15, 0.09f}, {16, 0.03f}, {17, 0.02f},
                    {18, 0.03f}},
                   {{"nose_width", -0.36f}, {"nose_bridge", -0.18f}, {"cheekbones", 0.5f}, {"cheek_fullness", -0.2f},
                    {"jaw_width", -0.16f}, {"chin_projection", 0.3f}, {"chin_height", 0.21f}, {"chin_width", 0.04f},
                    {"upper_lip", 0.9f}, {"lower_lip", -0.1f}, {"mouth_width", 0.26f}, {"brow_ridge", -0.2f},
                    {"eye_spacing", -0.12f}, {"eye_height", 0.4f}, {"eye_depth", 0.04f}, {"eye_size", 0.36f},
                    {"eye_open", 0.25f}})},
        // Lean and visibly trained (ADR-1508): low body fat shows the deltoids, the abdominal wall and
        // the quadriceps; narrower waist, hips and thighs; a little less buccal fullness in the face.
        {"athletic_female", "Athletic female",
         with_face(make(170, {{S::FaceCharacter, -0.5f}, {S::Frame, -0.6f}, {S::Muscle, 0.95f}, {S::Fullness, -0.8f}, {S::Belly, -1.0f},
                              {S::Waist, -4.5f}, {S::Hips, -3.5f}, {S::Thigh, -3.5f}, {S::Calf, 1.0f}, {S::ShoulderWidth, 1.0f},
                              {S::Seat, 0.3f}, {S::Landmarks, 0.5f}}),
                   {}, {{"cheek_fullness", -0.25f}})},
        {"heavy_male", "Heavy male", make(176, {{S::Frame, 0.5f}, {S::Fullness, 0.7f}})},
        {"heavy_female", "Heavy female", make(163, {{S::FaceCharacter, -0.4f}, {S::Frame, -0.5f}, {S::Fullness, 0.7f}, {S::Hips, 4}})},
        {"slim_male", "Slim male", make(181, {{S::Frame, 0.5f}, {S::Fullness, -0.6f}})},
        {"slim_female", "Slim female", make(167, {{S::FaceCharacter, -0.5f}, {S::Frame, -0.6f}, {S::Fullness, -0.6f}, {S::Belly, -0.7f}})},
        {"bodybuilder", "Bodybuilder",
         make(180, {{S::Frame, 0.9f}, {S::Muscle, 1}, {S::Fullness, 0.1f}, {S::UpperArm, 6}, {S::Thigh, 6}, {S::Neck, 3}})},
        {"tall_lean", "Tall and lean", make(196, {{S::Frame, 0.3f}, {S::Fullness, -0.4f}, {S::InsideLeg, 5}, {S::ArmLength, 3}})},
        {"petite", "Petite", make(152, {{S::FaceCharacter, -0.5f}, {S::Frame, -0.7f}, {S::Fullness, -0.2f}, {S::HandSize, -6}, {S::FootLength, -0.5f}})},
        {"stocky", "Stocky", make(168, {{S::Frame, 0.8f}, {S::Fullness, 0.4f}, {S::Muscle, 0.4f}, {S::InsideLeg, -4}, {S::Neck, 2}})},
        {"long_limbed", "Long-limbed", make(185, {{S::ArmLength, 6}, {S::InsideLeg, 6}, {S::TorsoLength, -3}, {S::HandSize, 8}})},
    };
}

// splitmix64: fixed, portable stream (std:: distributions are implementation-defined).
struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double uniform() { return double(next() >> 11) * (1.0 / 9007199254740992.0); } // [0, 1)
    double normal() {                                                                // Box-Muller
        const double u = 1.0 - uniform(), v = uniform();
        return std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586 * v);
    }
};

std::string_view trim(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.remove_suffix(1);
    return v;
}

// Shortest text that reads back to the same float.
std::string number(float v) {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}

} // namespace

std::span<const std::string_view> girth_names() noexcept { return kGirthNames; }

std::span<const FaceShapeInfo> face_shapes() noexcept { return kFaceShapes; }

namespace {
constexpr BrowControlInfo kBrowControls[] = {
    {"density", "Density", 0.2f, 1.6f, 1.0f, &BrowShape::density},
    {"thickness", "Thickness", 0.5f, 1.4f, 1.0f, &BrowShape::thickness},
    {"arch", "Arch", -1.0f, 1.0f, 0.0f, &BrowShape::arch},
    {"length", "Hair length", 0.6f, 1.5f, 1.0f, &BrowShape::length},
    {"height", "Height", -1.0f, 1.0f, 0.0f, &BrowShape::height}, // ADR-0690
    {"tail", "Tail drop", -1.0f, 1.0f, 0.0f, &BrowShape::tail},
    {"inner", "Head position (toward the nose)", -1.0f, 1.0f, 0.0f, &BrowShape::inner}, // ADR-1365
    {"outer", "Tail length", -1.0f, 1.0f, 0.0f, &BrowShape::outer},                   // ADR-1365
};
constexpr BrowSideControlInfo kBrowSideControls[] = {
    {"thickness", "Thickness, left minus right", 0.2f, &BrowSide::thickness},
    {"arch", "Arch, left minus right", 0.5f, &BrowSide::arch},
    {"height", "Height, left minus right", 0.5f, &BrowSide::height},
    {"tail", "Tail drop, left minus right", 0.5f, &BrowSide::tail},
    {"inner", "Head position, left minus right", 0.5f, &BrowSide::inner},
    {"outer", "Tail length, left minus right", 0.5f, &BrowSide::outer},
};
} // namespace
std::span<const BrowSideControlInfo> brow_side_controls() noexcept { return kBrowSideControls; }
int brow_side_control_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < std::size(kBrowSideControls); ++i)
        if (kBrowSideControls[i].name == name) return int(i);
    return -1;
}
std::span<const BrowControlInfo> brow_controls() noexcept { return kBrowControls; }
int brow_control_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < std::size(kBrowControls); ++i)
        if (kBrowControls[i].name == name) return int(i);
    return -1;
}

namespace {
constexpr DetailControlInfo kDetailControls[] = {
    {"form", "Nipple and navel form", &SkinDetail::form, true},
    {"areola", "Areola size", &SkinDetail::areola, true},
    {"nipple", "Nipple projection", &SkinDetail::nipple, true},
    {"navel", "Navel depth", &SkinDetail::navel, true},
    {"landmarks", "Bony landmarks", &SkinDetail::landmarks, true},
    {"ptosis", "Breast ptosis", &SkinDetail::ptosis, true},
    {"cleavage", "Cleavage", &SkinDetail::cleavage, false},
    {"bust_height", "Bust height", &SkinDetail::bust_height, false},
    {"muscle", "Muscle definition", &SkinDetail::muscle, true},
    {"glutes", "Buttock form", &SkinDetail::glutes, false},
};
} // namespace

std::span<const DetailControlInfo> detail_controls() noexcept { return kDetailControls; }

int detail_control_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < std::size(kDetailControls); ++i)
        if (kDetailControls[i].name == name) return int(i);
    return -1;
}

SkinDetail SkinDetail::clamped() const noexcept {
    SkinDetail d = *this;
    for (const DetailControlInfo& c : kDetailControls) {
        float& v = d.*c.field;
        v = std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
    }
    return d;
}

namespace {
constexpr GenitalControlInfo kGenitalControls[] = {
    {"vulva", "Anatomical detail", 0.0f, 1.0f, &Genitals::vulva},
    {"mons", "Mons pubis", -1.0f, 1.0f, &Genitals::mons},
    {"labia_majora", "Labia majora", -1.0f, 1.0f, &Genitals::labia_majora},
    {"labia_minora", "Labia minora", -1.0f, 1.0f, &Genitals::labia_minora},
    {"clitoral_hood", "Clitoral hood", -1.0f, 1.0f, &Genitals::clitoral_hood},
    {"clitoris", "Clitoral glans", -1.0f, 1.0f, &Genitals::clitoris},
    {"anus", "Anal verge", -1.0f, 1.0f, &Genitals::anus},
    {"pigment", "Vulval pigmentation", -1.0f, 1.0f, &Genitals::pigment},
};
} // namespace

std::span<const GenitalControlInfo> genital_controls() noexcept { return kGenitalControls; }

int genital_control_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < std::size(kGenitalControls); ++i)
        if (kGenitalControls[i].name == name) return int(i);
    return -1;
}

Genitals Genitals::clamped() const noexcept {
    Genitals g = *this;
    for (const GenitalControlInfo& c : kGenitalControls) {
        float& v = g.*c.field;
        v = std::isfinite(v) ? std::clamp(v, c.min, c.max) : 0.0f;
    }
    return g;
}

int face_shape_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kFaceShapeCount; ++i)
        if (kFaceShapes[i].name == name) return int(i);
    return -1;
}

std::span<const SculptHandleInfo> sculpt_handles() noexcept { return kSculptHandles; }
int sculpt_handle_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kSculptHandleCount; ++i)
        if (kSculptHandles[i].name == name) return int(i);
    return -1;
}

std::span<const Preset> presets() {
    static const std::vector<Preset> list = build_presets();
    return list;
}

const Preset* find_preset(std::string_view id) noexcept {
    for (const Preset& p : presets())
        if (p.id == id) return &p;
    return nullptr;
}

Design random(std::uint64_t seed, float spread) {
    Design d;
    if (!std::isfinite(spread) || spread <= 0.0f) return d;
    spread = std::min(spread, 2.0f);
    Rng rng{seed};
    for (float& c : d.raw.identity) c = float(std::clamp(rng.normal() * 0.8 * spread, -2.5, 2.5));
    // Symmetric bone-length offsets within an eighth of each validated range (both sides alike).
    static constexpr std::string_view kGroups[][2] = {
        {"spine_length", ""}, {"neck_length", ""}, {"shoulder_width", ""}, {"uparms", ""}, {"lowarms", ""},
        {"l_hands", "r_hands"}, {"hip_width", ""}, {"uplegs", ""}, {"lowlegs", ""},
    };
    const auto list = proportions();
    for (const auto& g : kGroups) {
        const int a = proportion_index(g[0]);
        if (a < 0) continue;
        const ProportionInfo& pi = list[std::size_t(a)];
        const float v = std::clamp(float(rng.normal() * 0.125 * spread) * (pi.max - pi.min) * 0.5f, pi.min, pi.max);
        d.raw.proportions[std::size_t(a)] = v;
        if (const int b = g[1].empty() ? -1 : proportion_index(g[1]); b >= 0) d.raw.proportions[std::size_t(b)] = v;
    }
    // Drawn after the body so the identity and proportion stream above stays as it was: regional
    // face shapes (ADR-0629) within about a third of their range, and a brow groom (ADR-0630).
    // The stylization shapes (ADR-0686) are art controls, not human variation: random bodies leave
    // them at 0 (and draw the same numbers as before they existed).
    for (std::size_t i = 0; i < std::size_t(FaceShape::NoseSize); ++i)
        d.raw.face[i] = float(std::clamp(rng.normal() * 0.3 * spread, -0.8, 0.8));
    const auto around = [&](float mid, float sd, float BrowShape::* field) {
        const BrowControlInfo* bc = nullptr;
        for (const BrowControlInfo& c : kBrowControls)
            if (c.field == field) bc = &c;
        return std::clamp(mid + float(rng.normal()) * sd * spread, bc->min, bc->max);
    };
    d.raw.brows.density = around(1.0f, 0.2f, &BrowShape::density);
    d.raw.brows.thickness = around(1.0f, 0.12f, &BrowShape::thickness);
    d.raw.brows.arch = around(0.0f, 0.35f, &BrowShape::arch);
    d.raw.brows.length = around(1.0f, 0.1f, &BrowShape::length);
    // ADR-0648: generated people carry a typical natural asymmetry with its own pattern seed.
    d.raw.asymmetry = 1.0f;
    d.raw.asymmetry_seed = std::uint32_t(rng.next() >> 32);
    return d;
}

bool is_mimic_text(std::string_view text) noexcept {
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        line = trim(line);
        if (line.empty()) continue;
        if (!line.starts_with("model")) return false;
        return trim(line.substr(5)) == "mimic";
    }
    return false;
}

std::string write_text(const Design& d) {
    std::string out = "# Gamut character design (MIMIC Human, docs/MIMIC.md)\nmodel mimic\n";
    const Params& p = d.raw;
    if (p.height_cm != 0.0f) out += "height " + number(p.height_cm) + "\n";
    const auto ids = identity_names();
    for (std::size_t i = 0; i < kIdentityCount; ++i)
        if (p.identity[i] != 0.0f) out += std::format("identity.{} {}\n", ids[i], number(p.identity[i]));
    const auto props = proportions();
    for (std::size_t i = 0; i < kProportionCount; ++i)
        if (p.proportions[i] != 0.0f) out += std::format("proportion.{} {}\n", props[i].name, number(p.proportions[i]));
    for (std::size_t i = 0; i < kGirthCount; ++i)
        if (p.girth[i] != 0.0f) out += std::format("girth.{} {}\n", kGirthNames[i], number(p.girth[i]));
    for (std::size_t i = 0; i < kGirthCount; ++i)
        if (p.girth_side[i] != 0.0f) out += std::format("girth_side.{} {}\n", kGirthNames[i], number(p.girth_side[i]));
    for (std::size_t i = 0; i < kFaceShapeCount; ++i)
        if (p.face[i] != 0.0f) out += std::format("face.{} {}\n", kFaceShapes[i].name, number(p.face[i]));
    for (std::size_t i = 0; i < kFaceShapeCount; ++i)
        if (p.face_side[i] != 0.0f) out += std::format("face_side.{} {}\n", kFaceShapes[i].name, number(p.face_side[i]));
    for (std::size_t i = 0; i < kSculptHandleCount; ++i) {
        const auto& a = p.sculpt[i];
        if (a[0] != 0.0f || a[1] != 0.0f || a[2] != 0.0f)
            out += std::format("sculpt.{} {} {} {}\n", kSculptHandles[i].name, number(a[0]), number(a[1]), number(a[2]));
    }
    for (std::size_t i = 0; i < kSculptHandleCount; ++i) {
        const auto& a = p.sculpt_side[i];
        if (a[0] != 0.0f || a[1] != 0.0f || a[2] != 0.0f)
            out += std::format("sculpt_side.{} {} {} {}\n", kSculptHandles[i].name, number(a[0]), number(a[1]), number(a[2]));
    }
    // ADR-2403: the per-vertex residual, one line per moved position, to 0.01 mm.
    for (std::size_t i = 0; i < p.residual.size(); ++i) {
        const auto& a = p.residual[i];
        const auto r2 = [](float v) { return std::isfinite(v) ? std::round(v * 100.0f) / 100.0f : 0.0f; };
        const float x = r2(a[0]), y = r2(a[1]), z = r2(a[2]);
        if (x != 0.0f || y != 0.0f || z != 0.0f) out += std::format("residual.{} {} {} {}\n", i, number(x), number(y), number(z));
    }
    const auto gnm_names = gnm_identity_names();
    for (std::size_t i = 0; i < kGnmIdentityCount && i < gnm_names.size(); ++i)
        if (p.gnm[i] != 0.0f) out += std::format("gnm.{} {}\n", gnm_names[i], number(p.gnm[i]));
    for (const BrowControlInfo& bc : kBrowControls)
        if (p.brows.*bc.field != bc.neutral) out += std::format("brow.{} {}\n", bc.name, number(p.brows.*bc.field));
    for (const BrowSideControlInfo& bc : kBrowSideControls)
        if (p.brow_side.*bc.field != 0.0f) out += std::format("brow_side.{} {}\n", bc.name, number(p.brow_side.*bc.field));
    for (const DetailControlInfo& c : kDetailControls)
        if (p.detail.*c.field != 0.0f) out += std::format("detail.{} {}\n", c.name, number(p.detail.*c.field));
    for (const GenitalControlInfo& gc : kGenitalControls)
        if (p.genitals.*gc.field != 0.0f) out += std::format("genitals.{} {}\n", gc.name, number(p.genitals.*gc.field));
    if (p.belly != 0.0f) out += "belly " + number(p.belly) + "\n";
    if (p.head_size != 0.0f) out += "head_size " + number(p.head_size) + "\n";
    if (p.head_size_in_height) out += "head_size_in_height 1\n"; // ADR-2651
    if (p.age_years != 0.0f) out += "age_years " + number(p.age_years) + "\n"; // ADR-2490
    if (p.facs_source == FacsSource::Gnm) out += "facs_source gnm\n"; // ADR-1362
    if (p.asymmetry != 0.0f) out += "asymmetry " + number(p.asymmetry) + "\n";
    if (p.asymmetry_seed != Params{}.asymmetry_seed) out += std::format("asymmetry_seed {}\n", p.asymmetry_seed);
    const auto sl = sliders();
    for (std::size_t i = 0; i < kSliderCount; ++i)
        if (d.sliders.value[i] != 0.0f) out += std::format("slider.{} {}\n", sl[i].name, number(d.sliders.value[i]));
    return out;
}

TextResult parse_text(std::string_view text) {
    TextResult r;
    std::size_t line_no = 0;
    bool saw_model = false;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        ++line_no;
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        line = trim(line);
        if (line.empty()) continue;
        const auto warn = [&](const std::string& m) { r.warnings.push_back(std::format("line {}: {}", line_no, m)); };
        const std::size_t sp = line.find_first_of(" \t");
        const std::string_view key = line.substr(0, sp);
        const std::string_view val = sp == std::string_view::npos ? std::string_view{} : trim(line.substr(sp + 1));
        if (key == "model") {
            if (val != "mimic") warn(std::format("model '{}' is not mimic", val));
            saw_model = true;
            continue;
        }
        if (key.starts_with("look.") || key.starts_with("hair.") || key.starts_with("beard.") || key.starts_with("makeup.") ||
            key.starts_with("accessory.") || key == "wear" || key.starts_with("outfit") || key == "pose" || key.starts_with("pose."))
            continue; // parse_look() (wear / outfit: ADR-0770, pose: ADR-0772)
        if (key == "preset") {
            if (const Preset* pr = find_preset(val)) r.design = pr->design;
            else warn(std::format("unknown preset '{}'", val));
            continue;
        }
        if (key == "facs_source") { // ADR-1362
            if (val == "mhr") r.design.raw.facs_source = FacsSource::Mhr;
            else if (val == "gnm") r.design.raw.facs_source = FacsSource::Gnm;
            else warn(std::format("'facs_source' is mhr or gnm, not '{}'", val));
            continue;
        }
        if (key == "asymmetry_seed") {
            std::uint32_t seed = 0;
            const auto [sp_end, sec] = std::from_chars(val.data(), val.data() + val.size(), seed);
            if (val.empty() || sec != std::errc{} || sp_end != val.data() + val.size()) warn("'asymmetry_seed' needs a whole number");
            else r.design.raw.asymmetry_seed = seed;
            continue;
        }
        if (key.starts_with("residual.")) { // ADR-2403: residual.<position> x y z, mm
            const std::string_view idx = key.substr(9);
            std::size_t at = 0;
            const auto [ie, iec] = std::from_chars(idx.data(), idx.data() + idx.size(), at);
            const std::size_t n = residual_size();
            if (idx.empty() || iec != std::errc{} || ie != idx.data() + idx.size() || at >= n) {
                warn(std::format("'{}' is not a template position (0 .. {})", key, n - 1));
                continue;
            }
            std::array<float, 3> o{};
            std::string_view rest = val;
            bool ok = true;
            for (int c = 0; c < 3 && ok; ++c) {
                rest = trim(rest);
                double x = 0;
                const auto [e, er] = gamut::from_chars_double(rest.data(), rest.data() + rest.size(), x);
                ok = er == std::errc{} && std::isfinite(x);
                if (ok) o[std::size_t(c)] = float(std::clamp(x, double(-kResidualLimitMm), double(kResidualLimitMm))),
                        rest = rest.substr(std::size_t(e - rest.data()));
            }
            if (!ok || !trim(rest).empty()) {
                warn(std::format("'{}' needs three numbers (x y z, mm)", key));
                continue;
            }
            if (r.design.raw.residual.size() != n) r.design.raw.residual.assign(n, {});
            r.design.raw.residual[at] = o;
            continue;
        }
        if (key.starts_with("sculpt.") || key.starts_with("sculpt_side.")) { // ADR-1641: three numbers, mm
            const bool side = key.starts_with("sculpt_side.");
            const int hi = sculpt_handle_index(key.substr(side ? 12 : 7));
            if (hi < 0) {
                warn(std::format("unknown sculpt handle '{}'", key));
                continue;
            }
            std::array<float, 3> o{};
            std::string_view rest = val;
            bool ok = true;
            for (int c = 0; c < 3 && ok; ++c) {
                rest = trim(rest);
                double x = 0;
                const auto [e, er] = gamut::from_chars_double(rest.data(), rest.data() + rest.size(), x);
                ok = er == std::errc{} && std::isfinite(x);
                if (ok) o[std::size_t(c)] = float(x), rest = rest.substr(std::size_t(e - rest.data()));
            }
            if (!ok || !trim(rest).empty()) {
                warn(std::format("'{}' needs three numbers (x y z, mm)", key));
                continue;
            }
            for (float& c : o) {
                if (std::abs(c) > kSculptLimitMm) warn(std::format("'{}' clamped to +-{} mm", key, kSculptLimitMm));
                c = std::clamp(c, -kSculptLimitMm, kSculptLimitMm);
            }
            (side ? r.design.raw.sculpt_side : r.design.raw.sculpt)[std::size_t(hi)] = o;
            continue;
        }
        double dv = 0;
        const auto [ptr, ec] = gamut::from_chars_double(val.data(), val.data() + val.size(), dv);
        const float v = float(dv);
        if (val.empty() || ec != std::errc{} || ptr != val.data() + val.size() || !std::isfinite(v)) {
            warn(std::format("'{}' needs a number", key));
            continue;
        }
        const auto set = [&](float& field, float lo, float hi) {
            if (v < lo || v > hi) warn(std::format("'{}' clamped to {} .. {}", key, lo, hi));
            field = std::clamp(v, lo, hi);
        };
        const auto find = [](const auto& names, std::string_view n, const auto& name_of) -> int {
            for (std::size_t i = 0; i < names.size(); ++i)
                if (name_of(names[i]) == n) return int(i);
            return -1;
        };
        const auto dot = key.find('.');
        const std::string_view group = key.substr(0, dot), name = dot == std::string_view::npos ? std::string_view{} : key.substr(dot + 1);
        int i = -1;
        if (key == "height") {
            if (v != 0.0f) set(r.design.raw.height_cm, 50.0f, 250.0f);
            else r.design.raw.height_cm = 0;
            continue;
        }
        if (key == "belly") {
            set(r.design.raw.belly, -1.0f, 1.0f);
            continue;
        }
        if (key == "head_size") {
            set(r.design.raw.head_size, -1.0f, 1.0f);
            continue;
        }
        if (key == "head_size_in_height") { // ADR-2651: 1 = the pinned height includes the head size
            r.design.raw.head_size_in_height = v != 0.0f;
            continue;
        }
        if (key == "age_years") { // ADR-2490: 0 an adult, 4 .. 18 a child
            set(r.design.raw.age_years, 0.0f, 18.0f);
            continue;
        }
        if (key == "asymmetry") {
            set(r.design.raw.asymmetry, 0.0f, 2.0f);
            continue;
        }
        if (group == "identity" && (i = find(identity_names(), name, [](std::string_view n) { return n; })) >= 0) {
            set(r.design.raw.identity[std::size_t(i)], -5.0f, 5.0f);
        } else if (group == "proportion" && (i = find(proportions(), name, [](const ProportionInfo& n) { return n.name; })) >= 0) {
            const ProportionInfo& pi = proportions()[std::size_t(i)];
            set(r.design.raw.proportions[std::size_t(i)], pi.min, pi.max);
        } else if (group == "girth" && (i = find(girth_names(), name, [](std::string_view n) { return n; })) >= 0) {
            set(r.design.raw.girth[std::size_t(i)], -0.3f, 0.5f);
        } else if (group == "girth_side" && (i = find(girth_names(), name, [](std::string_view n) { return n; })) >= 0) {
            set(r.design.raw.girth_side[std::size_t(i)], -0.2f, 0.2f);
        } else if (group == "face" && (i = face_shape_index(name)) >= 0) {
            set(r.design.raw.face[std::size_t(i)], -1.0f, 1.0f);
        } else if (group == "face_side" && (i = face_shape_index(name)) >= 0) {
            set(r.design.raw.face_side[std::size_t(i)], -0.5f, 0.5f);
        } else if (group == "gnm" && (i = find(gnm_identity_names(), name, [](const std::string& n) { return std::string_view(n); })) >= 0 &&
                   std::size_t(i) < kGnmIdentityCount) {
            set(r.design.raw.gnm[std::size_t(i)], -kGnmLimit, kGnmLimit);
        } else if (group == "brow" && (i = brow_control_index(name)) >= 0) {
            const BrowControlInfo& bc = kBrowControls[std::size_t(i)];
            set(r.design.raw.brows.*bc.field, bc.min, bc.max);
        } else if (group == "brow_side" && (i = brow_side_control_index(name)) >= 0) {
            const BrowSideControlInfo& bc = kBrowSideControls[std::size_t(i)];
            set(r.design.raw.brow_side.*bc.field, -bc.limit, bc.limit);
        } else if (group == "detail" && (i = detail_control_index(name)) >= 0) {
            set(r.design.raw.detail.*kDetailControls[std::size_t(i)].field, -1.0f, 1.0f);
        } else if (group == "genitals" && (i = genital_control_index(name)) >= 0) {
            const GenitalControlInfo& gc = kGenitalControls[std::size_t(i)];
            set(r.design.raw.genitals.*gc.field, gc.min, gc.max);
        } else if (group == "slider" && (i = slider_index(name)) >= 0) {
            const SliderInfo& si = sliders()[std::size_t(i)];
            set(r.design.sliders.value[std::size_t(i)], si.min, si.max);
        } else {
            warn(std::format("unknown parameter '{}'", key));
        }
    }
    if (!saw_model) r.warnings.emplace_back("missing 'model mimic' line");
    return r;
}

// ---- Edit history (ADR-2662) -----------------------------------------------------------------

EditHistory::EditHistory(std::size_t limit) : limit_(std::max<std::size_t>(limit, 2)) {}

void EditHistory::reset(const CharacterState& state, std::string label) {
    entries_.clear();
    entries_.push_back({state, std::move(label)});
    cursor_ = 0;
}

bool EditHistory::commit(const CharacterState& state, std::string label, bool merge) {
    if (entries_.empty()) {
        reset(state, std::move(label));
        return true;
    }
    if (entries_[cursor_].state == state) return false;
    entries_.resize(cursor_ + 1); // a new edit drops the redo branch
    // Merge into the last edit only when it can still be undone to the state before it.
    if (merge && cursor_ > 0 && entries_[cursor_].label == label) {
        entries_[cursor_].state = state;
        if (entries_[cursor_ - 1].state == state) { // merged back to where it started: no edit left
            entries_.pop_back();
            --cursor_;
        }
        return true;
    }
    entries_.push_back({state, std::move(label)});
    ++cursor_;
    if (entries_.size() > limit_) {
        const std::size_t drop = entries_.size() - limit_;
        entries_.erase(entries_.begin(), entries_.begin() + std::ptrdiff_t(drop));
        cursor_ -= drop;
    }
    return true;
}

std::string_view EditHistory::undo_label() const noexcept { return can_undo() ? std::string_view(entries_[cursor_].label) : std::string_view{}; }
std::string_view EditHistory::redo_label() const noexcept {
    return can_redo() ? std::string_view(entries_[cursor_ + 1].label) : std::string_view{};
}

const CharacterState* EditHistory::undo() noexcept {
    if (!can_undo()) return nullptr;
    --cursor_;
    return &entries_[cursor_].state;
}

const CharacterState* EditHistory::redo() noexcept {
    if (!can_redo()) return nullptr;
    ++cursor_;
    return &entries_[cursor_].state;
}

const CharacterState* EditHistory::current() const noexcept { return entries_.empty() ? nullptr : &entries_[cursor_].state; }

std::string describe_change(const CharacterState& a, const CharacterState& b) {
    std::vector<std::string_view> what;
    const Params &pa = a.design.raw, &pb = b.design.raw;
    if (pa.face != pb.face || pa.face_side != pb.face_side || pa.sculpt != pb.sculpt || pa.sculpt_side != pb.sculpt_side ||
        pa.head_size != pb.head_size)
        what.push_back("Face");
    if (pa.gnm != pb.gnm || pa.facs_source != pb.facs_source) what.push_back("GNM head");
    if (!(pa.brows == pb.brows) || !(pa.brow_side == pb.brow_side)) what.push_back("Brows");
    if (pa.residual != pb.residual) what.push_back("Conform");
    {
        // Everything else in the design is the body: identity, proportions, girths, sliders, detail.
        Params ra = pa, rb = pb;
        ra.face = rb.face, ra.face_side = rb.face_side, ra.sculpt = rb.sculpt, ra.sculpt_side = rb.sculpt_side;
        ra.head_size = rb.head_size, ra.gnm = rb.gnm, ra.facs_source = rb.facs_source, ra.brows = rb.brows;
        ra.brow_side = rb.brow_side, ra.residual = rb.residual;
        if (!(ra == rb) || !(a.design.sliders == b.design.sliders)) what.push_back("Body");
    }
    const Look &la = a.look, &lb = b.look;
    if (!(la.skin == lb.skin) || la.texture_size != lb.texture_size || la.wrinkles != lb.wrinkles || la.flat_color != lb.flat_color)
        what.push_back("Skin & eyes");
    if (la.hair_style != lb.hair_style || la.hair_length != lb.hair_length || la.hair_density != lb.hair_density ||
        la.hair_seed != lb.hair_seed || !(la.hair == lb.hair) || la.haircut != lb.haircut) // haircut: ADR-2671
        what.push_back("Hair");
    if (la.beard_style != lb.beard_style || !(la.beard == lb.beard)) what.push_back("Facial hair");
    if (!(la.outfit == lb.outfit)) what.push_back("Wardrobe");
    if (!(la.accessories == lb.accessories)) what.push_back("Accessories");
    if (!(la.pose == lb.pose)) what.push_back("Pose");
    if (what.size() == 1) return std::string(what.front());
    if (what.size() == 2) return std::string(what[0]) + " and " + std::string(what[1]);
    return "Edit";
}

} // namespace gamut::anatomy::mimic
