// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom hair structures (ADR-1116): procedural generators for the hairstyles that a
// comb, clump and curl cannot make because their hair is woven or gathered: plaits (two-strand
// rope twists and three-strand braids, hanging, French and Dutch), ponytails, buns and locs.
// Each generator writes authored curves (a CurveBuffer, one curve per lock of fibres) that
// layer_from_curves turns into a groom layer, so a structure simulates, binds to the skin, takes
// the editing brushes and renders like any other layer. Each curve also carries its tie point,
// the arc fraction up to which the hair is held to the head (Guide::tie), so a ponytail swings
// from its band and a French braid stays woven to the scalp.
#pragma once
#include "gamut/groom/curves.hpp"
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace gamut::groom {

// Owning storage for a CurveSet, with a per-curve tie (arc fraction 0..1 held to the head).
struct CurveBuffer {
    std::vector<math::Vec3> points;
    std::vector<std::uint32_t> first{0};
    std::vector<math::Vec3> normals;
    std::vector<float> widths;
    std::vector<float> ties;
    std::vector<std::uint32_t> leaders; // per curve: the curve it rides, or kNoLeader (ADR-1117)

    // Returns the new curve's index.
    std::uint32_t add(std::span<const math::Vec3> curve, math::Vec3 normal, float width, float tie,
                      std::uint32_t leader = kNoLeader);
    void append(const CurveBuffer& other);
    [[nodiscard]] std::size_t count() const noexcept { return first.empty() ? 0 : first.size() - 1; }
    [[nodiscard]] std::span<const math::Vec3> curve(std::size_t c) const noexcept {
        return std::span<const math::Vec3>(points).subspan(first[c], first[c + 1] - first[c]);
    }
    [[nodiscard]] CurveSet view() const noexcept { return {points, first, normals, widths, ties, leaders}; }
};

// The head a structure wraps around: a sphere (fit_sphere of the scalp), up and the face
// direction. Hair is kept `clearance` metres off it.
struct HeadFrame {
    Sphere head{{0, 0, 0}, 0.095f};
    math::Vec3 up{0, 1, 0};
    math::Vec3 forward{0, 0, 1};
    float clearance{0.003f};
    // Optional signed distance to the real skin (metres, + outside; ADR-1118). When set, curves
    // keep `clearance` off the skin itself (ears, nape, a non-round skull) instead of off `head`,
    // which then only orients them. mimic::hair_scalp provides one for a MIMIC Human.
    std::function<float(math::Vec3)> skin;
};

// A path over the head from direction `from` to direction `to` (seen from the head's centre, a
// great circle), `offset` off the skin (or the sphere when there is no skin field): the spine of a
// French braid or cornrow laid along the scalp (ADR-1118).
[[nodiscard]] std::vector<math::Vec3> head_path(const HeadFrame& head, math::Vec3 from, math::Vec3 to, float offset,
                                                std::uint32_t samples = 48);

enum class Weave : std::uint8_t {
    Twist, // two strands wound round each other (rope twist, Senegalese twist)
    Plait, // three strands crossed alternately over the middle (classic braid)
};

// A plait along a spine. The plait strands cross over the spine's top face (`out`); `dutch`
// crosses them under instead, so the braid stands proud of the head. With `feed` > 0 the braid
// is French (Dutch): fibres join it progressively over that fraction of the spine, each rooted on
// the head beside the spine where it is picked up, so the braid is woven into the scalp hair.
struct BraidSpec {
    std::vector<math::Vec3> spine; // centreline, start to end; at least 2 points
    math::Vec3 out{0, 0, -1};      // away from the head at the spine start (transported along it)
    Weave weave{Weave::Plait};
    bool dutch{false};
    float width{0.018f};           // half-width of the crossing at the start (metres)
    float end_width{0.6f};         // width and strand radius at the end, fraction of the start
    float pitch{0.04f};            // spine length per full crossing cycle (metres)
    float strand_radius{0.0065f};  // radius of one plait strand's bundle (metres)
    float tightness{0.85f};        // 1 packs the strands against each other; lower loosens the weave
    float twist{0.5f};             // turns of each bundle's fibres about its own axis per crossing cycle
    std::uint32_t fibres{20};      // curves (locks) per plait strand
    float tail{0.06f};             // loose hair after the band at the end (metres; 0 = no tail)
    float tail_spread{2.2f};       // tail radius at its end, as a multiple of the bundle at the band
    float feed{0.0f};              // French: fraction of the spine over which fibres join (0..0.9)
    float catchment{0.045f};       // French: how far beside the spine fed fibres root (metres)
    float frizz{0.0f};             // fibre wander off the bundle, fraction of the bundle radius
    HeadFrame head;                // French roots and clearance
    std::uint32_t samples_per_cycle{10};
    std::uint32_t seed{1};
    // ADR-1117: write the spine (through the tail) as a zero-width leader curve first and make every
    // fibre ride it, so the braid simulates as one rope and keeps its weave.
    bool bundle{true};
};

// Plait strand centrelines (weave strand count of them, `samples` points each) without fibres:
// for tests, previews and guide-only LODs.
[[nodiscard]] std::vector<std::vector<math::Vec3>> braid_strands(const BraidSpec& spec, std::uint32_t samples);
[[nodiscard]] CurveBuffer braid(const BraidSpec& spec);

enum class Gather : std::uint8_t {
    Ponytail, // a loose tail from the band
    Braid,    // the tail is plaited (BraidSpec defaults with the tail's width)
    Bun,      // the tail coils round the band and tucks under
};

// Hair gathered from the scalp into a band (a ponytail, a braided tail or a bun). The roots
// are the scalp hair being gathered (any sampling: a grown layer's guide roots, a MIMIC scalp).
struct GatherSpec {
    HeadFrame head;
    std::span<const math::Vec3> roots;
    std::span<const math::Vec3> normals; // optional, per root
    math::Vec3 tie{0, 0.07f, -0.07f};    // the band (projected to the head surface plus clearance)
    float tie_radius{0.011f};            // radius of the gathered hair at the band (metres)
    float sweep{0.6f};                   // 1 hugs the head all the way to the band, 0 runs straight to it
    Gather tail{Gather::Ponytail};
    math::Vec3 tail_direction{0, -0.4f, -1}; // the tail leaves the band this way, then hangs
    float tail_length{0.22f};
    float tail_spread{2.5f};             // ponytail radius at its end, as a multiple of tie_radius
    float hang{0.7f};                    // how far the tail turns toward gravity along its length (0..1)
    float bun_radius{0.035f};            // bun: outer radius of the coil
    float bun_turns{1.6f};               // bun: turns of the coil
    float tie_width{0.0015f};            // lock width written per curve (drives strand density)
    float wave{0.0f};                    // ponytail: wave amplitude, fraction of the local radius
    float wave_pitch{0.05f};             // ponytail: metres per wave
    std::uint32_t samples{48};
    std::uint32_t seed{1};
    // ADR-1117: the tail rides one zero-width core curve (always for a braided tail; a bun is held
    // whole). A loose ponytail swings as one mass with `bundle`, hair by hair without.
    bool bundle{false};
};

[[nodiscard]] CurveBuffer gather(const GatherSpec& spec);

// Locs (dreadlocks) or coil-out twists: each root grows one rope of hair, a tight coil of fibres
// round a hanging core. `coil_radius` is the rope radius and `coil_pitch` the length of hair per
// turn of its fibres; length and hang as for a ponytail.
struct LocSpec {
    HeadFrame head;
    std::span<const math::Vec3> roots;
    std::span<const math::Vec3> normals;
    float length{0.18f};
    float length_variation{0.2f};
    float rope_radius{0.0045f};
    float coil_pitch{0.012f};
    std::uint32_t fibres{6};     // curves per loc
    float lift{0.35f};           // how far the loc stands off the head before it hangs (0..1)
    float hang{0.85f};
    float frizz{0.08f};          // fraction of the rope radius
    std::uint32_t samples{40};
    std::uint32_t seed{1};
    bool bundle{true}; // ADR-1117: each loc's fibres ride its core (a zero-width leader curve)
    // Optional per root (ADR-2674): the loc's centreline, root first (at least 2 points), in place
    // of the hanging one; `length` and `lift` then do not apply to that root's loc.
    std::span<const std::vector<math::Vec3>> cores;
};

[[nodiscard]] CurveBuffer locs(const LocSpec& spec);

// Turns a structure into a layer (layer_from_curves with the curve ties), with clump and curl
// disabled in `style` (a structure's fibres are already where they should be).
[[nodiscard]] Result<Layer> structure_layer(const Surface& surface, const CurveBuffer& curves, Style style, std::uint32_t seed,
                                            std::string name = {});

} // namespace gamut::groom
