// SPDX-License-Identifier: Apache-2.0
// MIMIC Human (ADR-0610): Gamut's high-fidelity digital-human base model.
//
// One embedded asset (engine/anatomy/data/mimic_lod1.bin, baked by tools/anatomy/bake_mimic.py)
// holds an 18,439-vertex body derived from Meta's Momentum Human Rig (MHR v1.2.2, Apache-2.0):
// a watertight sculpted surface with mouth cavity, 45 identity components (20 body, 20 head,
// 5 hands), 72 FACS-style facial expressions, and skin weights remapped onto Gamut's 60-joint
// starter layout. The bake reposes MHR into the starter A-pose with elbow, knee and finger hinge
// axes matched to the starter clips, so every starter clip, controller, socket and ragdoll drives
// a MIMIC body unchanged. A regressor places the joints from the surface so the skeleton
// follows identity changes.
//
// The result is an ordinary anatomy::Body (model = Model::Mimic): skin(), pose(), measure(),
// validate(), expressions() and write_glb() all accept it. expressions() returns the same
// ARKit-named list as for the mannequin template, built from MHR's FACS shapes.
//
// Eyes, mouth interior, lashes and brows (M3), LODs (M7) and pose correctives (M6) are included;
// remaining work is tracked in docs/MIMIC_ROADMAP.md. No MHR code runs in Gamut; MHR data is
// read only by the offline bakes.
#pragma once
#include "gamut/anatomy/anatomy.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::mimic {

inline constexpr std::size_t kIdentityCount = 45; // body 0..19, head 20..39, hands 40..44
inline constexpr std::size_t kFacsCount = 72;
// GNM head identity (ADR-1361, ADR-2630): Google's GNM v4.0 identity components in gnm::identity_names()
// order (gnm::kIdentityCount = 253: head_000..112, eyes_000..002, teeth_000..009 as in the OpenXR variant,
// then the HEAD variant's head_113..169 and teeth_010..079), carried onto MIMIC's head. See Params::gnm.
// Saved by name, so files written with the 126-component OpenXR set load unchanged.
inline constexpr std::size_t kGnmIdentityCount = 253;
// The range GNM values are kept to (standard deviations). GNM's semantic sampler reaches about 8.3
// on head components and 18 on eye and teeth ones (500 draws, ADR-2630), so the old +-5 would have
// clipped sampled heads; beyond +-20 the linear model gives no plausible head.
inline constexpr float kGnmLimit = 20.0f;
// The skin shapes behind facs() and so expressions() (ADR-1362). Mhr: MHR's FACS basis. Gnm: GNM
// v4.0's expression shapes on the same FACS names (tongueWide, which GNM lacks, stays MHR's); the
// eye, mouth interior, lash, brow and beard passes run on either.
enum class FacsSource : std::uint8_t { Mhr = 0, Gnm = 1 };
// Skeletal proportions: MHR's 68 bone-length parameters (spine, neck, shoulder and hip width,
// upper/lower arm and leg, foot, hand scale, and every finger phalanx's length plus the knuckle
// offsets), in MHR order. See proportions() for names and ranges.
inline constexpr std::size_t kProportionCount = 68;
// Local girth controls (Gamut, not MHR): a smooth radial scale about one bone's axis, weighted
// by that limb's skin weights, both sides together. MHR's identity space cannot change these
// girths alone, so they complement it like MetaHuman's regional body controls. Bust is not a
// radial girth: two smooth mounds on the chest front, centred on the body's own bust points,
// projecting each up to 6 cm at the 0.5 clamp (0.12 m per unit); negative values flatten.
enum class Girth : std::uint8_t { Neck, UpperArm, Forearm, Wrist, Thigh, Calf, Ankle, Bust };
inline constexpr std::size_t kGirthCount = 8;
// Face shape controls (Gamut, ADR-0629), -1 .. 1, both sides together: local sculpts anchored on
// this face's own landmarks (nose tip, mouth rim, chin, cheekbones, jaw angles, brow), like
// MetaHuman's regional face controls. MHR's head components (identity 20..39) stay the global
// shape; these refine features on top. Eyes, lids, lashes, brows and the mouth interior are
// fitted afterwards, and the eye sockets themselves never move. See face_shapes().
enum class FaceShape : std::uint8_t {
    NoseWidth,
    NoseLength,
    NoseProjection,
    NoseBridge,
    Cheekbones,
    CheekFullness,
    JawWidth,
    ChinProjection,
    ChinHeight,
    ChinWidth,
    UpperLip,
    LowerLip,
    MouthWidth,
    BrowRidge,
    Forehead,
    // Eye region (ADR-0631): these move the eye joints, so the eyeballs, lids, lashes and brows
    // go with them.
    EyeSpacing,
    EyeHeight,
    EyeDepth,
    EyeTilt,
    // ADR-0636: scales each eye region (lids, lid opening, socket) and the eyeball about the eye
    // joint, 8 % at +1.
    EyeSize,
    // ADR-0679: opens (+) or narrows (-) the lid aperture: the upper lid rises and the lower lid
    // falls, the canthi stay put, and the lid fit then lays the margins back on the eyeball.
    EyeOpen,
    // ADR-0686: stylization controls with ranges past the realistic shapes above, for semi-real
    // and anime faces. NoseSize scales the external nose about its base (-45 % .. +25 %); LowerFace
    // lengthens (+) or shortens (-) the face below the lips by up to 9 mm; JawTaper draws the jaw
    // in towards the chin into a V (+) or squares it (-); EyeScale scales the eye region and
    // eyeball by up to 20 % (EyeSize's 8 % is the realistic range).
    NoseSize,
    LowerFace,
    JawTaper,
    EyeScale,
    // ADR-0733: the ears. EarSize scales each ear about its root by 0.85 .. 1.15 times;
    // EarProtrusion turns it out from the head by up to 15 degrees about its front attachment
    // (+, prominent ears) or pins it back, halving its offset from the skull at the back (-).
    EarSize,
    EarProtrusion,
    // ADR-0734: the upper-lid fold. + fills the upper lid so its skin hangs over the crease, with
    // an epicanthic fold over the inner canthus (monolid and East Asian lids); - hollows it
    // (deep-set lids). The baked lid crease follows (Body::lid_fold).
    LidFold,
    // ADR-0735: micro controls. Nose detail: NostrilFlare (alar base out), NoseTip (tip rotated
    // up), NoseHump (dorsal hump). Mouth detail: MouthCorners (corners up), MouthHeight (mouth up),
    // Philtrum (groove deeper). Face detail: CheekHollow (submalar hollows), ChinCleft, Temples
    // (fuller), DoubleChin (under-chin fullness).
    NostrilFlare,
    NoseTip,
    NoseHump,
    MouthCorners,
    MouthHeight,
    Philtrum,
    CheekHollow,
    ChinCleft,
    Temples,
    DoubleChin,
    // ADR-0793: structural facial ageing, the soft-tissue half of ageing that Look::age's skin
    // texture (ADR-0720) cannot show. +1 is roughly a 75-year-old's soft tissue: jowls over the
    // jaw line beside the chin, the malar fat pad descended (a deeper nasolabial line), thinner
    // lips set back with a longer upper lip, lower-lid bags, a lowered outer brow, hollower
    // temples, a drooping nose tip and turned-down mouth corners. -1 lifts and fills the same
    // regions (a youthful, tight face). Random bodies leave it at 0.
    FaceAge,
    // ADR-2666: the supratarsal crease, in the Eyelids group with LidFold. + defines it (a double
    // lid): the skin above the crease folds forward and down over it, the pretarsal skin between
    // the crease and the lash line sits back on the tarsal plate, and the baked crease deepens and
    // darkens. - hoods it: the fold hangs down over the crease and the pretarsal lid, and the
    // baked crease fades. Geometry and bake both follow Body::lid_crease. Random bodies leave it
    // at 0.
    LidCrease,
};
inline constexpr std::size_t kFaceShapeCount = 40;
struct FaceShapeInfo {
    std::string_view name;  // "nose_width", ...
    std::string_view label; // "Nose width", ...
    std::string_view group; // "Nose", "Cheeks", "Jaw", "Mouth", "Brow", "Eyes"
    float mm{0};            // peak displacement at +1 for a 63 mm eye spacing (widths: per side)
};
[[nodiscard]] std::span<const FaceShapeInfo> face_shapes() noexcept;
// Index into Params::face, or -1.
[[nodiscard]] int face_shape_index(std::string_view name) noexcept;

// Head Sculpt (ADR-1641): MetaHuman Creator's Sculpt tool. Named handles sit on the face's own
// landmarks (the MediaPipe canonical points baked onto the skin, mimic_landmarks.inc); each moves
// the skin around it by a 3D offset in head millimetres (x toward the character's left, y up, z
// forward, scaled to the face's eye spacing as the face shapes are), fading to nothing over the
// handle's radius measured along the skin, so an upper-lip handle never drags the lower lip and a
// cheek handle stops at the eye. Paired handles move both sides as mirror images; sculpt_side adds
// to the left and subtracts from the right for asymmetry. Each component is clamped to
// -kSculptLimitMm .. kSculptLimitMm, which keeps edits in a plausible human range (MetaHuman
// constrains its handles with its scan database; MIMIC has none to constrain against).
inline constexpr std::size_t kSculptHandleCount = 34;
inline constexpr float kSculptLimitMm = 12.0f;
struct SculptHandleInfo {
    std::string_view name;  // "nose_tip", ...
    std::string_view label; // "Nose tip", ...
    std::string_view group; // "Forehead", "Brows", "Eyes", "Nose", "Cheeks", "Mouth", "Jaw"
    std::uint16_t landmark; // MediaPipe canonical point (either side for paired handles)
    float radius_mm;        // falloff radius along the skin, for a 63 mm eye spacing
    bool paired;            // true: one handle per side, mirrored
};
[[nodiscard]] std::span<const SculptHandleInfo> sculpt_handles() noexcept;
// Index into Params::sculpt, or -1.
[[nodiscard]] int sculpt_handle_index(std::string_view name) noexcept;

// The eyebrow groom controls (ADR-0630), in BrowShape order: density, thickness, arch, length,
// height, tail, inner, outer.
struct BrowControlInfo {
    std::string_view name;  // "density", ...
    std::string_view label; // "Density", ...
    float min{0}, max{1}, neutral{0};
    float BrowShape::* field{nullptr};
};
[[nodiscard]] std::span<const BrowControlInfo> brow_controls() noexcept;
[[nodiscard]] int brow_control_index(std::string_view name) noexcept;
// The per-side brow controls (ADR-1365), in BrowSide order; each is -limit .. limit, 0 symmetric.
struct BrowSideControlInfo {
    std::string_view name;  // "arch", ... (as in brow_controls())
    std::string_view label; // "Arch, left minus right", ...
    float limit{0.5f};
    float BrowSide::* field{nullptr};
};
[[nodiscard]] std::span<const BrowSideControlInfo> brow_side_controls() noexcept;
[[nodiscard]] int brow_side_control_index(std::string_view name) noexcept;

// Surface micro-detail (ADR-0645, ADR-0646), each clamped to -1 .. 1; 0 is the default.
struct SkinDetail {
    float form{0};      // -1 feminine .. +1 masculine nipple-areola and navel form; `frame` drives it
    float areola{0};    // areola diameter, -1 .. +1 is 0.7 .. 1.3 times the form's default
    float nipple{0};    // nipple projection, 0.4 .. 1.6 times
    float navel{0};     // navel depth, 0.5 .. 1.5 times
    float landmarks{0}; // surface landmark strength (ADR-0645), 0 .. 2 times
    float ptosis{0};    // breast ptosis (ADR-0657): -1 lifted and firm .. +1 the lower pole and nipple fall
    float cleavage{0};  // ADR-0680: +1 pushed together and up (a push-up top) .. -1 set apart
    float bust_height{0}; // ADR-0682: the whole breast mound and its fold, -1 2.5 cm lower .. +1 2.5 cm higher
    float muscle{0};      // ADR-0698: limb muscle definition, -1 smooth .. +1 every belly and groove; the Muscle slider drives it
    float glutes{0};      // ADR-0732: buttock form, -1 flat and low (no lift, 0.4 times) .. +1 full and lifted (1.6 times)
    [[nodiscard]] SkinDetail clamped() const noexcept;
    [[nodiscard]] bool operator==(const SkinDetail&) const noexcept = default;
};

// One SkinDetail field for UIs, text and the command line (ADR-1363), in declaration order; every
// field is clamped to -1 .. 1. `slider` marks fields a measurement slider also drives (frame sets
// `form`, the Muscle slider `muscle`, Slider::Areola .. Ptosis the others): a UI that shows the
// sliders should offer the remaining fields as raw rows.
struct DetailControlInfo {
    std::string_view name;  // "areola", "glutes", ...
    std::string_view label; // "Areola size", "Buttock form", ...
    float SkinDetail::* field{nullptr};
    bool slider{false};
};
[[nodiscard]] std::span<const DetailControlInfo> detail_controls() noexcept;
[[nodiscard]] int detail_control_index(std::string_view name) noexcept;

// External genitalia and perineum (ADR-0790), off by default: the groin stays the smooth,
// non-explicit surface of the scan template unless `vulva` is above 0. The MHR identity space is
// fitted to adult scans; the detail is never applied to a child (Params::age_years, ADR-2490) or to
// a body generated shorter than kGenitalMinHeightCm. Shape controls are clamped to -1 .. 1, `vulva` to 0 .. 1.
// A body with the detail is built on a refined-groin variant of the template (more vertices, a
// different topology from the same body without it; Body::genitals.ok marks it).
inline constexpr float kGenitalMinHeightCm = 140.0f;
// Child body measurements (ADR-2490), as fractions of the standing height: the head from the vertex
// to the menton (the lowest head-weighted skin on the midline) and the leg from the floor to the
// crotch (the lowest midline skin above the knees). generate() aims these at the references.
struct AgeProportions {
    float stature_m{0}, head{0}, leg{0};
};
[[nodiscard]] AgeProportions age_proportions(const Body& body);
// The reference means and standard deviations those targets come from, for `age` (4 .. 18) and
// masculine weight (0 female .. 1 male): head/stature from Domljan et al. 2024 (sexes pooled),
// leg/stature as 1 - sitting height/stature from Fredriks et al. 2005, stature (cm) the CDC 2000
// median.
struct AgeReference {
    float stature_cm{0}, head{0}, head_sd{0}, leg{0}, leg_sd{0};
};
[[nodiscard]] AgeReference age_reference(float age, float masculine);
// The child age range the Character Creator offers (ADR-2670): is_child_age is true for
// 0 < age < 18, exactly when generate() builds a child; clamp_child_age keeps a child's age in
// kChildAgeMin .. kChildAgeMax (NaN becomes kChildAgeMin) so an edit never turns it into an adult.
inline constexpr float kChildAgeMin = 4.0f, kChildAgeMax = 17.0f;
[[nodiscard]] bool is_child_age(float age);
[[nodiscard]] float clamp_child_age(float age);
struct Genitals {
    float vulva{0};         // 0 off .. 1 full anatomical vulva, perineum and anal verge
    float mons{0};          // mons pubis fullness, 0.4 .. 1.6 times
    float labia_majora{0};  // labia majora fullness, 0.5 .. 1.5 times
    float labia_minora{0};  // -1 hidden inside the cleft .. +1 protruding past the labia majora
    float clitoral_hood{0}; // prepuce size, 0.5 .. 1.5 times
    float clitoris{0};      // glans size, 0.5 .. 1.5 times
    float anus{0};          // anal verge depth and folds, 0.4 .. 1.6 times
    float pigment{0};       // skin bake: -1 no darkening of the vulval skin .. +1 twice the default
    [[nodiscard]] Genitals clamped() const noexcept;
    [[nodiscard]] bool enabled() const noexcept { return clamped().vulva > 0.0f; }
    [[nodiscard]] bool operator==(const Genitals&) const noexcept = default;
};
// One Genitals field for UIs, text and the command line, in declaration order.
struct GenitalControlInfo {
    std::string_view name;  // "vulva", "mons", ...
    std::string_view label; // "Anatomical detail", "Mons pubis", ...
    float min{-1}, max{1};
    float Genitals::* field{nullptr};
};
[[nodiscard]] std::span<const GenitalControlInfo> genital_controls() noexcept;
[[nodiscard]] int genital_control_index(std::string_view name) noexcept;

struct Params {
    // Raw identity coefficients (roughly unit variance; -3 .. 3 covers the population).
    std::array<float, kIdentityCount> identity{};
    // Skeletal proportions in MHR units (translation channels in centimetres per unit times
    // MHR's channel weight, hand scale as log2), clamped to proportions()[i].min .. max.
    std::array<float, kProportionCount> proportions{};
    // Local girths as a fraction of the radius (0.1 = 10 % thicker), indexed by Girth, clamped to
    // -0.3 .. 0.5. Joints do not move.
    std::array<float, kGirthCount> girth{};
    // Left-right asymmetry per girth (Gamut): the left limb (or mound) uses girth + girth_side
    // and the right one girth - girth_side, each clamped to -0.3 .. 0.5; girth_side itself is
    // clamped to -0.2 .. 0.2. The neck has no sides and ignores it.
    std::array<float, kGirthCount> girth_side{};
    // Face shapes (FaceShape order), each clamped to -1 .. 1.
    std::array<float, kFaceShapeCount> face{};
    // Per-side face shapes (ADR-0723), like girth_side: the face's left half (+x) uses
    // face + face_side and its right half face - face_side, blended across the midline; each
    // clamped to -0.5 .. 0.5. Eye-region shapes move each eye joint on its own side.
    std::array<float, kFaceShapeCount> face_side{};
    // Head Sculpt handle offsets (ADR-1641), sculpt_handles() order, mm; see SculptHandleInfo.
    std::array<std::array<float, 3>, kSculptHandleCount> sculpt{};
    std::array<std::array<float, 3>, kSculptHandleCount> sculpt_side{};
    // GNM head identity (ADR-1361), in gnm::identity_names() order, standard deviations, each clamped
    // to -5 .. 5. GNM's scan-learned head space (113 skull and face components) is carried onto
    // MIMIC's head through a fixed correspondence between the two mean heads (gnm_fit()): every head
    // position moves by GNM's offset at its closest point on GNM's skin, scaled to this face's eye
    // spacing and faded out down the neck by the head skin weights, and the eye joints move with
    // GNM's eye joints. It is applied after MHR's identity and proportions and before the face
    // shapes, so the eyes, lids, lashes, brows, mouth interior, ears, hair, beard and every other
    // face system are fitted to the GNM-shaped head as usual. GNM's teeth and eyes components move
    // only GNM's own teeth and eyeballs, so they are kept and saved but have no effect here. All zero (the default) leaves the body unchanged.
    std::array<float, kGnmIdentityCount> gnm{};
    // Where facs() takes the face's skin shapes from (ADR-1362): MHR's own FACS basis (default) or
    // Google GNM's 68 expression shapes carried onto this head through the same correspondence as
    // `gnm`. Kept on the Body (Body::facs_source), so expressions(), exports and live faces follow.
    FacsSource facs_source{FacsSource::Mhr};
    // Strand eyebrow groom (ADR-0630); also shapes the painted brow under-tone.
    BrowShape brows;
    // Left-right brow differences (ADR-1365): the left brow uses brows + brow_side, the right brows - brow_side.
    BrowSide brow_side;
    // Nipples, areolae, navel and landmark strength (ADR-0646).
    SkinDetail detail;
    // External genitalia and perineum (ADR-0790); off unless genitals.vulva > 0.
    Genitals genitals;
    // Natural left-right asymmetry (ADR-0648), clamped to 0 .. 2. 0 keeps the body mirror-symmetric
    // (the reference and symmetric workflows); 1 is a typical adult: per-side face shape offsets
    // giving about 0.8 mm RMS surface asymmetry on the face (healthy adults measure 0.6-1.1 mm),
    // a dominant-side arm girth (right in 9 of 10 patterns) and small limb and bust girth offsets,
    // all added on top of girth_side. asymmetry_seed picks the pattern; the same seed gives the
    // same pattern on every platform.
    // Lower belly (ADR-0650), -1 .. 1: negative flattens the front of the abdomen towards the line
    // from the lower sternum to the pubis (-1 removes the whole bulge beyond 4 mm), positive adds a
    // rounded belly up to 3 cm forward. The flanks, hips and back do not move.
    float belly{0};
    // Head size (ADR-0681), -1 .. 1: the head, with its eyes, mouth, lashes and brows, scales about
    // the Head joint by 1 + 0.15 x (0.85 .. 1.15 times), blended down the neck by the skin weights,
    // as stylised characters' heads are larger than life. The standing height grows with it.
    float head_size{0};
    // ADR-2651: true when a pinned height_cm already includes head_size's crown rise (the feminine
    // face character sets it, as its head size only restores the head height its shape takes away),
    // so the body is scaled to leave room for the rise and stands exactly height_cm. Default false:
    // an explicit head_size makes the body taller (ADR-0681).
    bool head_size_in_height{false};
    // Child proportions (ADR-2490): 0 (the default) is an adult and changes nothing; 4 .. 18 (values
    // between 0 and 4 count as 4) builds a body of that age from the adult one. Stature, head height
    // and leg length follow paediatric references (CDC 2000 stature medians, Fredriks et al. 2005
    // sitting height ratios, Domljan et al. 2024 head canons), as offsets from this body's own adult
    // ratios so the identity's build shows through; the pelvis narrows, the eyes keep their near-adult
    // size, the face rounds (shorter nose and chin, fuller cheeks, softer brow), and below 18 the
    // genital detail, cleavage, ptosis and bust shape are forced off in generate() whatever the other
    // fields say. height_cm (or the identity's natural height) stays the adult's: the child is shorter in
    // the reference's ratio (a 170 cm adult design at 9 is about 139 cm). See the ADR for the limits.
    float age_years{0};
    float asymmetry{0};
    std::uint32_t asymmetry_seed{1};
    // Standing height in centimetres after identity; 0 keeps the identity's natural height.
    float height_cm{0};
    // Per-vertex residual (ADR-2403): an offset in mm for each template position, in
    // residual_size() order (the default template's welded positions), added after the Head
    // Sculpt so the eyes, mouth, lashes, brows and hair fit the result. Each axis is clamped to
    // +-kResidualLimitMm. It carries what the parameter spaces cannot reach (stylised and
    // non-human shapes, a scan's own detail) and is filled by conform() with
    // ConformOptions::residual. Empty (the default) or any other size has no effect. Joints do
    // not move, and bodies built on the genital template variant (ADR-0790) ignore it.
    std::vector<std::array<float, 3>> residual;

    [[nodiscard]] bool operator==(const Params&) const noexcept = default;
};
inline constexpr float kResidualLimitMm = 60.0f;
// The length Params::residual must have to apply: the default template's welded positions.
[[nodiscard]] std::size_t residual_size() noexcept;

struct Info {
    std::uint32_t vertices{0};  // render vertices (split at UV seams)
    std::uint32_t positions{0}; // welded surface points
    std::uint32_t triangles{0};
    float rest_height_m{0};     // the mean identity's standing height
    std::string_view source;    // provenance line for UIs and exported metadata
};
[[nodiscard]] const Info& info();

// Names of the identity components ("body00" ...) and FACS shapes ("jawDrop" ...), in order.
[[nodiscard]] std::span<const std::string_view> identity_names() noexcept;
[[nodiscard]] std::span<const std::string_view> facs_names() noexcept;

// One skeletal proportion control: MHR's name without the "scale_" prefix (e.g. "uparms",
// "r_index2_length"; "l_"/"r_" are the character's left/right) and MHR's validated range.
// min == max == 0 means MHR fixes it (eye scale, hip height/depth, knee knock, ankle height).
struct ProportionInfo {
    std::string_view name;
    float min{0};
    float max{0};
};
[[nodiscard]] std::span<const ProportionInfo> proportions();
// Index into Params::proportions, or -1.
[[nodiscard]] int proportion_index(std::string_view name) noexcept;

// A MIMIC body: standing on Y = 0, facing +Z, character's left = +X, metres.
[[nodiscard]] Body generate(const Params& params = {});

// How GNM's mean head was registered to MIMIC's (ADR-1361), for UIs and tests: a similarity
// (scale, pitch about +X, offset) fitted by trimmed closest-point iterations on the head, then
// the share of MIMIC's head positions whose closest GNM skin point is trusted (within 3 mm and
// facing the same way; the rest, such as the mouth cavity and the eye sockets, take the smoothed
// offsets of their neighbours) and the RMS distance over those.
struct GnmFit {
    std::uint32_t positions{0}; // MIMIC head positions the transfer moves
    float coverage{0};          // 0 .. 1: share with a trusted GNM correspondence
    float rms_mm{0};            // RMS distance to GNM's mean skin over the trusted ones
    float scale{1};             // GNM metres -> MIMIC metres
    float pitch_deg{0};         // GNM's head turned about +X onto MIMIC's
};
// Builds the correspondence on first use (about half a second, then cached).
[[nodiscard]] const GnmFit& gnm_fit();
// The nose of MIMIC's template is registered onto Google's GNM mean nose at load (ADR-2635): how
// that went, for tests and diagnostics. `scale` is the GNM nose's size on MIMIC relative to the
// eye-spacing scale; residuals are in millimetres (at a 63 mm eye spacing) where the fit holds.
struct NoseReport {
    bool grafted{false};
    std::uint32_t zone_vertices{0}, moved_vertices{0};
    float scale{1}, mean_residual_mm{0}, max_residual_mm{0};
};
[[nodiscard]] NoseReport nose_report(bool genitals = false);

// GNM identity names (gnm::identity_names()) for the text format and UIs.
[[nodiscard]] std::span<const std::string> gnm_identity_names();

// ---- Levels of detail (ADR-0620) -------------------------------------------------------
// Fills body.lods with coarser index-only levels: the skin and eye/mouth parts are simplified by
// quadric edge collapse that keeps original vertices (part borders, UV seams, the lid and lip
// openings are locked, and the head is weighted so the face keeps detail longest); lashes and brow
// hairs are thinned by whole strands, then dropped with the tear line, caruncle and mouth interior.
// Level k keeps about skin_ratio[k] of the skin's triangles. Errors are measured, not estimated.
struct LodOptions {
    std::vector<float> skin_ratio{0.5f, 0.25f, 0.12f, 0.05f}; // LOD 1, 2, 3, 4
    // Expressions to keep within each level's error (ADR-0745): every collapse must also pass the
    // distance gate with each shape that moves its neighbourhood at weight 1. Empty: rest pose only.
    std::span<const Expression> shapes{};
};
void build_lods(Body& body, const LodOptions& options = {});
// Per-expression switch error (ADR-0745): for each shape at weight 1, the farthest LOD 0 vertex the
// shape moves from `level`'s surface in that expression (metres; the LODs share the morph targets,
// so a collapsed edge can open up when a shape stretches it). Measured, as BodyLod::max_error is
// at rest. Zeros for a level the body does not have.
[[nodiscard]] std::vector<float> lod_expression_errors(const Body& body, std::span<const Expression> shapes,
                                                       std::size_t level);

// ---- Scalp hair (ADR-0622, ADR-0638) ---------------------------------------------------
// Hair cards grown on this body's own scalp: a hairline mask from the body's landmarks, strands
// combed by the style, bent by gravity and kept outside the head, neck and shoulders by a distance
// field, then laid as tapered alpha-masked ribbons textured with a procedural strand atlas.
// Grows on any identity (the mask and field are measured per body). A style is a set of defaults;
// HairShape (ADR-0638) grooms it: regional lengths, fade, layers, parting, sweep, volume,
// gravity, curl, frizz, hairline, recession, crown thinning, grey, roots and tips.
enum class HairStyle : std::uint8_t {
    None, Crop, SidePart, Bob, Long,
    // ADR-0638
    Buzz, SlickBack, Curly, Afro, Wavy, Ponytail, Pixie,
};
inline constexpr std::size_t kHairStyleCount = 12;
// "none", "crop", "side_part", "bob", "long", "buzz", "slick_back", "curly", "afro", "wavy",
// "ponytail", "pixie" (indexed by HairStyle).
[[nodiscard]] std::span<const std::string_view> hair_style_names() noexcept;
// "None", "Crop", "Side part", ... for menus.
[[nodiscard]] std::span<const std::string_view> hair_style_labels() noexcept;

// One HairShape field for UIs, text and the command line, in declaration order.
struct HairControlInfo {
    std::string_view name;  // "top", "curl", ...
    std::string_view label; // "Top length", ...
    std::string_view group; // "Length", "Combing", "Texture", "Hairline", "Colour"
    float min{0}, max{1}, neutral{0};
    float HairShape::* field{nullptr};
};
[[nodiscard]] std::span<const HairControlInfo> hair_controls() noexcept;
[[nodiscard]] int hair_control_index(std::string_view name) noexcept;

struct HairOptions {
    HairStyle style{HairStyle::SidePart};
    float length_scale{1.0f};                          // 0.3 .. 2
    float density{1.0f};                               // cards per area, 0.25 .. 2
    std::array<float, 3> color{0.09f, 0.06f, 0.045f};  // linear RGB (multiplies the atlas)
    std::uint32_t seed{1};
    std::uint32_t texture_size{1024};                  // strand atlas (square, 256 .. 4096)
    HairShape shape;                                   // groom on top of the style (ADR-0638)
    // Gravity while the hair grows, in the body's rest frame (ADR-0684). A body shown in a fixed
    // pose grows its hair with the posed head's down (its world down turned back into the head's
    // rest frame), so the hair hangs straight once posed instead of swinging out with a head tilt.
    std::array<float, 3> down{0.0f, -1.0f, 0.0f};
    [[nodiscard]] bool operator==(const HairOptions&) const noexcept = default;
};
// Appends the "hair_scalp" part (double-sided, alpha-masked) and its "HairCards" texture, and
// records options.shape in body.hair. Returns false for non-MIMIC bodies, HairStyle::None, or a
// body that already has hair.
bool add_hair(Body& body, const HairOptions& options = {});
// Carries the scalp hair of `from` onto `to`, another body from the same template without hair
// (ADR-1385): the "hair_scalp" and "hair_strands" parts, their textures and the groom record are
// copied, and every hair vertex moves by the identity change of its nearest skin vertex, so a
// reshaped body keeps its groom without growing it again. Translation only: normals, skin weights
// and collision against the new head are not redone (add_hair on the new body does that). Returns
// false if `from` has no hair, `to` already has hair, or the skins differ in topology.
bool carry_hair(const Body& from, Body& to);
// Scalp coverage per body vertex (0..1; skin vertices bound to Head, everything else 0), with
// body.hair's hairline, recession and crown.
[[nodiscard]] std::vector<float> scalp_mask(const Body& body);

// ---- Fibre groom (ADR-0783) ---------------------------------------------------------------
// The scalp groom as individual hair fibres: every grown strand of add_hair (the spine of each
// card, after clumping and collision) becomes the guide of a lock of real fibres, about 70 um
// thick, spread through the lock's elliptical cross-section, pinched toward pointed tips, with
// staggered cut ends, a slow per-fibre wander, stray flyaways and per-fibre colour variation.
// Fibres are curves, not triangles: a strand renderer (the engine's groom renderer, ADR-0369, or
// the review tool's fibre path) draws them. Deterministic for the body's skin and options, and
// the same locks as add_hair's cards, so a body may already wear its card hair.
struct FibreOptions {
    float density{1.0f};          // fibres per lock relative to real scalp density (0.05 .. 2)
    float radius_mm{0.04f};       // fibre radius at the root (East Asian hair 0.04-0.06, Caucasian 0.03-0.04)
    float tip_taper{0.25f};       // fraction of the fibre over which it tapers to a quarter of its radius
    float segment_mm{2.5f};       // target point spacing along a fibre
    float flyaways{1.0f};         // strays that leave the lock (0 none, 1 about 1.5 %)
    float wander{0.5f};           // slow per-fibre wander about the lock (0 = rigid locks)
    float color_variation{0.12f}; // per-fibre brightness variation (log-normal sigma)
    float baby_hairs{1.0f};       // fine short hairs over the hairline's soft band (0 none, 1 about 3 000, ADR-1115)
    std::uint32_t max_fibres{400000};
    [[nodiscard]] bool operator==(const FibreOptions&) const noexcept = default;
};
struct HairFibres {
    std::vector<math::Vec3> points;             // every fibre's points, root first (rest space)
    std::vector<float> radius;                  // per point (metres)
    std::vector<std::uint32_t> first;           // fibre f is points[first[f], first[f + 1])
    std::vector<std::array<float, 3>> color;    // per fibre: linear multiple-scattered colour (at the root)
    // Ombre (ADR-1800, HairShape::ombre > 0): per fibre, the colour its end blends to; empty when
    // the fibre is one colour root to tip. A point at fraction s of its fibre takes
    // mimic::hair_ombre_weight(ombre_shift, ombre_contrast, s) of it.
    std::vector<std::array<float, 3>> tip_color;
    float ombre_shift{0.5f}, ombre_contrast{0.5f};
    std::vector<std::uint8_t> layer;            // per fibre: the shell layer of its lock (0 innermost)
    std::vector<SkinJoints> skin_joints; // per point, as the body's (Head, Neck, Chest)
    std::vector<SkinWeights> skin_weights;
    [[nodiscard]] std::size_t fibres() const noexcept { return first.empty() ? 0 : first.size() - 1; }
};
// The share of a fibre's tip_color at fraction s (0 root .. 1 tip) of its length (ADR-1800): a
// smoothstep centred on `shift`, as wide as the whole strand at contrast 0, a dip-dye line at 1.
[[nodiscard]] float hair_ombre_weight(float shift, float contrast, float s) noexcept;
// Grows the fibres of `options` on `body` (with or without its hair). False for non-MIMIC bodies
// or HairStyle::None.
bool grow_hair_fibres(const Body& body, const HairOptions& options, HairFibres& out, const FibreOptions& fibre = {});

// The scalp groom's lock spines (ADR-1110): the grown, clumped and collided strands add_hair
// builds cards on and grow_hair_fibres fills with fibres, as curves for an engine groom
// (groom::layer_from_curves), so the strand simulation, skin binding, brushes and strand renderer
// work on a MIMIC Human's hair. Rest space, root on the skin first.
struct HairLocks {
    std::vector<math::Vec3> points;           // every lock's spine, root first
    std::vector<std::uint32_t> first;         // lock l is points[first[l], first[l + 1])
    std::vector<math::Vec3> normals;          // per lock: the scalp normal at the root
    std::vector<float> width;                 // per lock: card width (metres), its share of the hair
    std::vector<std::uint8_t> layer;          // per lock: shell layer (0 innermost)
    std::vector<float> shell;                 // per lock: the layer's stand-off from the skin (m); roots sit this far out
    std::vector<std::uint8_t> bang;           // per lock: 1 when it ends at the fringe line
    [[nodiscard]] std::size_t locks() const noexcept { return first.empty() ? 0 : first.size() - 1; }
};
bool grow_hair_locks(const Body& body, const HairOptions& options, HairLocks& out);

// The texture grow_hair_locks gives its spines (ADR-1127): the style's curl plus the shape's, in
// head millimetres (HairScalp::mm converts), so a strand groom built on the locks knows what the
// locks already carry and what it must add per strand.
struct HairTexture {
    float curl{0};           // lock curl amplitude 0..1
    float curl_radius_mm{0}; // lock helix radius at full amplitude
    float wave_mm{0};        // lock curl wavelength
    float flatness{0};       // 0 round helix .. 1 flat wave (the groom's curl_flatness)
    float clump{0}, frizz{0};
    float length_mm{0};      // the style's top length, length_scale applied
};
[[nodiscard]] HairTexture hair_texture(const HairOptions& options) noexcept;

// The scalp as a base for woven and gathered hair (ADR-1118): what groom::braid, gather and locs
// (gamut/groom/structure.hpp) need to build braids, ponytails, buns and locs on THIS body rather
// than on a sphere. Roots cover the groom's scalp mask (hairline, recession and crown included) at
// about `spacing_mm` apart; `distance` is the signed distance to the body's skin (metres, + outside,
// exact within about 20 head mm of it; deep inside, the distance into a core sphere), so curves can keep clear of the real head,
// ears and neck. Rest space.
struct HairScalp {
    math::Vec3 centre{};         // least-squares sphere through the scalp
    float radius{0};
    math::Vec3 up{0, 1, 0}, forward{0, 0, 1};
    math::Vec3 eyes{};           // between the eyes
    float mm{0.001f};            // metres per head millimetre (interpupillary distance / 63)
    std::vector<math::Vec3> roots, normals;
    std::vector<float> mask;     // per root: scalp coverage (0..1), 1 well inside the hairline
    std::function<float(math::Vec3)> distance;
};
bool hair_scalp(const Body& body, const HairOptions& options, HairScalp& out, float spacing_mm = 6.0f);

// ---- Wardrobe (ADR-0770) ----------------------------------------------------------------
// Clothing made for THIS body, the way MetaHuman Creator resizes an outfit to any body: each
// garment is a pattern of cut lines defined on the body's own landmarks (neck, shoulders, hip
// joints, knees, ankles) and limb axes, so it fits every identity, height and girth without
// authoring per size. The garment surface is the covered skin cut cleanly along those lines
// (exact iso-line hems, not triangle steps), offset by the fabric's ease, inflated across
// concavities the way cloth bridges them (navel, spine, between the breasts, under the
// buttocks), pushed outside the skin and every garment worn under it, then given a thickness
// (a turned-back hem facing and rim). Skin weights come from the skin under each garment
// vertex, so garments follow every starter clip and pose. Each fabric has procedural, tiling
// colour, normal and ORM maps (knit, weave, twill, fleece, rib, leather, rubber) mapped with
// cylindrical UVs whose seams sit where real garments have them (side seam, underarm, inseam).
// Skin that a garment covers well inside its hems is moved to a hidden "skin_hidden" part (not
// drawn or exported), as MetaHuman's body hidden-face map does, so it cannot poke through.
// Skirts, dresses and robes (ADR-2430) hang as a flared tube from the waist (or, for dresses and
// robes, overlapping a fitted bodice) to a hem anywhere down to the ankle, bridging the gap
// between the legs; the front follows the thighs and the back the pelvis, so it opens over
// the legs when walking and lies over the lap when seated, without a cloth simulation.
enum class Garment : std::uint8_t {
    Briefs, Socks, AnkleSocks, Leggings,
    Tank, TShirt, LongSleeve, Sweatshirt,
    Shorts, Trousers, Jeans,
    Sneakers, Boots,
    Jacket, CropTop, Belt, Strap, Gloves, // ADR-0771
    Skirt, Dress, Robe,                   // ADR-2430
    Camisole,                             // ADR-2631: level neckline, swept spaghetti straps, optional bow
};
inline constexpr std::size_t kGarmentCount = 22;
enum class Fabric : std::uint8_t { Jersey, Cotton, Denim, Fleece, Rib, Leather, Rubber, Canvas, Tartan /* ADR-2631 */ };
inline constexpr std::size_t kFabricCount = 9;
struct GarmentInfo {
    std::string_view name;  // "t_shirt", ...
    std::string_view label; // "T-shirt", ...
    std::string_view slot;  // "under", "legs", "feet", "top", "bottom", "shoes"
    Fabric fabric{Fabric::Cotton};
    std::array<float, 3> color{0.5f, 0.5f, 0.5f}; // default dye, linear RGB
    int layer{0};          // worn order: lower layers go on first, higher ones over them
    float ease_mm{3};      // distance from the skin
    float thickness_mm{1}; // fabric thickness (hem facing and rim)
    float drape_mm{10};    // how far the fabric may bridge out across concavities
};
[[nodiscard]] std::span<const GarmentInfo> garments() noexcept;
[[nodiscard]] int garment_index(std::string_view name) noexcept; // -1 if unknown
// "jersey", "cotton", "denim", "fleece", "rib", "leather", "rubber", "canvas".
[[nodiscard]] std::span<const std::string_view> fabric_names() noexcept;

struct GarmentOptions {
    Garment type{Garment::TShirt};
    std::array<float, 3> color{-1, -1, -1}; // linear RGB; negative = the garment's default
    int fabric{-1};                         // Fabric index; -1 = the garment's default
    float fit{1.0f};                        // ease and drape scale, 0.5 (snug) .. 2 (loose)
    float length{1.0f};                     // sleeve / leg / hem length scale, 0.5 .. 1.5
    // Cut overrides (ADR-0771), unset = the garment's own cut. Heights are in torso units U
    // (Neck.y - Hips.y, about 0.59 m), measured from the hip joint; widths in metres.
    std::optional<float> hem;    // tops: hem below the hips (negative = cropped above them); skirts, dresses, robes:
                                 // hem as a fraction of the way from the hip joint to the ankle (0.1 .. 1, ADR-2430)
    std::optional<float> sleeve; // tops: sleeve end, fraction of the arm (0 = sleeveless)
    std::optional<float> neck;   // tops: front neckline drop; bottoms: waist rise (negative = low rise)
    std::optional<float> plunge; // tops: extra V-neck depth at the centre front
    std::optional<float> open;   // tops: half-width of an open front (jackets worn open)
    std::optional<float> at;     // belts: band centre; straps: lowest point (front and back)
    std::optional<float> width;  // belts and straps: band width; gloves: finger coverage
    std::optional<float> offset; // straps: distance of each strap from the midline; belts: buckle x
    std::optional<float> gloss;  // 0 (matte) .. 1 (patent): lowers the fabric's roughness
    std::optional<float> collar; // tops: collar stand + folded lapel width (m) along the neckline and open front
    std::optional<float> halter; // tops: halter strap width (m); the upper edge runs level round the body at the
                                 // neckline drop (bare shoulders and back) and two straps rise to the neck (ADR-0774)
    std::optional<float> buckle; // belts: metal buckle height (m) on the centre front; straps: a slider on each (ADR-0776)
    std::optional<float> flare;  // skirts, dresses, robes: hem widening per metre of drop (ADR-2430), 0 = straight
    std::optional<float> drape;  // tops and bottoms: drape amount (ADR-1700), 0 = the fitted shell, 1 = default slack, 2 = twice
    // ADR-2631.
    std::optional<float> pleats;      // skirts, dresses, robes: pleat count round the tube (8 .. 64), unset or 0 = plain
    std::optional<float> pleat_depth; // pleat fold depth (m, 0.004 .. 0.04; default 0.014)
    std::optional<float> box;         // 1 = box pleats (symmetric), 0 = knife pleats (all folded one way, the default)
    std::optional<float> strap;       // camisoles: spaghetti strap width (m, 0.003 .. 0.03; default 0.006)
    std::optional<float> bow;         // camisoles: ribbon bow at the centre front, span in m (0 = none; default 0.028)
    std::optional<float> sole;        // shoes: sole height above the lowest foot point (m, 0.008 .. 0.06; default 0.016)
    std::optional<float> laces;       // shoes: 1 = laces over the instep (default for sneakers), 0 = none
    [[nodiscard]] bool operator==(const GarmentOptions&) const noexcept = default;
};
struct Outfit {
    std::vector<GarmentOptions> items;
    bool hide_skin{true};            // move covered skin to the hidden "skin_hidden" part
    std::uint32_t texture_size{512}; // fabric tile maps (power of two, 0 = flat colours)
    [[nodiscard]] bool operator==(const Outfit&) const noexcept = default;
};
// Named outfits: "casual" (T-shirt, jeans, socks, sneakers), "athletic", "winter", "office",
// "base" (briefs and a tank), "summer" (camisole, pleated tartan skirt, ankle socks, sneakers; ADR-2631).
struct OutfitPreset {
    std::string_view id, label;
};
[[nodiscard]] std::span<const OutfitPreset> outfit_presets() noexcept;
[[nodiscard]] Outfit outfit_preset(std::string_view id); // empty for an unknown id
struct DressStats {
    std::uint32_t garments{0};
    std::uint32_t triangles{0};    // garment triangles added
    std::uint32_t hidden_skin{0};  // skin triangles moved to "skin_hidden"
    float min_clearance_mm{0};     // smallest garment-vertex distance outside the skin at rest
                                   // (negative in the armpit and crotch folds, see `inside`)
    std::uint32_t checked{0};      // garment shell vertices measured
    std::uint32_t inside{0};       // of those, how many end inside the skin (in folds, ~0.1%)
    std::uint32_t collar_edges{0}; // neckline edges given a collar and lapels (ADR-0773)
    float ground_mm{0};            // how far shoe soles reach below the floor (Y = 0)
    std::uint32_t draped{0};       // garments given a drape settle (ADR-1700)
    float drape_max_mm{0};         // furthest a draped vertex moved from the fitted shell
    std::uint32_t long_hems{0};    // skirts, dresses and robes given a hanging tube (ADR-2430)
    std::uint32_t pleats{0};       // pleats folded into hanging tubes (ADR-2631)
    std::uint32_t straps{0};       // swept straps built (camisoles, ADR-2631)
    std::uint32_t lace_rows{0};    // lace crossings built over shoe instep (ADR-2631)
    std::uint32_t bows{0};         // ribbon bows built (ADR-2631)
    double ms{0};
};
// Adds one "cloth_<name>" part per garment (shoes add "cloth_<name>_sole" and, laced,
// "cloth_<name>_laces"; camisoles "cloth_camisole_straps" and "cloth_camisole_bow"), their fabric maps and
// (hide_skin) the "skin_hidden" part. Call before build_lods(). Returns false (body unchanged)
// for non-MIMIC bodies, an empty outfit or a body that is already dressed.
bool dress(Body& body, const Outfit& outfit, DressStats* stats = nullptr);
// Garment vertices inside the body (ADR-1700): each vertex of every "cloth_" part (outsoles and
// buckles included) is tested against the closed skin surface (the drawn and the hidden skin) by
// ray parity along three axes, the majority deciding. `positions` may hold posed positions for
// every body vertex (as anatomy::skin writes them); empty = the rest positions.
struct ClothPenetration {
    std::uint32_t checked{0}; // garment vertices tested
    std::uint32_t inside{0};  // of those, inside the skin
    std::vector<std::uint32_t> where; // body vertex index of each one inside (at most 256)
};
[[nodiscard]] ClothPenetration cloth_penetration(const Body& body, std::span<const math::Vec3> positions = {});
// The .gbody text of an outfit ("wear" lines, then "outfit.*" lines that differ from Outfit{}),
// and one line's parse: key "wear" with fields {garment, then name/value groups} or "outfit"
// {preset}, "outfit.hide_skin" {0|1}, "outfit.textures" {N}. Returns an empty string or the warning.
[[nodiscard]] std::string write_outfit(const Outfit& outfit);
[[nodiscard]] std::string parse_outfit_line(Outfit& outfit, std::string_view key, std::span<const std::string_view> fields);

// ---- Wardrobe editing (ADR-2662) -------------------------------------------------------------
// What a wardrobe editor (the Creator's Wardrobe card, scripts) needs to offer a garment's cut
// without knowing dress()'s internals: the cut overrides that garment reads, each with the range
// dress() clamps it to and the value dress() uses when it is unset (`neutral`). Setting a control
// back to its neutral clears the override, so a saved file only carries real changes.
struct GarmentControl {
    std::string_view key;     // the "wear" line key: "hem", "sleeve", ...
    std::string_view label;   // "Hem", "Sleeve length", ...
    std::string_view tooltip; // one line for UIs
    std::optional<float> GarmentOptions::* field{nullptr};
    float min{0}, max{1}, neutral{0};
    bool integer{false}; // pleat counts and on/off switches
};
// The controls `type` reads, in display order (empty for an unknown type). Fit and length are
// GarmentOptions' own fields and always apply, so they are not listed.
[[nodiscard]] std::vector<GarmentControl> garment_controls(Garment type);
// A control's current value: the override, or its neutral when unset.
[[nodiscard]] float control_value(const GarmentOptions& options, const GarmentControl& control) noexcept;
// Sets a control, clamped to its range; a value within 1e-4 of the neutral clears the override.
void set_control(GarmentOptions& options, const GarmentControl& control, float value) noexcept;
// Where a garment sits: the slot it fills. Two garments of one slot are not worn together, except
// in the "belt" slot (a belt and straps), so wear() replaces the old one.
[[nodiscard]] std::string_view garment_slot(Garment type) noexcept;
// Puts `garment` on: removes any item of the same type and, outside the "belt" slot, of the same
// slot (a new pair of shoes replaces the old one), then appends it. A dress also replaces the
// skirt or trousers worn under it, and a skirt or trousers take the dress off. Returns the number
// of items it replaced.
std::size_t wear(Outfit& outfit, const GarmentOptions& garment);
// Takes off item `index`; false when out of range.
bool take_off(Outfit& outfit, std::size_t index);
// The outfit's items in the order dress() puts them on (by layer, then as listed): what a
// wardrobe list shows from the skin outwards. Indices into outfit.items.
[[nodiscard]] std::vector<std::size_t> worn_order(const Outfit& outfit);

// ---- Facial hair (ADR-0638) --------------------------------------------------------------
// Short hair cards on the beard area the skin painter uses for stubble (jaw, chin, upper lip and
// sideburns), combed down and out over the skin and bound to the skin under each root, so they
// move with the jaw and lips in every expression.
enum class BeardStyle : std::uint8_t { None, Moustache, Goatee, ChinStrap, Short, Full, Long };
inline constexpr std::size_t kBeardStyleCount = 7;
// "none", "moustache", "goatee", "chin_strap", "short", "full", "long".
[[nodiscard]] std::span<const std::string_view> beard_style_names() noexcept;
[[nodiscard]] std::span<const std::string_view> beard_style_labels() noexcept;
// BeardShape (the facial-hair groom) is declared in anatomy.hpp so Body can record it.
struct BeardControlInfo {
    std::string_view name, label;
    float min{0}, max{1}, neutral{0};
    float BeardShape::* field{nullptr};
};
[[nodiscard]] std::span<const BeardControlInfo> beard_controls() noexcept;
[[nodiscard]] int beard_control_index(std::string_view name) noexcept;
struct BeardOptions {
    BeardStyle style{BeardStyle::Short};
    BeardShape shape;
    std::array<float, 3> color{0.09f, 0.06f, 0.045f}; // linear RGB
    std::uint32_t seed{1};
    std::uint32_t texture_size{1024}; // same strand density per texel as the scalp atlas
    [[nodiscard]] bool operator==(const BeardOptions&) const noexcept = default;
};
// Appends the "hair_beard" part and its "BeardCards" texture. False for non-MIMIC bodies,
// BeardStyle::None, or a body that already has a beard.
bool add_beard(Body& body, const BeardOptions& options = {});

// ---- Pose correctives (ADR-0621) -------------------------------------------------------
// MHR's pose-corrective network carried to the starter skeleton: per joint, the local rotation
// relative to rest as a 6D feature, a sparse layer to 3,000 ReLU units and 3,000 corrective
// blendshapes (knees, elbows, hips, shoulders, spine, neck, wrists and fingers keep their volume
// in deep bends). Offsets are relative to the rest pose (zero at rest), in the body's rest frame,
// one per body vertex (non-skin parts stay zero); add them to body.positions before skinning.
// Returns false (offsets zeroed) for bodies that are not MIMIC.
bool pose_correctives(const Body& body, const Pose& pose, std::vector<math::Vec3>& offsets);
// anatomy::skin() with pose correctives applied first; normals follow the corrected surface.
// Falls back to anatomy::skin() for other bodies.
void skin_corrected(const Body& body, const Pose& pose, std::vector<math::Vec3>& positions,
                    std::vector<math::Vec3>& normals);

// The corrective network itself, for run-time evaluation of any pose (ADR-1378): write_glb with
// `pose_network` stores it as the body mesh's GAMUT_pose_correctives extension, and Gamut's
// importer and renderer evaluate it every frame from the skin matrices, so clips, IK and edited
// poses all get MHR's correctives. Little-endian "GPCN" version 1:
//   u32 F feature joints, H hidden units, K first-layer weights, P base positions, R refined
//   positions, V vertices; f32 scale (glTF metres per asset metre)
//   F x { u16 driver, u16 parent driver (skin joint indices), f32 P[9], f32 C[9] }  row-major
//   u16[K] unit, u16[K] feature, f32[K] weight; f32[H] activations at rest
//   H x { f32 scale, u32 n, u16[n] positions, i8[n][3] offsets }   offset = i8 x scale x dh
//   R x u32[2] parents (position P + r is their mean); V x u32 position of each vertex (~0 = none)
//   "GPCE"
// The feature of joint m is the first two columns of (W[parent driver] P_m)^T (W[driver] C_m)
// minus identity, with W the world rotation deltas of the skin joints (the rotation part of the
// skin matrices); a global rotation cancels. Empty for bodies that are not MIMIC.
[[nodiscard]] std::vector<std::uint8_t> pose_network_blob(const Body& body);

// ---- MetaHuman-style measurement solve -------------------------------------------------
// Pin any subset of tape measurements (anatomy::measure(), centimetres) and solve for the most
// probable body that has them: the minimum-norm identity in MHR's statistical space plus the
// smallest skeletal proportion change (prior sigma = a quarter of MHR's range), by Gauss-Newton.
// Unpinned measurements follow their statistical correlation with the pinned ones, as in
// MetaHuman Creator's Body Params tool. A pinned height is met exactly by uniform scale.
enum class Measure : std::uint8_t {
    Height, Chest, Waist, Hips, Neck, ShoulderWidth, UpperArm, Wrist, Thigh, Calf, Ankle,
    ArmLength, InsideLeg, TorsoLength,
};
inline constexpr std::size_t kMeasureCount = 14;
// Same names and order as Measurements::rows() ("height", "chest", ...).
[[nodiscard]] std::string_view measure_name(Measure m) noexcept;
[[nodiscard]] float measurement(const Measurements& m, Measure which) noexcept;

struct Constraint {
    Measure measure{Measure::Height};
    float target_cm{0};
};

struct SolveOptions {
    int max_iterations{16}; // ADR-0732: 10 until the buttock form; the seven-pin solve now takes 12
    float tolerance_cm{0.25f};
    // Regularise toward the start parameters instead of the population mean (keeps edits made
    // elsewhere, e.g. raw components, at the cost of MetaHuman's "unpinned follow" behaviour).
    bool anchor_to_start{false};
    // Let the solve change skeletal proportions (bone lengths) as well as the identity.
    bool proportions{true};
};

struct SolveResult {
    Params params;
    Measurements achieved;
    int iterations{0};
    float worst_error_cm{0}; // over the pinned measurements
    bool converged{false};   // every pinned measurement within tolerance_cm
};
// Infeasible pins (outside the space MHR spans) return the closest body with converged = false.
[[nodiscard]] SolveResult solve(std::span<const Constraint> pinned, const Params& start = {}, const SolveOptions& options = {});

// ---- Character Creator sliders ----------------------------------------------------------
// Semantic controls layered on Params, in the units a user thinks in. Each slider is a fixed
// direction in identity/proportion space, so from_sliders() is instant and linear:
//  - "Body" globals (-1 .. 1): frame, fullness, muscle, plus bust, seat, torso depth and knees.
//    Identity directions follow Humanoit's hand-tuned MHR mapping (MIT, third_party/humanoit).
//  - "Measurements" (centimetres at the mean body): chest, waist and hips are minimum-change
//    identity directions that move their own tape measurement 1 cm while holding the other 13,
//    height included; shoulder width, arm length, inside leg and torso length are skeletal
//    directions that hold the other lengths and let height follow. Both are derived once from
//    the measurement Jacobian at the mean body (about 0.6 s on first use; prepare_sliders() does
//    it up front). Neck, upper arm, forearm (%), wrist, thigh, calf and ankle set Params::girth.
//  - "Lengths" (positive is longer): hand size in percent, foot length and per-finger length in
//    centimetres, both sides together. Raw per-side, per-phalanx control stays in proportions.
// Values are clamped to SliderInfo::min .. max; the resulting identity is clamped to +/-5 and
// proportions to MHR's limits.
enum class Slider : std::uint8_t {
    Frame,
    Fullness,
    Muscle,
    Bust,
    Seat,
    TorsoDepth,
    Knees,
    Chest,
    Waist,
    Hips,
    Neck,
    ShoulderWidth,
    UpperArm,
    Wrist,
    Thigh,
    Calf,
    Ankle,
    ArmLength,
    InsideLeg,
    TorsoLength,
    HandSize,
    FootLength,
    ThumbLength,
    IndexLength,
    MiddleLength,
    RingLength,
    PinkyLength,
    Forearm,
    // Asymmetry, left minus right: limb girths in cm (forearm in %) and hand size in %.
    UpperArmSide,
    ForearmSide,
    ThighSide,
    CalfSide,
    HandSide,
    // ADR-0639: the face's sex characteristics (-1 feminine .. +1 masculine), independent of Frame.
    FaceCharacter,
    // ADR-0646: surface micro-detail (SkinDetail), -1 .. 1.
    Areola,
    Nipple,
    Navel,
    Landmarks,
    // ADR-0650: lower belly, -1 flat .. +1 full (Params::belly).
    Belly,
    // ADR-0657: breast ptosis, -1 lifted .. +1 fallen (SkinDetail::ptosis).
    Ptosis,
};
inline constexpr std::size_t kSliderCount = 40;
struct SliderInfo {
    std::string_view name;  // "frame", "waist", "index_length", ...
    std::string_view label; // "Frame", "Waist", "Index finger length", ...
    std::string_view group; // "Body", "Measurements", "Lengths"
    std::string_view unit;  // "", "cm" or "%"
    float min{0};
    float max{0};
};
[[nodiscard]] std::span<const SliderInfo> sliders() noexcept;
// Index into Sliders::value, or -1.
[[nodiscard]] int slider_index(std::string_view name) noexcept;
struct Sliders {
    std::array<float, kSliderCount> value{}; // 0 = no change
    [[nodiscard]] bool operator==(const Sliders&) const noexcept = default;
};
// base + the slider offsets. base.height_cm is kept.
[[nodiscard]] Params from_sliders(const Sliders& sliders, const Params& base = {});
// Derives the measurement directions now instead of on first use. Thread-safe.
void prepare_sliders();

// ---- Presets, Generate and the .gbody text form ----------------------------------------
// A creator design: raw parameters plus the sliders on top (final = from_sliders(sliders, raw)).
struct Design {
    Params raw;
    Sliders sliders;
    [[nodiscard]] Params resolve() const { return from_sliders(sliders, raw); }
    [[nodiscard]] bool operator==(const Design&) const noexcept = default;
};
struct Preset {
    std::string_view id, label;
    Design design;
};
// Named starting points (average, athletic, heavy, slim, ... for both frames).
[[nodiscard]] std::span<const Preset> presets();
[[nodiscard]] const Preset* find_preset(std::string_view id) noexcept;
// A random but plausible body, the same for the same seed on every platform: identity
// components drawn from N(0, (0.8 * spread)^2) within +/-2.5 sigma, small symmetric proportion
// offsets, face shapes, a brow groom, natural asymmetry 1 with a drawn pattern seed (ADR-0648) and a
// natural height. spread 0 gives the mean body.
[[nodiscard]] Design random(std::uint64_t seed, float spread = 1.0f);

// ---- Heritage (ADR-0792) ----------------------------------------------------------------
// A people generator for users who are not sculptors: pick one or more ancestral regions (any mix,
// for mixed heritage), a sex characteristic and a seed, and get a whole plausible person: body,
// face, skin, eyes and hair texture. Each heritage is a population-average starting point drawn
// from published anthropometry (facial proportions after Farkas et al. 2005, adult heights after
// NCD-RisC 2016, skin reflectance after Jablonski and Chaplin 2000); a mix blends those averages by
// weight. Individual variation (the seeded random() draw) is kept on top at full size, because the
// variation inside any population is larger than the difference between population averages; a
// heritage shifts where faces start, it does not fix them. The result is an ordinary Design and
// Look: every value stays editable afterwards and nothing about heritage is stored in the .gbody.
inline constexpr std::size_t kHeritageCount = 15;
struct HeritageInfo {
    std::string_view name;   // "west_african", ...
    std::string_view label;  // "West African", ...
    std::string_view region; // "Africa", "Europe", "Asia", "Americas", "Oceania"
    float height_male_cm{0}, height_female_cm{0}; // adult means (NCD-RisC, born 1996)
};
[[nodiscard]] std::span<const HeritageInfo> heritages() noexcept;
[[nodiscard]] int heritage_index(std::string_view name) noexcept; // -1 if unknown
struct HeritageMix {
    std::array<float, kHeritageCount> weight{}; // relative weights (>= 0); all 0 = the unbiased random() person
    float sex{0};        // -1 female .. +1 male sex characteristics (body frame, face character, height, hair)
    float strength{1};   // 0 .. 1.5: how strongly the blended heritage's average features show
    float variation{1};  // 0 the blended average face .. 2: individual variation (random() spread)
    std::uint64_t seed{1};
    [[nodiscard]] bool operator==(const HeritageMix&) const noexcept = default;
};
// Parses "west_african=0.6,east_asian=0.4" (a bare name is weight 1) into mix.weight. Returns an
// empty string or the error (unknown name, bad or negative number).
[[nodiscard]] std::string parse_heritage(std::string_view spec, HeritageMix& mix);
// The body and face of a person of `mix`: random(seed) for the individual, with the heritage's face
// shapes, height and limb proportions blended in and the sex sliders set. Same seed, same person.
[[nodiscard]] Design heritage_design(const HeritageMix& mix);
// heritage_look() (declared after Look) gives the appearance that goes with it.

// ---- Design tools (ADR-0794) -----------------------------------------------------------
// The operations a character artist reaches for after a preset or Generate, so a person can be
// built inside the Creator instead of round-tripping through a sculpting package: blend several
// designs (MetaHuman's blend wheel), make a child or sibling of two people (inheritance), mirror or
// symmetrise, caricature or soften a face (exaggerate about the population mean), re-roll only some
// features (partial randomise) and measure how alike two people are per feature. Each operation
// acts on feature groups, so "take the nose and eyes from B" or "re-roll only the mouth" is one
// call. Everything is deterministic for its inputs and seed, and the results are ordinary Designs.
enum class Feature : std::uint8_t {
    Body,      // body and hand identity components, skeletal proportions, girths, belly, the body sliders
    Head,      // head identity components (overall skull and face shape), head size, face character
    Nose,      // nose shapes and nose detail
    Eyes,      // eye placement, size, opening, canthal tilt and lid fold
    Mouth,     // lips, mouth width and height, corners, philtrum
    Jaw,       // jaw and chin shapes, chin cleft, under-chin fullness
    Cheeks,    // cheekbones, cheek fullness and hollows
    Forehead,  // brow ridge, forehead slope, temples
    Ears,      // ear size and protrusion
    Brows,     // the eyebrow groom (BrowShape)
    Detail,    // surface detail (SkinDetail) and its sliders
    Stylize,   // the stylisation face shapes (nose size, lower face, V jaw, eye scale)
    Age,       // structural facial ageing (face_age)
    Asymmetry, // per-side face shapes and girths, the side sliders, natural asymmetry
    Height,    // the standing-height override
};
inline constexpr std::size_t kFeatureCount = 15;
using FeatureMask = std::uint32_t;
inline constexpr FeatureMask kAllFeatures = (1u << kFeatureCount) - 1u;
[[nodiscard]] constexpr FeatureMask feature_bit(Feature f) noexcept { return 1u << unsigned(f); }
// "body", "head", "nose", "eyes", "mouth", "jaw", "cheeks", "forehead", "ears", "brows", "detail",
// "stylize", "age", "asymmetry", "height" (indexed by Feature).
[[nodiscard]] std::span<const std::string_view> feature_names() noexcept;
// Parses "nose,eyes" (or "all", "face": every face feature, "none") into a mask. Returns an empty
// string or the error (unknown name).
[[nodiscard]] std::string parse_features(std::string_view spec, FeatureMask& out);
// The feature a face shape belongs to (FaceShape order).
[[nodiscard]] Feature face_shape_feature(std::size_t face_shape) noexcept;

// Weighted blend of `designs` (weights >= 0, renormalised; an all-zero or mismatched weight list
// returns designs[0]). Only the features in `features` are blended; the others are taken from
// designs[0], the base. Every value is blended linearly (the identity space is linear), then
// clamped to its range. The asymmetry pattern seed comes from the heaviest design; explicit
// heights blend among the designs that set one (0 = natural height stays 0 when none does).
// Genitals and other opt-in detail stay the base's. An empty span returns Design{}.
[[nodiscard]] Design blend(std::span<const Design> designs, std::span<const float> weights,
                           FeatureMask features = kAllFeatures);
// blend({a, b}, {1 - t, t}, features): t = 0 is a, 1 is b (t may run -1 .. 2 to extrapolate).
[[nodiscard]] Design mix(const Design& a, const Design& b, float t, FeatureMask features = kAllFeatures);

// ---- Blend wheel (ADR-1568) -------------------------------------------------------------
// MetaHuman Creator's blend workflow: up to three source designs sit on the corners of a triangle
// and each feature region has its own handle in it. A handle at the centre keeps the base (the
// character as it was when blending began); dragged toward a corner, that region takes on the
// corner's shape; on an edge it is a mix of the two corners with none of the base left. Handle
// positions are in the triangle's own plane: corner 0 at (0, -1) (top), corner 1 at (-0.866, 0.5)
// (bottom left), corner 2 at (0.866, 0.5) (bottom right), centre (0, 0); points outside are pulled
// onto the nearest edge.
inline constexpr std::array<std::array<float, 2>, 3> kBlendCorners{{{0.0f, -1.0f}, {-0.8660254f, 0.5f}, {0.8660254f, 0.5f}}};
// The weights of (base, corner 0, corner 1, corner 2) for a handle at (x, y): with barycentric
// coordinates b and m = min(b), the base gets 3m and corner i gets b_i - m (they sum to 1, are
// all >= 0 and change continuously, and the centre is the base alone).
[[nodiscard]] std::array<float, 4> blend_wheel_weights(float x, float y) noexcept;
// The point (x, y) pulled inside the triangle (unchanged when it already is).
[[nodiscard]] std::array<float, 2> clamp_to_blend_wheel(float x, float y) noexcept;
struct BlendWheel {
    // One handle per Feature (Body, Head, Nose, ...); Height follows Body's handle.
    std::array<std::array<float, 2>, kFeatureCount> handle{};
    [[nodiscard]] bool operator==(const BlendWheel&) const noexcept = default;
};
// `base` with each feature region blended toward `corners` (1 to 3 designs; a missing corner is
// the base) by its handle in `wheel`. All handles at the centre return `base` unchanged.
[[nodiscard]] Design blend_wheel(const Design& base, std::span<const Design> corners, const BlendWheel& wheel);

struct InheritOptions {
    float sex{0};        // -1 female .. +1 male: the child's sex characteristics and height
    float likeness{0};   // -1 takes after parent a .. +1 after parent b (0: either, feature by feature)
    float variation{1};  // 0 the parents' blend only .. 2: individual (segregation) variation on top
    [[nodiscard]] bool operator==(const InheritOptions&) const noexcept = default;
};
// A child (or, with another seed, a sibling) of `a` and `b`. Each feature group takes its own share
// of the two parents, drawn around 0.5 (shifted by likeness), so a child can have one parent's nose
// and the other's jaw, as real children do; within-family variation is added on top at half the
// population spread (additive polygenic traits vary within a family by about half the population
// variance). The child's sex characteristics follow `sex` (the parents' own are removed first),
// and its height is the sex-adjusted mid-parental height (Tanner: 13 cm between the sexes) with a
// 5 cm within-family spread, measured on the parents' bodies when they carry no explicit height.
// The asymmetry pattern is new. Same parents, options and seed, same child.
[[nodiscard]] Design inherit(const Design& a, const Design& b, std::uint64_t seed, const InheritOptions& options = {});

enum class MirrorMode : std::uint8_t {
    Symmetric, // remove every left-right difference: per-side shapes and girths, the side sliders,
               // natural asymmetry, and left/right proportion pairs averaged
    Flip,      // swap the sides: per-side values negated and left/right proportion pairs swapped
               // (the seeded natural-asymmetry pattern is a pattern, not a side, and is kept)
};
[[nodiscard]] Design mirror(const Design& d, MirrorMode mode = MirrorMode::Symmetric);

// Caricature (factor > 1) or soften (0 .. 1) a design about the population mean: every value in
// `features` moves its distance from neutral times `factor` (0 gives the average person in those
// features), then is clamped. Heights are left as they are. factor is clamped to 0 .. 3.
[[nodiscard]] Design exaggerate(const Design& d, float factor, FeatureMask features = kAllFeatures);

// Re-rolls only `features`: the values move `amount` (0 .. 1) of the way to random(seed)'s person,
// so 1 replaces those features and 0.3 nudges them. Height is never re-rolled (random() has none).
[[nodiscard]] Design randomize(const Design& d, std::uint64_t seed, FeatureMask features, float amount = 1.0f);

// How different two designs are per feature: the RMS difference of the feature's values in units
// of each value's population spread (random()'s), so about 1.4 separates two random people and 0
// is identical. Indexed by Feature.
[[nodiscard]] std::array<float, kFeatureCount> feature_distance(const Design& a, const Design& b);

// .gbody text, sharing the mannequin's "id value" lines: a "model mimic" line, then
// "height", "identity.<name>", "proportion.<name>", "girth.<name>", "girth_side.<name>", "face.<name>", "face_side.<name>" (ADR-0723),
// "brow.<name>" (non-default values only), "brow_side.<name>" (ADR-1365), "detail.<name>", "belly" (ADR-0650), "head_size" (ADR-0681), "head_size_in_height" (0 or 1, ADR-2651), "asymmetry", "asymmetry_seed" and
// "sculpt.<name> x y z", "sculpt_side.<name> x y z" (mm, ADR-1641), "residual.<position> x y z" (mm,
// to 0.01 mm, ADR-2403) and "slider.<name>", with
// '#' comments; zero values are omitted and floats round-trip exactly.
[[nodiscard]] std::string write_text(const Design& d);
struct TextResult {
    Design design;
    std::vector<std::string> warnings; // unknown names, bad numbers, clamped values
};
[[nodiscard]] TextResult parse_text(std::string_view text);
// True when the text's first non-comment line is "model mimic".
[[nodiscard]] bool is_mimic_text(std::string_view text) noexcept;
// Names of the local girths ("neck", "upper_arm", ...), indexed by Girth.
[[nodiscard]] std::span<const std::string_view> girth_names() noexcept;

// Skin, eye and mouth materials (ADR-0613). bake_materials() paints textures for a MIMIC body in
// its UV layout and points its parts at them; write_glb() then embeds them as PNGs. Everything
// is procedural (no scanned or third-party images). The tone palette follows Humanoit's
// rose-to-gold / light-to-deep bands (MIT).
// Cosmetics painted over the skin (ADR-0671). Every amount is 0 by default (bare skin) and runs
// 0..1; colours are linear RGB. The liner follows each eye's lid-opening rim on this body, so it
// fits any eye shape; the lipstick fills the painted vermilion; the shadow sits on the upper lid
// under the brow; the blush on the cheekbone.
struct Makeup {
    float liner{0.0f};       // upper lash-line liner (opacity)
    float liner_width{1.0f}; // 0.3 .. 3: thickness (about 0.6 mm medially to 1.8 mm at the outer corner)
    float wing{0.0f};        // 0 .. 1: flick past the outer corner, up and out (up to 7 mm)
    float lower_liner{0.0f}; // lower lash line, outer two thirds
    float shadow{0.0f};      // eyeshadow on the upper lid, deepest at the lash line and outer corner
    float lipstick{0.0f};    // vermilion colour
    float gloss{0.0f};       // lip shine (lower roughness)
    float blush{0.0f};       // cheekbone colour
    float mascara{0.0f};     // lashes: up to 2.2x wider, 1.35x longer and blacker (apply_mascara)
    std::array<float, 3> liner_color{0.012f, 0.010f, 0.010f};
    std::array<float, 3> shadow_color{0.30f, 0.13f, 0.12f};
    std::array<float, 3> lip_color{0.42f, 0.055f, 0.045f};
    std::array<float, 3> blush_color{0.78f, 0.32f, 0.30f};
    [[nodiscard]] bool operator==(const Makeup&) const noexcept = default;
};
// One Makeup amount for UIs and text, in declaration order ("liner", "Liner", 0, 1, ...).
struct MakeupControlInfo {
    std::string_view name, label;
    float min{0}, max{1}, neutral{0};
    float Makeup::* field{nullptr};
};
[[nodiscard]] std::span<const MakeupControlInfo> makeup_controls() noexcept;

struct SkinLook {
    float tone{0.3f};     // 0 very light .. 1 very deep
    float warmth{0.5f};   // 0 rose .. 1 gold
    float flush{0.5f};    // haemoglobin: cheeks, nose, ears, lips (0..1)
    float freckles{0.0f}; // 0..1
    float stubble{0.0f};  // beard shadow: shaved follicles on jaw, chin and upper lip (0..1)
    float brows{0.7f};    // painted brow density under the groom (0..1)
    float pores{1.0f};    // normal-map relief (0..2)
    float creases{1.0f};  // joint creases, palm and neck lines, superficial veins (0..2; ADR-0697)
    float moles{1.0f};    // mole density (0..3; ADR-0697)
    // ADR-0720: skin age, 0 a young adult (unchanged) .. 1 about 75: permanent forehead, frown,
    // crow's-feet, smile and lip lines (the body's own wrinkle maps held partly in), deeper creases,
    // coarser pores and crepey fine lines, age spots on the face and the backs of the hands, and a
    // sallower, more mottled colour. Texture only: the face and body shape do not sag.
    float age{0.0f};
    // ADR-0778: skin oiliness, 0 (default, unchanged) .. 1: the T-zone, nose and cheekbone tops get
    // glossier (roughness towards 0.3) and the rest of the face a little, so a portrait key light
    // draws highlights on the forehead, bridge, nose tip and cheekbones. Roughness only.
    float sheen{0.0f};
    // Painted iris size (ADR-0781): 0 = anatomical 11.8 mm limbus, 1 = 20 % wider iris painted
    // over the sclera next to the limbus (stylised large irises). Texture only; "look.iris_size".
    float iris_size{0.0f};
    // Fantasy skin (ADR-1927): 0 (human, unchanged) .. 1 re-pigments the baked skin toward
    // fantasy_color (linear RGB, the colour of an even patch of cheek), keeping all of the skin's
    // light and dark detail (pores, creases, flush, lips, stubble) as ratios of the human tone:
    // green orcs and goblins, blue, grey or violet aliens and elves. "look.fantasy",
    // "look.fantasy_color". The eyes, teeth and hair are not changed.
    float fantasy{0.0f};
    std::array<float, 3> fantasy_color{0.22f, 0.36f, 0.16f};
    std::array<float, 3> hair_color{0.09f, 0.06f, 0.045f}; // linear RGB (brows)
    std::array<float, 3> iris_color{0.25f, 0.14f, 0.06f};  // linear RGB (stroma)
    std::uint64_t seed{1};
    Makeup makeup; // ADR-0671
    [[nodiscard]] bool operator==(const SkinLook&) const noexcept = default;
};
// Hair pigment (ADR-1570): natural hair colour from its two melanins, as MetaHuman
// Creator's Melanin/Redness picker. melanin 0 (platinum) .. 1 (jet black); redness 0 (pure
// eumelanin, ash/brown/black) .. 1 (pure pheomelanin, ginger/strawberry). The absorption is
// d'Eon's eumelanin and pheomelanin spectra (pbrt-v3), turned into a colour through Chiang et
// al. 2016's absorption-to-albedo mapping, with the chroma compressed toward the luminance (most
// for dark, ashy hair) so the colours match the shading of MIMIC's card and fibre hair. Returns
// linear RGB, a value for SkinLook::hair_color.
[[nodiscard]] std::array<float, 3> hair_color_from_pigment(float melanin, float redness) noexcept;
struct HairPigment {
    float melanin{0}, redness{0};
};
// The pigment whose colour is nearest `rgb` (in log RGB): the picker position for an existing
// colour. Dyed colours outside the natural range land on the nearest natural one.
[[nodiscard]] HairPigment hair_pigment_from_color(const std::array<float, 3>& rgb) noexcept;
struct BakeOptions {
    std::uint32_t skin_size{2048}; // skin maps (square, power of two, 256..8192)
    std::uint32_t eye_size{512};
    std::uint32_t mouth_size{512}; // teeth, gum and tongue maps (80 mm across)
    bool wrinkles{false};          // also bake the animated wrinkle maps (bake_wrinkles, ADR-0696)
};
// Adds textures to `body` (replacing any) and binds them to the skin, eye and mouth parts.
// Returns false (and leaves the body unchanged) if the body is not a MIMIC body with eyes.
bool bake_materials(Body& body, const SkinLook& look = {}, const BakeOptions& options = {});
// Mascara (ADR-0671): widens each lash ribbon about its spine, lengthens it from its root and makes
// the lashes blacker and less shiny. generate(Design, Look) applies Look's makeup.mascara; it is
// geometry, so call it once, before expressions(): it records the amount in Body::mascara and the
// expression rows regrow the lashes with the same coat (ADR-1386). Returns false when the body
// has no lashes or amount is 0.
bool apply_mascara(Body& body, float amount);
// The skin's base albedo for a tone and warmth (linear RGB), before regional colour and detail.
[[nodiscard]] std::array<float, 3> skin_base_color(const SkinLook& look) noexcept;

// ---- Animated wrinkle maps (ADR-0696) ------------------------------------------------------
// Expression wrinkles as MetaHuman-style animated maps: three alternative skin normal maps
// (WM1 brows raised and lids closed, WM2 frown, sneer, purse and chin, WM3 smile, squint and jaw)
// with matching blood-flow colour maps (CM1..CM3), and sixteen region masks. Where wrinkles form
// and which way they run is measured from this body's own expression shapes (principal skin
// compression), so they follow identity, face shapes and seeds. A renderer shows them by
// blending, per frame, normal = lerp(lerp(lerp(base, WM1, f1), WM2, f2), WM3, f3) (the same for
// colour), where f_k sums region weight x mask over the regions of map k, clamped to 1;
// compose_wrinkles() is that blend on the CPU.
inline constexpr std::size_t kWrinkleRegions = 16;
struct WrinkleDriver {
    std::string_view expression; // an expression_names() entry (empty = unused slot)
    float weight{0};
};
struct WrinkleRegionInfo {
    std::string_view name;               // "brow_raise_inner", "crows_feet_L", ... (_L = the character's left)
    int map{0};                          // 0..2: the wrinkle set it shows (WM1..WM3 / CM1..CM3)
    int mask_texture{0}, mask_channel{0}; // its mask: Body::wrinkles.mask[mask_texture], RGBA channel
    std::array<WrinkleDriver, 3> drivers; // weight = clamp(sum of gain x expression weight, 0, 1)
};
[[nodiscard]] std::span<const WrinkleRegionInfo> wrinkle_regions() noexcept;
// Region weights for one weight per expression_names() entry (missing entries are 0).
[[nodiscard]] std::array<float, kWrinkleRegions> wrinkle_weights(std::span<const float> expression_weights) noexcept;
struct WrinkleOptions {
    float depth{1.0f};     // groove depth and flush multiplier (0 .. 3; 1 is about 0.3-0.45 mm grooves)
    std::uint64_t seed{1}; // line placement and breakup
};
// Adds (or replaces) the wrinkle textures of a baked MIMIC body (bake_materials first) and records
// them in Body::wrinkles; the maps match the skin maps' size. Uses the body's expressions(), or
// `shapes` when given (they must be this body's). False if the body has no baked skin or eyes.
bool bake_wrinkles(Body& body, const WrinkleOptions& options = {});
bool bake_wrinkles(Body& body, std::span<const Expression> shapes, const WrinkleOptions& options = {});
// The skin normal (and optionally base-colour) map with the wrinkles of `region_weights`
// (wrinkle_weights()) blended in. False without baked wrinkles.
bool compose_wrinkles(const Body& body, std::span<const float> region_weights, Texture& normal_out,
                      Texture* color_out = nullptr);

// ---- Appearance in the Creator (M8) -------------------------------------------------------
// What a design wears besides its shape: skin look, scalp hair and the texture resolution. It is
// saved in the same .gbody text as "look.*" and "hair.*" lines (parse_text() ignores them):
//   look.tone 0.3   look.warmth 0.5   look.flush 0.5   look.freckles 0   look.stubble 0   look.brows 0.7
//   look.pores 1    look.seed 1       look.iris 0.25 0.14 0.06   look.hair_color 0.09 0.06 0.045
//   look.color 0.8 0.66 0.56 (flat skin colour without textures)   look.textures 2048 (0 = none)
//   makeup.<control> (makeup_controls(): makeup.liner 0.8, ...)   makeup.lip_color 0.42 0.05 0.04
//   makeup.liner_color / makeup.shadow_color / makeup.blush_color r g b (ADR-0671)
//   hair.style side_part   hair.length 1   hair.density 1   hair.seed 1
//   hair.<control> (hair_controls(): hair.curl 0.5, hair.part -0.3, ...; ADR-0638)
//   beard.style full   beard.<control> (beard_controls(): beard.length 1.5, ...)
//   wear t_shirt [color r g b] [fabric jersey] [fit 1] [length 1]   (one line per garment, ADR-0770)
//   outfit <preset>   outfit.hide_skin 0   outfit.textures 512
// Hair colour is look.hair_color (brows, scalp and beard share it).
// ---- Accessories (ADR-0673) -------------------------------------------------------------
// Jewellery and eyewear built from the body they are worn on and laid against its skin with a
// clearance; each part is skinned rigidly (glasses and earrings to Head, the choker to Neck, the
// necklace from Neck to Chest), so it follows the skeleton but not facial expressions. Metal
// parts set BodyPart::metallic. Each add_* returns false for non-MIMIC bodies or when the body
// already wears that accessory.
struct GlassesOptions {
    float lens_width_mm{50}, lens_height_mm{37};
    float roundness{0.75f}; // 0 square .. 1 oval
    float bridge_mm{17};    // gap between the lenses
    float wire_mm{1.2f};    // rim wire thickness
    float vertex_mm{12};    // lens distance in front of the cornea (moved forward to clear the face)
    float lift_mm{1.5f};    // lens centres above the pupils
    float wrap_deg{6}, tilt_deg{8};
    std::array<float, 3> frame_color{0.60f, 0.60f, 0.62f}; // linear; metal
    float frame_roughness{0.28f};
    std::array<float, 4> lens_color{0.92f, 0.94f, 0.96f, 0.10f}; // alpha: lens opacity
    [[nodiscard]] bool operator==(const GlassesOptions&) const noexcept = default;
};
bool add_glasses(Body& body, const GlassesOptions& options = {});
struct EarringOptions {
    int side{1};         // +1 the character's left ear, -1 the right ("acc_earring_l" / "_r")
    float hoop_mm{4.5f}; // hoop radius through the lobe
    float drop_mm{15};   // teardrop ring height
    float wire_mm{0.9f};
    std::array<float, 3> color{0.80f, 0.80f, 0.82f};
    float roughness{0.2f};
    [[nodiscard]] bool operator==(const EarringOptions&) const noexcept = default;
};
bool add_earring(Body& body, const EarringOptions& options = {});
struct ChokerOptions {
    float height{0.62f}; // 0 at the Neck joint .. 1 at the Head joint
    float width_mm{14}, thickness_mm{2.2f};
    std::array<float, 3> color{0.012f, 0.011f, 0.011f}; // black leather
    float roughness{0.42f};
    bool buckle{true};
    float buckle_mm{12};
    std::array<float, 3> buckle_color{0.80f, 0.80f, 0.82f};
    [[nodiscard]] bool operator==(const ChokerOptions&) const noexcept = default;
};
bool add_choker(Body& body, const ChokerOptions& options = {});
struct NecklaceOptions {
    float height_mm{40}; // back of the chain relative to the Neck joint
    float drop_mm{115};  // how far the front hangs below the back
    float wire_mm{1.0f};
    bool pendant{true};
    float pendant_mm{16}; // V arm length
    std::array<float, 3> color{0.80f, 0.80f, 0.82f};
    float roughness{0.22f};
    [[nodiscard]] bool operator==(const NecklaceOptions&) const noexcept = default;
};
bool add_necklace(Body& body, const NecklaceOptions& options = {});
// A look's accessories (.gbody lines "accessory.<name> 1" and "accessory.<name>.<field> v ...").
struct Accessories {
    bool glasses{false}, earring{false}, choker{false}, necklace{false};
    GlassesOptions glasses_options;
    EarringOptions earring_options;
    ChokerOptions choker_options;
    NecklaceOptions necklace_options;
    [[nodiscard]] bool operator==(const Accessories&) const noexcept = default;
};
// Adds the enabled accessories; true if any was added.
bool add_accessories(Body& body, const Accessories& accessories);
// .gbody lines for the non-default accessories, and one line's parse ("accessory.glasses.wire_mm",
// values); false for an unknown key or a wrong value count.
[[nodiscard]] std::string write_accessories(const Accessories& accessories);
bool set_accessory(Accessories& accessories, std::string_view key, std::span<const float> values);

struct Look {
    SkinLook skin;
    HairStyle hair_style{HairStyle::None};
    float hair_length{1.0f}, hair_density{1.0f};
    std::uint32_t hair_seed{1};
    HairShape hair;                                       // groom (ADR-0638): "hair.<control>" lines
    // A procedural haircut (ADR-2671): the name of a groom::hairstyle_preset (ADR-2663), "hair.cut
    // <name>". Empty (the default) is none. It is strand hair only: groom::mimic_look_groom grows it
    // instead of the card style's locks, while generate() still grows hair_style as cards. Names are
    // 1 .. kHaircutNameMax lowercase letters, digits and underscores; the groom module rejects an
    // unknown one when it grows the hair.
    std::string haircut;
    BeardStyle beard_style{BeardStyle::None};             // "beard.style"
    BeardShape beard;                                     // "beard.<control>"
    Accessories accessories;                              // "accessory.<name>" (ADR-0673)
    Outfit outfit;                                        // clothing: "wear" lines (ADR-0770); empty = none
    // The pose the character is shown in (ADR-0772): "pose <preset>", "pose.turn <joint> <x|y|z>
    // <degrees>", "pose.reach <effector> <anchor> dx dy dz [pole px py pz]". The body stays in
    // its rest pose; generate() grows the hair under this pose's head-frame down and viewers and
    // exporters apply anatomy::pose(body, look.pose).
    PoseEdit pose;
    std::uint32_t texture_size{0};                        // skin maps; 0 = flat colours, else 256 .. 8192
    bool wrinkles{false}; // "look.wrinkles 1": with textures, also bake the expression wrinkle maps (ADR-0696, ADR-1383)
    std::array<float, 3> flat_color{0.80f, 0.66f, 0.56f}; // linear skin colour without textures
    [[nodiscard]] bool operator==(const Look&) const noexcept = default;
};
// The HairOptions generate() grows `look`'s scalp hair with on `body` (before its hair), so a
// viewer can grow the same groom as fibres (grow_hair_fibres, ADR-0783).
[[nodiscard]] HairOptions look_hair_options(const Body& body, const Look& look);
// Only non-default lines (empty for Look{}).
inline constexpr std::size_t kHaircutNameMax = 32;
// True for a name hair.cut accepts (ADR-2671): 1 .. kHaircutNameMax of [a-z0-9_].
[[nodiscard]] bool valid_haircut_name(std::string_view name) noexcept;
[[nodiscard]] std::string write_look(const Look& look);
// A plausible random appearance (ADR-0632), reproducible on every platform: skin tone and warmth,
// with iris and hair colours drawn from palettes weighted by the tone (lighter skin is more likely
// to have blue, green or grey eyes and light hair), flush, freckles (mostly light skin), stubble
// on about a third, a hair style, length and density, and flat_color from the tone. The texture
// size is taken from `keep`, so a preview stays as fast as it was.
[[nodiscard]] Look random_look(std::uint64_t seed, const Look& keep = {});
// The appearance of a heritage_design() person (ADR-0792): skin tone and warmth in the heritage's
// range, iris and hair colours from its palettes, hair texture (straight, wavy, curly or coily), a
// style that suits the texture and sex, freckles, brow density and facial hair. texture_size is
// taken from `keep`. Same mix, same look.
[[nodiscard]] Look heritage_look(const HeritageMix& mix, const Look& keep = {});
// The appearance of an inherit() child (ADR-0794): skin tone, warmth, flush and freckles between
// the parents' with a little variation, eye colour from one parent (the darker one three times in
// four, as brown is largely dominant) lightly mixed with the other's, hair colour blended in
// log (melanin-like) space, hair texture (curl and curl size) between the parents', the cut of one
// parent, and facial hair and stubble only for a male child (options.sex > 0.3). Clothing,
// accessories, makeup, pose and texture_size come from `keep`. Same inputs and seed, same look.
[[nodiscard]] Look inherit_look(const Look& a, const Look& b, std::uint64_t seed, const InheritOptions& options = {},
                                const Look& keep = {});
struct LookResult {
    Look look;
    bool any{false};                   // the text had at least one look / hair line
    std::vector<std::string> warnings; // "line 4: ..."
};
[[nodiscard]] LookResult parse_look(std::string_view text);

// ---- Edit history (ADR-2662) ---------------------------------------------------------------
// Undo and redo for a character editor: a linear history of whole (Design, Look) states, each
// labelled with the edit that produced it. An editor commits after every finished edit (a slider
// released, a garment put on); commit() ignores a state equal to the current one, drops the redo
// branch, and keeps at most `limit` states (the oldest go first). The state is the character, so
// undoing it restores everything that is saved in its .gbody file and nothing else.
struct CharacterState {
    Design design;
    Look look;
    [[nodiscard]] bool operator==(const CharacterState&) const noexcept = default;
};
class EditHistory {
public:
    explicit EditHistory(std::size_t limit = 200);
    // Forgets everything and starts from `state` (opening a file, switching model).
    void reset(const CharacterState& state, std::string label = "Open");
    // Records `state` as the result of edit `label`; false (nothing recorded) when it equals the
    // current state. With `merge` and the same label as the last commit, that entry is replaced
    // instead of a new one added, so a run of small edits (typing a value) is one undo step.
    bool commit(const CharacterState& state, std::string label, bool merge = false);
    [[nodiscard]] bool can_undo() const noexcept { return cursor_ > 0; }
    [[nodiscard]] bool can_redo() const noexcept { return cursor_ + 1 < entries_.size(); }
    // The label of the edit undo() / redo() would revert / replay ("" when there is none).
    [[nodiscard]] std::string_view undo_label() const noexcept;
    [[nodiscard]] std::string_view redo_label() const noexcept;
    // Steps back or forward and returns the state to show; nullptr when there is nothing to do.
    const CharacterState* undo() noexcept;
    const CharacterState* redo() noexcept;
    [[nodiscard]] const CharacterState* current() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] std::size_t position() const noexcept { return cursor_; }

private:
    struct Entry {
        CharacterState state;
        std::string label;
    };
    std::vector<Entry> entries_;
    std::size_t cursor_{0};
    std::size_t limit_{200};
};
// A short label for what changed between two states, for an undo menu: "Face", "Wardrobe",
// "Hair", ... ("Edit" when several areas changed or nothing did).
[[nodiscard]] std::string describe_change(const CharacterState& before, const CharacterState& after);
// The design's body wearing `look`: generate(), then hair, then (texture_size > 0) baked
// materials. Without textures, the skin part takes flat_color and brows / scalp hair the hair
// colour. `textures` false skips the bake whatever texture_size says (fast previews).
[[nodiscard]] Body generate(const Design& design, const Look& look, bool textures = true);
// The same, with the scalp hair grown under hair_down(body) (HairOptions::down, ADR-0684), which
// sees the body before its hair (a character shown in one fixed pose passes that pose's head-frame down).
[[nodiscard]] Body generate(const Design& design, const Look& look, bool textures,
                            const std::function<std::array<float, 3>(const Body&)>& hair_down);

// Preview helpers for viewports that draw one untextured mesh with vertex colours: per vertex
// linear RGB from its part's base colour times its base-colour texture (sampled at the vertex UV,
// sRGB decoded), and the triangles of opaque parts (blended parts such as the cornea and eye
// occlusion are left out; alpha-masked hair cards only with `masked`).
[[nodiscard]] std::vector<std::array<float, 3>> preview_colors(const Body& body);
[[nodiscard]] std::vector<std::uint32_t> preview_indices(const Body& body, bool masked = true);

// The 72 FACS shapes for this body (sparse position and normal offsets at full weight).
[[nodiscard]] std::vector<Expression> facs(const Body& body);

// How each ARKit name of expression_names() is made from FACS shapes.
struct ArkitTerm {
    std::string_view facs;
    float weight;
};
[[nodiscard]] std::span<const ArkitTerm> arkit_recipe(std::string_view arkit_name) noexcept;

// Face joints (ADR-1122): a joint-based face rig on top of the 60-joint layout, for animators who
// pose faces with joints (as in MetaHuman or game face rigs) instead of, or as well as, the FACS
// shapes. add_face_joints appends face_joint_names() (52 joints: brows, forehead, three upper and
// three lower lid joints per eye, eye corners, cheeks, nose, nostrils, nasolabial folds, lips, lip
// corners, mouth sides, chin and jaw line; ADR-1123 widened their reach) after
// the existing joints, each under one of this face's MediaPipe landmarks, oriented like Head and
// parented to Head or Jaw (lower lip, chin, jaw line). Their skin weights are carved out of the
// Head and Jaw weights with smooth bumps scaled by the face's width, so the rest pose is unchanged;
// teeth, gums, tongue, mouth bag and eyeballs stay rigid. Call on the cage (before subdivide()),
// after any brows, lashes and beard so their cards follow the joints too.
struct FaceJointOptions {
    float radius{1.0f};   // scales every joint's reach (0.25 .. 3)
    float strength{1.0f}; // share of the Head/Jaw weight the joints may take (0 .. 1)
    // ADR-1135: also add detail_face_joint_names() (27 joints: a second outer and inner lip ring,
    // inner lip corners, cheekbones, lower cheeks, temples, nose wings, lid creases, under-eyes,
    // glabella, philtrum, chin tip and jaw angles), 79 face joints in all, as film face rigs use.
    bool detail{false};
};
struct FaceJointResult {
    std::uint32_t joints{0};   // joints added (0 on error)
    std::uint32_t vertices{0}; // vertices bound to at least one face joint
    float face_width{0};       // outer eye corner to outer eye corner, metres
    float folded_weight{0};    // the largest face-joint weight folded back into Head/Jaw (8-influence limit, ADR-1132)
    float dropped_weight{0};   // the largest other influence cut by the limit
    std::string error;         // why nothing was added
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};
[[nodiscard]] std::span<const std::string_view> face_joint_names() noexcept;
[[nodiscard]] std::span<const std::string_view> detail_face_joint_names() noexcept;
[[nodiscard]] bool has_face_joints(const Body& body);
FaceJointResult add_face_joints(Body& body, const FaceJointOptions& options = {});

// Tongue joints (ADR-1131): a chain TongueRoot > Tongue1 > Tongue2 > TongueTip under Jaw along the
// tongue's midline, back to tip, oriented like Head. The tongue's Jaw weight is split between the
// two chain joints either side of each vertex (linear along the tongue), so curling, lifting and
// pointing the tongue for speech is a bone pose; the rest pose is unchanged. Call on the cage
// (before subdivide()); errors without a tongue, Jaw or when already rigged.
struct TongueJointResult {
    std::uint32_t joints{0}, vertices{0};
    float length{0}; // root to tip joint, metres
    std::string error;
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};
[[nodiscard]] std::span<const std::string_view> tongue_joint_names() noexcept;
TongueJointResult add_tongue_joints(Body& body);

// Joint-driven expressions (ADR-1123): each expression as face joint moves and turns plus jaw and
// eye turns, the least-squares fit of its vertex deltas under the body's own skin weights
// (linearised: a bone moves a vertex by w (t + omega x (p - c))), so game runtimes can play ARKit
// faces through bones alone or bake blend shapes for only the residual. A ridge of `smoothing`
// times each unknown's own curvature keeps unused bones still. `translation[i]` is face joint i's
// (face_joint_names() order, then detail_face_joint_names() when rigged) world offset, `rotation[i]` its world rotation vector (radians) about
// its rest position; `jaw_rotation` and `eye_rotation` (0 = Eye.L) turn those joints and
// `jaw_translation` moves the jaw (a turn about the jaw hinge is a turn plus a move). Empty
// without face joints.
struct FaceJointShape {
    std::string name;
    std::vector<math::Vec3> translation, rotation;
    math::Vec3 jaw_rotation{}, jaw_translation{};
    std::array<math::Vec3, 2> eye_rotation{};
    // Tongue joints (ADR-1134; empty without them): world moves and turns of tongue_joint_names(),
    // on top of the jaw's, like the lower lip joints.
    std::vector<math::Vec3> tongue_translation, tongue_rotation;
    float captured{0};  // 1 - |residual| / |deltas| over the shape's vertices and the rig's
    float max_error{0}; // metres, worst vertex
};
[[nodiscard]] std::vector<FaceJointShape> face_joint_shapes(const Body& body, std::span<const Expression> shapes,
                                                            float smoothing = 1e-3f);
// The rest pose with weighted shapes applied (weights[i] for shapes[i]); skin() it.
[[nodiscard]] Pose face_joint_pose(const Body& body, std::span<const FaceJointShape> shapes, std::span<const float> weights);

} // namespace gamut::anatomy::mimic
