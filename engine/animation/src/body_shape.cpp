// SPDX-License-Identifier: Apache-2.0
#include "gamut/animation/body_shape.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>

namespace gamut::animation {

using math::Mat4;
using math::Vec3;

namespace {

struct Preset {
    const char* name;
    BodyShapeComponent shape;
};

BodyShapeComponent make(float height, float head, float neck, float torso, float shoulders, float chest, float waist,
                        float hips, float arms, float legs, float hands, float feet, float muscle, float weight) {
    BodyShapeComponent c;
    c.height = height;
    c.head = head;
    c.neck = neck;
    c.torso = torso;
    c.shoulders = shoulders;
    c.chest = chest;
    c.waist = waist;
    c.hips = hips;
    c.arms = arms;
    c.legs = legs;
    c.hands = hands;
    c.feet = feet;
    c.muscle = muscle;
    c.weight = weight;
    return c;
}

//                               height head  neck torso shou chest waist hips arms legs hands feet  musc  weight
const Preset kPresets[] = {
    {"average", make(1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 0.50f, 0.50f)},
    {"athletic", make(1.00f, 1.00f, 1.00f, 1.00f, 1.05f, 1.04f, 0.95f, 0.98f, 1.00f, 1.01f, 1.00f, 1.00f, 0.75f, 0.40f)},
    {"heroic", make(1.06f, 0.95f, 1.00f, 1.00f, 1.12f, 1.10f, 0.92f, 0.98f, 1.02f, 1.04f, 1.03f, 1.02f, 0.95f, 0.50f)},
    {"slender", make(1.00f, 1.00f, 1.04f, 1.01f, 0.96f, 0.95f, 0.90f, 0.97f, 1.02f, 1.03f, 0.98f, 0.98f, 0.35f, 0.20f)},
    {"heavy", make(1.00f, 1.02f, 0.95f, 1.00f, 1.04f, 1.10f, 1.25f, 1.12f, 0.98f, 0.98f, 1.03f, 1.03f, 0.45f, 0.95f)},
    {"stocky", make(0.93f, 1.02f, 0.85f, 0.98f, 1.08f, 1.06f, 1.04f, 1.03f, 0.96f, 0.93f, 1.04f, 1.03f, 0.75f, 0.70f)},
    {"child", make(0.62f, 1.30f, 0.85f, 0.95f, 0.90f, 0.95f, 1.00f, 0.95f, 0.95f, 0.90f, 0.90f, 0.90f, 0.30f, 0.45f)},
    {"elder", make(0.97f, 1.00f, 0.95f, 0.97f, 0.95f, 0.98f, 1.06f, 1.02f, 1.00f, 0.99f, 1.00f, 1.00f, 0.30f, 0.55f)},
    {"giant", make(1.35f, 0.90f, 1.00f, 1.02f, 1.10f, 1.08f, 1.02f, 1.04f, 1.03f, 1.02f, 1.10f, 1.10f, 0.85f, 0.65f)},
};
constexpr const char* kPresetNames[] = {"average", "athletic", "heroic", "slender", "heavy",
                                        "stocky",  "child",    "elder",  "giant"};
static_assert(std::size(kPresetNames) == std::size(kPresets));

struct PartName {
    std::string_view name;
    BodyPart part;
};
const PartName kParts[] = {
    {"Hips", BodyPart::Hips},          {"Spine", BodyPart::Spine},
    {"Chest", BodyPart::Chest},        {"Neck", BodyPart::Neck},
    {"Head", BodyPart::Head},          {"Shoulder", BodyPart::Shoulder},
    {"UpperArm", BodyPart::UpperArm},  {"UpperArmTwist", BodyPart::UpperArm},
    {"LowerArm", BodyPart::LowerArm},  {"LowerArmTwist", BodyPart::LowerArm},
    {"Hand", BodyPart::Hand},          {"UpperLeg", BodyPart::UpperLeg},
    {"UpperLegTwist", BodyPart::UpperLeg}, {"LowerLeg", BodyPart::LowerLeg},
    {"LowerLegTwist", BodyPart::LowerLeg}, {"Foot", BodyPart::Foot},
};

BodyPart part_of(std::string_view name) noexcept {
    if (name.size() > 2 && name[name.size() - 2] == '.' && (name.back() == 'L' || name.back() == 'R'))
        name.remove_suffix(2);
    for (const PartName& p : kParts)
        if (p.name == name) return p.part;
    return BodyPart::None;
}

// The part of the joint a segment points at: its bone runs from the joint to that child.
BodyPart segment_child(BodyPart p) noexcept {
    switch (p) {
    case BodyPart::Hips: return BodyPart::Spine;
    case BodyPart::Spine: return BodyPart::Chest;
    case BodyPart::Chest: return BodyPart::Neck;
    case BodyPart::Neck: return BodyPart::Head;
    case BodyPart::Shoulder: return BodyPart::UpperArm;
    case BodyPart::UpperArm: return BodyPart::LowerArm;
    case BodyPart::LowerArm: return BodyPart::Hand;
    case BodyPart::UpperLeg: return BodyPart::LowerLeg;
    case BodyPart::LowerLeg: return BodyPart::Foot;
    default: return BodyPart::None;
    }
}

bool is_group(BodyPart p) noexcept { return p == BodyPart::Head || p == BodyPart::Hand || p == BodyPart::Foot; }

float clampf(float v, float lo, float hi) noexcept { return std::isfinite(v) ? std::clamp(v, lo, hi) : 1.0f; }

// girth * I + (length - girth) * a a^T, times `uniform`.
Mat4 axis_scale(Vec3 a, float length, float girth, float uniform) noexcept {
    Mat4 m;
    const float d = length - girth;
    const float v[3] = {a.x, a.y, a.z};
    for (int c = 0; c < 3; ++c) {
        Vec3 col{d * a.x * v[c], d * a.y * v[c], d * a.z * v[c]};
        if (c == 0) col.x += girth;
        if (c == 1) col.y += girth;
        if (c == 2) col.z += girth;
        m.c[c] = {col * uniform, 0.0f};
    }
    return m;
}

FacePart face_of(std::string_view name) noexcept {
    if (name == "Head") return FacePart::Head;
    if (name == "Jaw") return FacePart::Jaw;
    if (name == "Eye.L" || name == "Eye.R" || name == "Eye") return FacePart::Eye;
    return FacePart::None;
}

// I + (sa - 1) a a^T + (sb - 1) b b^T for orthonormal a and b.
Mat4 two_axis_scale(Vec3 a, float sa, Vec3 b, float sb) noexcept {
    Mat4 m;
    const float av[3] = {a.x, a.y, a.z}, bv[3] = {b.x, b.y, b.z};
    for (int c = 0; c < 3; ++c) {
        Vec3 col = a * ((sa - 1.0f) * av[c]) + b * ((sb - 1.0f) * bv[c]);
        if (c == 0) col.x += 1.0f;
        if (c == 1) col.y += 1.0f;
        if (c == 2) col.z += 1.0f;
        m.c[c] = {col, 0.0f};
    }
    return m;
}

float face_k(float v) noexcept { return clampf(v, 0.75f, 1.25f); }

// Chin direction in a jaw's frame: forward and down.
Vec3 chin_axis(const BodyRig::Joint& j) noexcept { return math::normalize(j.fwd * 0.8f - j.up * 0.6f); }

// Face scale of one face joint's skin (identity elsewhere).
Mat4 face_skin(const BodyShapeComponent& c, const BodyRig::Joint& j) noexcept {
    switch (j.face) {
    case FacePart::Head: return two_axis_scale(j.side, face_k(c.face_width), j.up, face_k(c.face_length));
    case FacePart::Jaw: return two_axis_scale(j.side, face_k(c.jaw), chin_axis(j), face_k(c.chin));
    case FacePart::Eye: return Mat4::scale(Vec3{1, 1, 1} * clampf(c.eyes, 0.85f, 1.15f));
    default: return Mat4{};
    }
}

// Child offsets under a face joint follow its skin, so the eyes and jaw stay in place on a wider
// or longer face (and teeth under the jaw move with the chin).
Vec3 face_offset(const BodyShapeComponent& c, const BodyRig::Joint& parent, Vec3 t) noexcept {
    if (parent.face == FacePart::None) return t;
    return face_skin(c, parent).transform_vector(t);
}

bool face_neutral(const BodyShapeComponent& c) noexcept {
    for (const float x : {c.face_width, c.face_length, c.jaw, c.chin, c.eyes})
        if (std::abs(x - 1.0f) > 1e-4f) return false;
    return true;
}

} // namespace

bool apply_body_preset(BodyShapeComponent& c, std::string_view name) noexcept {
    for (const Preset& p : kPresets) {
        if (name != p.name) continue;
        // Presets set the body only: the face the user shaped is kept.
        const BodyShapeComponent face = c;
        c = p.shape;
        c.enabled = face.enabled;
        c.face_width = face.face_width;
        c.face_length = face.face_length;
        c.jaw = face.jaw;
        c.chin = face.chin;
        c.eyes = face.eyes;
        return true;
    }
    return false;
}

std::span<const char* const> body_preset_names() noexcept { return kPresetNames; }

bool body_is_neutral(const BodyShapeComponent& c) noexcept {
    const float v[] = {c.height, c.head, c.neck, c.torso, c.shoulders, c.chest, c.waist,
                       c.hips,   c.arms, c.legs, c.hands, c.feet};
    for (const float x : v)
        if (std::abs(x - 1.0f) > 1e-4f) return false;
    return std::abs(c.muscle - 0.5f) <= 1e-4f && std::abs(c.weight - 0.5f) <= 1e-4f && face_neutral(c);
}

BodyRig build_body_rig(const AnimationSet& set) {
    BodyRig rig;
    const std::size_t n = set.nodes.size();
    rig.joints.resize(n);
    std::vector<math::Quat> global(n);
    for (std::size_t i = 0; i < n; ++i) {
        const AnimationSet::Node& node = set.nodes[i];
        BodyRig::Joint& j = rig.joints[i];
        const bool has_parent = node.parent >= 0 && static_cast<std::size_t>(node.parent) < i;
        global[i] = math::normalize((has_parent ? global[static_cast<std::size_t>(node.parent)] : math::Quat{}) * node.rest.rotation);
        if (node.is_morph()) continue;
        j.part = part_of(node.name);
        j.face = face_of(node.name);
        const math::Quat inv = global[i].conjugate();
        j.side = math::normalize(inv.rotate(Vec3{1, 0, 0}));
        j.up = math::normalize(inv.rotate(Vec3{0, 1, 0}));
        j.fwd = math::normalize(inv.rotate(Vec3{0, 0, 1}));
        const bool parent_ok = node.parent >= 0 && static_cast<std::size_t>(node.parent) < i;
        const BodyRig::Joint* parent = parent_ok ? &rig.joints[static_cast<std::size_t>(node.parent)] : nullptr;
        if (j.part == BodyPart::Hips && !(parent && parent->body)) {
            j.pelvis = true;
            rig.valid = true;
        }
        j.body = j.pelvis || (parent && parent->body);
        j.group = is_group(j.part) ? j.part : (parent ? parent->group : BodyPart::None);
        if (j.group != BodyPart::None && !is_group(j.part)) j.part = BodyPart::None; // fingers, toes, eyes, jaw
    }
    // Bone axes: toward the segment's child joint, or the parent's axis for twist joints.
    for (std::size_t i = 0; i < n; ++i) {
        const AnimationSet::Node& node = set.nodes[i];
        if (node.is_morph() || node.parent < 0 || static_cast<std::size_t>(node.parent) >= n) continue;
        BodyRig::Joint& p = rig.joints[static_cast<std::size_t>(node.parent)];
        if (p.has_axis || segment_child(p.part) != rig.joints[i].part || rig.joints[i].part == BodyPart::None) continue;
        const Vec3 t = node.rest.translation;
        const float l = math::length(t);
        if (l < 1e-6f) continue;
        p.axis = t * (1.0f / l);
        p.has_axis = true;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const AnimationSet::Node& node = set.nodes[i];
        BodyRig::Joint& j = rig.joints[i];
        if (j.has_axis || j.part == BodyPart::None || node.parent < 0 || static_cast<std::size_t>(node.parent) >= i) continue;
        const BodyRig::Joint& p = rig.joints[static_cast<std::size_t>(node.parent)];
        if (p.part != j.part || !p.has_axis) continue; // twist joint of the same limb
        j.axis = math::normalize(node.rest.rotation.conjugate().rotate(p.axis));
        j.has_axis = true;
    }
    return rig;
}

BodyFactors body_factors(const BodyShapeComponent& c, BodyPart part, BodyPart group) noexcept {
    const float m = clampf(c.muscle, 0.0f, 1.0f) - 0.5f;
    const float w = clampf(c.weight, 0.0f, 1.0f) - 0.5f;
    const auto k = [](float v) { return clampf(v, 0.25f, 3.0f); };
    BodyFactors f;
    switch (group) {
    case BodyPart::Head: f.uniform = k(c.head); break;
    case BodyPart::Hand: f.uniform = k(c.hands); break;
    case BodyPart::Foot: f.uniform = k(c.feet); break;
    default: break;
    }
    switch (part) {
    case BodyPart::Hips:
        f.girth = k(c.hips) * (1.0f + 0.30f * w + 0.05f * m);
        f.width = k(c.hips);
        break;
    case BodyPart::Spine:
        f.length = k(c.torso);
        f.girth = k(c.waist) * (1.0f + 0.50f * w + 0.05f * m);
        break;
    case BodyPart::Chest:
        f.length = k(c.torso);
        f.girth = k(c.chest) * (1.0f + 0.25f * m + 0.25f * w);
        f.width = 1.0f + 0.5f * (f.girth - 1.0f); // shoulders sit on the ribcage
        break;
    case BodyPart::Neck:
        f.length = k(c.neck);
        f.girth = 1.0f + 0.30f * m + 0.20f * w;
        break;
    case BodyPart::Shoulder:
        f.length = k(c.shoulders);
        f.girth = 1.0f + 0.30f * m + 0.10f * w;
        break;
    case BodyPart::UpperArm:
        f.length = k(c.arms);
        f.girth = 1.0f + 0.40f * m + 0.30f * w;
        break;
    case BodyPart::LowerArm:
        f.length = k(c.arms);
        f.girth = 1.0f + 0.30f * m + 0.20f * w;
        break;
    case BodyPart::UpperLeg:
        f.length = k(c.legs);
        f.girth = 1.0f + 0.30f * m + 0.35f * w;
        break;
    case BodyPart::LowerLeg:
        f.length = k(c.legs);
        f.girth = 1.0f + 0.30f * m + 0.20f * w;
        break;
    default: break;
    }
    return f;
}

std::uint32_t apply_body_shape(const BodyRig& rig, const AnimationSet& set, const BodyShapeComponent& c,
                               std::span<NodePose> pose, std::vector<Mat4>& skin, std::vector<std::uint8_t>* animated,
                               std::vector<float>* girth) {
    const std::size_t n = std::min({rig.joints.size(), set.nodes.size(), pose.size()});
    skin.assign(set.nodes.size(), Mat4{});
    if (girth) girth->assign(set.nodes.size(), 1.0f);
    if (!rig.valid) return 0;
    const float height = clampf(c.height, 0.1f, 10.0f);
    const float legs = clampf(c.legs, 0.25f, 3.0f);
    std::uint32_t written = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const BodyRig::Joint& j = rig.joints[i];
        if (!j.body) continue;
        Vec3 t = pose[i].translation;
        if (j.pelvis) {
            // Pelvis height follows leg length; everything scales with height.
            const Vec3 rest = set.nodes[i].rest.translation;
            const float l = math::length(rest);
            if (l > 1e-6f) {
                const Vec3 d = rest * (1.0f / l);
                t = t + d * ((legs - 1.0f) * math::dot(t, d));
            }
            t = t * height;
        } else {
            const auto& p = rig.joints[static_cast<std::size_t>(set.nodes[i].parent)];
            const BodyFactors pf = body_factors(c, p.part, p.group);
            if (p.has_axis) {
                const float along = math::dot(t, p.axis);
                const Vec3 side = t - p.axis * along;
                t = p.axis * (along * pf.length) + side * pf.width;
            }
            t = face_offset(c, p, t) * (pf.uniform * height);
        }
        pose[i].translation = t;
        const BodyFactors f = body_factors(c, j.part, j.group);
        skin[i] = j.has_axis ? axis_scale(j.axis, f.length, f.girth, f.uniform * height)
                             : Mat4::scale(Vec3{1, 1, 1} * (f.girth * f.uniform * height));
        if (j.face != FacePart::None) skin[i] = skin[i] * face_skin(c, j);
        if (girth) (*girth)[i] = f.girth * f.uniform * height;
        if (animated && i < animated->size()) (*animated)[i] = 1;
        ++written;
    }
    return written;
}

void register_body_shape_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        static const std::string presets = [] {
            std::string s = "Presets (Luau entity:set_body_preset): ";
            for (std::size_t i = 0; i < std::size(kPresetNames); ++i) s += (i ? ", " : "") + std::string(kPresetNames[i]);
            return s;
        }();
        const scene::FieldOptions scale{.min = 0.5f, .max = 1.5f, .speed = 0.005f};
        auto opt = [&](const char* tip) {
            scene::FieldOptions o = scale;
            o.tooltip = tip;
            return o;
        };
        scene::Schema<BodyShapeComponent>("BodyShape", "Animation")
            .field(&BodyShapeComponent::enabled, "enabled", {.tooltip = presets.c_str()})
            .field(&BodyShapeComponent::height, "height", opt("Overall scale; feet stay on the ground"))
            .field(&BodyShapeComponent::head, "head", opt("Head size (eyes, jaw and attachments under Head)"))
            .field(&BodyShapeComponent::neck, "neck", opt("Neck length"))
            .field(&BodyShapeComponent::torso, "torso", opt("Spine and chest length"))
            .field(&BodyShapeComponent::shoulders, "shoulders", opt("Shoulder width"))
            .field(&BodyShapeComponent::chest, "chest", opt("Chest girth"))
            .field(&BodyShapeComponent::waist, "waist", opt("Waist girth"))
            .field(&BodyShapeComponent::hips, "hips", opt("Hip width and girth"))
            .field(&BodyShapeComponent::arms, "arms", opt("Arm length"))
            .field(&BodyShapeComponent::legs, "legs", opt("Leg length; the pelvis rises with it"))
            .field(&BodyShapeComponent::hands, "hands", opt("Hand and finger size"))
            .field(&BodyShapeComponent::feet, "feet", opt("Foot size"))
            .field(&BodyShapeComponent::muscle, "muscle",
                   {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "0 slight, 0.5 average, 1 heavily muscled"})
            .field(&BodyShapeComponent::weight, "weight", {.min = 0, .max = 1, .speed = 0.005f, .tooltip = "0 lean, 0.5 average, 1 heavy"})
            .field(&BodyShapeComponent::face_width, "face_width",
                   {.min = 0.75f, .max = 1.25f, .speed = 0.005f, .tooltip = "Face width; eyes and jaw move with it"})
            .field(&BodyShapeComponent::face_length, "face_length", {.min = 0.75f, .max = 1.25f, .speed = 0.005f, .tooltip = "Face and head height"})
            .field(&BodyShapeComponent::jaw, "jaw", {.min = 0.75f, .max = 1.25f, .speed = 0.005f, .tooltip = "Jaw width (needs skin on the Jaw joint)"})
            .field(&BodyShapeComponent::chin, "chin", {.min = 0.75f, .max = 1.25f, .speed = 0.005f, .tooltip = "Chin length, forward and down"})
            .field(&BodyShapeComponent::eyes, "eyes", {.min = 0.85f, .max = 1.15f, .speed = 0.002f, .tooltip = "Eyeball size"})
            .commit();
    });
}

} // namespace gamut::animation
