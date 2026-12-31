// SPDX-License-Identifier: Apache-2.0
#pragma once
// Hair cards from a strand groom (ADR-1133): the low-tier and far-LOD fallback. Every guide that
// strands clump toward becomes one textured ribbon along its rest curve, as wide as the strands
// it replaces (measured per station), lying along the scalp. A texture atlas is baked from the
// strands themselves in each card's own space (coverage, depth, root-to-tip, strand id), and the
// cards are re-posed every frame from the same simulated guide points the strands use, so a
// character switches between strands and cards without a separate card groom or a DCC round trip.

#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/groom/groom.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace gamut::groom {

struct CardOptions {
    std::uint32_t segments{0};       // quads along a card; 0 = the guide's segments (1 .. kMaxGuideSegments)
    std::uint32_t min_strands{3};    // clumps with fewer strands get no card
    float width_scale{1.0f};         // card width over the measured clump width (0.25 .. 4)
    float coverage{0.9f};            // share of the clump's strands (laterally) inside the card (0.5 .. 1)
    float min_width{0.002f};         // metres
    float max_width{0.04f};          // metres: a stray strand cannot widen a card past this
    float bend{0.15f};               // centre lift of a three-wide card, fraction of its half width (0 = flat)
    std::uint32_t atlas_size{1024};  // texels per side (64 .. 8192, power of two)
    std::uint32_t atlas_tiles{4};    // tiles per atlas side (tiles^2 card textures; 1 .. 16)
    float min_texel_width{0.75f};    // strands are drawn at least this many texels wide
};

// The card mesh. Vertices run root to tip, three across (left, centre, right) per station.
struct CardMesh {
    std::vector<math::Vec3> positions, normals;
    std::vector<math::Vec4> tangents;            // xyz root-to-tip, w = +1
    std::vector<std::array<float, 2>> uvs;       // into the atlas (v = 0 at the root)
    std::vector<math::Vec3> colors;              // mean colour of the strands at that station
    std::vector<std::uint32_t> indices;          // triangles, counter-clockwise seen from the normal side
    // Deformation binding: per vertex the guide, the station's guide parameter (point index +
    // fraction) and the offset in the guide's rest frame (tangent, side, normal).
    std::vector<std::uint32_t> guide;
    std::vector<float> station;
    std::vector<math::Vec3> offset;
    std::vector<std::uint32_t> card_guide;       // per card: its guide
    std::vector<std::uint32_t> card_tile;        // per card: its atlas tile
    std::vector<float> card_width;               // per card: widest station (m)
    std::vector<float> card_mean_width;          // per card: mean station width (m)
    std::uint32_t vertices_per_card{0};
    std::uint32_t strands_covered{0};            // strands of the clumps that got a card
    [[nodiscard]] std::size_t cards() const noexcept { return card_guide.size(); }
};

// RGBA8 atlas: R coverage, G depth (128 = on the card, higher = toward its normal), B root to tip
// along the strand (0 .. 255), A a random value per strand (0 where empty).
struct CardAtlas {
    std::uint32_t size{0}, tiles{0};
    std::vector<std::uint8_t> rgba;
    [[nodiscard]] std::array<std::uint8_t, 4> at(std::uint32_t x, std::uint32_t y) const noexcept {
        const std::size_t i = (std::size_t(y) * size + x) * 4;
        return {rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
    }
};

struct HairCards {
    CardMesh mesh;
    CardAtlas atlas;
};

// Builds cards from `layer`'s rest guides and render strands (call after build_strands).
[[nodiscard]] Result<HairCards> make_cards(const Layer& layer, const CardOptions& options = {});

// Clump-strand tier (ADR-1133): a layer with one wide, uncurled strand per card, on the card's
// guide and as wide as the card on average, for the strand renderer at far LODs. Its guides are
// the source layer's, so the same simulated guide points drive it.
[[nodiscard]] Layer clump_strand_layer(const Layer& layer, const CardMesh& cards);

// Far-LOD tiers at runtime (ADR-1924). Thinned strands keep only a fraction f of the strands
// with widths grown by 1/sqrt(f), so their coverage falls as sqrt(f) and a distant head turns
// see-through; the clump tier draws one card-wide strand per clump on the same simulated guides
// instead, keeping the silhouette at a fraction of the points.
// Cards (ADR-2308): the card mesh itself, alpha-tested with its atlas, for low quality settings,
// very small heads and devices without strand shaders.
enum class GroomTier : std::uint8_t { Strands, Clumps, Cards };
// The clump tier takes over once the strand LOD keeps fewer than this many strands per clump
// strand, and hands back above 1.25 times as many (hysteresis, so a groom does not flicker).
inline constexpr float kClumpTierStrands = 10.0f;
// The clump tier of `layer` (cards measured from its strands, then clump_strand_layer), or an
// error when its clumps are too small to stand for the strands: fewer than 8 cards, or cards
// covering under 80% of the strands (brows, lashes, sparse body hair).
[[nodiscard]] Result<Layer> make_clump_tier(const Layer& layer);
// The tier for `layer` drawn at `lod`, with `clump_strands` strands in its clump tier (0: none).
// Always strands at full count (lod.strands >= 1).
[[nodiscard]] GroomTier select_tier(const Layer& layer, std::size_t clump_strands, const Lod& lod, GroomTier previous) noexcept;
// Coverage of drawn strands: the sum over segments of length x mean width (m^2), the area the
// hair hides seen side on. For comparing LOD tiers.
[[nodiscard]] double strand_coverage(const StrandBuffer& strands) noexcept;

// ADR-2308: the colour texture cards draw with, from the atlas (RGBA8, same size): alpha is the
// coverage; RGB is a grey that darkens toward the roots (light reaches the tips more) and varies
// a little per strand, multiplied in the shader by the card's vertex colours.
[[nodiscard]] std::vector<std::uint8_t> card_albedo(const CardAtlas& atlas);
// ADR-2496: the full mip chain of card_albedo for a square power-of-two atlas, level 0 first
// (sizes size, size/2 .. 1). Each level averages 2x2 texels, colour weighted by alpha, then scales
// its alpha so the share of texels at or above `alpha_cutoff` matches level 0. A plain box
// filter thins sub-texel strands below the cutoff, so alpha-tested cards vanished at a distance.
[[nodiscard]] std::vector<std::vector<std::uint8_t>> card_albedo_mips(const CardAtlas& atlas, float alpha_cutoff = 0.5f);
// ADR-2308: whether a layer drawn at `pixels` (projected head height, hair detail applied) shows
// as cards: always without strand shaders, else when `card_pixels` > 0 and the head is smaller.
// Hysteresis: cards hand back to strands above 1.25 x card_pixels.
[[nodiscard]] bool wants_cards(float pixels, float card_pixels, bool strand_shaders, bool previous) noexcept;

// Re-poses the cards from guide points (as guide_points(), e.g. the simulation's). `head` turns
// every root frame (the head joint's rotation since rest), so a rigid head motion moves the cards
// rigidly; past the root each frame follows its guide by parallel transport.
void deform_cards(const Layer& layer, const CardMesh& mesh, std::span<const math::Vec3> guides, math::Quat head,
                  std::vector<math::Vec3>& positions, std::vector<math::Vec3>& normals);

} // namespace gamut::groom
