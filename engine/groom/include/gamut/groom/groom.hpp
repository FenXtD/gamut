// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom: one strand representation for every kind of hair (ADR-0367,
// docs/GROOM.md, docs/DIGITAL_HUMANS.md workstream 1).
//
// A groom is a list of layers. Each layer is one region of hair on a surface (a head or body
// mesh): scalp hair, eyebrows, eyelashes, moustache, beard, sideburns or body hair. Regions are
// presets over the same data, not separate systems:
//
//   - Guides: a sparse set of strands rooted on the surface (one every `guide_spacing` metres),
//     each a polyline of `segments + 1` points. Guides carry the shape (comb direction, lift,
//     droop, length) and are what a simulation moves.
//   - Render strands: the dense hair (`density` per cm^2), each rooted at its own point of the
//     surface and interpolated from its three nearest guides (inverse-distance weights) with its
//     root offset kept in a frame that turns with the guides, then clumped toward one guide,
//     curled, frizzed, shortened and tapered.
//
// Everything is deterministic for a given surface, style and seed, so a .vgroom file stores the
// style, seed and guides, and render strands are cooked from the mesh at load. Render strands are
// stored in a shuffled order: any prefix is an even thinning of the whole groom, which is how LOD
// works (fewer strands, each wider, so coverage holds and nothing pops).
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::groom {

enum class Region : std::uint8_t { Scalp, Eyebrows, Eyelashes, Moustache, Beard, Sideburns, Body, Custom };

[[nodiscard]] std::string_view region_name(Region r) noexcept;
[[nodiscard]] std::optional<Region> parse_region(std::string_view name) noexcept;

// Shape and look of one layer. Lengths and widths in metres; directions in the surface's space.
struct Style {
    float density{40.0f};          // render strands per cm^2 of (masked) surface
    float guide_spacing{0.012f};   // metres between guides
    std::uint32_t max_strands{60000};
    float length{0.07f};           // metres
    float length_variation{0.25f}; // strands are shortened by up to this fraction
    // ADR-2667: hairline baby hairs. Strands rooted where the surface mask is under 0.75 (a graded
    // hairline's fringe and the mask's soft edge) are cut toward this length (metres) and thinned,
    // fully at mask 0 and not at all at 0.75, as the fine short hairs at a real hairline are. 0 = off.
    float edge_length{0.0f};
    float root_width{0.00009f}, tip_width{0.00003f};
    std::uint32_t segments{12};    // per guide (points = segments + 1), 1..kMaxGuideSegments (128)
    // Render strand segments (ADR-1120): 0 renders strands at the guides' resolution. Strands
    // resample their guides, so tight curls can be drawn with up to kMaxRenderSegments while the
    // simulation keeps few points.
    std::uint32_t render_segments{0};
    math::Vec3 comb{0, -1, -0.35f}; // flow direction, projected onto the surface
    float lift{0.3f};              // 0 lies along the comb, 1 stands out along the normal
    // ADR-1504: hair in front of the head's centre turns from `comb` toward back over the head
    // (away from the face, which looks opposite comb's horizontal part), as hair is worn, instead
    // of falling over the face. 0 = comb everywhere.
    float sweep{0.0f};
    float droop{0.35f};            // bend of the rest shape toward -Y (negative curls up)
    // ADR-2626: 0..1 of the way strands longer than about 9 cm are pulled down onto the head
    // sphere while growing (the band the hair beneath fills), so long hair falls along the skull
    // instead of standing off it. Mesh heads with a distance field always hug it (ADR-1505).
    float drape{0.0f};
    bool collide{true};            // keep guides outside the fitted head sphere while growing
    float clump{0.35f};            // pull toward the clump guide at the tip (0..1)
    float clump_shape{1.5f};       // >1 keeps roots loose and clumps the ends
    // Second clump level (ADR-1125): strands also gather into small sub-clumps, about
    // `sub_clump_size` across (m), around seed strands inside each guide clump. 0 = off.
    float sub_clump{0.0f};
    float sub_clump_shape{0.7f};
    float sub_clump_size{0.004f};
    float curl_radius{0.0f};       // metres
    float curl_frequency{0.0f};    // turns per metre
    // 0 a round helix .. 1 a flat S-wave (ADR-1124): the curl's second axis shrinks by this much, so
    // wavy hair (types II-IV) waves in one plane, as it does, while coils stay round.
    float curl_flatness{0.0f};
    // ADR-2663: 0 every strand starts its curl at a random phase .. 1 the strands of a guide clump
    // share their clump guide's phase (with a little jitter), so curly hair forms ringlets and
    // waves move together instead of averaging into frizz.
    float curl_coherence{0.0f};
    // Random displacement toward the tip, fraction of length. ADR-2627: it is spread over the
    // strands as real hair is, smooth and a few flyaways: 6% of strands (by seed) frizz 3x, the rest
    // 0.4x (kFrizz*), so the mean is about 0.56x and the outline is not uniformly fuzzy.
    float frizz{0.03f};
    math::Vec3 root_color{0.045f, 0.032f, 0.024f}, tip_color{0.075f, 0.055f, 0.04f};
    float color_variation{0.12f};
    friend bool operator==(const Style&, const Style&) = default;
};

inline constexpr std::uint32_t kMaxRenderSegments = 255;
// ADR-2627: the per-strand frizz spread (also in strand_deform.comp).
inline constexpr float kFrizzFlyawayShare = 0.06f, kFrizzFlyaway = 3.0f, kFrizzSmooth = 0.4f;
// Guide segments (ADR-1127: 128, so tightly curled imported locks keep their curl).
inline constexpr std::uint32_t kMaxGuideSegments = 128;
// Segments of a render strand: render_segments, or segments when 0.
[[nodiscard]] inline std::uint32_t strand_segments(const Style& s) noexcept { return s.render_segments ? s.render_segments : s.segments; }

// Preset styles per region (density, length, widths, comb, lift, droop, clump...).
[[nodiscard]] Style region_style(Region r);

// The mesh hair grows on. `mask` (optional, per vertex 0..1) limits and thins a region; an empty
// mask grows everywhere.
struct Surface {
    std::vector<math::Vec3> positions;
    std::vector<math::Vec3> normals;   // per vertex; computed from triangles when empty
    std::vector<std::uint32_t> indices; // triangle list
    std::vector<float> mask;
    // Optional per-vertex hair flow (ADR-1910): where present it replaces Style::comb at each root
    // (interpolated, then projected onto the surface), so one layer can follow a direction field
    // the way body hair follows its hair streams (forearm toward the wrist and the little finger,
    // shin down and out, chest toward the sternum). Empty = comb everywhere.
    std::vector<math::Vec3> flow;
};

struct Guide {
    math::Vec3 root, normal;
    std::uint32_t triangle{0};
    math::Vec3 bary; // root barycentric in `triangle`
    std::vector<math::Vec3> points; // rest shape, points[0] = root
    // Points 0..tie are held to the head: the simulation moves them rigidly with the root's
    // attachment (a band, a braid woven to the scalp, gel). 0 holds only the root (ADR-1116).
    std::uint32_t tie{0};
    // Index of the guide this one rides (ADR-1117), or kNoLeader. A follower is not simulated: past
    // its tie it keeps its rest offset in the leader's frame, so the fibres of a braid or a loc move
    // as one rope and the weave cannot come apart. Leaders do not follow others.
    std::uint32_t leader{0xFFFFFFFFu};
    // ADR-2663: the interpolation group (a side of a parting, the undercut, one pigtail). Render
    // strands blend only guides of their nearest guide's group, so hair combed apart at a parting
    // or cut short under an undercut is not averaged across the boundary. 0 = the default group.
    std::uint32_t group{0};
};
inline constexpr std::uint32_t kNoLeader = 0xFFFFFFFFu;

inline constexpr std::uint32_t kNoSubSeed = 0xFFFFFFFFu;
struct Strand {
    std::array<std::uint32_t, 3> guides{};
    std::array<float, 3> weights{};
    std::uint32_t clump{0};       // guide the strand clumps toward
    math::Vec3 offset;            // root offset from the blended guide root, in the guide frame
    float length{1.0f};           // fraction of the guide length
    float width{1.0f};            // width multiplier
    float phase{0.0f};            // curl phase (radians)
    std::uint32_t sub_seed{kNoSubSeed}; // strand whose curve this one sub-clumps toward (ADR-1125)
    std::uint32_t seed{0};
    math::Vec3 color;
    // ADR-2624: ambient occlusion baked at rest by bake_strand_occlusion, at the root, the middle
    // and the tip (1 = open sky). Not stored in .vgroom: the cook recomputes it.
    std::array<float, 3> occlusion{1.0f, 1.0f, 1.0f};
};

// Hair rig joints (ADR-1916): a joint in its bind pose, groom space. Parents come before their
// children.
inline constexpr std::uint32_t kNoJoint = 0xFFFFFFFFu;
inline constexpr std::size_t kMaxRigJoints = 4096;
struct HairJoint {
    math::Vec3 position;
    math::Quat rotation;
    std::uint32_t parent{kNoJoint};
};

// A keyed hair animation (ADR-1931): per key, one rotation per joint relative to its bind pose
// (forward_kinematics semantics). Keys are in ascending time from 0 to `duration`.
struct RigKey {
    float time{0.0f};
    std::vector<math::Quat> local;
};
struct RigClip {
    std::string name;
    float duration{1.0f}; // seconds
    bool loop{true};
    std::vector<RigKey> keys;
};

// A layer's authored rig (ADR-1931), stored in .vgroom: joints bound to the guides with
// `chains_per_guide` nearest chains blended by `falloff` (RigSpec), and its clips. No joints = none.
struct LayerRig {
    std::vector<HairJoint> joints;
    std::uint32_t chains_per_guide{2};
    float falloff{1.0f};
    std::vector<RigClip> clips;
};

// Authored render strands (ADR-2304): the groomer's own curves, kept as drawn instead of being
// regrown from the guides. Each strand keeps its rest shape and is bound to its three nearest
// guides (Strand::guides and weights); every frame it moves with the rotation and translation of
// those guides at the same arc length from the root, so curls, partings and flyaways sculpted in
// the DCC tool survive simulation. This is the binding and guiding used by Capcom's RE ENGINE and
// EA's Frostbite strand hair: artists groom every strand, a fraction are simulated and the motion
// is broadcast to the rest. Clump, curl, frizz and sub-clumps do not apply (the shape is authored).
inline constexpr std::size_t kMaxAuthoredPoints = std::size_t{1} << 26; // 64 Mi points per layer
struct AuthoredStrands {
    std::uint32_t points_per_strand{0}; // 0 = none: strands are cooked from the guides
    std::vector<math::Vec3> points;     // rest shape, strand-major, in Layer::strands order
    std::vector<float> widths;          // optional per-strand width multiplier (empty = from the seed)
    std::vector<math::Vec3> colors;     // optional per-strand colour multiplier of root_color (empty = from the seed)
    // Per guide: the guide whose root, seen from this guide's root, fixes the frame the guide's
    // rotation is measured in (its nearest neighbour; itself when the layer has one guide).
    std::vector<std::uint32_t> frame_ref;
    [[nodiscard]] bool empty() const noexcept { return points_per_strand == 0; }
    friend bool operator==(const AuthoredStrands&, const AuthoredStrands&) = default;
};

// ADR-2312: an animated groom's guides, baked (an Alembic groom with time samples, like Unreal's
// groom cache of guides). Frame f holds, per guide point, its offset from the layer's rest guide
// point, frame-major then guide-major (frames x guides x (segments + 1)); offsets survive the
// re-rooting and fitting that move the rest guides onto a head. Played at `fps`, looping.
inline constexpr std::size_t kMaxCacheOffsets = std::size_t{1} << 24; // 16 Mi offsets per layer
struct GuideCache {
    float fps{24.0f};
    std::uint32_t frames{0}; // 0 = none
    std::vector<math::Vec3> offsets;
    [[nodiscard]] bool empty() const noexcept { return frames == 0; }
    [[nodiscard]] float duration() const noexcept { return frames > 1 && fps > 0 ? static_cast<float>(frames - 1) / fps : 0.0f; }
    friend bool operator==(const GuideCache&, const GuideCache&) = default;
};

struct Layer {
    std::string name;
    Region region{Region::Scalp};
    Style style;
    std::uint32_t seed{1};
    std::vector<Guide> guides;
    std::vector<Strand> strands; // shuffled: any prefix is an even LOD
    // Render strands a loaded .vgroom says the layer had (ADR-1929; 0 = not known). Files store
    // only guides, so rebinding uses it to cook as many strands as were authored.
    std::uint32_t authored_strands{0};
    LayerRig rig; // ADR-1931: an authored hair rig and its keyed clips (empty: none)
    AuthoredStrands authored; // ADR-2304: authored render strands (empty: cooked from the guides)
    GuideCache cache;         // ADR-2312: baked guide animation (empty: none)
};

// ADR-2312: the guides of `layer` posed by its cache at `time` seconds (looping; linear between
// frames), guide-major with segments + 1 points per guide in groom space, into `pose`. False
// (pose untouched) when the layer has no cache or it does not match the guides.
bool sample_guide_cache(const Layer& layer, float time, std::vector<math::Vec3>& pose);

struct Groom {
    std::string name;
    std::vector<Layer> layers;
};

// Grows guides on `surface` from the style, then cooks the render strands.
[[nodiscard]] Result<Layer> grow_layer(const Surface& surface, Region region, const Style& style, std::uint32_t seed,
                                       std::string name = {});
struct DistanceField;
// The same, with guides grown against `field`, a distance field of `surface` (ADR-1505), instead
// of a sphere fitted to it: each guide point keeps clear of the surface and, while the surface is
// within reach under it, is drawn down to lie on the hair beneath (a band that thickens towards
// the tip with `lift`), so hair follows a head's real shape instead of leaving it along the
// tangent where the head curves away (over the ears, at the back). A null field grows as above.
[[nodiscard]] Result<Layer> grow_layer(const Surface& surface, Region region, const Style& style, std::uint32_t seed,
                                       std::string name, const DistanceField* field);
// Points every strand at its sub-clump seed (ADR-1125; Strand::sub_seed) from the strands' root
// positions (`roots`, one per strand; only distances within a guide clump matter). build_strands
// calls it; code that deals its own strands calls it after.
void assign_sub_clumps(Layer& layer, std::span<const math::Vec3> roots);
// Cooks render strands for a layer whose guides are set (grown, loaded or authored).
[[nodiscard]] Result<void> build_strands(Layer& layer, const Surface& surface);

// ADR-2624: strand ambient occlusion baked at rest, the ambient half of what Unreal's hair
// voxelization and Lipp et al. 2026's hair-mesh occlusion give. The rest strands are splatted into
// a fibre density grid (0.7 x projected fibre area per volume, the renderer's fibre opacity) and
// every strand's root, middle and tip march `directions` cosine-weighted rays over the hemisphere
// facing away from the head (a sphere fitted to the roots, which blocks rays), `reach` metres
// each. The result is stored in Strand::occlusion and costs nothing per frame: it rides with the
// strand through simulation, as the guides move it. build_strands and rebind_authored_strands
// call it for scalp, beard and custom layers; other regions (short, sparse) keep 1.
struct OcclusionBake {
    float reach{0.06f};        // metres each ray looks through the hair
    float cell{0.004f};        // density grid cell (m), widened to keep at most 112 cells a side
    float fibre_opacity{0.7f}; // optical depth of one fibre crossing
    bool head{true};           // the fitted root sphere blocks rays
};
void bake_strand_occlusion(Layer& layer, const OcclusionBake& bake = {});
// Regions whose cook bakes occlusion (scalp, beard, custom).
[[nodiscard]] bool bakes_occlusion(Region region) noexcept;
// 18 bits: root, middle and tip occlusion at 6 bits each.
[[nodiscard]] std::uint32_t pack_strand_occlusion(const Strand& s) noexcept;
// The per-strand appearance record the renderer reads after the colour (ADR-2624): the tip
// colour (style tip_color x the strand's tint) and, as an exactly representable integer in w,
// pack_strand_occlusion << 6 | a 6-bit per-strand random.
[[nodiscard]] math::Vec4 strand_appearance(const Layer& layer, const Strand& s) noexcept;

// Authored strand curves to bind (ADR-2304): polylines in the layer's space, curve k spanning
// points[first[k], first[k + 1]). `widths` (one per curve, a multiplier of the style's widths) and
// `colors` (one per curve, a multiplier of root_color) are optional.
struct StrandCurveInput {
    std::span<const math::Vec3> points;
    std::span<const std::uint32_t> first;
    std::span<const float> widths;
    std::span<const math::Vec3> colors;
};
// Replaces the layer's render strands with `curves`, each resampled by arc length to
// strand_segments(style) + 1 points and bound to its three nearest guide roots (inverse squared
// distance, as cooked strands). Strands are shuffled with the layer seed, so any prefix is an even
// LOD. Curves with fewer than two points or no length are skipped; errors name the layer.
[[nodiscard]] Result<void> bind_authored_strands(Layer& layer, const StrandCurveInput& curves);
// Recomputes the binding (guides, weights, frame references) of a layer whose authored points are
// set, e.g. after loading or after its guides were replaced. Keeps the strand order.
[[nodiscard]] Result<void> rebind_authored_strands(Layer& layer);
// Moves authored rest shapes from guides `from` to guides `to` (both guide_points() layouts of the
// layer's guide count) with the same deformation deform_strands applies, then makes `to` the rest
// guides and rebinds. Used when a groom is fitted to a different head.
[[nodiscard]] Result<void> transfer_authored_strands(Layer& layer, std::span<const math::Vec3> from, std::span<const math::Vec3> to);

// Validates sizes, finite values and ranges. Every error names the layer and field.
[[nodiscard]] Result<void> validate(const Groom& groom);

// Flattened guide points (guides * (segments + 1)), the input of deform_strands and of the
// simulation.
[[nodiscard]] std::vector<math::Vec3> guide_points(const Layer& layer);

// Render strands written for a frame: `points_per_strand` points each, xyz + width (metres).
struct StrandBuffer {
    std::vector<math::Vec4> points;
    std::vector<math::Vec3> colors; // per strand: root colour
    // ADR-2624, per strand: tip colour (linear rgb) and, in w, the packed occlusion and random
    // of strand_appearance(). Empty from producers that predate it (drawn as root colour, open).
    std::vector<math::Vec4> appearance;
    std::uint32_t points_per_strand{0};
    std::uint32_t strands{0};
};

struct Lod {
    float strands{1.0f};          // fraction of render strands kept (0..1); widths grow to keep coverage
    std::uint32_t max_segments{0}; // 0 = the layer's segments
    // ADR-1926: metres. When > 0, kept strands widen by 1 / kept (the drawn hair area, and so the
    // opacity of sub-pixel strands, holds) until the widest reaches this width, about a pixel at
    // the head; never less than 1 / sqrt(kept). 0 widens by 1 / sqrt(kept) only.
    float max_width{0.0f};
};

// Rebuilds render strands from the current guide points (`guides`, as guide_points()). Cost is
// strands * points; `lod` trims both.
void deform_strands(const Layer& layer, std::span<const math::Vec3> guides, const Lod& lod, StrandBuffer& out);
// The same, with ranges of strands on `jobs` (bit-identical to the serial result).
void deform_strands(const Layer& layer, std::span<const math::Vec3> guides, const Lod& lod, StrandBuffer& out,
                    jobs::JobSystem* jobs);

// GPU twin of deform_strands (ADR-0982, render/shaders/strand_deform.comp). The per-strand inputs
// never change after cooking: pack them once (five vec4s per strand: blend and clump guide indices
// as uint bits, weights 0 and 1, length, curl phase, root-frame offset, width, colour, seed) and
// upload them (a sixth vec4, ADR-2624, is the strand_appearance record); each frame only the guide points and these parameters go to the GPU.
inline constexpr std::uint32_t kGpuStrandRecordVec4s = 6; // + sub-clump seed (ADR-1125), appearance (ADR-2624)
void pack_gpu_strands(const Layer& layer, std::vector<math::Vec4>& out);
struct GpuDeformParams {
    std::uint32_t strands{0}, points{0}, per_guide{0}, segments{0}; // strands kept by the LOD, points per strand
    std::uint32_t authored_points{0}; // ADR-2307: authored layers, points per stored strand (0: interpolated strands)
    math::Vec4 style0; // clump, clump shape, curl radius, curl radians per unit of guide length
    math::Vec4 style1; // frizz amplitude (m), root width, tip width (LOD-scaled), curl on (1) / off (0)
    // LOD fade (ADR-0998): x where the kept prefix ends (strand count x keep, fractional), y the
    // band before it over which strand widths fall to 0 (in strands; 0 = no fade), z the curl
    // flatness (ADR-1124), w unused.
    math::Vec4 style2;
    math::Vec4 style3; // sub-clump amount and shape (ADR-1125), zw unused
};
// Strand and point counts and style constants for `lod`, exactly as deform_strands uses them.
[[nodiscard]] GpuDeformParams gpu_deform_params(const Layer& layer, const Lod& lod);

// ADR-2307: GPU twin of the authored-strand deform (ADR-2304, render/shaders/strand_authored.comp).
// pack_gpu_authored writes, once, four vec4s per strand (guide indices and the first rest point
// as uint bits; the three weights and the width; the colour; the strand_appearance), then every strand's rest points
// (xyz, arc length from the root). Each frame authored_gpu_knots writes three vec4s per guide knot
// (current point and rest arc length; rest-to-current rotation; rest point), the same tables the
// CPU deform uses. Both are empty when the layer has no usable authored strands; with them
// gpu_deform_params sets `authored_points`, the widths and the LOD fade.
inline constexpr std::uint32_t kGpuAuthoredHeaderVec4s = 4; // + appearance (ADR-2624)
inline constexpr std::uint32_t kGpuAuthoredKnotVec4s = 3;
void pack_gpu_authored(const Layer& layer, std::vector<math::Vec4>& out);
void authored_gpu_knots(const Layer& layer, std::span<const math::Vec3> guides, std::vector<math::Vec4>& out);
// Per authored strand, the farthest any of its rest points lies from a guide's rest point at the
// same arc length (m): a deformed strand stays within this of its guides' current points, which
// bounds the GPU draw. Empty without usable authored strands.
void authored_gpu_reach(const Layer& layer, std::vector<float>& out);

struct GroomStats {
    std::uint32_t layers{0}, guides{0}, strands{0}, points{0};
};
[[nodiscard]] GroomStats stats(const Groom& groom);

// .vgroom: name, layers with region, seed, style and guides. Cooked render strands are not stored;
// authored strands (ADR-2304) are, as 16-bit positions quantised to the layer's bounds.
[[nodiscard]] json::Value to_json(const Groom& groom);
[[nodiscard]] Result<Groom> from_json(const json::Value& doc);

// Least-squares sphere through the surface (a head), used to keep grown guides outside it.
struct Sphere {
    math::Vec3 centre;
    float radius{0};
};
[[nodiscard]] Sphere fit_sphere(std::span<const math::Vec3> points) noexcept;
// The cranium of a head surface (ADR-1504): a sphere fitted to the part of the surface above
// the first fit's centre, refitted a few times, so a selection that also holds the face, jaw and
// neck (a character mesh's head) is not dragged down and forward by them. Region masks read the
// hairline from it. Falls back to fit_sphere when too few points are above.
[[nodiscard]] Sphere fit_head_sphere(const Surface& surface);

// Where each region grows on a head (ADR-0370), for heads without painted masks: a per-vertex
// mask (0..1) for `surface` from each vertex's direction from the head centre, with +Y up and
// `forward` the way the face looks. Scalp is the cap above a hairline that is high at the
// forehead and low at the nape; brows, lashes, moustache, beard and sideburns are soft-edged
// patches of the face; Body and Custom grow everywhere.
[[nodiscard]] std::vector<float> region_mask(const Surface& surface, Region region, const Sphere& head,
                                             math::Vec3 forward = {0, 0, 1});
// The eye centres of a head (ADR-1506), in the surface's space, in either order.
struct Eyes {
    math::Vec3 a, b;
};
// Brow and lash masks placed from the eyes (ADR-1506) rather than from a head sphere, whose
// centre a character mesh's face, jaw and neck move: brows in a band 10-23 mm above each eye
// (for 64 mm between the eyes; everything scales with that distance) from just inside the eye
// to past its outer corner, the tail dropping a little, and lashes along the upper lid margin,
// both only on skin in front of the eye that faces forward. Other regions return an empty mask.
[[nodiscard]] std::vector<float> eye_region_mask(const Surface& surface, Region region, const Eyes& eyes,
                                                 math::Vec3 forward = {0, 0, 1});
// A smooth head-shaped surface (an ellipsoid slightly longer front to back) of `radius` metres,
// centred on the origin, to grow a groom on when no head mesh is given.
[[nodiscard]] Surface make_head_surface(float radius, std::uint32_t rings = 32);

} // namespace gamut::groom
