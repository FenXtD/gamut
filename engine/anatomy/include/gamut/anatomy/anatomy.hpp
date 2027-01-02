// SPDX-License-Identifier: Apache-2.0
// Gamut Anatomy (ADR-0600): Gamut's own parametric human generator.
//
// One embedded template (engine/anatomy/data/template.bin, baked by tools/anatomy/bake_template.py)
// holds Mannequin M's skinned surface and a Mannequin F target carried onto the same topology.
// generate() blends the two by `sex`, then deforms every vertex through its own skin weights:
// each influencing bone widens the vertex about its cross-section centre (frame, fullness,
// muscle and regional bells), stretches it by the bone's length/width scales and maps it back
// through the scaled skeleton. Topology, UVs and skin weights are the template's, so every body
// is a drop-in for the starter clips, controllers, sockets and ragdolls, and one body costs a
// single pass over ~13.5k vertices (well under a millisecond per thousand vertices).
//
// Provenance: the mannequins are Gamut's own builds (tools/characters) whose proportions were
// fitted from MakeHuman's CC0 asset library. No MakeHuman code or data is read at runtime;
// MakeHuman stays an optional import/export format (gamut::human), not the internal model.
#pragma once
#include "gamut/core/math.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::anatomy {

// Every slider is -1 .. 1 (0 = average) except height (centimetres) and sex (0 .. 1).
struct BodyParams {
    float height_cm{175.0f};
    float sex{1.0f}; // 0 = the female profile set, 1 = the male one; values between blend them
    // Body
    float frame{0}, fullness{0}, muscle{0};
    // Torso
    float shoulders{0}, chest{0}, bust{0}, waist{0}, hips{0}, seat{0}, torso_depth{0}, torso_length{0}, belly{0};
    // Legs
    float leg_length{0}, thigh_length{0}, thighs{0}, knees{0}, calves{0}, ankles{0}, foot_length{0}, foot_width{0};
    // Arms
    float arm_length{0}, upper_arms{0}, forearms{0}, wrists{0}, hand_size{0}, finger_length{0};
    // Head and neck
    float neck_length{0}, neck_width{0}, head_size{0}, head_width{0}, jaw{0};
    // Face (ADR-0606): sculpted features on the head's front.
    float nose_length{0}, nose_width{0}, nose_bridge{0}, brow_ridge{0}, cheekbones{0}, eye_depth{0};
    float lip_fullness{0}, mouth_width{0}, chin{0};

    [[nodiscard]] bool operator==(const BodyParams&) const noexcept = default;
};

struct ParamInfo {
    std::string_view id;    // stable key used by .gbody files, the CLI and Luau ("leg_length")
    std::string_view label; // "Leg length"
    std::string_view group; // "Body", "Torso", "Legs", "Arms", "Head", "Face"
    float min{-1}, max{1}, neutral{0};
    float BodyParams::*field{nullptr};
};

// All sliders in display order.
[[nodiscard]] std::span<const ParamInfo> parameters() noexcept;
[[nodiscard]] const ParamInfo* find_parameter(std::string_view id) noexcept;
// Every field clamped to its range; non-finite values take the neutral value.
[[nodiscard]] BodyParams clamp(const BodyParams& p) noexcept;

// Named starting points (Average male, Average female, Athletic, Heavy, Slender, Child-like ...).
struct Preset {
    std::string_view id, label;
    BodyParams params;
};
[[nodiscard]] std::span<const Preset> presets() noexcept;
[[nodiscard]] const Preset* find_preset(std::string_view id) noexcept;

// Text form: one "id value" pair per line, '#' comments; unknown ids are reported.
[[nodiscard]] std::string write_params(const BodyParams& p);
struct ParseResult {
    BodyParams params;
    std::vector<std::string> warnings;
};
[[nodiscard]] ParseResult parse_params(std::string_view text);

// Joint indices of one skinned vertex (ADR-1121): 16-bit, so a body can carry up to 65,536 joints
// (face, muscle and helper joints on top of the 60-joint layout), as glTF's JOINTS_0 allows.
// Up to eight influences per vertex (ADR-1132), heaviest first; unused slots have weight 0 and
// name joint 0. GLB export writes slots 4..7 as JOINTS_1/WEIGHTS_1 when any vertex uses them.
inline constexpr int kSkinInfluences = 8;
using SkinJoints = std::array<std::uint16_t, std::size_t(kSkinInfluences)>;
using SkinWeights = std::array<float, std::size_t(kSkinInfluences)>;
inline constexpr std::uint32_t kMaxBodyJoints = 65536;

struct Joint {
    std::string name;
    int parent{-1};
    math::Vec3 translation; // local, metres
    math::Quat rotation;    // local rest rotation (identical to the starter layout's)
    math::Vec3 world_position;
    math::Quat world_rotation;
};

// Equipment attachment point (Socket.Hand.R ...), local to a joint; parent -1 = the character root.
struct Socket {
    std::string name;
    int parent{-1};
    math::Vec3 translation;
    math::Quat rotation;
};

struct GenerateOptions {
    int offset_smoothing{12}; // passes over the deformation offsets (0 = raw per-bone result)
};

struct GenerateStats {
    std::uint32_t vertices{0};
    double milliseconds{0};
};

// Which base model a Body was generated from. Mannequin = the parametric template above;
// Mimic = MIMIC Human (gamut/anatomy/mimic.hpp, ADR-0610). Both share the 60-joint layout.
enum class Model : std::uint8_t { Mannequin = 0, Mimic = 1 };

// MIMIC eyebrow groom (ADR-0630): the strand brows' shape. Values are clamped to the ranges given.
struct BrowShape {
    float density{1.0f};   // hair count relative to 650 per brow (0.2 .. 1.6)
    float thickness{1.0f}; // brow height across the arc (0.5 .. 1.4)
    float arch{0.0f};      // -1 flat .. 0 natural .. 1 high arch (peak lift 1 .. 7 mm)
    float length{1.0f};    // hair length (0.6 .. 1.5)
    float height{0.0f};    // -1 .. 1: the whole brow 5 mm lower .. 5 mm higher over the eye (ADR-0690)
    float tail{0.0f};      // -1 .. 1: the tail 3 mm higher (straighter) .. 3 mm lower (droop) (ADR-0690)
    float inner{0.0f};     // -1 .. 1: the medial head 4 mm farther from .. 4 mm nearer the midline (ADR-1365)
    float outer{0.0f};     // -1 .. 1: the tail ends 6 mm shorter .. 6 mm longer (ADR-1365)
    [[nodiscard]] BrowShape clamped() const noexcept;
    [[nodiscard]] bool operator==(const BrowShape&) const noexcept = default;
};
// Left-right brow differences (ADR-1365), like Params::face_side: the character's left brow (+x)
// grows from BrowShape + BrowSide and the right one from BrowShape - BrowSide (each then clamped).
// thickness is clamped to -0.2 .. 0.2, the others to -0.5 .. 0.5; density and hair length are shared.
struct BrowSide {
    float thickness{0}, arch{0}, height{0}, tail{0}, inner{0}, outer{0};
    [[nodiscard]] BrowSide clamped() const noexcept;
    [[nodiscard]] bool operator==(const BrowSide&) const noexcept = default;
};
// The groom one brow grows from: side 0 is the character's left (+x), side 1 the right.
[[nodiscard]] BrowShape brow_for_side(const BrowShape& shape, const BrowSide& sides, int side) noexcept;

// MIMIC scalp groom (ADR-0638): how a hairstyle is cut, combed and coloured, on top of the style's
// own defaults. Every field's neutral value leaves the style as designed, so a shape can move
// between styles. Ranges are in mimic::hair_controls(); clamped() applies them.
struct HairShape {
    // Length, as multipliers of the style's length.
    float top{1.0f};    // crown and top (0.2 .. 2.5)
    float fringe{1.0f}; // front hairline / bangs (0.2 .. 2.5)
    float sides{1.0f};  // temples and over the ears (0.2 .. 2.5)
    float back{1.0f};   // back of the head and nape (0.2 .. 2.5)
    float fade{0.0f};   // 0 .. 1: clipper fade, sides and back short toward the hairline
    float layers{0.0f}; // 0 .. 1: length varies strand to strand (choppy, layered ends)
    // Combing.
    float part{0.0f};    // -1 .. 1: moves the parting (head mm x 45), + = character's left
    float sweep{0.0f};   // -1 forward (fringe) .. 1 back (slicked)
    float volume{0.0f};  // -1 flat .. 1 full: root lift and how far the mass stands off the head
    float gravity{0.0f}; // -1 stiff .. 1 heavy
    float frame{0.0f};   // -1 tucked behind the ears .. 1 falling forward round the face (ADR-0640)
    float bang_side{0.0f}; // -1 .. 1: forward-swept bangs fall toward the character's right / left,
                           // longer on that side (ADR-0672)
    float tuck{0.0f};      // -1 .. 1: hair tucked behind the character's right / left ear (ADR-0672)
    // Tied hair (ADR-2650), used by the ponytail: where the tie sits, how strongly the hair on the
    // top parts at `part` before it is combed back, and how much of the front hairline is left out
    // of the tie as loose face-framing locks.
    float tie_height{0.0f}; // -1 at the nape .. 0 above the occiput .. 1 high on the crown
    float tie_part{0.0f};   // 0 combed straight back .. 1 parted at `part`, sweeping out to the sides
    float loose{0.0f};      // 0 .. 1: share of the temple and sideburn locks left hanging free
    // Texture.
    float curl{0.0f};      // 0 straight .. 1 tight: wave / curl amplitude
    float curl_size{1.0f}; // 0.3 .. 3: curl wavelength and radius
    float frizz{0.0f};     // 0 .. 1: flyaways and strand noise
    float width{1.0f};     // 0.5 .. 2: card width (clump size)
    float clump{0.0f};     // 0 .. 1: strands gather into locks toward their tips (ADR-0676)
    float wisp{0.0f};      // 0 .. 1: cut ends (bangs, bob line) break into tapered pieces of uneven length (ADR-0678)
    // Hairline.
    float hairline{0.0f};  // -1 low .. 1 high (about 12 mm)
    float recession{0.0f}; // 0 .. 1: temples recede (Norwood-style M shape)
    float crown{0.0f};     // 0 .. 1: crown thins out, then goes bald
    // Colour on top of the hair colour.
    float grey{0.0f};  // 0 .. 1: fraction of grey and white strands
    float roots{0.0f}; // 0 .. 1: darker roots
    float tips{0.0f};  // -1 darker .. 1 lighter (sun-bleached) ends
    float shine{0.0f}; // -1 matte .. 1 glossy: the hair part's roughness, 0.6 at 0 (ADR-0777)
    // 0 .. 1: strand bundles (ADR-0780). Above 0 the outer card layers are replaced by thin tapered
    // strand ribbons that follow each card (a `hair_strands` part); the innermost layer stays as
    // cards for coverage. The value scales the strands per card (1: about one per 0.5 mm of card).
    float strands{0.0f};
    // Dye (ADR-1800), as MetaHuman's hair colour overrides: a root-to-tip ombre toward a second
    // colour, highlight streaks in a third, and a face-framing region in the highlight colour.
    // Colours are linear RGB; every neutral leaves the hair its natural colour.
    float ombre{0.0f};          // 0 .. 1: how far the ends take the ombre colour
    float ombre_shift{0.5f};    // 0 .. 1: where along the strand the blend is centred (0 roots, 1 ends)
    float ombre_contrast{0.5f}; // 0 .. 1: soft (blend over the whole strand) .. sharp (a dip-dye line)
    float ombre_r{0.55f}, ombre_g{0.40f}, ombre_b{0.22f};
    float highlights{0.0f};     // 0 .. 1: share of the hair in highlight streaks (sections of locks)
    float face_frame{0.0f};     // 0 .. 1: the front hairline's locks in the highlight colour ("money piece")
    float highlight_r{0.42f}, highlight_g{0.29f}, highlight_b{0.15f};
    [[nodiscard]] HairShape clamped() const noexcept;
    [[nodiscard]] bool operator==(const HairShape&) const noexcept = default;
};

// MIMIC facial-hair groom (ADR-0638); mimic::beard_controls() lists the ranges.
struct BeardShape {
    float length{1.0f};   // multiplier of the style's length (0.3 .. 3)
    float density{1.0f};   // 0.2 .. 2
    float moustache{1.0f}; // moustache coverage (0 .. 1.5; 0 = shaved upper lip)
    float cheeks{0.0f};    // -1 low .. 1 high cheek line
    float neck{0.0f};      // -1 short .. 1 down the throat
    float curl{0.0f};      // 0 .. 1
    float width{1.0f};     // card width (0.5 .. 2)
    float grey{0.0f};      // 0 .. 1 grey strands (independent of the scalp)
    [[nodiscard]] BeardShape clamped() const noexcept;
    [[nodiscard]] bool operator==(const BeardShape&) const noexcept = default;
};

// A range of Body::indices drawn with one material (MIMIC eyes, ADR-0611). The skin is always
// parts[0] and starts at index 0; an empty `parts` means the whole mesh is skin.
struct BodyPart {
    std::string name;              // "skin", "eye_socket", "eye_sclera", "eye_iris", "eye_pupil", "eye_cornea"
    std::uint32_t first_index{0}; // into Body::indices
    std::uint32_t index_count{0};
    std::array<float, 4> base_color{1, 1, 1, 1}; // linear RGBA; alpha < 1 blends
    float roughness{0.6f};
    float metallic{0.0f}; // glTF metallicFactor without an orm texture (accessories, ADR-0673)
    // Indices into Body::textures, -1 = none (MIMIC materials, ADR-0613). With a texture the
    // factors above multiply it, as in glTF. `orm`: R occlusion, G roughness, B metalness.
    int base_color_texture{-1}, normal_texture{-1}, orm_texture{-1};
    bool double_sided{false}; // thin geometry seen from both sides (lashes)
    float alpha_cutoff{0};    // > 0: the base-colour texture's alpha cuts out below it (hair cards, glTF MASK)
    // MIMIC wardrobe (ADR-0770). `open`: a garment shell, open at its hems by design, so
    // validate() does not require its edges to close. `hidden`: skin covered by clothing; kept in
    // the body (the skin stays closed for validate, simulation and measurement) but not drawn
    // or exported.
    bool open{false};
    bool hidden{false};
};

// An RGBA8 image a BodyPart samples with TEXCOORD_0 (row 0 = v 0); write_glb() embeds it as PNG.
struct Texture {
    std::string name;
    std::uint32_t width{0}, height{0};
    std::vector<std::uint8_t> rgba; // width * height * 4
};

// A coarser level of detail (MIMIC, ADR-0620): triangles over the SAME vertices as Body::indices,
// so skinning, morph targets and UVs carry over unchanged (the engine's LODs are index-only too).
// parts[k] = {first, count} into `indices` for Body::parts[k]; count 0 = the part is dropped.
struct BodyLod {
    std::vector<std::uint32_t> indices;
    std::vector<std::array<std::uint32_t, 2>> parts;
    float max_error{0};  // metres: farthest kept-part vertex of LOD 0 from this level's surface
    float face_error{0}; // the same over the head (Head, Jaw and eye joints)
    float screen_coverage{0}; // suggested switch: use this level below this fraction of screen height
};

// MIMIC animated wrinkle maps (ADR-0696): indices into Body::textures, -1 = none. `normal[k]` and
// `color[k]` are the skin's normal and base-colour maps with wrinkle set k (WM1..WM3, CM1..CM3)
// in; `mask` holds the sixteen region masks, four per RGBA texture (mimic::wrinkle_regions()).
inline constexpr std::size_t kWrinkleMaskTextures = 4;
struct WrinkleTextures {
    std::array<int, 3> normal{-1, -1, -1}, color{-1, -1, -1};
    std::array<int, kWrinkleMaskTextures> mask{-1, -1, -1, -1};
    [[nodiscard]] bool ok() const noexcept { return normal[0] >= 0; }
};

struct Body {
    Model model{Model::Mannequin};
    std::vector<Joint> joints; // the 60-joint layout in starter order, then any added joints (ADR-1121)
    std::vector<math::Vec3> positions, normals;
    std::vector<std::array<float, 2>> uvs;    // the template's UV layout (stable across bodies)
    std::vector<std::uint32_t> indices;       // triangles, counter-clockwise from outside
    std::vector<SkinJoints> skin_joints;
    std::vector<SkinWeights> skin_weights;          // sum 1
    std::vector<BodyPart> parts;                    // material ranges of `indices` (see BodyPart)
    std::vector<Texture> textures;                  // images the parts sample (empty = flat colours)
    WrinkleTextures wrinkles;                       // MIMIC expression wrinkle maps (ADR-0696), in `textures`
    std::vector<Socket> sockets;                    // the eight starter sockets, fitted to this body
    std::vector<BodyLod> lods;                      // coarser levels (empty = LOD 0 only; ADR-0620)
    BodyParams params;                              // the (clamped) parameters it was made from
    BrowShape brows;                                // MIMIC: the brow groom it was made with (clamped)
    BrowSide brow_side;                             // MIMIC: its left-right brow differences (ADR-1365)
    HairShape hair;                                 // MIMIC: the scalp groom of its hair (hairline, recession, crown)
    // MIMIC facial hair as made by mimic::add_beard (style 0 = none): expressions() regrow it on
    // the expressed skin from these.
    BeardShape beard;
    std::uint8_t beard_style{0};
    // MIMIC nipple-areola complexes for the skin bake (ADR-0652): per side (0 = +x, the body's left)
    // the render vertex at the nipple's centre (~0u = none), the areola's semi-axes across and up
    // and the nipple radius in metres, and the form (0 masculine .. 1 feminine).
    struct NippleMarks {
        std::array<std::uint32_t, 2> vertex{~0u, ~0u};
        float across{0}, up{0}, nipple{0}, feminine{0};
    } nipples;
    // MIMIC landmark fades for the skin bake's fine relief (ADR-0662): per side (0 = the body's
    // left) the visibility of each landmark region (neck, chest, back, lumbar, elbow, knee, ankle)
    // after the Landmarks slider, and the masculine weight; `ok` is false on other models.
    struct LandmarkFade {
        bool ok{false};
        std::array<std::array<float, 7>, 2> visibility{};
        float masculine{0};
    } landmark_fade;
    // MIMIC external genitalia for the skin bake (ADR-0790): when `ok`, per skin render vertex the
    // (s, u) coordinates in template millimetres (s along the midline from the posterior commissure,
    // u from the midline; both 1e4 outside the region), the labia minora setting and the pigment
    // strength (0 .. 2). Empty and `ok` false on bodies without the detail.
    struct GenitalMarks {
        bool ok{false};
        float minora{0}, pigment{1};
        std::vector<std::array<float, 2>> su;
    } genitals;
    std::uint32_t beard_seed{0};
    float height_m{0};
    float model_scale{1.0f}; // uniform scale applied to the base model's units (MIMIC height fit)
    float age_years{0};      // MIMIC child proportions (ADR-2490): 0 an adult, else the age it was built at
    float head_scale{1.0f};  // MIMIC head size (ADR-0681): the head's scale about the Head joint
    // MIMIC upper-lid fold per side (ADR-0734; 0 = the body's left, -1 .. 1): the skin bake lowers
    // and fades the lid crease under a full lid (+) and deepens it on a hollow one (-).
    std::array<float, 2> lid_fold{0.0f, 0.0f};
    // MIMIC supratarsal crease per side (ADR-2666, FaceShape::LidCrease; -1 .. 1): the skin bake
    // deepens and darkens the crease where it is defined (+) and fades it under a hooded lid (-).
    std::array<float, 2> lid_crease{0.0f, 0.0f};
    // MIMIC mascara applied to the lashes (ADR-0671, 0 .. 1): expression rows regrow the lashes
    // with the same coat (ADR-1386).
    float mascara{0};
    // MIMIC expression source (ADR-1362, mimic::FacsSource): 0 = MHR's FACS shapes, 1 = GNM's.
    std::uint8_t facs_source{0};
    // Render subdivision levels applied by subdivide() (ADR-0791); 0 = the generated cage. MIMIC's
    // template-indexed calls (expressions, facs, pose_correctives) refuse subdivided bodies: build
    // them on the cage and carry them across with Subdivision::apply / subdivide_expressions.
    std::uint8_t subdivision{0};
    // Pose correctives for vertices added after the template (ADR-1701): per vertex, the template
    // render vertex whose corrective offset it takes (~0u = none; shorter than `positions` = the
    // rest take none). mimic::dress sets it for garment vertices, so cloth follows the skin under
    // it in mimic::pose_correctives and the run-time network.
    std::vector<std::uint32_t> corrective_source;
    GenerateStats stats;
};

// Rest skeleton only (cheap): joint transforms for `params`.
[[nodiscard]] std::vector<Joint> skeleton(const BodyParams& params);
// Vertices of the embedded template; every body shares its topology and UVs.
[[nodiscard]] std::uint32_t template_vertex_count();

[[nodiscard]] Body generate(const BodyParams& params, const GenerateOptions& options = {});

// Self-checks a body: watertight edge use, finite data, weight sums, joint bounds.
[[nodiscard]] std::vector<std::string> validate(const Body& body);

// Pose presets (ADR-0603): A-pose (rest), T-pose, Relaxed, Contrapposto, Stride, Squat, Reach.
struct PoseInfo {
    std::string_view id, label, description;
};
[[nodiscard]] std::span<const PoseInfo> poses() noexcept;
// Local joint transforms of a pose for a rest skeleton (same order as `rest`); the root is moved
// vertically so the lowest foot joint stays at its rest height. nullopt for an unknown id.
struct Pose {
    std::string name;                     // display label ("Contrapposto")
    std::vector<math::Quat> rotation;     // local
    std::vector<math::Vec3> translation;  // local
    std::vector<math::Vec3> world_position;
};
[[nodiscard]] std::optional<Pose> pose(std::span<const Joint> rest, std::string_view id);
// The same pose fitted to a body's skin (ADR-0649): arms that hang beside the body open (at most
// 20 degrees per side) until the forearm and hand clear the hips and thighs by 4 mm, so wide-hipped
// and full bodies do not push their hands into their sides. Use this whenever the skin is known.
[[nodiscard]] std::optional<Pose> pose(const Body& body, std::string_view id);
// The same from explicit turns: world_delta[j] turns joint j in its parent's rest frame (a
// rotation about axes of the rest pose's world frame, inherited by its children), then the feet
// are grounded as above (fixed display poses are built this way).
[[nodiscard]] Pose pose_from_turns(std::span<const Joint> rest, std::span<const math::Quat> world_delta, std::string name = {});
// A pose edit (ADR-0772): a preset (fitted to the skin as above), then turns, then reaches, so a
// recipe can describe any pose from a basic one. `turns` are pose_from_turns turns (rest world
// axes, inherited by children), applied after the preset's own turns of the same joint. Each
// reach is two-bone IK: the effector joint (a hand, a fingertip, a foot) is brought to the anchor
// joint's posed position plus `offset` (rest world axes, turned with the anchor), by bending the
// limb's middle joint (LowerArm / LowerLeg) and swinging its root (UpperArm / UpperLeg), with
// the elbow or knee turned towards `pole` (a rest world direction from the limb's root).
struct PoseEdit {
    struct Turn {
        std::string joint;
        math::Vec3 axis{1, 0, 0};
        float degrees{0};
        [[nodiscard]] bool operator==(const Turn&) const noexcept = default;
    };
    struct Reach {
        std::string effector, anchor;
        math::Vec3 offset{};
        math::Vec3 pole{0, -1, -0.3f};
        [[nodiscard]] bool operator==(const Reach&) const noexcept = default;
    };
    std::string base; // pose preset id, empty = the rest pose
    std::vector<Turn> turns;
    std::vector<Reach> reach;
    [[nodiscard]] bool empty() const noexcept { return base.empty() && turns.empty() && reach.empty(); }
    [[nodiscard]] bool operator==(const PoseEdit&) const noexcept = default;
};
// nullopt for an unknown preset; unknown joints are skipped. `miss_m` (optional) receives the
// largest distance left between an effector and its target (0 when every reach is in range).
[[nodiscard]] std::optional<Pose> pose(const Body& body, const PoseEdit& edit, float* miss_m = nullptr);

// Turns joints of an already posed body on top of `pose` (ADR-2634): each (joint, rotation) turns
// that joint by `rotation` (an axis-angle in the character's world frame, Y up, +Z forward) about
// its rest orientation relative to its parent, so a head turn stays a head turn whatever the
// spine is doing. World positions are then recomputed by forward kinematics; the feet are not
// re-grounded (these are small upper-body motions: gaze, breathing, reactions). Costs a few
// microseconds, against milliseconds for pose(), so a living preview fits the pose once and
// turns it every frame. Out-of-range joint indices are ignored.
struct JointTurn {
    int joint{-1};
    math::Quat rotation;
};
void add_turns(const Body& body, Pose& pose, std::span<const JointTurn> turns);

// The body's vertices and normals in `pose` (linear blend skinning on the CPU; about a
// millisecond for the template). `positions`/`normals` are resized to the vertex count.
void skin(const Body& body, const Pose& pose, std::vector<math::Vec3>& positions, std::vector<math::Vec3>& normals);

// A sampled animation on a Body's joints and face (MIMIC Capture, ADR-0623; gamut/anatomy/capture.hpp
// makes them from BVH and ARKit face tracks). write_glb exports each as LINEAR keys.
struct MotionClip {
    std::string name;
    std::vector<float> times;                 // seconds, ascending, starting at 0
    std::vector<math::Quat> rotations;        // times.size() * joint count, local (empty = no joints)
    std::vector<math::Vec3> root_translation; // times.size() (empty = the root stays)
    // Local translations of every joint (ADR-1752), times.size() * joint count; empty = each joint
    // keeps its rest translation (the root's still comes from root_translation). Soft-tissue jiggle
    // joints (tissue::bake_jiggle) move this way; write_glb exports a channel per joint that moves.
    std::vector<math::Vec3> translations;
    // Which joints the clip keys (ADR-1752), one flag per joint; empty = every joint. A clip read
    // from a GLB (read_clips) keys only the joints its channels target, so a face clip that turns
    // the jaw alone stays a layer and write_glb writes no rest rotations over the body.
    std::vector<std::uint8_t> keyed;
    std::vector<float> face_weights;          // times.size() * expression_names().size() (empty = none)
    // Ground-level character root (ADR-1161): where the character stands on the floor (y = 0)
    // and which way it faces (radians about +Y), the parent of the root joint. write_glb puts it
    // on the character's root node, so `root_motion` states take clean travel from it. Both
    // empty = no trajectory (the root joint carries all the motion); otherwise times.size().
    std::vector<math::Vec3> trajectory;
    std::vector<float> trajectory_yaw;

    [[nodiscard]] bool has_trajectory() const noexcept {
        return !times.empty() && trajectory.size() == times.size() && trajectory_yaw.size() == times.size();
    }

    [[nodiscard]] std::size_t frames() const noexcept { return times.size(); }
};

// glTF 2.0 binary with one skinned primitive, the joint hierarchy (node names match the
// starter layout), inverse bind matrices and a single PBR material. `clips_from` may hold a
// starter character GLB whose animations are copied across (they target joints by name).
// `pose_clips` adds one single-key clip per pose preset ("Pose_TPose", ...); `display_pose`
// writes that pose into the joint nodes, so viewers without animation show it (the bind pose
// stays the rest pose). `face_shapes` adds the expression morph targets; `face_weights` (one
// per expression_names() entry, see expression_weights) is the mesh's default mix, 0 if absent.
// `motion` adds sampled clips (captured performances); face channels need `face_shapes`.
// `pose_network` (MIMIC only, ADR-1378) stores the whole pose-corrective network (about 5 MB,
// mimic::pose_network_blob) as the body mesh's GAMUT_pose_correctives extension for run-time
// evaluation in Gamut, in place of the per-preset "corrective_<pose>" morph targets.
// `display` (ADR-2415), when set, is written into the joint nodes in place of `display_pose`, so a
// recipe's own pose (a PoseEdit resolved with pose()) can be the shown pose.
[[nodiscard]] std::vector<std::uint8_t> write_glb(const Body& body, std::string_view name,
                                                  std::span<const std::uint8_t> clips_from = {},
                                                  math::Vec3 base_color = {0.62f, 0.60f, 0.58f},
                                                  bool pose_clips = true, std::string_view display_pose = {},
                                                  bool face_shapes = true, std::span<const float> face_weights = {},
                                                  std::span<const MotionClip> motion = {}, bool pose_network = false,
                                                  const Pose* display = nullptr);

// Clips read back from a glTF binary (ADR-1750), such as a starter character
// (project::starter_character_glb) or a saved character: each animation (only those in `names`,
// when given) is sampled at `fps` into a MotionClip on this body's joints, matched by name, with
// the root's translation keys kept relative to the file's rest and scaled by the hip-height ratio
// as write_glb copies them. Joints the file does not animate keep their rest rotation; translation
// keys on joints other than the root are ignored. Empty when the file has no usable animation.
[[nodiscard]] std::vector<MotionClip> read_clips(const Body& body, std::span<const std::uint8_t> glb, float fps = 60.0f,
                                                 std::span<const std::string_view> names = {});

// Face expressions (ADR-0606): ARKit-named blend shapes made for this body's face. Each is a
// sparse set of vertex offsets at full weight. The template has no eyeballs, lids, mouth opening
// or tongue, so its eye-look shapes and tongueOut are empty, a blink fills the eye socket and
// jawOpen stretches the closed mouth with the jaw instead of parting the lips.
struct Expression {
    std::string_view name;            // "jawOpen", "mouthSmileLeft" (Left = the character's left, +X)
    std::vector<std::uint32_t> indices; // ascending vertex indices
    std::vector<math::Vec3> position_deltas, normal_deltas;
};
// Names of the shapes expressions() makes, in its order (all 52 of ARKit's, ADR-0617). The list is the same
// for every Model; MIMIC bodies build each name from their FACS shapes (mimic::arkit_recipe).
[[nodiscard]] std::span<const std::string_view> expression_names() noexcept;
[[nodiscard]] std::vector<Expression> expressions(const Body& body);
// Positions and normals of `body` with expression weights applied (weights[i] for
// expression_names()[i]; missing entries are 0). Normals are renormalised.
void apply_expressions(const Body& body, std::span<const Expression> shapes, std::span<const float> weights,
                       std::vector<math::Vec3>& positions, std::vector<math::Vec3>& normals);

// Per-frame expression evaluation (MIMIC M4): keeps the expressed positions and normals between
// frames and only rewrites the vertices the shapes touch, so driving all 52 ARKit channels costs
// a fraction of a full copy. `body` and `shapes` must outlive the evaluator and stay unchanged.
// Deltas are stored as 16-bit integers with a per-shape scale (as MetaHuman's RigLogic compresses
// blend shapes), so positions match apply_expressions to about a micrometre per shape; vertices no
// shape touches keep the body's rest values exactly.
class ExpressionEvaluator {
public:
    ExpressionEvaluator(const Body& body, std::span<const Expression> shapes);
    // weights[i] for shapes[i]; missing entries are 0. With a job system the vertices are split
    // across its workers (same results).
    void evaluate(std::span<const float> weights, jobs::JobSystem* job_system = nullptr);
    [[nodiscard]] const std::vector<math::Vec3>& positions() const noexcept { return positions_; }
    [[nodiscard]] const std::vector<math::Vec3>& normals() const noexcept { return normals_; }
    // Ascending vertices any shape moves: everything else always equals the body's rest values,
    // so a renderer can upload just these.
    [[nodiscard]] std::span<const std::uint32_t> touched() const noexcept { return touched_; }

private:
    // Vertex-major quantised deltas: for touched vertex t, entries [start_[t], start_[t + 1]) in
    // shape order, so each vertex is summed in registers and written once. One entry is one
    // 12 bytes: position delta in int16s 0-2, normal delta in 3-5 (the array has 4 spare int16s
    // at the end, so 8-byte vector loads never run past it).
    std::vector<std::int16_t> deltas_;
    std::vector<std::uint16_t> entry_shape_;
    const Body* body_;
    std::size_t shape_count_{0};
    std::vector<float> scale_p_, scale_n_; // per shape: delta = int16 * scale
    std::vector<std::uint32_t> touched_, start_;
    std::vector<math::Vec3> positions_, normals_;
};

// Render subdivision (ADR-0791): Loop subdivision of the skin and every part welded to it (eye
// sockets, mouth cavity), like the SubD levels of Character Creator 5 and Daz Genesis. Each level
// splits every triangle of those parts into four and smooths the surface (Loop's rules, with
// cubic boundary rules on open edges); other parts (eyes, teeth, lashes, hair, garments) keep
// their triangles. Vertex k of the input stays vertex k of the output (moved by the smoothing), so
// Body::lods, the nipple marks and other per-vertex records stay valid; new edge vertices are
// appended. UVs are interpolated linearly across each edge (seams stay where they were) and skin
// weights are blended from the same stencil (the four largest kept). Every new vertex is a fixed
// linear combination of old ones, recorded in Subdivision, so blend shapes and pose-corrective
// offsets made for the cage map onto the subdivided body exactly.
struct SubdivisionLevel {
    std::uint32_t from_vertices{0};          // vertices before this level
    std::vector<std::uint32_t> start;        // per output vertex: its row in src / weight
    std::vector<std::uint32_t> src;          // input vertices
    std::vector<float> weight;               // matching weights (sum 1 per row)
};
struct Subdivision {
    std::vector<SubdivisionLevel> levels;
    // Per-vertex data of the cage (positions, offsets) carried through every level.
    [[nodiscard]] std::vector<math::Vec3> apply(std::span<const math::Vec3> cage) const;
    [[nodiscard]] std::uint32_t vertices() const noexcept;
};
// `levels` 0 .. 2 (clamped; level 2 of a MIMIC body has about 0.53 million vertices). Bake textures,
// grow hair and add LODs on the cage first; the result keeps them.
[[nodiscard]] Body subdivide(const Body& body, int levels, Subdivision* stencil = nullptr);
// Blend shapes of the cage (expressions(), mimic::facs()) carried onto the subdivided body.
[[nodiscard]] std::vector<Expression> subdivide_expressions(const Subdivision& stencil, std::span<const Expression> shapes);

// Named mixes of the shapes for previews and tests ("smile", "surprise" ...).
struct ExpressionPreset {
    std::string_view id, label;
};
[[nodiscard]] std::span<const ExpressionPreset> expression_presets() noexcept;
// One weight per expression_names() entry for a preset id (all 0 for "neutral" or an unknown id).
[[nodiscard]] std::vector<float> expression_weights(std::string_view preset);

// Tape measurements in centimetres (circumferences are convex-hull perimeters of a slice).
struct Measurements {
    float height_cm{0}, chest_cm{0}, waist_cm{0}, hips_cm{0}, neck_cm{0}, shoulder_width_cm{0};
    float upper_arm_cm{0}, wrist_cm{0}, thigh_cm{0}, calf_cm{0}, ankle_cm{0};
    float arm_length_cm{0}, inside_leg_cm{0}, torso_length_cm{0};
    // (name, value) pairs in display order, as written by measurements_csv.
    [[nodiscard]] std::vector<std::pair<std::string_view, float>> rows() const;
};
[[nodiscard]] Measurements measure(const Body& body);
// "measurement,cm" CSV, one row per measurement.
[[nodiscard]] std::string measurements_csv(const Measurements& m);

} // namespace gamut::anatomy
